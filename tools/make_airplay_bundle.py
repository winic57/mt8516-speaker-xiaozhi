#!/usr/bin/env python3
"""把已 strip 的 X1 AirPlay2 四组件+叮咚配置打成可复现 gzip tar（主机侧构建工具）。

二进制输入来自 artifacts/raw/airplay-spike/{shairport-sync,avahi-daemon,dbus-daemon,nqptp}
（由只读 X1 发布件复制后交叉 strip --strip-all，详见 docs/AIRPLAY-SPIKE.md）。
输出 artifacts/airplay-bundle.tar.gz，仅用于部署到 /data/xiaozhi/airplay/，不自动启动。
"""
from pathlib import Path
import gzip
import hashlib
import io
import json
import tarfile

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "artifacts/raw/airplay-spike"
CONF = ROOT / "deploy/airplay"
OUT = ROOT / "artifacts/airplay-bundle.tar.gz"
FILES = [
    (BIN / "shairport-sync", "shairport-sync", 0o755),
    (BIN / "avahi-daemon", "avahi-daemon", 0o755),
    (BIN / "dbus-daemon", "dbus-daemon", 0o755),
    (BIN / "nqptp", "nqptp", 0o755),
    (CONF / "shairport-sync.conf", "shairport-sync.conf", 0o644),
    (CONF / "avahi-daemon.conf", "avahi-daemon.conf", 0o644),
    (CONF / "dbus-system.conf", "dbus-system.conf", 0o644),
]


def main():
    manifest = []
    tar_buf = io.BytesIO()
    with tarfile.open(fileobj=tar_buf, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for src, arc, mode in FILES:
            data = src.read_bytes()
            ti = tarfile.TarInfo(arc)
            ti.size, ti.mode, ti.mtime, ti.uid, ti.gid, ti.uname, ti.gname = (
                len(data), mode, 0, 0, 0, "root", "root")
            tar.addfile(ti, io.BytesIO(data))
            manifest.append({"name": arc, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()})
    # gzip mtime=0/filename 固定，输出字节可复现；仅 USTAR 7 文件，无路径穿越。
    with open(OUT, "wb") as raw:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=9, mtime=0) as gz:
            gz.write(tar_buf.getvalue())
    meta = {"bundle": str(OUT), "bytes": OUT.stat().st_size,
            "sha256": hashlib.sha256(OUT.read_bytes()).hexdigest(), "files": manifest}
    (ROOT / "artifacts/airplay-bundle.manifest.json").write_text(
        json.dumps(meta, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({k: meta[k] for k in ("bundle", "bytes", "sha256")}, ensure_ascii=False))


if __name__ == "__main__":
    main()
