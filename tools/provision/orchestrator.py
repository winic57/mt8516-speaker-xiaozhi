"""One-run state machine: backup -> raw bootstrap -> forced kernel UBI -> app -> cold boot."""
from __future__ import annotations

import json
import time
from dataclasses import dataclass, asdict
from pathlib import Path
from typing import Any, Callable

from .backup import (
    validate_backup, read_nvram, blank_nvram_sn,
)
from .constants import (
    NAND_SIZE, NVRAM_OFF, NVRAM_SIZE, USRDATA_OFF, USRDATA_SIZE, SUCCESS_FINAL,
)
from .raw_lk import RawBackend, dump_full, read_exact_backend, write_verified


class ProvisionError(RuntimeError):
    def __init__(self, stage: str, message: str):
        super().__init__(f"{stage}: {message}")
        self.stage = stage


@dataclass
class ImageBundle:
    run_id: str
    bootstrap_full: Path
    base_ubifs: Path
    base_ubi: Path


@dataclass
class Options:
    label: str
    expected_wlan_mac: str | None = None
    boot_timeout: int = 180
    cold_boots: int = 2


class Provisioner:
    """Dependencies are injected so all gates can be tested without hardware."""

    def __init__(self, *, backend: RawBackend, adb, rewasher, deployer, validator,
                 out_dir: str | Path, bundle: ImageBundle | None, options: Options,
                 prepare_images: Callable[[Path], ImageBundle] | None = None,
                 log: Callable[[str], None] | None = None):
        self.backend = backend
        self.adb = adb
        self.rewasher = rewasher
        self.deployer = deployer
        self.validator = validator
        self.out = Path(out_dir)
        self.out.mkdir(parents=True, exist_ok=True)
        self.bundle = bundle
        self.prepare_images = prepare_images
        self.opt = options
        self._log = log or (lambda s: print(s, flush=True))
        self.report: dict[str, Any] = {
            "tool": "flash_dingdong.py", "schema": 1, "label": options.label,
            "run_id": bundle.run_id if bundle else None, "state": "PLANNED", "stages": [], "error": None,
            "started": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        }

    def log(self, msg: str) -> None:
        self._log(msg)

    def checkpoint(self, state: str, **evidence: Any) -> None:
        self.report["state"] = state
        self.report["stages"].append({"state": state, "time": time.strftime("%Y-%m-%dT%H:%M:%S%z"), **evidence})
        tmp = self.out / "provision-report.json.tmp"
        tmp.write_text(json.dumps(self.report, ensure_ascii=False, indent=2), encoding="utf-8")
        tmp.replace(self.out / "provision-report.json")
        self.log(f"[{state}]")

    def _validate_bundle(self) -> None:
        if self.bundle is None:
            if self.prepare_images is None:
                raise ProvisionError("PLANNED", "no images and no host image builder supplied")
            return
        sizes = {"bootstrap_full": USRDATA_SIZE}
        for key, size in sizes.items():
            p: Path = getattr(self.bundle, key)
            if not p.is_file() or p.stat().st_size != size:
                raise ProvisionError("PLANNED", f"{key} must be an existing {size}-byte padded image")
        for key in ("base_ubifs", "base_ubi"):
            p: Path = getattr(self.bundle, key)
            if not p.is_file() or p.stat().st_size <= 0 or p.stat().st_size > USRDATA_SIZE:
                raise ProvisionError("PLANNED", f"{key} missing or invalid size")
        if not self.bundle.run_id or not self.bundle.run_id.isalnum():
            raise ProvisionError("PLANNED", "invalid run id")

    def provision(self) -> dict[str, Any]:
        self._validate_bundle()
        try:
            self._stage_backup()
            self._stage_raw_bootstrap()
            serial = self._stage_wait_raw_adb()
            try:
                raw_health = self.rewasher.assess_raw(serial, self.bundle.run_id)
            except Exception as e:
                raise ProvisionError("ADB_READY", f"cannot assess temporary raw bootstrap: {e}") from e
            self.report["raw_health"] = raw_health
            adbd_safe = raw_health.get("adbd_safe", raw_health.get("adbd_tmpfs"))
            if not raw_health.get("root") or not adbd_safe:
                raise ProvisionError("ADB_READY_UNSAFE",
                                     f"raw ADB is not safe to rewrite in place: root={raw_health.get('root')} adbd_exe={raw_health.get('adbd_exe')} adbd_safe={adbd_safe}")
            self.checkpoint("ADB_READY", serial=serial, raw_health=raw_health,
                            note="reachability evidence only; raw /data is never accepted as final")
            serial = self._stage_kernel_rewash(serial)
            self.checkpoint("KERNEL_BASE_BOOTED", serial=serial)
            try:
                app = self.deployer.deploy(serial=serial, run_id=self.bundle.run_id, adb=self.adb,
                                           report=self.report, out_dir=self.out)
            except Exception as e:
                raise ProvisionError("APP_DEPLOYMENT", str(e)) from e
            self.checkpoint("APP_DEPLOYED", evidence=app)
            for i in range(1, self.opt.cold_boots + 1):
                try:
                    serial = self.adb.reboot_and_wait(serial, f"kernel-base {self.bundle.run_id}",
                                                      timeout=self.opt.boot_timeout)
                    evidence = self.validator.verify(serial=serial, run_id=self.bundle.run_id, adb=self.adb,
                                                     report=self.report, boot_index=i)
                except Exception as e:
                    raise ProvisionError(f"COLD_BOOT_{i}", str(e)) from e
                self.checkpoint("COLD_BOOT_OK", boot=i, evidence=evidence)
            self.report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")
            self.checkpoint(SUCCESS_FINAL, ok=True)
            return self.report
        except Exception as e:
            self.report["error"] = {"stage": self.report.get("state"), "type": type(e).__name__, "message": str(e)}
            self.report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")
            try:
                self.checkpoint(self.report.get("state", "PLANNED"), error=self.report["error"])
            except Exception:
                pass
            raise
        finally:
            try:
                self.backend.close()
            except Exception:
                pass

    # ---------- stages ----------
    def _stage_backup(self) -> None:
        final = self.out / "backup.bin"
        if final.exists():
            raise ProvisionError("BACKUP", f"refuse to overwrite existing backup: {final}")
        self.log("开始补丁 LK 只读整片备份（不要拔线）")
        last_decile = [-1]
        def backup_progress(done: int, total: int) -> None:
            decile = done * 10 // total
            if done == total or decile > last_decile[0]:
                last_decile[0] = decile
                self.log(f"备份进度 {done * 100 // total}%（{done}/{total} 字节）")
        raw = dump_full(self.backend, final, progress=backup_progress)
        self.log(f"整片读取完成：{raw['size']} 字节，正在校验 GPT/签名底座/身份")
        v = validate_backup(final)
        if raw["md5"] != v["md5"] or raw["sha256"] != v["sha256"]:
            raise ProvisionError("BACKUP", "digest changed between write and validation")
        if self.opt.expected_wlan_mac:
            if v["wlan_mac"].lower() != self.opt.expected_wlan_mac.lower():
                raise ProvisionError("BACKUP", f"target identity mismatch: observed {v['wlan_mac']} != expected {self.opt.expected_wlan_mac}")
        # Do not put raw SN in report. MAC is needed for identity binding.
        self.report["backup"] = {k: v[k] for k in ("size", "md5", "sha256", "profile", "wlan_mac", "bt_addr",
                                                   "nvram_sha256", "reserved_peb_sha256", "signed_parts")}
        self.checkpoint("BACKUP_OK", file=str(final))
        if self.bundle is None and self.prepare_images is not None:
            self.log("依据刚完成的本机备份生成引导层与内核重洗底座镜像")
            self.bundle = self.prepare_images(final)
            self.report["run_id"] = self.bundle.run_id
            self._validate_bundle()
            self.checkpoint("BACKUP_OK", file=str(final), images_prepared=True)

    def _stage_raw_bootstrap(self) -> None:
        backup = self.out / "backup.bin"
        original_nv = read_nvram(backup)
        patched_nv, nvmeta = blank_nvram_sn(original_nv)
        self.report["sn_patch"] = nvmeta
        (self.out / "nvram.snblank.bin").write_bytes(patched_nv)
        bootstrap = self.bundle.bootstrap_full.read_bytes()
        if len(bootstrap) != USRDATA_SIZE:
            raise ProvisionError("RAW_BOOTSTRAP", "bootstrap size changed")
        self.log("工具 A：补丁 LK 裸写本机去 SN 的 NVRAM，并回读")
        self.backend.erase("NVRAM")
        self.backend.write(NVRAM_OFF, patched_nv)
        back_nv = read_exact_backend(self.backend, NVRAM_OFF, NVRAM_SIZE)
        if back_nv != patched_nv:
            raise ProvisionError("RAW_NVRAM", "NVRAM readback mismatch; USRDATA was not touched")
        self.report["raw_nvram"] = {
            "sha256": __import__("hashlib").sha256(patched_nv).hexdigest(),
            "readback": "byte-exact", "diff_bytes_vs_original": 126,
        }
        self.log("工具 A：补丁 LK 仅裸写引导 USRDATA（临时顶出 ADB，不是最终 /data）")
        self.backend.erase("USRDATA")
        self.backend.write(USRDATA_OFF, bootstrap)
        back = read_exact_backend(self.backend, USRDATA_OFF, USRDATA_SIZE)
        if back != bootstrap:
            first = next(i for i, (a, b) in enumerate(zip(bootstrap, back)) if a != b)
            raise ProvisionError("RAW_BOOTSTRAP", f"raw bootstrap readback mismatch at 0x{first:x}; kernel rewrite still required if retry allowed")
        self.report["raw_bootstrap"] = {
            "sha256": __import__("hashlib").sha256(bootstrap).hexdigest(),
            "raw_readback_equal": True,
            "authoritative": False,
            "next_required": "device-kernel UBI rewrite",
        }
        self.checkpoint("RAW_WRITTEN", note="bootstrap only; not delivered")
        self.backend.reboot()

    def _stage_wait_raw_adb(self) -> str:
        self.log("等待新启动的引导环境出 ADB（按本次 run_id 识别，不碰其他在线设备）")
        try:
            return self.adb.wait_marker(f"raw-bootstrap {self.bundle.run_id}", timeout=self.opt.boot_timeout)
        except Exception as e:
            raise ProvisionError("RAW_BOOTSTRAP_NO_ADB", str(e)) from e

    def _stage_kernel_rewash(self, serial: str) -> str:
        self.log("工具 B：ADB 已就绪，强制通过设备内核 UBI 重洗并替换为干净底座")
        try:
            self.rewasher.push_payload(serial, self.bundle.run_id, self.bundle.base_ubifs, self.bundle.base_ubi)
            ev = self.rewasher.run(serial, self.bundle.run_id)
        except Exception as e:
            raise ProvisionError("KERNEL_REWASH_REQUESTED", str(e)) from e
        self.report["kernel_rewash"] = ev
        return ev["rebooted_serial"]
