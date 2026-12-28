#!/usr/bin/env python3
"""叮咚融合宿主 ESPHome 原生 API 最小合同探针（只读网络，不控制设备）。

不依赖 aioesphomeapi；直接按 ESPHome plaintext framing 验证：
hello -> auth -> device info -> capabilities -> list entities -> ping -> disconnect。
用于主机/真机 P1 验收，也作为后续 P2 VoiceAssistant 消息回归底座。
"""
import argparse
import json
import socket
import sys
import time


def varint(n):
    out = bytearray()
    while n > 0x7F:
        out.append((n & 0x7F) | 0x80)
        n >>= 7
    out.append(n)
    return bytes(out)


def read_varint(buf, pos):
    n = shift = 0
    while True:
        if pos >= len(buf) or shift > 63:
            raise ValueError("bad varint")
        b = buf[pos]
        pos += 1
        n |= (b & 0x7F) << shift
        if not b & 0x80:
            return n, pos
        shift += 7


def frame(msg_type, payload=b""):
    return b"\x00" + varint(len(payload)) + varint(msg_type) + payload


def decode_fields(buf):
    out = []
    pos = 0
    while pos < len(buf):
        tag, pos = read_varint(buf, pos)
        num, wt = tag >> 3, tag & 7
        if wt == 0:
            val, pos = read_varint(buf, pos)
        elif wt == 1:
            val = buf[pos:pos + 8]
            pos += 8
        elif wt == 2:
            ln, pos = read_varint(buf, pos)
            val = buf[pos:pos + ln]
            pos += ln
        elif wt == 5:
            val = buf[pos:pos + 4]
            pos += 4
        else:
            raise ValueError(f"unsupported wire type {wt}")
        if pos > len(buf):
            raise ValueError("truncated field")
        out.append((num, wt, val))
    return out


def fmap(payload):
    d = {}
    for num, wt, val in decode_fields(payload):
        d.setdefault(num, []).append(val)
    return d


def text(fields, num):
    v = fields.get(num)
    return v[0].decode("utf-8", "replace") if v and isinstance(v[0], bytes) else None


class Conn:
    def __init__(self, host, port, timeout=3.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.rx = bytearray()

    def send(self, msg_type, payload=b""):
        self.sock.sendall(frame(msg_type, payload))

    def one(self, deadline):
        while True:
            if self.rx:
                if self.rx[0] != 0:
                    raise ValueError("unexpected encrypted/non-plaintext frame")
                try:
                    size, pos = read_varint(self.rx, 1)
                    mtype, pos = read_varint(self.rx, pos)
                except ValueError:
                    pos = 0
                if pos and len(self.rx) >= pos + size:
                    payload = bytes(self.rx[pos:pos + size])
                    del self.rx[:pos + size]
                    return mtype, payload
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("frame wait timeout")
            self.sock.settimeout(left)
            chunk = self.sock.recv(4096)
            if not chunk:
                raise EOFError("server closed")
            self.rx.extend(chunk)

    def expect(self, wanted, timeout=3.0):
        if isinstance(wanted, int):
            wanted = {wanted}
        end = time.monotonic() + timeout
        seen = []
        while True:
            t, p = self.one(end)
            seen.append((t, p))
            if t in wanted:
                return t, p, seen

    def close(self):
        try:
            self.send(5)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host")
    ap.add_argument("--port", type=int, default=6053)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    c = Conn(a.host, a.port)
    try:
        c.send(1)  # HelloRequest
        _, p, _ = c.expect(2)
        h = fmap(p)
        major = h.get(1, [None])[0]
        minor = h.get(2, [None])[0]
        server = text(h, 3)
        name = text(h, 4)
        if not server or not name:
            raise AssertionError("hello missing server/name")

        c.send(3)  # AuthRequest（旧客户端兼容路径；当前实验端口无加密）
        _, p, _ = c.expect(4)
        auth = fmap(p)
        invalid = auth.get(2, [0])[0] if auth else 0
        if invalid:
            raise AssertionError("auth rejected")

        c.send(9)  # DeviceInfoRequest
        _, p, _ = c.expect(10)
        d = fmap(p)
        info = {k: text(d, n) for k, n in
                {"name": 2, "mac": 3, "esphome_version": 4, "compilation_time": 5,
                 "model": 6, "manufacturer": 12, "friendly_name": 13}.items()}
        if not info["name"].startswith("dingdong-mini2-"):
            raise AssertionError("device identity is not derived from Dingdong")
        if info["model"] != "dingdong-mini2" or info["manufacturer"] != "Dingdong":
            raise AssertionError("unexpected model/manufacturer")
        if 15 in d:
            raise AssertionError("P1 must not advertise bluetooth proxy flags")

        c.send(149)  # DeviceCapabilitiesRequest（新客户端）
        _, p, _ = c.expect(150)
        cap = fmap(p)
        va_flags = None
        bt_flags = None
        if 2 in cap:
            va_flags = fmap(cap[2][0]).get(1, [0])[0]
        if 1 in cap:
            btc = fmap(cap[1][0])
            bt_flags = btc.get(1, [0])[0]
        if bt_flags not in (None, 0):
            raise AssertionError("P1 must not advertise BLE proxy")

        c.send(11)  # ListEntitiesRequest
        entities = []
        while True:
            t, p, _ = c.expect({16, 17, 18, 19, 61, 63}, timeout=3.0)
            if t == 19:
                break
            entities.append({"type": t, "object_id": text(fmap(p), 3)})

        c.send(7)  # PingRequest
        c.expect(8)
        result = {"ok": True, "host": a.host, "port": a.port, "api": [major, minor],
                  "server": server, "identity": info, "va_flags": va_flags,
                  "bluetooth_flags": bt_flags, "entities": entities}
        if a.json:
            print(json.dumps(result, ensure_ascii=False, indent=2))
        else:
            print(f"PASS hello api={major}.{minor} server={server}")
            print(f"PASS auth invalid=0")
            print(f"PASS device name={info['name']} mac={info['mac']} model={info['model']} "
                  f"app={info['compilation_time']} friendly={info['friendly_name']}")
            print(f"PASS capabilities va_flags={va_flags} bt_flags={bt_flags}")
            print(f"PASS entities count={len(entities)} {entities}")
            print("PASS ping")
    finally:
        c.close()
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print(f"FAIL {type(e).__name__}: {e}", file=sys.stderr)
        if __import__("os").environ.get("ESPHOME_PROBE_DEBUG"):
            import traceback
            traceback.print_exc()
        sys.exit(1)
