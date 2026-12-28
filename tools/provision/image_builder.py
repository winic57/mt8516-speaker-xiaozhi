"""Build per-device bootstrap and kernel-rewash images from the device's own backup.

This is a host-side developer/provisioner helper, invoked automatically by
the one entrypoint. It never reuses another machine's /data image.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path
from typing import Any

from .backup import BackupError, blank_active_product_info, validate_backup
from .constants import USRDATA_OFF, USRDATA_SIZE, USRDATA_END


class ImageBuildError(RuntimeError):
    pass


def _run(cmd: list[str], timeout: int = 300) -> subprocess.CompletedProcess:
    cp = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    if cp.returncode != 0:
        raise ImageBuildError(f"command failed rc={cp.returncode}: {' '.join(cmd[:4])}\n{cp.stdout.decode('utf-8','replace')[-1600:]}")
    return cp


def _wsl_path(p: Path) -> str:
    s = str(p.resolve()).replace("\\", "/")
    if len(s) >= 2 and s[1] == ":":
        return "/mnt/" + s[0].lower() + s[2:]
    raise ImageBuildError(f"path is not drive-letter absolute: {p}")


def _tar_add(tar: tarfile.TarFile, arc: str, data: bytes, mode: int) -> None:
    ti = tarfile.TarInfo(arc)
    ti.size, ti.mode, ti.mtime, ti.uid, ti.gid = len(data), mode, 0, 0, 0
    tar.addfile(ti, __import__("io").BytesIO(data))


def _tar_dir(tar: tarfile.TarFile, root: Path) -> None:
    dirs: set[str] = set()
    for p in sorted(root.rglob("*")):
        rel = p.relative_to(root).as_posix()
        if p.is_dir():
            parts = rel.split("/")
            for i in range(1, len(parts) + 1):
                d = "/".join(parts[:i])
                if d not in dirs:
                    dirs.add(d)
                    ti = tarfile.TarInfo(d)
                    ti.type, ti.mode, ti.mtime, ti.uid, ti.gid = tarfile.DIRTYPE, 0o755, 0, 0, 0
                    tar.addfile(ti)
            continue
        if p.is_file():
            relp = p.relative_to(root)
            parts = relp.parts[:-1]
            for i in range(1, len(parts) + 1):
                d = "/".join(parts[:i])
                if d not in dirs:
                    dirs.add(d)
                    ti = tarfile.TarInfo(d)
                    ti.type, ti.mode, ti.mtime, ti.uid, ti.gid = tarfile.DIRTYPE, 0o755, 0, 0, 0
                    tar.addfile(ti)
            if rel in ("usr/bin/adbd", "usr/bin/adbd.real", "usr/bin/android-gadget-setup",
                       "dingdong/factory/test_factory_dingdong.bin"):
                mode = 0o755
            elif rel == "dingdong/factory/uart":
                mode = 0o777
            else:
                mode = 0o644
            _tar_add(tar, rel, p.read_bytes(), mode)


def _extract_original_userdata(backup: Path, work: Path) -> Path:
    slice_path = work / "orig-usrdeta.ubi"
    try:
        with backup.open("rb") as src, slice_path.open("wb") as dst:
            src.seek(USRDATA_OFF)
            left = USRDATA_SIZE
            while left:
                b = src.read(min(left, 1 << 20))
                if not b:
                    raise ImageBuildError("short USRDATA extraction from backup")
                dst.write(b)
                left -= len(b)
        out = work / "orig-extracted"
        cp = subprocess.run([sys.executable, "-X", "utf8", "-m", "ubireader.scripts.ubireader_extract_files",
                             "-o", str(out), str(slice_path)],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=180)
        # ubireader on Windows reports harmless symlink privilege warnings.
        trees = [p for p in out.rglob("nvram") if p.is_dir() and (p / "APCFG" / "APRDEB" / "PRODUCT_INFO").is_file()]
        if len(trees) != 1:
            raise ImageBuildError(f"cannot locate original userdata tree: candidates={len(trees)} rc={cp.returncode}\n"
                                  + cp.stdout.decode("utf-8", "replace")[-1200:])
        return trees[0].parent
    finally:
        try:
            slice_path.unlink()
        except OSError:
            pass


def _make_tree(original_tree: Path, staging: Path, *, role: str, run_id: str, label: str,
               wlan_mac: str, repo_root: Path) -> None:
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)
    # Hardware identity files are taken only from this device's own backup.
    shutil.copytree(original_tree / "nvram", staging / "nvram")
    shutil.copytree(original_tree / "misc", staging / "misc")
    shutil.copyfile(original_tree / "BT_Addr", staging / "BT_Addr")
    pi = staging / "nvram" / "APCFG" / "APRDEB" / "PRODUCT_INFO"
    pi.write_bytes(blank_active_product_info(pi.read_bytes()))
    # Sanity-check active WIFI MAC equals raw NVRAM's first identity byte group.
    wifi_bytes = (staging / "nvram" / "APCFG" / "APRDEB" / "WIFI").read_bytes()
    if wifi_bytes[4:10].hex(":") != wlan_mac.lower():
        raise ImageBuildError("active WIFI MAC does not equal this device's raw NVRAM MAC")
    (staging / "usr" / "bin").mkdir(parents=True)
    # Keep the stock adbd bytes, but launch them from tmpfs. If adbd stays
    # mmap'd from UBIFS, a later in-place kernel volume update is refused
    # with EBUSY. The wrapper exits into /tmp/adbd; the real binary remains
    # /data/usr/bin/adbd.real for the wrapper to refresh on every restart.
    shutil.copyfile(original_tree / "usr" / "bin" / "adbd", staging / "usr" / "bin" / "adbd.real")
    (staging / "usr" / "bin" / "adbd").write_bytes(
        b"#!/bin/sh\n"
        b"cp /data/usr/bin/adbd.real /tmp/adbd.new || exit 1\n"
        b"chmod 755 /tmp/adbd.new || exit 1\n"
        b"mv -f /tmp/adbd.new /tmp/adbd || exit 1\n"
        b"exec /tmp/adbd \"$@\"\n"
    )
    shutil.copyfile(original_tree / "usr" / "bin" / "android-gadget-setup",
                    staging / "usr" / "bin" / "android-gadget-setup")
    (staging / "dingdong" / "factory").mkdir(parents=True)
    shutil.copyfile(repo_root / "deploy" / "boot" / "uart", staging / "dingdong" / "factory" / "uart")
    # Deliberately DO NOT install the real factory test binary. It contains
    # WriteProductInfo/default SN logic and would undo the deliberate SN state.
    stub = staging / "dingdong" / "factory" / "test_factory_dingdong.bin"
    stub.write_bytes(b"#!/bin/sh\n# inert: never restores SN\n exit 0\n")
    (staging / "etc").mkdir()
    # Deliberately do NOT create /data/etc/wpa_supplicant.conf. Wi-Fi belongs
    # to the eventual user, not to the factory image or the flashing operator.
    # Binary write: Windows text mode would turn LF into CRLF and make the
    # device-side exact marker comparison fail.
    (staging / "etc" / "dd-provision-stage").write_bytes(f"{role} {run_id}\n".encode("ascii"))
    identity = {"run_id": run_id, "label": label, "role": role, "wlan_mac": wlan_mac,
                "release": "new-xiaozhi factory provisioning"}
    (staging / "etc" / "dd-provision-identity.json").write_text(json.dumps(identity, indent=2), encoding="ascii")
    for d in ("var/volatile", "var/log", "var/lock", "var/tmp", "tmp", "root"):
        (staging / d).mkdir(parents=True, exist_ok=True)


def _wsl_build(tar_path: Path, out_dir: Path, run_id: str, repo_root: Path) -> tuple[Path, Path]:
    """Return unpadded .ubi and .ubifs paths on Windows; uses WSL mtd-utils."""
    win_tmp = out_dir / f"wsl-src-{run_id}"
    linux_tmp = f"/tmp/dd-provision-{run_id}"
    _run(["wsl", "-d", "Ubuntu", "--", "rm", "-rf", linux_tmp])
    _run(["wsl", "-d", "Ubuntu", "--", "mkdir", "-p", linux_tmp + "/tree"])
    _run(["wsl", "-d", "Ubuntu", "--", "tar", "-xf", _wsl_path(tar_path), "-C", linux_tmp + "/tree"])
    # mkfs.ubifs args are the proven LS-TOP2 geometry.
    _run(["wsl", "-d", "Ubuntu", "--", "mkfs.ubifs", "-r", linux_tmp + "/tree", "-m", "2048", "-e", "126976",
          "-c", "129", "-x", "zlib", "-o", linux_tmp + "/image.ubifs"])
    cfg = (f"[usrdata]\nmode=ubi\nimage={linux_tmp}/image.ubifs\nvol_id=0\nvol_type=dynamic\n"
           f"vol_name=useradata\nvol_flags=autoresize\nvol_size=16379904\n")
    cfg_win = win_tmp / "ubinize.cfg"
    cfg_win.parent.mkdir(parents=True, exist_ok=True)
    cfg_win.write_text(cfg, encoding="ascii", newline="\n")
    _run(["wsl", "-d", "Ubuntu", "--", "ubinize", "-o", linux_tmp + "/image.ubi", "-m", "2048",
          "-p", "128KiB", "-s", "2048", "-O", "2048", _wsl_path(cfg_win)])
    ubifs = out_dir / "image.ubifs"
    ubi = out_dir / "image.ubi"
    _run(["wsl", "-d", "Ubuntu", "--", "cp", linux_tmp + "/image.ubifs", _wsl_path(ubifs)])
    _run(["wsl", "-d", "Ubuntu", "--", "cp", linux_tmp + "/image.ubi", _wsl_path(ubi)])
    _run(["wsl", "-d", "Ubuntu", "--", "rm", "-rf", linux_tmp])
    return ubi, ubifs


def build_device_images(backup: str | Path, repo_root: str | Path, output_dir: str | Path,
                        *, label: str, run_id: str) -> dict[str, Any]:
    backup, repo_root, out = Path(backup).resolve(), Path(repo_root).resolve(), Path(output_dir).resolve()
    out.mkdir(parents=True, exist_ok=True)
    v = validate_backup(backup)
    work = Path(tempfile.mkdtemp(prefix="dd-images-"))
    result: dict[str, Any] = {"run_id": run_id, "label": label, "wlan_mac": v["wlan_mac"],
                              "backup_sha256": v["sha256"], "images": {}}
    try:
        orig = _extract_original_userdata(backup, work)
        raw_tree = work / "tree-raw"
        base_tree = work / "tree-base"
        _make_tree(orig, raw_tree, role="raw-bootstrap", run_id=run_id, label=label,
                   wlan_mac=v["wlan_mac"], repo_root=repo_root)
        _make_tree(orig, base_tree, role="kernel-base", run_id=run_id, label=label,
                   wlan_mac=v["wlan_mac"], repo_root=repo_root)
        for role, tree, final_ubi_name in (("raw-bootstrap", raw_tree, "bootstrap_full.ubi"),
                                           ("kernel-base", base_tree, "base.ubi")):
            tpath = work / f"{role}.tar"
            with tarfile.open(tpath, "w", format=tarfile.PAX_FORMAT) as tar:
                _tar_dir(tar, tree)
            rdir = out / role
            if rdir.exists():
                shutil.rmtree(rdir)
            ubi, ubifs = _wsl_build(tpath, rdir, run_id, repo_root)
            data = ubi.read_bytes()
            if len(data) > USRDATA_SIZE:
                raise ImageBuildError(f"{role} UBI exceeds USRDATA: {len(data)}")
            if role == "raw-bootstrap":
                full = data + b"\xff" * (USRDATA_SIZE - len(data))
                target = out / final_ubi_name
                target.write_bytes(full)
                result["images"]["bootstrap_full"] = {"bytes": len(full), "sha256": hashlib.sha256(full).hexdigest()}
                result["images"]["bootstrap_unpadded_bytes"] = len(data)
            else:
                target = out / "base.ubi"
                target.write_bytes(data)
                shutil.copyfile(ubifs, out / "base.ubifs")
                result["images"]["base_ubi"] = {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
                bu = (out / "base.ubifs").read_bytes()
                result["images"]["base_ubifs"] = {"bytes": len(bu), "sha256": hashlib.sha256(bu).hexdigest()}
        (out / "images-manifest.json").write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
        return result
    finally:
        shutil.rmtree(work, ignore_errors=True)
