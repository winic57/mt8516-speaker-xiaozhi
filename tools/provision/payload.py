"""Deterministic application payload packing and ADB deployment.

Only release files from the repository are copied. Device state, pairing
keys, voiceprint databases, logs and another machine's configuration are
never included.
"""
from __future__ import annotations

import gzip
import hashlib
import io
import json
import os
import re
import tarfile
import time
from pathlib import Path
from typing import Any

from .adb_host import HostAdb, AdbError
from .constants import SUCCESS_FINAL


class PayloadError(RuntimeError):
    pass


def _add(tar: tarfile.TarFile, arc: str, data: bytes, mode: int) -> dict:
    info = tarfile.TarInfo(arc)
    info.size = len(data)
    info.mode = mode
    info.mtime = 0
    info.uid = info.gid = 0
    info.uname = info.gname = "root"
    tar.addfile(info, io.BytesIO(data))
    return {"path": arc, "bytes": len(data), "mode": oct(mode), "sha256": hashlib.sha256(data).hexdigest()}


def build_payload(repo_root: str | Path, output_tar: str | Path,
                  extra_assets: str | Path | None = None, version: str | None = None) -> dict[str, Any]:
    root = Path(repo_root)
    out = Path(output_tar)
    out.parent.mkdir(parents=True, exist_ok=True)
    ver = version or (root / "VERSION").read_text(encoding="utf-8").strip()
    entries: list[tuple[Path, str, int]] = []

    def one(src: str, dst: str, mode: int, required: bool = True):
        p = root / src
        if not p.is_file():
            if required:
                raise PayloadError(f"required release file missing: {p}")
            return
        entries.append((p, dst, mode))

    one("build/xiaozhi_aarch64.stripped", "data/xiaozhi/xiaozhi_aarch64", 0o755)
    one("webui/build/dingdong_webui.stripped", "data/xiaozhi/webui/dingdong_webui", 0o755)
    for n in ("index.html", "app.js", "style.css"):
        one("webui/www/" + n, "data/xiaozhi/webui/www/" + n, 0o644)
    one("webui/deploy/webui.conf", "data/xiaozhi/webui/webui.conf", 0o644)
    for n in ("wake_words.conf", "xiaozhi.conf", "xiaozhi-start.sh", "xiaozhi-stop.sh", "xiaozhi-restart.sh"):
        one("deploy/" + n, "data/xiaozhi/" + n, 0o755 if n.endswith(".sh") else 0o644)
    one("deploy/boot/boot_init.sh", "data/xiaozhi/boot_init.sh", 0o755)
    one("deploy/aux_route/aux_auto.sh", "data/xiaozhi/aux_auto.sh", 0o755)
    one("deploy/airplay/airplay_mode.sh", "data/xiaozhi/airplay_mode.sh", 0o755)
    one("artifacts/airplay-bundle.tar.gz", "data/xiaozhi/airplay/airplay-bundle.tar.gz", 0o644)
    one("artifacts/airplay-bundle.manifest.json", "data/xiaozhi/airplay/manifest.json", 0o644)
    one("bt/bt_audio_helper", "data/xiaozhi/bt/bt_audio_helper", 0o755)
    one("bt/asound.conf", "data/xiaozhi/bt/asound.conf", 0o644)
    one("tools/voiceprint_ubm_v1.bin", "data/xiaozhi/voiceprint/ubm.bin", 0o644)
    for folder, prefix in (("deploy/prompts", "data/xiaozhi/prompts"),
                           ("deploy/vendor", "data/xiaozhi/vendor"),
                           ("deploy/aec", "data/xiaozhi/aec")):
        d = root / folder
        for p in sorted(d.rglob("*")):
            if p.is_file():
                rel = p.relative_to(d).as_posix()
                entries.append((p, prefix + "/" + rel, 0o644))

    extra_files = []
    if extra_assets:
        ex = Path(extra_assets)
        if not ex.is_dir():
            raise PayloadError(f"extra asset dir missing: {ex}")
        forbidden = {"state.json", "voiceprints.dat", "sendspin_identity.bin", "sendspin_pairing_psk.bin",
                     "alarms.conf", "airplay-bundle.tar.gz", "manifest.json"}
        for p in sorted(ex.rglob("*")):
            if not p.is_file():
                continue
            rel = p.relative_to(ex).as_posix()
            if any(part in forbidden for part in p.relative_to(ex).parts) or rel.startswith(("airplay/", "voiceprint/")):
                raise PayloadError(f"per-device/state file forbidden in extra release assets: {rel}")
            mode = 0o755 if os.name == "nt" or p.suffix in (".so", ".bin") else 0o644
            entries.append((p, "data/xiaozhi/" + rel, mode))
            extra_files.append(rel)

    seen: set[str] = set()
    files_meta = []
    # gzip header mtime fixed at zero for reproducibility.
    with out.open("wb") as raw:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as gz:
            with tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as tar:
                for p, arc, mode in entries:
                    if arc in seen:
                        raise PayloadError(f"duplicate payload path: {arc}")
                    seen.add(arc)
                    files_meta.append(_add(tar, arc, p.read_bytes(), mode))
                # Mode-only directories are created by extraction automatically.
    manifest = {
        "schema": 1, "version": ver, "built": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "archive": out.name, "bytes": out.stat().st_size,
        "sha256": hashlib.sha256(out.read_bytes()).hexdigest(),
        "extra_assets": extra_files, "files": files_meta,
        "note": "release payload only; no per-device state or secrets",
    }
    out.with_suffix(out.suffix + ".json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
    return manifest


class AppDeployer:
    """Extract a prebuilt release through normal mounted UBIFS via ADB."""
    REMOTE = "/tmp/dd-app.tar.gz"

    def __init__(self, adb: HostAdb, payload_tar: str | Path, payload_manifest: str | Path, log=print):
        self.adb, self.tar, self.manifest_path, self.log = adb, Path(payload_tar), Path(payload_manifest), log
        self.manifest = json.loads(self.manifest_path.read_text(encoding="utf-8"))
        if hashlib.sha256(self.tar.read_bytes()).hexdigest() != self.manifest["sha256"]:
            raise PayloadError("application payload hash mismatch")

    def deploy(self, *, serial: str, run_id: str, adb, report: dict, out_dir: Path) -> dict:
        a = self.adb
        # Some newer factory rootfs builds omit the `id` applet; /proc is
        # authoritative and works on both old and new firmware.
        rc, out = a.shell(serial, "grep '^Uid:' /proc/self/status")
        if not re.search(r"Uid:\s+0\s+0", out):
            raise PayloadError("ADB is not root")
        a.shell(serial, "mount | grep 'ubi1_0 on /data' || mount -t ubifs ubi1_0 /data")
        self.log("部署应用：上传发布包到 /tmp（内存盘）")
        a.push_verified(serial, self.tar, self.REMOTE, timeout=300)
        _, remote_sha = a.shell(serial, f"/bin/busybox sha256sum {self.REMOTE} 2>/dev/null || sha256sum {self.REMOTE}")
        if self.manifest["sha256"] not in remote_sha:
            raise PayloadError("remote payload sha256 mismatch")
        # Verify every packaged file against the manifest on the actual device.
        expected = {f["path"]: (f["sha256"], f["bytes"]) for f in self.manifest["files"]}
        remote_list = " ".join("/" + p for p in expected)
        # Some newer factory rootfs images ship sha256sum only as a busybox
        # applet (no /usr/bin/sha256sum symlink). Use busybox first, fallback
        # to PATH for older images.
        def read_remote_hashes() -> dict[str, str]:
            _, hashes = a.shell(serial, f"/bin/busybox sha256sum {remote_list} 2>/dev/null || sha256sum {remote_list}", timeout=120)
            got = {}
            for line in hashes.splitlines():
                parts = line.strip().split(None, 1)
                if len(parts) == 2 and parts[1].startswith("/"):
                    got[parts[1][1:]] = parts[0]
            return got
        # Idempotent redeploy: on a nearly-full UBIFS, avoid a second in-place
        # extraction when every expected file already matches this payload.
        actual = read_remote_hashes()
        if not all(actual.get(p) == sha for p, (sha, _) in expected.items()):
            self.log("部署应用：解压到正常挂载的 UBIFS（由内核 UBI 落盘）")
            a.shell(serial, f"tar -xzf {self.REMOTE} -C /", timeout=300)
            actual = read_remote_hashes()
        bad = [p for p, (sha, _) in expected.items() if actual.get(p) != sha]
        if bad:
            raise PayloadError(f"post-extract hash mismatch for {len(bad)} files: {bad[:5]}")
        a.shell(serial, "chmod 755 /data/xiaozhi/xiaozhi_aarch64 /data/xiaozhi/webui/dingdong_webui "
                        "/data/xiaozhi/*.sh /data/xiaozhi/bt/bt_audio_helper; "
                        "chmod 644 /data/xiaozhi/airplay/* /data/xiaozhi/webui/webui.conf; sync")
        # AirPlay unified receiver is enabled by default on this product.
        # Do not rewrite /data/dingdong/factory/uart: it is already the final
        # healer in the kernel-rewritten base and is executing during deploy.
        a.shell(serial, "printf 'enabled\\n' > /data/xiaozhi/airplay/autostart; chmod 644 /data/xiaozhi/airplay/autostart; sync")
        release = {"run_id": run_id, "version": self.manifest["version"], "sha256": self.manifest["sha256"]}
        # Write release marker through a small stdin-free printf command.
        a.shell(serial, "printf '%s\\n' '%s' > /data/xiaozhi/.dd-release" %
                (self.manifest["version"], self.manifest["sha256"]))
        return {"files_verified": len(expected), **release}


class DeviceValidator:
    """Cold-boot acceptance. Activation waiting is expected, not failure."""
    def __init__(self, adb: HostAdb, log=print, ready_timeout: int = 150):
        self.adb, self.log, self.ready_timeout = adb, log, ready_timeout

    def verify(self, *, serial: str, run_id: str, adb, report: dict, boot_index: int) -> dict:
        a = self.adb
        deadline = time.monotonic() + self.ready_timeout
        last = ""
        while time.monotonic() < deadline:
            try:
                _, out = a.shell(serial, "echo ROOTSTATUS=$(grep '^Uid:' /proc/self/status); cat /data/etc/dd-provision-stage; "
                                         "cat /data/xiaozhi/.boot_ready 2>/dev/null; "
                                         "printf 'core='; pidof xiaozhi_aarch64; printf 'web='; pidof dingdong_webui; "
                                         "cat /data/xiaozhi/.dd-release 2>/dev/null; "
                                         "echo MOUNT; mount | grep 'ubi1_0 on /data'; "
                                         "echo BADPEB=$(cat /sys/class/ubi/ubi1/bad_peb_count 2>/dev/null); "
                                         "echo ECC=$(cat /sys/class/mtd/mtd10/ecc_failures 2>/dev/null)", timeout=20)
            except AdbError as e:
                last = str(e)
                time.sleep(3)
                continue
            last = out
            if (f"kernel-base {run_id}" in out and re.search(r"Uid:\s+0\s+0", out) and "ubi1_0 on /data" in out
                    and "core=" in out and "web=" in out and out.count("\n") >= 2):
                # Ensure pidof actually printed a numeric pid after each label.
                if re.search(r"core=\d+", out) and re.search(r"web=\d+", out):
                    bad = re.search(r"BADPEB=(\d+)", out)
                    ecc = re.search(r"ECC=(\d+)", out)
                    if not bad or not ecc:
                        last = "cannot read UBI health counters"
                    elif int(ecc.group(1)) != 0:
                        raise PayloadError(f"mtd10 ECC errors after kernel rewrite: {ecc.group(1)}")
                    else:
                        return {"serial": serial, "kernel_base": True, "root_adb": True,
                                "core_running": True, "webui_running": True, "bad_peb_count": int(bad.group(1)),
                                "ecc_failures": 0, "boot_index": boot_index}
            time.sleep(3)
        raise PayloadError(f"cold boot {boot_index} acceptance timed out: {last[-1200:]}")
