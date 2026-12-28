"""_event_sink.py —— 收 GENA NOTIFY 并打印正文（PC 侧验证事件体用）

用法（Windows / WSL 都行，绑全网卡）：
    python tools/event_sink.py 9999
然后对设备 SUBSCRIBE（CALLBACK 指到 PC）：
    curl -X SUBSCRIBE -H 'CALLBACK: <http://192.0.2.10:9999/avt>' \
         -H 'NT: upnp:event' -H 'TIMEOUT: Second-300' \
         http://192.0.2.20:8090/event/AVTransport
它会把 SEQ / 正文原样打印，正文里 LastChange 是**转义后**的 XML。
"""
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 9999


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_NOTIFY(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n).decode("utf-8", "replace")
        print("=== SEQ=%s SID=%s CT=%s len=%d ===" % (
            self.headers.get("SEQ"), self.headers.get("SID"),
            self.headers.get("Content-Type"), n), flush=True)
        print(body, flush=True)
        self.send_response(200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *a):
        pass


print("listening on :%d" % PORT, flush=True)
ThreadingHTTPServer(("", PORT), H).serve_forever()
