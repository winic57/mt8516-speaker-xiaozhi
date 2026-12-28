#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""dlna_dmr.py -- 最小 DLNA MediaRenderer（Python 版，P0 阶段用）

为什么要先写这个（不是玩具）：
  1) 当"被测设备"：验证 tools/dlna_probe.py 的断言，工具链自洽；
  2) 当"真机靶子"：手机上的网易云/QQ音乐/酷狗可以直接投到这台 PC，
     提前验证协议层互操作 —— 不用等 3000 行 C++ 写完才知道能不能投；
  3) 当"格式探针"：每次 SetAVTransportURI 都去抓 URL 的 Content-Type 与前 4KB 魔数，
     直接产出"App x 音质档 -> 实际格式"的表（方案 §6.1 要的那张）。

只依赖标准库。Windows 首次运行需放行 TCP 8090 与 UDP 1900。
本机 IP 默认自动探测（连 8.8.8.8 取本地出口地址，不发包）。

用法：
  python tools/dlna_dmr.py                       # 8090，名字取主机名
  python tools/dlna_dmr.py --port 8090 --name 小智音箱 --verbose
  python tools/dlna_dmr.py --no-ssdp             # 只起 HTTP，手工 curl 调
  python tools/dlna_dmr.py --sniff-timeout 3     # 抓媒体头缩短超时
"""

import argparse
import hashlib
import json
import os
import random
import re
import socket
import ssl
import struct
import threading
import time
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
from email.utils import formatdate
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SSDP_ADDR = "239.255.255.250"
SSDP_PORT = 1900
MAX_AGE = 1800
SERVER_HDR = "Linux/4.4 UPnP/1.0 DLNADOC/1.50 xiaozhi-mock/0.1"
SERVICE_TYPES = {
    "AVTransport": "urn:schemas-upnp-org:service:AVTransport:1",
    "RenderingControl": "urn:schemas-upnp-org:service:RenderingControl:1",
    "ConnectionManager": "urn:schemas-upnp-org:service:ConnectionManager:1",
}
DEVICE_TYPE = "urn:schemas-upnp-org:device:MediaRenderer:1"

LOCK = threading.RLock()
STATE = {
    "transport": "NO_MEDIA_PRESENT",
    "uri": "",
    "title": "",
    "duration_ms": 0,
    "pos_base_ms": 0,
    "pos_t0": 0.0,
    "volume": 50,
    "mute": False,
    "next_uri": "",
    "media": {},          # 抓到的媒体信息（给 /status 看）
    "last_event": "",
}
SUBSCRIBERS = []          # [{sid, callback, seq}]
CFG = {}


# ---------------------------------------------------------------- 工具函数

def log(msg):
    print("[dmr] %s %s" % (time.strftime("%H:%M:%S"), msg), flush=True)


def vlog(msg):
    if CFG.get("verbose"):
        log(msg)


def local_ip():
    """取本机对外出口 IP（不真的发包）。"""
    if CFG.get("host"):
        return CFG["host"]
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    finally:
        s.close()


def now_s():
    return time.monotonic()


def fmt_httpdate():
    return formatdate(timeval=None, localtime=False, usegmt=True)


def xml_escape(s):
    return (s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
             .replace('"', "&quot;").replace("'", "&apos;"))


def xml_unescape(s):
    for a, b in (("&lt;", "<"), ("&gt;", ">"), ("&quot;", '"'),
                 ("&apos;", "'"), ("&amp;", "&")):
        s = s.replace(a, b)
    # 数字实体：2026-12-13 实测网易云的标题是 &#26228;（"曦"），不解就是乱码
    s = re.sub(r"&#(\d+);", lambda m: chr(int(m.group(1))), s)
    s = re.sub(r"&#[xX]([0-9a-fA-F]+);", lambda m: chr(int(m.group(1), 16)), s)
    return s


def sniff_name(head):
    """按前 12 字节判容器（不靠 URL 后缀）。"""
    if head[:3] == b"ID3" or (len(head) > 1 and head[0] == 0xFF and (head[1] & 0xE0) == 0xE0):
        return "mp3"
    if head[:4] == b"fLaC":
        return "flac"
    if head[:4] == b"RIFF":
        return "wav"
    if head[:4] == b"OggS":
        return "ogg"
    if head[:4] == b"MAC ":
        return "ape"
    if head[4:8] == b"ftyp":
        return "m4a/aac"
    if head[:2] == b"\xff\xf1" or head[:2] == b"\xff\xf9":
        return "aac(adts)"
    return "?"


def sniff_url(url, timeout):
    """GET Range 0-4095，拿 Content-Type + 魔数 + 长度。失败不抛。"""
    info = {"url": url, "ctype": "", "magic": "", "guess": "?", "len": None, "err": ""}
    try:
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        req = urllib.request.Request(url, headers={
            "Range": "bytes=0-4095",
            "User-Agent": "xiaozhi-dmr/0.1",
            "getcontentFeatures.dlna.org": "1",
        })
        with urllib.request.urlopen(req, timeout=timeout, context=ctx) as r:
            info["ctype"] = r.headers.get("Content-Type", "")
            info["len"] = r.headers.get("Content-Length")
            info["dlnafeatures"] = r.headers.get("contentFeatures.dlna.org", "")
            head = r.read(12)
            info["magic"] = head.hex(" ")
            info["guess"] = sniff_name(head)
    except Exception as e:                                  # noqa: BLE001
        info["err"] = "%s: %s" % (type(e).__name__, e)
    return info


# ---------------------------------------------------------------- 描述文档

ROOT_DESC = """<?xml version="1.0" encoding="utf-8"?>
<root xmlns="urn:schemas-upnp-org:device-1-0" xmlns:dlna="urn:schemas-dlna-org:device-1-0">
  <specVersion><major>1</major><minor>0</minor></specVersion>
  <device>
    <deviceType>$DEVICE_TYPE</deviceType>
    <friendlyName>$NAME</friendlyName>
    <manufacturer>xiaozhi</manufacturer>
    <manufacturerURL>http://example.invalid/</manufacturerURL>
    <modelDescription>Xiaozhi mock renderer</modelDescription>
    <modelName>X1</modelName>
    <modelNumber>0.1</modelNumber>
    <serialNumber>$SERIAL</serialNumber>
    <UDN>uuid:$UUID</UDN>
    <dlna:X_DLNADOC>DMR-1.50</dlna:X_DLNADOC>
    <serviceList>
$SERVICES
    </serviceList>
  </device>
</root>
"""

SERVICE_TMPL = """      <service>
        <serviceType>$TYPE</serviceType>
        <serviceId>urn:upnp-org:serviceId:$NAME</serviceId>
        <SCPDURL>/$NAME.xml</SCPDURL>
        <controlURL>/control/$NAME</controlURL>
        <eventSubURL>/event/$NAME</eventSubURL>
      </service>"""

AVT_SCPD = """<?xml version="1.0" encoding="utf-8"?>
<scpd xmlns="urn:schemas-upnp-org:service-1-0">
  <specVersion><major>1</major><minor>0</minor></specVersion>
  <actionList>
    <action><name>SetAVTransportURI</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>CurrentURI</name><direction>in</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>
        <argument><name>CurrentURIMetaData</name><direction>in</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>SetNextAVTransportURI</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>NextURI</name><direction>in</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>
        <argument><name>NextURIMetaData</name><direction>in</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>GetMediaInfo</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>NrTracks</name><direction>out</direction><relatedStateVariable>NumberOfTracks</relatedStateVariable></argument>
        <argument><name>MediaDuration</name><direction>out</direction><relatedStateVariable>CurrentMediaDuration</relatedStateVariable></argument>
        <argument><name>CurrentURI</name><direction>out</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>
        <argument><name>CurrentURIMetaData</name><direction>out</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>
        <argument><name>NextURI</name><direction>out</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>
        <argument><name>NextURIMetaData</name><direction>out</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>
        <argument><name>PlayMedium</name><direction>out</direction><relatedStateVariable>PlaybackStorageMedium</relatedStateVariable></argument>
        <argument><name>RecordMedium</name><direction>out</direction><relatedStateVariable>RecordStorageMedium</relatedStateVariable></argument>
        <argument><name>WriteStatus</name><direction>out</direction><relatedStateVariable>RecordMediumWriteStatus</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>GetTransportInfo</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>CurrentTransportState</name><direction>out</direction><relatedStateVariable>TransportState</relatedStateVariable></argument>
        <argument><name>CurrentTransportStatus</name><direction>out</direction><relatedStateVariable>TransportStatus</relatedStateVariable></argument>
        <argument><name>CurrentSpeed</name><direction>out</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>GetPositionInfo</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>Track</name><direction>out</direction><relatedStateVariable>CurrentTrack</relatedStateVariable></argument>
        <argument><name>TrackDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>
        <argument><name>TrackMetaData</name><direction>out</direction><relatedStateVariable>CurrentTrackMetaData</relatedStateVariable></argument>
        <argument><name>TrackURI</name><direction>out</direction><relatedStateVariable>CurrentTrackURI</relatedStateVariable></argument>
        <argument><name>RelTime</name><direction>out</direction><relatedStateVariable>RelativeTimePosition</relatedStateVariable></argument>
        <argument><name>AbsTime</name><direction>out</direction><relatedStateVariable>AbsoluteTimePosition</relatedStateVariable></argument>
        <argument><name>RelCount</name><direction>out</direction><relatedStateVariable>RelativeCounterPosition</relatedStateVariable></argument>
        <argument><name>AbsCount</name><direction>out</direction><relatedStateVariable>AbsoluteCounterPosition</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>Stop</name>
      <argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument></argumentList></action>
    <action><name>Play</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>Speed</name><direction>in</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>Pause</name>
      <argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument></argumentList></action>
    <action><name>Seek</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>Unit</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekMode</relatedStateVariable></argument>
        <argument><name>Target</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekTarget</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>GetDeviceCapabilities</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>PlayMedia</name><direction>out</direction><relatedStateVariable>PossiblePlaybackStorageMedia</relatedStateVariable></argument>
        <argument><name>RecMedia</name><direction>out</direction><relatedStateVariable>PossibleRecordStorageMedia</relatedStateVariable></argument>
        <argument><name>RecQualityModes</name><direction>out</direction><relatedStateVariable>PossibleRecordQualityModes</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>GetTransportSettings</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>PlayMode</name><direction>out</direction><relatedStateVariable>CurrentPlayMode</relatedStateVariable></argument>
        <argument><name>RecQualityMode</name><direction>out</direction><relatedStateVariable>CurrentRecordQualityMode</relatedStateVariable></argument>
      </argumentList></action>
  </actionList>
  <serviceStateTable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_SeekMode</name><dataType>string</dataType>
      <allowedValueList><allowedValue>REL_TIME</allowedValue><allowedValue>TRACK_NR</allowedValue></allowedValueList></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_SeekTarget</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="yes"><name>TransportState</name><dataType>string</dataType>
      <allowedValueList><allowedValue>STOPPED</allowedValue><allowedValue>PLAYING</allowedValue><allowedValue>PAUSED_PLAYBACK</allowedValue><allowedValue>TRANSITIONING</allowedValue><allowedValue>NO_MEDIA_PRESENT</allowedValue></allowedValueList></stateVariable>
    <stateVariable sendEvents="no"><name>TransportStatus</name><dataType>string</dataType>
      <allowedValueList><allowedValue>OK</allowedValue><allowedValue>ERROR_OCCURRED</allowedValue></allowedValueList></stateVariable>
    <stateVariable sendEvents="no"><name>TransportPlaySpeed</name><dataType>string</dataType>
      <allowedValueList><allowedValue>1</allowedValue></allowedValueList></stateVariable>
    <stateVariable sendEvents="no"><name>NumberOfTracks</name><dataType>ui4</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>CurrentTrack</name><dataType>ui4</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>CurrentMediaDuration</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>CurrentTrackDuration</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>CurrentTrackMetaData</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>CurrentTrackURI</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>NextAVTransportURI</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>NextAVTransportURIMetaData</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>RelativeTimePosition</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>AbsoluteTimePosition</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>RelativeCounterPosition</name><dataType>i4</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>AbsoluteCounterPosition</name><dataType>i4</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>CurrentPlayMode</name><dataType>string</dataType>
      <allowedValueList><allowedValue>NORMAL</allowedValue></allowedValueList><defaultValue>NORMAL</defaultValue></stateVariable>
    <stateVariable sendEvents="no"><name>CurrentRecordQualityMode</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>PossiblePlaybackStorageMedia</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>PossibleRecordStorageMedia</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>PossibleRecordQualityModes</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>PlaybackStorageMedium</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>RecordStorageMedium</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>RecordMediumWriteStatus</name><dataType>string</dataType></stateVariable>
  </serviceStateTable>
</scpd>
"""

RC_SCPD = """<?xml version="1.0" encoding="utf-8"?>
<scpd xmlns="urn:schemas-upnp-org:service-1-0">
  <specVersion><major>1</major><minor>0</minor></specVersion>
  <actionList>
    <action><name>ListPresets</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>CurrentPresetNameList</name><direction>out</direction><relatedStateVariable>PresetNameList</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>SelectPreset</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>PresetName</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_PresetName</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>GetMute</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>
        <argument><name>CurrentMute</name><direction>out</direction><relatedStateVariable>Mute</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>SetMute</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>
        <argument><name>DesiredMute</name><direction>in</direction><relatedStateVariable>Mute</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>GetVolume</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>
        <argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>Volume</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>SetVolume</name>
      <argumentList>
        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>
        <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>
        <argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>Volume</relatedStateVariable></argument>
      </argumentList></action>
  </actionList>
  <serviceStateTable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType>
      <allowedValueList><allowedValue>Master</allowedValue></allowedValueList></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_PresetName</name><dataType>string</dataType>
      <allowedValueList><allowedValue>FactoryDefaults</allowedValue></allowedValueList></stateVariable>
    <stateVariable sendEvents="no"><name>PresetNameList</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="yes"><name>Volume</name><dataType>ui2</dataType><allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange></stateVariable>
    <stateVariable sendEvents="yes"><name>Mute</name><dataType>boolean</dataType></stateVariable>
  </serviceStateTable>
</scpd>
"""

CM_SCPD = """<?xml version="1.0" encoding="utf-8"?>
<scpd xmlns="urn:schemas-upnp-org:service-1-0">
  <specVersion><major>1</major><minor>0</minor></specVersion>
  <actionList>
    <action><name>GetProtocolInfo</name>
      <argumentList>
        <argument><name>Source</name><direction>out</direction><relatedStateVariable>SourceProtocolInfo</relatedStateVariable></argument>
        <argument><name>Sink</name><direction>out</direction><relatedStateVariable>SinkProtocolInfo</relatedStateVariable></argument>
      </argumentList></action>
    <action><name>GetCurrentConnectionIDs</name>
      <argumentList><argument><name>ConnectionIDs</name><direction>out</direction><relatedStateVariable>CurrentConnectionIDs</relatedStateVariable></argument></argumentList></action>
    <action><name>GetCurrentConnectionInfo</name>
      <argumentList>
        <argument><name>ConnectionID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>
        <argument><name>RcsID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_RcsID</relatedStateVariable></argument>
        <argument><name>AVTransportID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_AVTransportID</relatedStateVariable></argument>
        <argument><name>ProtocolInfo</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ProtocolInfo</relatedStateVariable></argument>
        <argument><name>PeerConnectionManager</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionManager</relatedStateVariable></argument>
        <argument><name>PeerConnectionID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>
        <argument><name>Direction</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_Direction</relatedStateVariable></argument>
        <argument><name>Status</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionStatus</relatedStateVariable></argument>
      </argumentList></action>
  </actionList>
  <serviceStateTable>
    <stateVariable sendEvents="no"><name>SourceProtocolInfo</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="yes"><name>SinkProtocolInfo</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="yes"><name>CurrentConnectionIDs</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_ConnectionStatus</name><dataType>string</dataType>
      <allowedValueList><allowedValue>OK</allowedValue><allowedValue>ContentFormatMismatch</allowedValue><allowedValue>InsufficientBandwidth</allowedValue><allowedValue>UnreliableChannel</allowedValue><allowedValue>Unknown</allowedValue></allowedValueList></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_ConnectionManager</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_Direction</name><dataType>string</dataType>
      <allowedValueList><allowedValue>Input</allowedValue><allowedValue>Output</allowedValue></allowedValueList></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_ProtocolInfo</name><dataType>string</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_ConnectionID</name><dataType>i4</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_AVTransportID</name><dataType>i4</dataType></stateVariable>
    <stateVariable sendEvents="no"><name>A_ARG_TYPE_RcsID</name><dataType>i4</dataType></stateVariable>
  </serviceStateTable>
</scpd>
"""

FLAGS = "DLNA.ORG_FLAGS=01700000000000000000000000000000"
SINK_PROTOCOL_INFO = ",".join([
    "http-get:*:audio/mpeg:DLNA.ORG_PN=MP3;DLNA.ORG_OP=01;DLNA.ORG_CI=0;" + FLAGS,
    # 2026-12-13 真机实测后补：网易云会给 MP4/AAC-LC，且不看本列表（方案 §6.1）
    "http-get:*:audio/mp4:DLNA.ORG_PN=AAC_ISO;DLNA.ORG_OP=01;DLNA.ORG_CI=0;" + FLAGS,
    "http-get:*:audio/x-flac:*",
    "http-get:*:audio/flac:*",
    "http-get:*:audio/wav:*",
    "http-get:*:audio/x-wav:*",
    "http-get:*:audio/L16;rate=44100;channels=2:*",
])


# ---------------------------------------------------------------- GENA 事件

def notify_state(extra=""):
    """把当前 TransportState 推给所有订阅者。"""
    with LOCK:
        subs = list(SUBSCRIBERS)
        body = (
            '<?xml version="1.0" encoding="utf-8"?>'
            '<e:propertyset xmlns:e="urn:schemas-upnp-org:event-1-0">'
            '<e:property><LastChange>&lt;Event xmlns="urn:schemas-upnp-org:metadata-1-0/AVT/"&gt;'
            '&lt;InstanceID val="0"&gt;'
            '&lt;TransportState val="%s"/&gt;'
            '&lt;CurrentTrackURI val="%s"/&gt;'
            '&lt;CurrentTrackMetaData val="%s"/&gt;'
            '&lt;Volume val="%d"/&gt;'
            '&lt;Mute val="%d"/&gt;'
            '%s'
            '&lt;/InstanceID&gt;&lt;/Event&gt;</LastChange></e:property>'
            '</e:propertyset>'
        ) % (STATE["transport"], xml_escape(STATE["uri"]), xml_escape(STATE["title"]),
             STATE["volume"], 1 if STATE["mute"] else 0, extra)
        for s in subs:
            t = threading.Thread(target=send_notify, args=(s, body), daemon=True)
            t.start()
    vlog("event: %s -> %d 订阅者" % (STATE["transport"], len(subs)))


def send_notify(sub, body):
    seq = sub["seq"]
    sub["seq"] = (sub["seq"] + 1) % (1 << 32)
    msg = (
        "NOTIFY %s HTTP/1.1\r\n"
        "HOST: %s\r\n"
        "CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
        "CONTENT-LENGTH: %d\r\n"
        "NT: upnp:event\r\n"
        "NTS: upnp:propchange\r\n"
        "SID: %s\r\n"
        "SEQ: %d\r\n"
        "Connection: close\r\n\r\n%s"
    ) % (sub["path"], sub["host"], len(body.encode()), sub["sid"], seq, body)
    try:
        host, port = sub["addr"]
        with socket.create_connection((host, port), timeout=2.0) as s:
            s.sendall(msg.encode())
    except Exception as e:                                  # noqa: BLE001
        vlog("NOTIFY 失败 %s: %s" % (sub["sid"], e))


# ---------------------------------------------------------------- SSDP

def ssdp_targets(uuid):
    return [
        ("upnp:rootdevice", "uuid:%s::upnp:rootdevice" % uuid),
        ("uuid:%s" % uuid, "uuid:%s" % uuid),
        (DEVICE_TYPE, "uuid:%s::%s" % (uuid, DEVICE_TYPE)),
    ] + [(t, "uuid:%s::%s" % (uuid, t)) for t in SERVICE_TYPES.values()]


def ssdp_message(nt, usn, location):
    lines = ["NOTIFY * HTTP/1.1", "HOST: %s:%d" % (SSDP_ADDR, SSDP_PORT),
             "NT: %s" % nt, "NTS: ssdp:%s" % CFG["nts"]]
    lines += ["USN: %s" % usn]
    if CFG["nts"] != "byebye":
        lines += ["LOCATION: %s" % location, "CACHE-CONTROL: max-age=%d" % MAX_AGE]
    lines += ["SERVER: %s" % SERVER_HDR, "BOOTID.UPNP.ORG: 1", "CONFIGID.UPNP.ORG: 1"]
    if nt in (DEVICE_TYPE, "upnp:rootdevice") or nt.startswith("uuid:"):
        lines += ["X_DLNADOC: DMR-1.50"]
    return ("\r\n".join(lines) + "\r\n\r\n").encode()


def send_advertisement(kind, location, uuid):
    """kind = advertised / byebye"""
    CFG["nts"] = "alive" if kind == "advertised" else "byebye"
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2)
    try:
        for nt, usn in ssdp_targets(uuid):
            pkt = ssdp_message(nt, usn, location)
            s.sendto(pkt, (SSDP_ADDR, SSDP_PORT))
    finally:
        s.close()
    log("SSDP %s: 6 条已发" % kind)


def ssdp_thread(location, uuid):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        sock.bind(("", SSDP_PORT))
    except OSError as e:
        log("绑定 1900 失败（端口被占？）：%s" % e)
        return
    mreq = struct.pack("4s4s", socket.inet_aton(SSDP_ADDR), socket.inet_aton(local_ip()))
    try:
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
    except OSError as e:
        log("加入组播失败（不影响响应单播 M-SEARCH）：%s" % e)
    sock.settimeout(0.5)
    log("SSDP 监听 %d/udp，组播 %s" % (SSDP_PORT, SSDP_ADDR))
    my_ip = local_ip()
    last_alive = time.time()
    while not CFG["stop"]:
        try:
            data, addr = sock.recvfrom(4096)
        except socket.timeout:
            data, addr = None, None
        except OSError:
            break
        if data and (addr[0] != my_ip or CFG["allow_self"]):
            text = data.decode("utf-8", "ignore")
            if text.startswith("M-SEARCH"):
                st = ""
                mx = 1
                man = ""
                for line in text.split("\r\n")[1:]:
                    k, _, v = line.partition(":")
                    k = k.strip().upper()
                    if k == "ST":
                        st = v.strip()
                    elif k == "MX":
                        try:
                            mx = max(1, min(5, int(v.strip())))
                        except ValueError:
                            mx = 1
                    elif k == "MAN":
                        man = v.strip().strip('"')
                vlog("M-SEARCH from %s st=%s mx=%d man=%s" % (addr, st, mx, man))
                if man.lower() != "ssdp:discover":
                    continue
                want = ssdp_targets(uuid)
                hits = [(nt, usn) for nt, usn in want
                        if st == "ssdp:all" or st.lower() == nt.lower()]
                for nt, usn in hits:
                    time.sleep(random.uniform(0, mx / 4.0))
                    resp = (
                        "HTTP/1.1 200 OK\r\n"
                        "CACHE-CONTROL: max-age=%d\r\n"
                        "DATE: %s\r\n"
                        "EXT:\r\n"
                        "LOCATION: %s\r\n"
                        "SERVER: %s\r\n"
                        "ST: %s\r\n"
                        "USN: %s\r\n"
                        "BOOTID.UPNP.ORG: 1\r\n"
                        "CONFIGID.UPNP.ORG: 1\r\n"
                        "X_DLNADOC: DMR-1.50\r\n\r\n"
                    ) % (MAX_AGE, fmt_httpdate(), location, SERVER_HDR, nt, usn)
                    try:
                        sock.sendto(resp.encode(), addr)
                    except OSError:
                        pass
                    vlog("  -> 应答 %s" % nt)
        if time.time() - last_alive > MAX_AGE / 2:
            last_alive = time.time()
            send_advertisement("advertised", location, uuid)
    sock.close()


# ---------------------------------------------------------------- SOAP 处理

def didl_title(meta):
    if not meta:
        return ""
    m = re.search(r"<dc:title[^>]*>(.*?)</dc:title>", meta, re.S | re.I)
    return xml_unescape(m.group(1)).strip() if m else ""


def didl_res(meta):
    if not meta:
        return ""
    m = re.search(r"<res[^>]*>(.*?)</res>", meta, re.S | re.I)
    return xml_unescape(m.group(1)).strip() if m else ""


def position_str(ms):
    ms = max(0, int(ms))
    h, rem = divmod(ms, 3600000)
    m, rem = divmod(rem, 60000)
    s, _ = divmod(rem, 1000)
    return "%02d:%02d:%02d" % (h, m, s)


def current_pos_ms():
    with LOCK:
        if STATE["transport"] == "PLAYING" and STATE["pos_t0"]:
            return STATE["pos_base_ms"] + (now_s() - STATE["pos_t0"]) * 1000
        return STATE["pos_base_ms"]


def set_transport(new, why):
    with LOCK:
        old = STATE["transport"]
        if new == "PLAYING":
            STATE["pos_t0"] = now_s()
        elif old == "PLAYING":
            STATE["pos_base_ms"] = current_pos_ms()
        STATE["transport"] = new
    if old != new:
        log("TransportState: %s -> %s (%s)" % (old, new, why))
        notify_state()


APP_HOSTS = (("qplay", "QQ音乐(QPlay队列)"), ("qq.com", "QQ音乐"),
             ("126.net", "网易云"), ("163.com", "网易云"),
             ("kugou", "酷狗"), ("kgimg", "酷狗"))


def guess_app(uri):
    u = (uri or "").lower()
    for h, name in APP_HOSTS:
        if h in u:
            return name
    return "?"


def handle_uri(uri, meta):
    title = didl_title(meta) or ""
    if not title:
        title = os.path.basename(uri.split("?")[0]) or uri[:40]
    with LOCK:
        STATE.update({"uri": uri, "title": title, "duration_ms": 0,
                      "pos_base_ms": 0, "pos_t0": 0.0, "media": {"url": uri}})
    log("SetAVTransportURI: %s" % uri)
    log("  App 判定（按域名）: %s" % guess_app(uri))
    if "qplay" in uri.lower():
        # QPlay 2.0 推的是"播放列表"，不是音频直链；设备侧要配 GetTracksInfo 才能用。
        # 我们不发 QPlay 能力，所以这里只记录、不去抓（抓也只会 404）。
        log("  ⚠ QPlay 播放列表地址（非 DLNA 直链），本设备未声明 QPlay 能力")
        with LOCK:
            STATE["media"] = {"url": uri, "ctype": "", "guess": "qplay",
                              "magic": "", "len": None, "err": "QPlay 需队列协议"}
        return
    if title:
        log("  标题: %s" % title)
    if meta:
        vlog("  DIDL: %s" % meta[:400].replace("\n", " "))
        if CFG.get("verbose"):
            try:
                with open("tools/_last_meta.txt", "w", encoding="utf-8") as f:
                    f.write(meta)
            except OSError:
                pass
    res = didl_res(meta)
    if res and res != uri:
        log("  DIDL 里的 res: %s" % res)

    def worker():
        t0 = time.time()
        info = sniff_url(uri, CFG["sniff_timeout"])
        with LOCK:
            STATE["media"] = info
        dt = time.time() - t0
        if info["err"]:
            log("  [media] 抓取失败(%.1fs): %s" % (dt, info["err"]))
        else:
            log("  [media] %s | ctype=%s | magic=%s | 判定=%s | 耗时%.1fs"
                % (info["guess"], info["ctype"] or "-", info["magic"][:17] or "-",
                   info["guess"], dt))
            log("          url=%s" % uri[:160])
        with LOCK:
            STATE["duration_ms"] = CFG["fake_duration_ms"]
        notify_state()

    threading.Thread(target=worker, daemon=True).start()
    set_transport("STOPPED", "新 URI")


NS_HOSTS = ("purl.org", "schemas-upnp-org", "schemas.xmlsoap.org",
            "schemas-dlna-org", "dlna.org", "w3.org")
AUDIO_EXT = re.compile(r"\.(mp3|flac|wav|m4a|aac|ape|ogg|wma)(\?|$)", re.I)


def media_url_from_meta(meta):
    """从 DIDL-Lite 里取 res@href。按标准解析，再保留兜底。

    标准事实（UPnP AV / DLNA）：item 里必须有 <res protocolInfo="...">，音频地址就是
    它的文本节点。所以第一选择永远是 XML 解析，不是正则 —— 正则必然把
    xmlns="http://purl.org/dc/elements/1.1/" 这种命名空间当成"第一个 URL"
    （2026-12-13 实测就是这么把 App 投的歌认成了 purl.org）。

    顺带一个必须容忍的现实：有的 App 把 CurrentURI 发成空串、地址只放在 metadata 里，
    这违反 AVTransport:1（CurrentURI 是必填），但渲染器必须容错，否则整台设备不可用。
    """
    if not meta:
        return ""
    # ① 标准路径：命名空间无关的 XML 解析（连双重转义一起试）
    for cand in (meta, xml_unescape(meta)):
        try:
            root = ET.fromstring(cand.strip())
        except (ET.ParseError, ValueError):
            continue
        for el in root.iter():
            if el.tag.split("}")[-1].lower() == "res":
                u = (el.text or "").strip()
                if u.startswith("http"):
                    return u
    # ② 兜底：解析失败时按标签正则（老实现，保留）
    for cand in (meta, xml_unescape(meta)):
        m = re.search(r"<res[^>]*>\s*([^<]+?)\s*</res>", cand, re.S | re.I)
        if m:
            u = xml_unescape(m.group(1)).strip()
            if u.startswith("http"):
                return u
    # ③ 最后兜底：剔除 xmlns 声明后抓 URL，优先音频后缀，绝不用命名空间冒充
    t = re.sub(r'xmlns(:\w+)?\s*=\s*"[^"]*"', " ", xml_unescape(meta))
    urls = [u for u in re.findall(r"https?://[^\s<>\"']+", t)
            if not any(h in u for h in NS_HOSTS)]
    for u in urls:
        if AUDIO_EXT.search(u):
            return u
    return urls[0] if urls else ""


def avt_action(name, args):
    if name == "SetAVTransportURI":
        uri = args.get("CurrentURI", "")
        meta = args.get("CurrentURIMetaData", "")
        if not uri:
            uri = didl_res(meta) or media_url_from_meta(meta)
        if not uri or any(h in uri for h in NS_HOSTS):
            raise SoapError(402, "Invalid Args")
        handle_uri(uri, meta)
        return ""
    if name == "SetNextAVTransportURI":
        with LOCK:
            STATE["next_uri"] = args.get("NextURI", "")
        return ""
    if name == "GetTransportInfo":
        return ("<CurrentTransportState>%s</CurrentTransportState>"
                "<CurrentTransportStatus>OK</CurrentTransportStatus>"
                "<CurrentSpeed>1</CurrentSpeed>") % STATE["transport"]
    if name == "GetMediaInfo":
        with LOCK:
            return ("<NrTracks>1</NrTracks>"
                    "<MediaDuration>%s</MediaDuration>"
                    "<CurrentURI>%s</CurrentURI>"
                    "<CurrentURIMetaData>%s</CurrentURIMetaData>"
                    "<NextURI>%s</NextURI>"
                    "<NextURIMetaData></NextURIMetaData>"
                    "<PlayMedium>NETWORK</PlayMedium>"
                    "<RecordMedium>NOT_IMPLEMENTED</RecordMedium>"
                    "<WriteStatus>NOT_IMPLEMENTED</WriteStatus>") % (
                position_str(STATE["duration_ms"]), xml_escape(STATE["uri"]),
                xml_escape(STATE["title"]), xml_escape(STATE["next_uri"]))
    if name == "GetPositionInfo":
        with LOCK:
            d = position_str(STATE["duration_ms"])
            return ("<Track>1</Track><TrackDuration>%s</TrackDuration>"
                    "<TrackMetaData>%s</TrackMetaData><TrackURI>%s</TrackURI>"
                    "<RelTime>%s</RelTime><AbsTime>%s</AbsTime>"
                    "<RelCount>2147483647</RelCount><AbsCount>2147483647</AbsCount>") % (
                d, xml_escape(STATE["title"]), xml_escape(STATE["uri"]),
                position_str(current_pos_ms()), position_str(current_pos_ms()))
    if name == "Play":
        if STATE["transport"] == "NO_MEDIA_PRESENT":
            raise SoapError(701, "Transition not available")
        set_transport("PLAYING", "Play")
        return ""
    if name == "Pause":
        if STATE["transport"] != "PLAYING":
            raise SoapError(701, "Transition not available")
        set_transport("PAUSED_PLAYBACK", "Pause")
        return ""
    if name == "Stop":
        set_transport("STOPPED", "Stop")
        with LOCK:
            STATE["pos_base_ms"] = 0
            STATE["pos_t0"] = 0.0
        return ""
    if name == "Seek":
        unit = args.get("Unit", "")
        target = args.get("Target", "")
        if unit not in ("REL_TIME", "ABS_TIME"):
            raise SoapError(710, "Seek mode not supported")
        parts = target.split(":")
        try:
            sec = int(parts[0]) * 3600 + int(parts[1]) * 60 + float(parts[2])
        except (IndexError, ValueError):
            raise SoapError(402, "Invalid Args")
        with LOCK:
            STATE["pos_base_ms"] = max(0, int(sec * 1000))
            if STATE["transport"] == "PLAYING":
                STATE["pos_t0"] = now_s()
        log("Seek -> %s" % target)
        return ""
    if name == "GetDeviceCapabilities":
        return ("<PlayMedia>NETWORK</PlayMedia><RecMedia>NOT_IMPLEMENTED</RecMedia>"
                "<RecQualityModes>NOT_IMPLEMENTED</RecQualityModes>")
    if name == "GetTransportSettings":
        return "<PlayMode>NORMAL</PlayMode><RecQualityMode>NOT_IMPLEMENTED</RecQualityMode>"
    raise SoapError(401, "Invalid Action")


def rc_action(name, args):
    if name == "GetVolume":
        return "<CurrentVolume>%d</CurrentVolume>" % STATE["volume"]
    if name == "SetVolume":
        try:
            v = max(0, min(100, int(args.get("DesiredVolume", "50"))))
        except ValueError:
            raise SoapError(402, "Invalid Args")
        with LOCK:
            STATE["volume"] = v
        log("Volume -> %d" % v)
        notify_state()
        return ""
    if name == "GetMute":
        return "<CurrentMute>%d</CurrentMute>" % (1 if STATE["mute"] else 0)
    if name == "SetMute":
        with LOCK:
            STATE["mute"] = args.get("DesiredMute", "0") in ("1", "true", "True", "yes")
        log("Mute -> %d" % (1 if STATE["mute"] else 0))
        notify_state()
        return ""
    if name == "ListPresets":
        return "<CurrentPresetNameList>FactoryDefaults</CurrentPresetNameList>"
    if name == "SelectPreset":
        return ""
    raise SoapError(401, "Invalid Action")


def cm_action(name, args):
    if name == "GetProtocolInfo":
        return "<Source></Source><Sink>%s</Sink>" % SINK_PROTOCOL_INFO
    if name == "GetCurrentConnectionIDs":
        return "<ConnectionIDs>0</ConnectionIDs>"
    if name == "GetCurrentConnectionInfo":
        return ("<RcsID>0</RcsID><AVTransportID>0</AVTransportID>"
                "<ProtocolInfo></ProtocolInfo>"
                "<PeerConnectionManager></PeerConnectionManager>"
                "<PeerConnectionID>-1</PeerConnectionID>"
                "<Direction>Input</Direction><Status>OK</Status>")
    raise SoapError(401, "Invalid Action")


ACTIONS = {"AVTransport": avt_action, "RenderingControl": rc_action,
           "ConnectionManager": cm_action}


class SoapError(Exception):
    def __init__(self, code, desc):
        super().__init__(desc)
        self.code = code
        self.desc = desc


def soap_envelope(service, action, inner):
    return (
        '<?xml version="1.0" encoding="utf-8"?>'
        '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
        's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
        '<s:Body><u:%sResponse xmlns:u="%s">%s</u:%sResponse></s:Body></s:Envelope>'
    ) % (action, SERVICE_TYPES[service], inner, action)


def soap_fault(code, desc):
    return (
        '<?xml version="1.0" encoding="utf-8"?>'
        '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
        's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
        '<s:Body><s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring>'
        '<detail><UPnPError xmlns="urn:schemas-upnp-org:control-1-0">'
        '<errorCode>%d</errorCode><errorDescription>%s</errorDescription>'
        '</UPnPError></detail></s:Fault></s:Body></s:Envelope>'
    ) % (code, desc)


# 只取"不带命名空间、不带属性"的叶子参数标签。
# ★ 名字里不能允许 ':'：否则 <s:Envelope> 会被当成第一个参数，`.*?` 一路吞到最后一个
#   </s:Envelope>，嵌套参数一个都取不到（2026-12-13 实测：CurrentURI 恒为空 → 402）。
#   DIDL 里的 <dc:title>/<res protocolInfo="..."> 正好都带冒号或属性，也不会被误取。
ARG_RE = re.compile(r"<([A-Za-z_][\w.-]*)>(.*?)</\1>", re.S)


def parse_args(body):
    out = {}
    for k, v in ARG_RE.findall(body or ""):
        v = v.strip()
        if v.startswith("<![CDATA[") and v.endswith("]]>"):
            v = v[9:-3]
        else:
            v = xml_unescape(v)
        out[k] = v.strip()
    return out


# ---------------------------------------------------------------- HTTP 服务

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "xiaozhi-dmr/0.1"

    def log_message(self, fmt, *args):                      # 静音默认访问日志
        vlog("HTTP %s" % (fmt % args))

    def _send(self, code, body="", ctype='text/xml; charset="utf-8"', extra=None):
        data = body.encode("utf-8") if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Server", SERVER_HDR)
        self.send_header("EXT", "")
        self.send_header("Connection", "close")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def do_GET(self):
        path = self.path.split("?")[0]
        pages = {
            "/rootDesc.xml": root_desc_xml(),
            "/AVTransport.xml": AVT_SCPD,
            "/RenderingControl.xml": RC_SCPD,
            "/ConnectionManager.xml": CM_SCPD,
        }
        if path in pages:
            self._send(200, pages[path])
            vlog("GET %s  UA=%s" % (path, self.headers.get("User-Agent", "-")))
            return
        if path == "/status":
            with LOCK:
                snap = dict(STATE)
            self._send(200, json.dumps(snap, ensure_ascii=False, indent=2),
                       "application/json; charset=utf-8")
            return
        self._send(404, "not found", "text/plain; charset=utf-8")

    do_HEAD = do_GET

    def _read_body(self):
        """读请求体。必须支持 chunked —— 2026-12-13 实测：有的 App 用
        Transfer-Encoding: chunked 且不带 Content-Length，只按长度读会得到空 body，
        表现为 SetAVTransportURI 恒 402（7 次投放挂了 6 次）。"""
        if (self.headers.get("Transfer-Encoding", "") or "").lower() == "chunked":
            out = []
            while True:
                line = self.rfile.readline(64).strip()
                if not line:
                    break
                try:
                    size = int(line.split(b";")[0], 16)
                except ValueError:
                    break
                if size == 0:
                    self.rfile.readline(64)
                    break
                out.append(self.rfile.read(size))
                self.rfile.readline(2)
            return b"".join(out).decode("utf-8", "ignore")
        n = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(n).decode("utf-8", "ignore") if n else ""

    def do_POST(self):
        m = re.fullmatch(r"/control/(\w+)", self.path.split("?")[0])
        if not m:
            self._send(404, "not found", "text/plain")
            return
        service = m.group(1)
        if service not in ACTIONS:
            self._send(404, "unknown service", "text/plain")
            return
        body = self._read_body()
        soapaction = self.headers.get("SOAPACTION", "")
        action = soapaction.split("#")[-1].strip('"') if "#" in soapaction else ""
        if not action:
            mm = re.search(r"<u:(\w+)", body)
            action = mm.group(1) if mm else ""
        args = parse_args(body)
        ua = self.headers.get("User-Agent", "-")
        vlog("SOAP %s#%s args=%s" % (service, action, list(args)))
        # UA + 来源 IP 是判断"这是哪个 App、哪台设备"的唯一可靠线索
        log("  ← %s#%s  来自 %s  UA=%s" % (service, action, self.client_address[0], ua))
        try:
            inner = ACTIONS[service](action, args)
        except SoapError as e:
            log("SOAP 错误 %s#%s -> %d %s" % (service, action, e.code, e.desc))
            if e.code == 402 and CFG.get("verbose"):
                # 402 = 参数没抓到。落一份完整 body 到文件，截断日志会看不出 DIDL 结构。
                head = (body or "").replace("\r", " ").replace("\n", " ")
                log("  原始 body(%d 字节): %s" % (len(body or ""), head[:500]))
                log("  头: TE=%s CL=%s" % (self.headers.get("Transfer-Encoding"),
                                          self.headers.get("Content-Length")))
                try:
                    with open("tools/_soap_402_body.txt", "w", encoding="utf-8") as f:
                        f.write(body or "")
                except OSError:
                    pass
            self._send(500, soap_fault(e.code, e.desc))
            return
        except Exception as e:                              # noqa: BLE001
            log("SOAP 异常 %s#%s: %s" % (service, action, e))
            self._send(500, soap_fault(501, "Action Failed"))
            return
        self._send(200, soap_envelope(service, action, inner))

    def do_SUBSCRIBE(self):
        m = re.fullmatch(r"/event/(\w+)", self.path.split("?")[0])
        if not m:
            self._send(404, "not found", "text/plain")
            return
        sid = self.headers.get("SID")
        callback = self.headers.get("CALLBACK", "")
        timeout = self.headers.get("TIMEOUT", "Second-1800")
        if sid:
            for s in SUBSCRIBERS:
                if s["sid"] == sid:
                    self._send(200, "", extra={"SID": sid, "TIMEOUT": timeout})
                    return
            self._send(412, "unknown SID", "text/plain")
            return
        mm = re.search(r"<([^>]+)>", callback)
        if not mm:
            self._send(412, "bad CALLBACK", "text/plain")
            return
        url = mm.group(1)
        parsed = urllib.parse.urlsplit(url)
        sid = "uuid:%s" % uuid_like()
        port = parsed.port or (443 if parsed.scheme == "https" else 80)
        sub = {"sid": sid, "callback": url, "seq": 0,
               "addr": (parsed.hostname, port),
               "host": "%s:%d" % (parsed.hostname, port),
               "path": parsed.path or "/"}
        SUBSCRIBERS.append(sub)
        log("SUBSCRIBE %s -> %s  UA=%s" % (m.group(1), url,
                                           self.headers.get("User-Agent", "-")))
        self._send(200, "", extra={"SID": sid, "TIMEOUT": timeout})
        threading.Thread(target=send_notify, args=(sub, initial_event()),
                         daemon=True).start()

    def do_UNSUBSCRIBE(self):
        sid = self.headers.get("SID", "")
        for s in list(SUBSCRIBERS):
            if s["sid"] == sid:
                SUBSCRIBERS.remove(s)
                log("UNSUBSCRIBE %s" % sid)
                self._send(200, "")
                return
        # 未知 SID 也回 200：有的 App 用上一进程的 SID 退订，回 412 会让它以为设备异常
        log("UNSUBSCRIBE 未知 SID %s（容忍，回 200）" % sid)
        self._send(200, "")


def initial_event():
    return (
        '<?xml version="1.0" encoding="utf-8"?>'
        '<e:propertyset xmlns:e="urn:schemas-upnp-org:event-1-0">'
        '<e:property><LastChange>&lt;Event xmlns="urn:schemas-upnp-org:metadata-1-0/AVT/"&gt;'
        '&lt;InstanceID val="0"&gt;&lt;TransportState val="%s"/&gt;&lt;/InstanceID&gt;'
        '&lt;/Event&gt;</LastChange></e:property></e:propertyset>'
    ) % STATE["transport"]


def stable_uuid(name, port):
    """由"名字+端口"派生 UUID：重启后不变，手机列表里不会出现两个同名设备。"""
    h = hashlib.md5(("xiaozhi-dmr/%s/%d" % (name, port)).encode("utf-8")).hexdigest()
    return "%s-%s-4%s-%s%s-%s" % (h[0:8], h[8:12], h[13:16],
                                  "89ab"[int(h[16], 16) % 4], h[17:20], h[20:32])


def uuid_like():
    return "%08x-%04x-%04x-%04x-%012x" % (
        random.getrandbits(32), random.getrandbits(16), random.getrandbits(16),
        random.getrandbits(16), random.getrandbits(48))


def root_desc_xml():
    services = "\n".join(
        SERVICE_TMPL.replace("$TYPE", SERVICE_TYPES[n]).replace("$NAME", n)
        for n in SERVICE_TYPES)
    return (ROOT_DESC.replace("$DEVICE_TYPE", DEVICE_TYPE)
            .replace("$NAME", xml_escape(CFG["name"]))
            .replace("$SERIAL", CFG["uuid"][-12:])
            .replace("$UUID", CFG["uuid"])
            .replace("$SERVICES", services))


# ---------------------------------------------------------------- main

class DmrServer(ThreadingHTTPServer):
    # Windows 上 SO_REUSEADDR 的语义是"允许别人抢占同一端口"，两个实例会双双 LISTEN、
    # 请求随机落到其中一个 —— 2026-12-13 实测就是这么被坑的（测试结果一半一半）。
    # 不要复用：端口被占就直接报错，行为明确。
    allow_reuse_address = False
    daemon_threads = True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8090)
    ap.add_argument("--name", default=os.environ.get("COMPUTERNAME", "xiaozhi-mock"))
    ap.add_argument("--host", default="", help="对外公布 IP，默认自动探测")
    ap.add_argument("--uuid", default="", help="固定 UDN（重启用同一个，手机列表不重复）")
    ap.add_argument("--no-ssdp", action="store_true")
    ap.add_argument("--allow-self", action="store_true",
                    help="本机自测用：不忽略自己发的包（默认忽略，防自问自答）")
    ap.add_argument("--verbose", "-v", action="store_true")
    ap.add_argument("--sniff-timeout", type=float, default=8.0)
    ap.add_argument("--fake-duration-ms", type=int, default=180000,
                    help="假总时长（真解码前用于让进度条动起来）")
    args = ap.parse_args()

    CFG.update({"verbose": args.verbose, "host": args.host, "name": args.name,
                "stop": False, "nts": "alive", "sniff_timeout": args.sniff_timeout,
                "allow_self": args.allow_self,
                "fake_duration_ms": args.fake_duration_ms,
                "uuid": args.uuid or stable_uuid(args.name, args.port)})
    host = local_ip()
    location = "http://%s:%d/rootDesc.xml" % (host, args.port)

    try:
        srv = DmrServer(("0.0.0.0", args.port), Handler)
    except OSError as e:
        log("端口 %d 绑定失败（被占用？）：%s" % (args.port, e))
        raise SystemExit(2)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    log("HTTP  %s（%d）" % (location, args.port))
    log("设备名 %s / UDN uuid:%s" % (args.name, CFG["uuid"]))

    if not args.no_ssdp:
        send_advertisement("advertised", location, CFG["uuid"])
        threading.Thread(target=ssdp_thread, args=(location, CFG["uuid"]),
                         daemon=True).start()
    log("就绪。手机与这台 PC 需在同一局域网；Ctrl+C 退出")
    log("注意：本工具**不出声**（无解码/无播放），只验证协议与抓格式；出声要等 C++ 版")
    try:
        while True:
            time.sleep(0.5)
    except KeyboardInterrupt:
        log("退出")
    finally:
        CFG["stop"] = True
        if not args.no_ssdp:
            send_advertisement("byebye", location, CFG["uuid"])
        srv.shutdown()


if __name__ == "__main__":
    main()
