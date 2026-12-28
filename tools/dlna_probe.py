#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""dlna_probe.py -- 最小 DLNA 控制点（DMC）与协议断言工具

用途：
  discover  发现局域网里的 DMR（发 M-SEARCH 组播，收 ssdp:all 应答）
  desc      取设备描述与 3 份 SCPD，校验字段是否齐全
  suite     跑一整套断言（描述 / protocolInfo / 传输状态机 / 音量 / GENA 事件），
            输出 PASS/FAIL 表，失败时退出码非 0 —— 可直接当 P1/P2 的验收脚本

为什么不用现成客户端：手机 App 不可回归、不可脚本化。这个工具能在 PC 上把
"设备像不像一个合格的 DMR" 全部断言掉，出问题时能一眼看出是哪一层坏了。

用法：
  python tools/dlna_probe.py discover
  python tools/dlna_probe.py desc 192.0.2.10:8090
  python tools/dlna_probe.py suite 192.0.2.10:8090
  python tools/dlna_probe.py suite            # 自动发现第一台
  python tools/dlna_probe.py suite --url http://192.0.2.10:8090/rootDesc.xml
"""

import argparse
import re
import socket
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

MCAST = "239.255.255.250"
SSDP_PORT = 1900
SERVICES = {
    "AVTransport": "urn:schemas-upnp-org:service:AVTransport:1",
    "RenderingControl": "urn:schemas-upnp-org:service:RenderingControl:1",
    "ConnectionManager": "urn:schemas-upnp-org:service:ConnectionManager:1",
}
REQUIRED_ACTIONS = {
    "AVTransport": ["SetAVTransportURI", "GetTransportInfo", "GetPositionInfo",
                    "GetMediaInfo", "Play", "Pause", "Stop", "Seek"],
    "RenderingControl": ["GetVolume", "SetVolume", "GetMute", "SetMute"],
    "ConnectionManager": ["GetProtocolInfo", "GetCurrentConnectionIDs",
                          "GetCurrentConnectionInfo"],
}
VERBOSE = False


def log(msg):
    print(msg, flush=True)


def vlog(msg):
    if VERBOSE:
        print("    " + msg, flush=True)


# ------------------------------------------------------------------ 基础

def local_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    finally:
        s.close()


def http_get(url, timeout=6):
    with urllib.request.urlopen(url, timeout=timeout) as r:
        return r.status, r.read().decode("utf-8", "ignore")


def parse_headers(text):
    """SSDP 应答/请求头 → 字典。键统一大写，并把 '_' 归一成 '-'。"""
    out = {}
    for line in text.split("\r\n")[1:]:
        k, sep, v = line.partition(":")
        if not sep:
            continue
        out[k.strip().upper().replace("_", "-")] = v.strip()
    return out


def tag(text, name):
    m = re.search(r"<%s[^>]*>(.*?)</%s>" % (name, name), text, re.S | re.I)
    return m.group(1).strip() if m else None


# ------------------------------------------------------------------ 发现

def discover(st="ssdp:all", wait=3.0, want_dmr=False):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF,
                 socket.inet_aton(local_ip()))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
    s.settimeout(0.3)
    msg = ("M-SEARCH * HTTP/1.1\r\n"
           "HOST: %s:%d\r\n"
           "MAN: \"ssdp:discover\"\r\n"
           "MX: 2\r\n"
           "ST: %s\r\n\r\n") % (MCAST, SSDP_PORT, st)
    s.sendto(msg.encode(), (MCAST, SSDP_PORT))
    found = {}
    t0 = time.time()
    while time.time() - t0 < wait:
        try:
            data, addr = s.recvfrom(8192)
        except socket.timeout:
            continue
        except OSError:
            break
        text = data.decode("utf-8", "ignore")
        if not text.upper().startswith("HTTP/1.1 200"):
            continue
        h = parse_headers(text)
        loc = h.get("LOCATION")
        if not loc:
            continue
        if want_dmr and "mediaRenderer" not in (h.get("ST", "") + h.get("USN", "")).lower():
            continue
        found.setdefault(loc, {"location": loc, "addr": addr,
                               "st": set(), "usn": h.get("USN", ""),
                               "server": h.get("SERVER", ""),
                               "x-dlnadoc": h.get("X-DLNADOC", "")})
        found[loc]["st"].add(h.get("ST", ""))
    s.close()
    return list(found.values())


# ------------------------------------------------------------------ 描述

def load_desc(location):
    url = location
    if not url.startswith("http"):
        url = "http://" + url
    if not url.endswith(".xml"):
        url = url.rstrip("/") + "/rootDesc.xml"
    status, xml = http_get(url)
    if status != 200:
        raise RuntimeError("取描述失败：HTTP %d %s" % (status, url))
    return url, xml


def services_from_desc(base_url, xml):
    out = {}
    for block in re.findall(r"<service>(.*?)</service>", xml, re.S | re.I):
        stype = tag(block, "serviceType") or ""
        name = stype.rsplit(":", 2)[-2] if stype.count(":") >= 2 else stype
        out[name] = {
            "serviceType": stype,
            "serviceId": tag(block, "serviceId") or "",
            "SCPDURL": urllib.parse.urljoin(base_url, tag(block, "SCPDURL") or ""),
            "controlURL": urllib.parse.urljoin(base_url, tag(block, "controlURL") or ""),
            "eventSubURL": urllib.parse.urljoin(base_url, tag(block, "eventSubURL") or ""),
        }
    return out


# ------------------------------------------------------------------ SOAP

def xml_esc(s):
    return (str(s).replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
            .replace('"', "&quot;"))


def soap(ctrl_url, service_type, action, args=None, timeout=10):
    inner = "".join("<%s>%s</%s>" % (k, xml_esc(v), k) for k, v in (args or {}).items())
    body = (
        '<?xml version="1.0" encoding="utf-8"?>'
        '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
        's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
        '<s:Body><u:%s xmlns:u="%s">%s</u:%s></s:Body></s:Envelope>'
    ) % (action, service_type, inner, action)
    req = urllib.request.Request(ctrl_url, data=body.encode("utf-8"), headers={
        "Content-Type": 'text/xml; charset="utf-8"',
        "SOAPACTION": '"%s#%s"' % (service_type, action),
        "User-Agent": "xiaozhi-probe/0.1",
    })
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read().decode("utf-8", "ignore")
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", "ignore")


# ------------------------------------------------------------------ GENA 接收端

class EventSink:
    """临时 HTTP 监听，收 NOTIFY，用于验证事件订阅。"""

    def __init__(self):
        sink = self
        self.events = []
        self.ready = threading.Event()
        self.sid = None

        class H(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *a):
                pass

            def do_NOTIFY(self):
                n = int(self.headers.get("Content-Length") or 0)
                body = self.rfile.read(n).decode("utf-8", "ignore") if n else ""
                sink.events.append({"sid": self.headers.get("SID", ""),
                                    "seq": self.headers.get("SEQ", ""),
                                    "body": body})
                self.send_response(200)
                self.send_header("Content-Length", "0")
                self.end_headers()

        class Srv(ThreadingHTTPServer):
            allow_reuse_address = False
            daemon_threads = True

        self.httpd = Srv(("0.0.0.0", 0), H)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    @property
    def callback(self):
        return "http://%s:%d/cb" % (local_ip(), self.port)

    def close(self):
        self.httpd.shutdown()


def subscribe(event_url, callback, timeout="Second-300"):
    req = urllib.request.Request(event_url, method="SUBSCRIBE", headers={
        "CALLBACK": "<%s>" % callback,
        "NT": "upnp:event",
        "TIMEOUT": timeout,
        "User-Agent": "xiaozhi-probe/0.1",
    })
    try:
        with urllib.request.urlopen(req, timeout=8) as r:
            return r.status, r.headers.get("SID", ""), r.headers.get("TIMEOUT", "")
    except urllib.error.HTTPError as e:
        return e.code, "", ""


def unsubscribe(event_url, sid):
    req = urllib.request.Request(event_url, method="UNSUBSCRIBE",
                                 headers={"SID": sid, "User-Agent": "xiaozhi-probe/0.1"})
    try:
        with urllib.request.urlopen(req, timeout=8) as r:
            return r.status
    except urllib.error.HTTPError as e:
        return e.code


# ------------------------------------------------------------------ 断言套件

class Suite:
    def __init__(self):
        self.ok = 0
        self.bad = 0

    def check(self, name, cond, extra=""):
        mark = "PASS" if cond else "FAIL"
        line = "  %-4s %s" % (mark, name)
        if extra:
            line += "   [%s]" % extra
        log(line)
        if cond:
            self.ok += 1
        else:
            self.bad += 1
        return cond


def run_suite(location):
    s = Suite()
    base, desc = load_desc(location)
    log("目标 %s" % base)

    # --- 描述层
    dev_type = tag(desc, "deviceType") or ""
    s.check("deviceType 是 MediaRenderer:1", "MediaRenderer:1" in dev_type, dev_type)
    friendly = tag(desc, "friendlyName") or ""
    s.check("有 friendlyName", bool(friendly), friendly)
    s.check("有 UDN", bool(tag(desc, "UDN")), tag(desc, "UDN") or "")
    s.check("声明 X_DLNADOC DMR-1.50", "DMR-1.50" in desc)
    svcs = services_from_desc(base, desc)
    for name in SERVICES:
        s.check("描述含 service %s" % name, name in svcs,
                svcs.get(name, {}).get("serviceType", "缺失"))
    if not svcs:
        return s

    # --- SCPD 层
    for name, info in svcs.items():
        try:
            st, xml = http_get(info["SCPDURL"])
        except Exception as e:                              # noqa: BLE001
            s.check("%s SCPD 可取" % name, False, str(e))
            continue
        s.check("%s SCPD 可取" % name, st == 200 and "<scpd" in xml, "HTTP %s" % st)
        for act in REQUIRED_ACTIONS.get(name, []):
            s.check("  %s 含 action %s" % (name, act), ("<name>%s</name>" % act) in xml)

    # --- protocolInfo
    cm = svcs.get("ConnectionManager", {}).get("controlURL")
    avt = svcs.get("AVTransport", {}).get("controlURL")
    rc = svcs.get("RenderingControl", {}).get("controlURL")
    if not (cm and avt and rc):
        return s
    st, body = soap(cm, SERVICES["ConnectionManager"], "GetProtocolInfo")
    sink = tag(body, "Sink") or ""
    s.check("GetProtocolInfo 有 Sink", st == 200 and len(sink) > 20, "%d 字符" % len(sink))
    for t in ("audio/mpeg", "audio/mp4", "audio/flac", "audio/wav"):
        s.check("  Sink 声明 %s" % t, t in sink)
    s.check("  Sink 声明 MP3 profile", "DLNA.ORG_PN=MP3" in sink)
    # 声明即承诺：写了 audio/mp4 就必须真能解 AAC（2026-12-13 实测网易云会给 MP4/AAC-LC）
    s.check("  Sink 的 audio/mp4 带 AAC profile", "DLNA.ORG_PN=AAC_ISO" in sink)

    # --- 传输状态机
    st, body = soap(avt, SERVICES["AVTransport"], "GetTransportInfo",
                    {"InstanceID": "0"})
    initial = tag(body, "CurrentTransportState")
    s.check("GetTransportInfo 可用", st == 200 and bool(initial), str(initial))
    if initial == "NO_MEDIA_PRESENT":
        st, body = soap(avt, SERVICES["AVTransport"], "Play",
                        {"InstanceID": "0", "Speed": "1"})
        s.check("无媒体时 Play 拒绝（701）", st == 500 and "701" in body, "HTTP %s" % st)
    else:
        log("  skip 无媒体 Play 断言（当前态 %s）" % initial)

    uri = "http://192.0.2.1/probe-nonexistent.mp3"      # TEST-NET-1，不会真的连
    st, body = soap(avt, SERVICES["AVTransport"], "SetAVTransportURI",
                    {"InstanceID": "0", "CurrentURI": uri, "CurrentURIMetaData": ""})
    s.check("SetAVTransportURI 成功", st == 200, "HTTP %s" % st)
    st, body = soap(avt, SERVICES["AVTransport"], "GetTransportInfo", {"InstanceID": "0"})
    s.check("  设置后 STOPPED", tag(body, "CurrentTransportState") == "STOPPED",
            tag(body, "CurrentTransportState"))
    st, body = soap(avt, SERVICES["AVTransport"], "GetMediaInfo", {"InstanceID": "0"})
    s.check("  GetMediaInfo 回显 URI", uri in (body or ""), "")

    soap(avt, SERVICES["AVTransport"], "Play", {"InstanceID": "0", "Speed": "1"})
    st, body = soap(avt, SERVICES["AVTransport"], "GetTransportInfo", {"InstanceID": "0"})
    s.check("Play → PLAYING", tag(body, "CurrentTransportState") == "PLAYING",
            tag(body, "CurrentTransportState"))
    st, b1 = soap(avt, SERVICES["AVTransport"], "GetPositionInfo", {"InstanceID": "0"})
    t1 = tag(b1, "RelTime")
    time.sleep(2.2)
    st, b2 = soap(avt, SERVICES["AVTransport"], "GetPositionInfo", {"InstanceID": "0"})
    t2 = tag(b2, "RelTime")
    s.check("进度在走", bool(t1) and t1 != t2, "%s → %s" % (t1, t2))

    soap(avt, SERVICES["AVTransport"], "Pause", {"InstanceID": "0"})
    st, body = soap(avt, SERVICES["AVTransport"], "GetTransportInfo", {"InstanceID": "0"})
    s.check("Pause → PAUSED_PLAYBACK", tag(body, "CurrentTransportState") == "PAUSED_PLAYBACK",
            tag(body, "CurrentTransportState"))
    st, body = soap(avt, SERVICES["AVTransport"], "Seek",
                    {"InstanceID": "0", "Unit": "REL_TIME", "Target": "00:01:00"})
    s.check("Seek(REL_TIME) 成功", st == 200, "HTTP %s" % st)
    st, body = soap(avt, SERVICES["AVTransport"], "GetPositionInfo", {"InstanceID": "0"})
    s.check("  位置约 00:01:00", (tag(body, "RelTime") or "").startswith("00:01:00"),
            tag(body, "RelTime"))
    st, body = soap(avt, SERVICES["AVTransport"], "Seek",
                    {"InstanceID": "0", "Unit": "BOGUS", "Target": "x"})
    s.check("非法 Seek 拒绝（710）", st == 500 and "710" in body, "HTTP %s" % st)
    soap(avt, SERVICES["AVTransport"], "Stop", {"InstanceID": "0"})
    st, body = soap(avt, SERVICES["AVTransport"], "GetTransportInfo", {"InstanceID": "0"})
    s.check("Stop → STOPPED", tag(body, "CurrentTransportState") == "STOPPED",
            tag(body, "CurrentTransportState"))

    # --- 音量 / 静音（先记原值，测完还原：真机上这是别人的设备状态）
    st, body = soap(rc, SERVICES["RenderingControl"], "GetVolume",
                    {"InstanceID": "0", "Channel": "Master"})
    old_vol = tag(body, "CurrentVolume")
    st, body = soap(rc, SERVICES["RenderingControl"], "GetMute",
                    {"InstanceID": "0", "Channel": "Master"})
    old_mute = tag(body, "CurrentMute")
    soap(rc, SERVICES["RenderingControl"], "SetVolume",
         {"InstanceID": "0", "Channel": "Master", "DesiredVolume": "37"})
    st, body = soap(rc, SERVICES["RenderingControl"], "GetVolume",
                    {"InstanceID": "0", "Channel": "Master"})
    s.check("SetVolume 37 生效", tag(body, "CurrentVolume") == "37",
            tag(body, "CurrentVolume"))
    soap(rc, SERVICES["RenderingControl"], "SetMute",
         {"InstanceID": "0", "Channel": "Master", "DesiredMute": "1"})
    st, body = soap(rc, SERVICES["RenderingControl"], "GetMute",
                    {"InstanceID": "0", "Channel": "Master"})
    s.check("SetMute 1 生效", tag(body, "CurrentMute") == "1", tag(body, "CurrentMute"))
    if old_mute is not None:
        soap(rc, SERVICES["RenderingControl"], "SetMute",
             {"InstanceID": "0", "Channel": "Master", "DesiredMute": old_mute})
    else:
        soap(rc, SERVICES["RenderingControl"], "SetMute",
             {"InstanceID": "0", "Channel": "Master", "DesiredMute": "0"})

    # --- 错误码
    st, body = soap(avt, SERVICES["AVTransport"], "BogusAction", {"InstanceID": "0"})
    s.check("未知 action → 401", st == 500 and "401" in body, "HTTP %s" % st)

    # --- GENA
    ev = svcs["AVTransport"]["eventSubURL"]
    sink = EventSink()
    try:
        code, sid, tmo = subscribe(ev, sink.callback)
        s.check("SUBSCRIBE 返回 SID", code == 200 and sid.startswith("uuid:"),
                "HTTP %s SID=%s" % (code, sid))
        deadline = time.time() + 4
        while time.time() < deadline and not sink.events:
            time.sleep(0.1)
        s.check("收到初始 NOTIFY", bool(sink.events),
                "seq=%s" % (sink.events[0]["seq"] if sink.events else "-"))
        if sink.events:
            s.check("  NOTIFY 含 TransportState", "TransportState" in sink.events[0]["body"])
        soap(avt, SERVICES["AVTransport"], "Play", {"InstanceID": "0", "Speed": "1"})
        deadline = time.time() + 4
        while time.time() < deadline and len(sink.events) < 2:
            time.sleep(0.1)
        s.check("状态变化触发 NOTIFY", len(sink.events) >= 2, "共 %d 条" % len(sink.events))
        if sid:
            s.check("UNSUBSCRIBE 成功", unsubscribe(ev, sid) == 200)
    finally:
        sink.close()

    # --- 收尾：把设备还原（停止播放、音量/静音回原值），不留下测试痕迹
    soap(avt, SERVICES["AVTransport"], "Stop", {"InstanceID": "0"})
    if old_vol is not None:
        soap(rc, SERVICES["RenderingControl"], "SetVolume",
             {"InstanceID": "0", "Channel": "Master", "DesiredVolume": old_vol})
        vlog("已还原音量 %s" % old_vol)

    return s


# ------------------------------------------------------------------ main

def cmd_play(target, media_url, wait_s, do_stop, seek_to=""):
    """推一个 URI 上去并播放，每秒打印状态/位置。P3 验收用，不依赖手机。"""
    base, xml = load_desc(target)
    svcs = services_from_desc(base, xml)
    avt = svcs["AVTransport"]["controlURL"]
    svt = svcs["AVTransport"]["serviceType"]

    st, _ = soap(avt, svt, "SetAVTransportURI",
                 {"InstanceID": "0", "CurrentURI": media_url, "CurrentURIMetaData": ""})
    log("SetAVTransportURI -> HTTP %d" % st)
    if st != 200:
        return 1
    st, _ = soap(avt, svt, "Play", {"InstanceID": "0", "Speed": "1"})
    log("Play -> HTTP %d" % st)
    if st != 200:
        return 1

    t0 = time.time()
    seek_done = False
    while time.time() - t0 < wait_s:
        time.sleep(1.0)
        el = int(time.time() - t0)
        # 播放中拖进度：验证 Seek 真的把音频挪过去（P3 的 seek 改动全靠这条）
        if seek_to and not seek_done and el >= 3:
            parts = (seek_to.split(":") + ["0", "0"])[:3]
            tgt = "%02d:%02d:%02d" % (int(parts[0]), int(parts[1]), int(parts[2]))
            st, _ = soap(avt, svt, "Seek",
                         {"InstanceID": "0", "Unit": "REL_TIME", "Target": tgt})
            log("Seek %s -> HTTP %d" % (tgt, st))
            seek_done = True
        _, ti = soap(avt, svt, "GetTransportInfo", {"InstanceID": "0"})
        _, pi = soap(avt, svt, "GetPositionInfo", {"InstanceID": "0"})
        _, mi = soap(avt, svt, "GetMediaInfo", {"InstanceID": "0"})
        log("t+%2ds state=%-9s pos=%-8s dur=%-8s codec=%s" % (
            el,
            tag(ti, "CurrentTransportState") or "?",
            tag(pi, "RelTime") or "?",
            tag(pi, "TrackDuration") or "?",
            tag(mi, "CurrentURIMetaData") or "-"))

    if do_stop:
        soap(avt, svt, "Stop", {"InstanceID": "0"})
        log("已发送 Stop")
    return 0


def main():
    global VERBOSE
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["discover", "desc", "suite", "play"])
    ap.add_argument("target", nargs="?", help="ip:port 或 http://.../rootDesc.xml")
    ap.add_argument("--url", default="")
    ap.add_argument("--st", default="ssdp:all")
    ap.add_argument("--wait", type=float, default=3.0)
    ap.add_argument("--verbose", "-v", action="store_true")
    ap.add_argument("--media", default="", help="play 的媒体地址（http://...wav）")
    ap.add_argument("--stop", action="store_true", help="play 结束后发 Stop")
    ap.add_argument("--seek-to", default="", help="play 第 3 秒 Seek 到该位置（mm:ss）")
    args = ap.parse_args()
    VERBOSE = args.verbose

    if args.cmd == "discover":
        found = discover(args.st, args.wait)
        if not found:
            log("没有发现设备（同网段？路由器开了 AP 隔离？Windows 防火墙？）")
            return 1
        for d in found:
            name = ""
            try:
                _, xml = load_desc(d["location"])
                name = tag(xml, "friendlyName") or ""
            except Exception:                               # noqa: BLE001
                pass
            log("%-16s %s  ST=%s" % (name or "?", d["location"], ",".join(sorted(d["st"]))))
        return 0

    if args.cmd == "desc":
        target = args.url or args.target
        if not target:
            log("需要 ip:port 或 --url")
            return 2
        base, xml = load_desc(target)
        print(xml)
        return 0

    if args.cmd == "play":
        target = args.url or args.target
        if not target or not args.media:
            log("用法: play <ip:port> --media http://.../x.wav [--wait 8] [--stop]")
            return 2
        return cmd_play(target, args.media, args.wait, args.stop, args.seek_to)

    target = args.url or args.target
    if not target:
        found = discover("urn:schemas-upnp-org:device:MediaRenderer:1", 4.0)
        if not found:
            log("自动发现没有结果，请直接给 ip:port")
            return 1
        target = found[0]["location"]
        log("自动选中 %s" % target)
    s = run_suite(target)
    log("\n结果: %d 通过 / %d 失败" % (s.ok, s.bad))
    return 0 if s.bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
