#!/usr/bin/env python3
"""The ONE operator entrypoint for reliable DingDong mini2 provisioning.

Normal use — ONLY this command (no flags at all), then insert the target in BROM:
  python flash_dingdong.py
It automatically switches to the bundled venv (libusb backend), enables
unbuffered live output, generates its own run label/id, backs up, flashes,
verifies and delivers without any other flags or scripts.

Offline inspection/building uses the same script; no separate operator step:
  python tools/provision/flash_dingdong.py --inspect-backup D:/path/004.bin
  python tools/provision/flash_dingdong.py --build-images-only D:/path/004.bin --label 004 --out DIR

The only raw writes are NVRAM and the temporary bootstrap USRDATA. A raw
bootstrap write is never reported as success. Delivery requires the kernel
UBI rewrite, ADB application deployment and two verified cold boots.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import secrets
import subprocess
import sys
import time
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent.parent
REPO_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

_configured_python = os.environ.get("DINGDONG_PROVISION_PYTHON")
VENV_PYTHON = Path(_configured_python) if _configured_python else Path("/nonexistent/dingdong-provision-python")


def _bootstrap_runtime() -> None:
    """Allow plain `python flash_dingdong.py -u` on Windows.

    System Python313 has pyusb but no libusb backend; the documented venv has
    both. Re-exec once in that venv with -u so operator needs no path/flags.
    """
    if os.environ.get("DD_PROVISION_REEXEC") == "1" or not VENV_PYTHON.is_file():
        return
    args = [a for a in sys.argv[1:] if a not in ("-u", "--unbuffered")]
    env = dict(os.environ, DD_PROVISION_REEXEC="1", PYTHONIOENCODING="utf-8", PYTHONUNBUFFERED="1")
    # Always re-exec once into the venv with -u. Windows os.execve from the
    # system Python313 crashes with an access violation; a normal child venv
    # process inherits the console and streams unbuffered output reliably,
    # and we forward its exit code.
    raise SystemExit(subprocess.call(
        [str(VENV_PYTHON), "-u", str(Path(__file__).resolve()), *args],
        env=env,
    ))


_bootstrap_runtime()

from provision.backup import BackupError, validate_backup  # noqa: E402
from provision.constants import LK_V6_MD5, LK_V6_SIZE, SUCCESS_FINAL  # noqa: E402
from provision.raw_lk import HardwareRawBackend, RawLKError  # noqa: E402
from provision.orchestrator import ImageBundle, Options, Provisioner, ProvisionError  # noqa: E402
from provision.adb_host import AdbError, HostAdb  # noqa: E402
from provision.kernel_ubi import KernelRewashError, KernelUbiRewasher  # noqa: E402
from provision.payload import AppDeployer, DeviceValidator, PayloadError, build_payload  # noqa: E402
from provision.image_builder import ImageBuildError, build_device_images  # noqa: E402

VENDOR_DIR = Path(__file__).resolve().parent / "vendor"
LEGACY_TOOL_DIR = VENDOR_DIR / "lk"


def _check_lk(tool_dir: Path) -> None:
    p = tool_dir / "lk_nandump.bin"
    if not p.is_file():
        raise SystemExit(f"patched LK missing: {p}")
    if p.stat().st_size != LK_V6_SIZE or hashlib.md5(p.read_bytes()).hexdigest() != LK_V6_MD5:
        raise SystemExit(f"patched LK is not the verified v6 build: {p}")


def _load_bundle(out: Path, run_id: str) -> ImageBundle:
    return ImageBundle(run_id=run_id, bootstrap_full=out / "bootstrap_full.ubi",
                       base_ubifs=out / "base.ubifs", base_ubi=out / "base.ubi")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-u", "--unbuffered", action="store_true", help="unbuffered live output (also applied automatically by the launcher)")
    ap.add_argument("--label", help="optional human label; default automatic 'device' (identity always comes from this device's backup)")
    ap.add_argument("--expected-wlan-mac", help="optional expected MAC, must equal this device's raw NVRAM MAC")
    ap.add_argument("--execute", action="store_true", help="compatibility no-op: normal invocation executes automatically")
    ap.add_argument("--yes", action="store_true", help="compatibility no-op: normal invocation needs no confirmation")
    ap.add_argument("--plan-only", action="store_true", help="print the plan without accessing hardware")
    ap.add_argument("--inspect-backup", metavar="FILE", help="offline validate a complete raw backup")
    ap.add_argument("--build-images-only", metavar="BACKUP", help="offline build images from a validated backup")
    ap.add_argument("--resume", metavar="RUN_DIR", help="resume ADB app deployment/verification only; never raw-writes again")
    ap.add_argument("--out", help="run directory (must not exist for --execute)")
    ap.add_argument("--run-id", help="hex run id (random by default)")
    ap.add_argument("--tool-dir", default=str(LEGACY_TOOL_DIR))
    ap.add_argument("--ubi-tools-dir", default=str(VENDOR_DIR / "ubi"))
    ap.add_argument("--adb", default=r"D:\adb\adb.exe")
    ap.add_argument("--base-backup", metavar="FILE",
                    help="verified same-device original backup to build images from when the fresh dump's live USRDATA is not cleanly extractable")
    ap.add_argument("--attach-existing-fastboot", action="store_true",
                    help="recovery/resume only: patched LK is already resident; skip fbtool/BROM and attach to 0e8d:201c")
    ap.add_argument("--boot-timeout", type=int, default=180)
    ap.add_argument("--cold-boots", type=int, default=2)
    args = ap.parse_args(argv)

    if args.resume:
        rd = Path(args.resume).resolve()
        rp = rd / "provision-report.json"
        if not rp.is_file():
            raise SystemExit(f"resume report missing: {rp}")
        report = json.loads(rp.read_text(encoding="utf-8"))
        confirmed = {x["state"] for x in report.get("stages", [])}
        if "KERNEL_BASE_BOOTED" not in confirmed:
            raise SystemExit("refuse --resume: this run has not proved a kernel-rewritten base; do not re-flash blindly")
        if report.get("state") == SUCCESS_FINAL:
            print("already DELIVERED; nothing to resume")
            return 0
        run_id = report["run_id"]
        adb = HostAdb(args.adb)
        try:
            serial = adb.wait_marker(f"kernel-base {run_id}", timeout=args.boot_timeout)
            deployer = AppDeployer(adb, rd / "app-payload.tar.gz", rd / "app-payload.tar.gz.json")
            validator = DeviceValidator(adb)
            evidence = deployer.deploy(serial=serial, run_id=run_id, adb=adb, report=report, out_dir=rd)
            report["stages"].append({"state": "APP_DEPLOYED", "time": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "evidence": evidence, "resumed": True})
            for i in range(1, args.cold_boots + 1):
                serial = adb.reboot_and_wait(serial, f"kernel-base {run_id}", timeout=args.boot_timeout)
                ev = validator.verify(serial=serial, run_id=run_id, adb=adb, report=report, boot_index=i)
                report["stages"].append({"state": "COLD_BOOT_OK", "time": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "boot": i, "evidence": ev})
            report["state"] = SUCCESS_FINAL
            report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")
            report["error"] = None
            report["stages"].append({"state": SUCCESS_FINAL, "time": report["finished"], "ok": True})
            tmp = rp.with_suffix(".json.tmp")
            tmp.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
            tmp.replace(rp)
            print(f"FINAL_STATE={SUCCESS_FINAL} report={rp}")
            return 0
        except Exception as e:
            print(f"RESUME_FAILED: {type(e).__name__}: {e}", file=sys.stderr)
            return 2

    if args.inspect_backup:
        try:
            v = validate_backup(args.inspect_backup)
        except (BackupError, OSError) as e:
            print(f"BACKUP_INVALID: {e}", file=sys.stderr)
            return 2
        print(json.dumps(v, ensure_ascii=False, indent=2))
        return 0

    label = args.label or "device"
    run_id = args.run_id or secrets.token_hex(6)
    if not run_id.isalnum():
        raise SystemExit("--run-id must be alphanumeric")
    out = Path(args.out).resolve() if args.out else REPO_ROOT / "build" / "provision" / f"{label or 'offline'}-{time.strftime('%Y%m%d-%H%M%S')}-{run_id}"
    if args.build_images_only:
        if not label:
            raise SystemExit("--build-images-only requires --label")
        try:
            manifest = build_device_images(args.build_images_only, REPO_ROOT, out, label=label,
                                           run_id=run_id)
        except (BackupError, ImageBuildError, OSError) as e:
            print(f"IMAGE_BUILD_FAILED: {e}", file=sys.stderr)
            return 2
        print(json.dumps(manifest, ensure_ascii=False, indent=2))
        return 0

    if args.cold_boots < 2:
        ap.error("at least two cold-boot validations are required")
    if args.plan_only:
        print("PLAN ONLY — no hardware access, no flashing.")
        print(f"label={label} run_id={run_id} output={out}")
        print("Stages: backup -> raw NVRAM/bootstrap (patched LK) -> ADB -> mandatory kernel UBI rewrite -> ADB app deploy -> 2 cold boots.")
        print("Normal use: python flash_dingdong.py (no flags; executes automatically).")
        return 0
    if out.exists():
        raise SystemExit(f"run directory already exists; choose a fresh --out: {out}")
    _check_lk(Path(args.tool_dir))
    print("=" * 64, flush=True)
    print(f"叮咚 mini2 自动交付  label={label}  run_id={run_id}", flush=True)
    print("现在请让目标设备断电，按住音量+插入数据线进入 BROM。", flush=True)
    print("脚本会自动继续，看到 [DELIVERED] 即完成；期间不要拔线。", flush=True)
    print("=" * 64, flush=True)
    out.mkdir(parents=True, exist_ok=False)
    try:
        payload = build_payload(REPO_ROOT, out / "app-payload.tar.gz")
        (out / "app-payload.manifest.json").write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
        adb = HostAdb(args.adb)
        rewasher = KernelUbiRewasher(adb, args.ubi_tools_dir, out / "device-scripts")
        deployer = AppDeployer(adb, out / "app-payload.tar.gz", out / "app-payload.tar.gz.json")
        validator = DeviceValidator(adb)
        if args.attach_existing_fastboot:
            backend = HardwareRawBackend(args.tool_dir, out / "brom-load.log", boot_timeout=300,
                                         fastboot_timeout=args.boot_timeout, attach_existing=True)
        else:
            # Transparent recovery: if patched LK is already resident (e.g. a
            # previous run stopped after backup), attach to it directly.
            # Otherwise wait for a fresh BROM insertion through fbtool.
            try:
                backend = HardwareRawBackend(args.tool_dir, out / "brom-load.log", boot_timeout=300,
                                             fastboot_timeout=3, attach_existing=True)
            except RawLKError:
                backend = HardwareRawBackend(args.tool_dir, out / "brom-load.log", boot_timeout=300,
                                             fastboot_timeout=args.boot_timeout, attach_existing=False)
        image_source = None
        def prepare(backup: Path) -> ImageBundle:
            nonlocal image_source
            source = backup
            if args.base_backup:
                source = Path(args.base_backup).resolve()
                fresh = validate_backup(backup)
                base = validate_backup(source)
                for key in ("profile", "wlan_mac", "bt_addr", "nvram_sha256", "signed_parts", "reserved_peb_sha256"):
                    if fresh.get(key) != base.get(key):
                        raise ProvisionError("IMAGE_SOURCE", f"base backup identity mismatch on {key}")
                image_source = {"path": str(source), "sha256": base["sha256"], "md5": base["md5"],
                                "reason": "explicit verified same-device base backup; fresh dump retained as audit evidence"}
                print(f"镜像源使用已校验的同机原始备份：{source} SHA256={base['sha256']}", flush=True)
            build_device_images(source, REPO_ROOT, out / "images", label=label, run_id=run_id)
            return _load_bundle(out / "images", run_id)
        prov = Provisioner(backend=backend, adb=adb, rewasher=rewasher, deployer=deployer, validator=validator,
                           out_dir=out, bundle=None, options=Options(label=label, expected_wlan_mac=args.expected_wlan_mac,
                           boot_timeout=args.boot_timeout, cold_boots=args.cold_boots), prepare_images=prepare)
        report = prov.provision()
        if image_source:
            report["image_source"] = image_source
            (out / "provision-report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"FINAL_STATE={report['state']} report={out/'provision-report.json'}")
        return 0 if report["state"] == SUCCESS_FINAL else 2
    except (ProvisionError, RawLKError, PayloadError, AdbError, KernelRewashError, ImageBuildError, BackupError, OSError) as e:
        print(f"PROVISION_FAILED: {type(e).__name__}: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
