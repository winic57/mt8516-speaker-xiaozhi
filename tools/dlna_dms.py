#!/usr/bin/env python3
"""dlna_dms.py —— 最小静态媒体服务（给 P3 之后的所有播放测试当上游）

为什么需要它而不是 `python -m http.server`：
  播放链路的故障有一半在"服务器怎么答"，而 http.server 只有一种答法（不发
  Accept-Ranges、忽略 Range）。本工具能精确复现三种真实服务器：
    · 默认            —— 不发 Accept-Ranges，忽略 Range（≈ Python http.server）
    · --range         —— 正常支持 Range（≈ 音乐 CDN）
    · --fake-range    —— 声明 Accept-Ranges 却对所有 Range 回 200（CDN 也有这种）
    · --cut N         —— 宣告完整长度、只发 N 字节就断（复现"源掐流"：
                         QQ音乐私有节点在手机 App 被系统冻结后就是这个行为）

用法：

  python3 tools/dlna_dms.py 8077 <dir>               # 无 Range
  python3 tools/dlna_dms.py 8077 <dir> --range       # 有 Range
  python3 tools/dlna_dms.py 8077 <dir> --fake-range  # 假装有 Range，实际回 200

为什么需要它：设备侧 Dr_wav 失败时日志是"[无 Range，靠本地回退]"，必须能在
PC 上精确复现"无 Range"这一条，而不是靠换服务器碰运气。
"""
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = "."
ALLOW_RANGE = False
FAKE_RANGE = False
CUT_BYTES = 0      # >0：宣告完整 Content-Length，但只发这么多字节就关连接
CTYPE = {
    ".wav": "audio/wav",
    ".mp3": "audio/mpeg",
    ".flac": "audio/flac",
    ".m4a": "audio/mp4",
}


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):   # 静音，测试输出只看被测程序
        pass

    def do_GET(self):
        path = self.path.split("?")[0]
        fp = os.path.join(ROOT, os.path.basename(path))
        if not os.path.isfile(fp):
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        data = open(fp, "rb").read()
        ext = os.path.splitext(fp)[1].lower()
        ctype = CTYPE.get(ext, "application/octet-stream")

        start, end = 0, len(data) - 1
        rng = self.headers.get("Range")
        partial = False
        if ALLOW_RANGE and not FAKE_RANGE and rng and rng.startswith("bytes="):
            spec = rng[6:].split(",")[0]
            a, _, b = spec.partition("-")
            if a:
                start = int(a)
                if b:
                    end = min(int(b), len(data) - 1)
            elif b:                      # bytes=-N 尾部
                start = max(0, len(data) - int(b))
            if start > end or start >= len(data):
                self.send_response(416)
                self.send_header("Content-Range", "bytes */%d" % len(data))
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            partial = True

        body = data[start:end + 1]
        self.send_response(206 if partial else 200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        if ALLOW_RANGE:
            self.send_header("Accept-Ranges", "bytes")
        if partial:
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, len(data)))
        self.end_headers()
        if CUT_BYTES > 0 and len(body) > CUT_BYTES:
            self.wfile.write(body[:CUT_BYTES])
            self.wfile.flush()
            self.close_connection = True   # 模拟源端直接 FIN，不发剩余数据
            return
        self.wfile.write(body)


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8077
    ROOT = sys.argv[2] if len(sys.argv) > 2 else "."
    ALLOW_RANGE = "--range" in sys.argv or "--fake-range" in sys.argv
    FAKE_RANGE = "--fake-range" in sys.argv   # 宣告支持却总回 200（真实 CDN 也会这样）
    if "--cut" in sys.argv:
        CUT_BYTES = int(sys.argv[sys.argv.index("--cut") + 1])
    print("serving %s on :%d range=%s fake=%s cut=%d" %
          (ROOT, port, ALLOW_RANGE, FAKE_RANGE, CUT_BYTES), flush=True)
    # 绑 0.0.0.0：这是给"设备"当上游用的，只绑回环的话设备连不上（踩过）。
    ThreadingHTTPServer(("", port), H).serve_forever()
