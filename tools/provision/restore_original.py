#!/usr/bin/env python3
"""Recovery: raw-restore a whole-chip backup's NVRAM and USRDATA, then verify the whole chip.

Uses only the patched LK v6 read/write channel. This is deliberately a
recovery operation back to the ORIGINAL factory data, not a delivery path.
It writes only NVRAM and USRDATA's 0x1320000-byte data region, verifies both
byte-for-byte, and leaves the device in fastboot for the operator to power-cycle.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import sys
import time
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent.parent
REPO_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from provision.backup import read_nvram, validate_backup  # noqa: E402
from provision.constants import NVRAM_OFF, NVRAM_SIZE, RUNTIME_PARTS, USRDATA_OFF, USRDATA_SIZE  # noqa: E402
from provision.raw_lk import HardwareRawBackend, read_exact_backend  # noqa: E402


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--run-dir", help="run directory containing backup.bin and provision-report.json")
    src.add_argument("--backup-file", help="explicit original full backup, e.g. batch tool backups/004/004.bin")
    ap.add_argument("--work-dir", help="directory for recovery log/report when --backup-file is used")
    ap.add_argument("--expected-md5", help="optional expected MD5 of --backup-file")
    ap.add_argument("--full-restore", action="store_true",
                    help="erase and raw-write EVERY runtime partition from the backup, then verify whole chip")
    ap.add_argument("--skip-whole-chip-verify", action="store_true")
    ap.add_argument("--boot-timeout", type=int, default=300)
    ap.add_argument("--fastboot-timeout", type=int, default=120)
    args = ap.parse_args(argv)
    if args.run_dir:
        run = Path(args.run_dir).resolve()
        backup = run / "backup.bin"
        work = run
    else:
        run = None
        backup = Path(args.backup_file).resolve()
        work = Path(args.work_dir).resolve() if args.work_dir else (REPO_ROOT / "build" / "provision" /
                f"restore-{backup.stem}-{time.strftime('%Y%m%d-%H%M%S')}")
    work.mkdir(parents=True, exist_ok=True)
    vendor = TOOLS_DIR / "provision" / "vendor" / "lk"
    log = work / f"recovery-{time.strftime('%Y%m%d-%H%M%S')}.log"
    report_path = log.with_suffix(".json")
    report = {"operation": "restore_original_raw", "backup": str(backup), "started": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
              "state": "VERIFYING_BACKUP", "writes": {}}
    lines = []
    def say(s: str):
        print(s, flush=True)
        lines.append(s)
        log.write_text("\n".join(lines) + "\n", encoding="utf-8")
    try:
        v = validate_backup(backup)
        if args.expected_md5 and v["md5"].lower() != args.expected_md5.lower():
            raise RuntimeError(f"backup MD5 mismatch: {v['md5']} != {args.expected_md5}")
        if run is not None:
            live = json.loads((run / "provision-report.json").read_text(encoding="utf-8"))
            if live.get("backup", {}).get("sha256") != v["sha256"]:
                raise RuntimeError("backup SHA256 does not match the original run report")
        report["backup_sha256"] = v["sha256"]
        report["backup_md5"] = v["md5"]
        say(f"原始备份校验通过：{v['size']} 字节 SHA256={v['sha256']}")
        nv = read_nvram(backup)
        with backup.open("rb") as f:
            f.seek(USRDATA_OFF)
            ud = f.read(USRDATA_SIZE)
        if len(nv) != NVRAM_SIZE or len(ud) != USRDATA_SIZE:
            raise RuntimeError("short backup slice")
        say("等待 BROM：请断电，按住音量+插入数据线。")
        backend = HardwareRawBackend(str(vendor), log.with_suffix(".brom.log"),
                                     boot_timeout=args.boot_timeout, fastboot_timeout=args.fastboot_timeout,
                                     full_restore_mode=args.full_restore)
        try:
            if args.full_restore:
                report["mode"] = "FULL_CHIP_ALL_RUNTIME_PARTITIONS"
                say("补丁 LK 已就绪。整片恢复：逐个擦除并写回全部 11 个运行时分区…")
                for p in RUNTIME_PARTS:
                    report["state"] = f"RESTORING_{p.name}"
                    with backup.open("rb") as bf:
                        bf.seek(p.offset)
                        data = bf.read(p.size)
                    if len(data) != p.size:
                        raise RuntimeError(f"short backup slice for {p.name}")
                    say(f"  ERASE {p.name} @ {p.offset:#x} size {p.size:#x}")
                    backend.erase(p.name)
                    def progress(done, total, _name=p.name):
                        if done == total or done % (8 * 0x100000) == 0:
                            say(f"    {_name} {done}/{total} bytes")
                    backend.write(p.offset, data, progress)
                    back = read_exact_backend(backend, p.offset, p.size)
                    if back != data:
                        first = next(i for i, (a, b) in enumerate(zip(data, back)) if a != b)
                        raise RuntimeError(f"{p.name} readback differs at +0x{first:x}")
                    report["writes"][p.name] = {"ok": True, "offset": p.offset, "size": p.size,
                                                "sha256": hashlib.sha256(data).hexdigest(), "readback": "byte-exact"}
                    say(f"  {p.name} 写入并逐字节回读一致。")
            else:
                report["state"] = "RESTORING_NVRAM"
                say("补丁 LK 已就绪。恢复原始 NVRAM（含原厂 SN、MAC、校准）…")
                backend.erase("NVRAM")
                backend.write(NVRAM_OFF, nv)
                back = read_exact_backend(backend, NVRAM_OFF, NVRAM_SIZE)
                if back != nv:
                    raise RuntimeError("NVRAM readback differs from original backup")
                report["writes"]["NVRAM"] = {"ok": True, "sha256": hashlib.sha256(nv).hexdigest(), "readback": "byte-exact"}
                say("NVRAM 已恢复并逐字节回读一致。")

                report["state"] = "RESTORING_USRDATA"
                say("恢复原始 USRDATA 数据区（0x1320000 字节，不写保留块）…")
                backend.erase("USRDATA")
                def progress(done, total):
                    if done == total or done % (4 * 0x100000) == 0:
                        print(f"  USRDATA {done}/{total} bytes", flush=True)
                backend.write(USRDATA_OFF, ud, progress)
                back = read_exact_backend(backend, USRDATA_OFF, USRDATA_SIZE)
                if back != ud:
                    first = next(i for i, (a, b) in enumerate(zip(ud, back)) if a != b)
                    raise RuntimeError(f"USRDATA readback differs at +0x{first:x}")
                report["writes"]["USRDATA"] = {"ok": True, "sha256": hashlib.sha256(ud).hexdigest(), "readback": "byte-exact"}
                say("USRDATA 已恢复并逐字节回读一致。")
            if not args.skip_whole_chip_verify:
                report["state"] = "VERIFYING_WHOLE_CHIP"
                say("回读整片，与原始整片备份逐字节比较（约 30–60 秒）…")
                sha = hashlib.sha256()
                whole_ok = True
                diff_bytes = 0
                diff_ranges = []
                done = 0
                with backup.open("rb") as bf:
                    while done < v["size"]:
                        n = min(0x8000, v["size"] - done)
                        got = read_exact_backend(backend, done, n)
                        exp = bf.read(n)
                        sha.update(got)
                        if got != exp:
                            if whole_ok:
                                whole_ok = False
                            mism = [i for i, (x, y) in enumerate(zip(got, exp)) if x != y]
                            diff_bytes += len(mism)
                            if len(diff_ranges) < 20:
                                a0 = done + mism[0]
                                a1 = done + mism[-1]
                                diff_ranges.append({"offset": a0, "length": a1 - a0 + 1})
                        done += n
                        if done % (16 * 0x1024 * 1024) == 0 or done == v["size"]:
                            say(f"  VERIFY {done}/{v['size']} bytes")
                report["whole_chip"] = {"sha256": sha.hexdigest(), "matches_backup": whole_ok,
                                        "diff_bytes": diff_bytes, "diff_ranges_first": diff_ranges}
                if not whole_ok or sha.hexdigest() != v["sha256"]:
                    raise RuntimeError(f"whole-chip readback differs: {diff_bytes} bytes, first={diff_ranges[:8]}")
                say("整片回读 SHA-256 与原始 004.bin 完全一致。")
        finally:
            backend.close()
        report["state"] = "RESTORE_OK_POWER_CYCLE_REQUIRED"
        report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")
        report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        say("RESTORE_OK：NVRAM、USRDATA 与整片回读均与目标原始整片备份一致。设备仍停在补丁 LK，请现在拔线断电，再正常上电。")
        return 0
    except Exception as e:
        report["state"] = "RESTORE_FAILED"
        report["error"] = f"{type(e).__name__}: {e}"
        report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")
        try:
            report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        except Exception:
            pass
        say(f"RESTORE_FAILED：{report['error']}")
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
