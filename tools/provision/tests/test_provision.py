from __future__ import annotations

import hashlib
import json
import mmap
import os
import shutil
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[2]
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

from provision.backup import BackupError, blank_active_product_info, blank_nvram_sn, read_nvram, validate_backup
from provision.constants import *
from provision.orchestrator import ImageBundle, Options, Provisioner, ProvisionError
from provision.raw_lk import RawLKError, dump_full, read_exact_backend
from provision.kernel_ubi import KernelRewashError, KernelUbiRewasher, script_a, script_b

BACKUP = Path(os.environ.get("DINGDONG_TEST_BACKUP_004", ""))
HAS_004 = BACKUP.is_file() and BACKUP.stat().st_size == NAND_SIZE
BACKUP_006 = Path(os.environ.get("DINGDONG_TEST_BACKUP_006", ""))
HAS_006 = BACKUP_006.is_file() and BACKUP_006.stat().st_size == NAND_SIZE


class FakeBackend:
    def __init__(self, backup: Path, corrupt_usrdata_readback=False):
        self.f = backup.open("rb")
        self.mm = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        self.over = {}
        self.ops = []
        self.corrupt = corrupt_usrdata_readback
        self.fail_read_at = None
        self.rebooted = False
        self.closed = False

    def read_chunk(self, off, n):
        if self.fail_read_at is not None and off >= self.fail_read_at:
            raise RawLKError("injected transport failure")
        for base, b in self.over.items():
            if base <= off and off + n <= base + len(b):
                x = b[off - base:off - base + n]
                if self.corrupt and base == USRDATA_OFF and off - base >= 0x1000:
                    x = bytes([x[0] ^ 0xff]) + x[1:]
                return x
        return bytes(self.mm[off:off + n])

    def erase(self, part):
        self.ops.append(("erase", part))
        if part == "NVRAM":
            self.over[NVRAM_OFF] = bytearray(b"\xff" * NVRAM_SIZE)
        elif part == "USRDATA":
            self.over[USRDATA_OFF] = bytearray(b"\xff" * USRDATA_SIZE)

    def write(self, off, data, progress=None):
        self.ops.append(("write", off, len(data), hashlib.sha256(data).hexdigest()))
        self.over[off] = bytes(data)
        if progress:
            progress(len(data), len(data))

    def reboot(self):
        self.ops.append(("reboot",))
        self.rebooted = True

    def close(self):
        self.closed = True
        self.mm.close()
        self.f.close()


class FakeAdb:
    def __init__(self, kernel_ok=True):
        self.kernel_ok = kernel_ok
        self.waits = []
        self.reboots = 0

    def wait_marker(self, expected, timeout=180, poll=2.0, forbidden=None):
        self.waits.append(expected)
        if expected.startswith("raw-bootstrap"):
            return "RAWADB"
        if self.kernel_ok and expected.startswith("kernel-base"):
            return "NEWADB"
        raise RuntimeError("marker not found")

    def reboot_and_wait(self, serial, expected, timeout=180):
        self.reboots += 1
        return f"NEWADB{self.reboots}"


class FakeRewasher:
    def __init__(self, fail=False, raw_health=None):
        self.fail, self.calls, self.pushed = fail, [], False
        self.raw_health = raw_health

    def push_payload(self, serial, run_id, base_ubifs, base_ubi):
        self.pushed = True
        return "/tmp/dd-provision"

    def assess_raw(self, serial, run_id):
        return self.raw_health or {"root": True, "adbd_tmpfs": True, "mounted_rw": True, "io_probe_ok": True,
                                   "upd_marker": 0, "classification": "RAW_MOUNTED_APPEARS_USABLE", "authoritative": False}

    def run(self, serial, run_id):
        self.calls.append((serial, run_id))
        if self.fail:
            raise RuntimeError("kernel UBI rewrite failed")
        return {"route": "A", "ok": True, "rebooted_serial": "NEWADB",
                "kernel_health": {"classification": "KERNEL_REWRITTEN_AND_VERIFIED", "authoritative": True}}


class FakeDeployer:
    def __init__(self, fail=False):
        self.fail, self.calls = fail, []

    def deploy(self, **kw):
        self.calls.append(kw["serial"])
        if self.fail:
            raise RuntimeError("app push failed")
        return {"files_verified": 3, "version": "test"}


class FakeValidator:
    def __init__(self):
        self.calls = []

    def verify(self, **kw):
        self.calls.append((kw["serial"], kw["boot_index"]))
        return {"root_adb": True, "core_running": True, "webui_running": True, "ecc_failures": 0}


@unittest.skipUnless(HAS_004, "requires the read-only 004 backup on this host")
class BackupTests(unittest.TestCase):
    def test_004_is_complete_and_matches_signed_baseline(self):
        v = validate_backup(BACKUP)
        self.assertEqual(v["size"], NAND_SIZE)
        self.assertEqual(v["md5"], "2b9007689c5692d3c718125ba602aca8")
        self.assertEqual(v["misc_slot"], 0)
        self.assertEqual(v["wlan_mac"], "3c:42:7e:10:80:b6")
        self.assertEqual(len(v["gpt"]), 11)
        self.assertEqual(v["gpt"][-1], ("USRDATA", USRDATA_OFF, USRDATA_SIZE))

    def test_nvram_patch_changes_exactly_126_bytes(self):
        orig = read_nvram(BACKUP)
        patched, meta = blank_nvram_sn(orig)
        self.assertEqual(meta["changed_bytes"], 126)
        self.assertEqual(meta["change_start"], 0x2026A)
        self.assertEqual(meta["change_end"], 0x202E8)
        self.assertTrue(meta["wlan_mac_preserved"])
        self.assertTrue(meta["bt_addr_preserved"])
        self.assertEqual(sum(1 for a, b in zip(orig, patched) if a != b), 126)
        self.assertEqual(patched[0x2026A:0x202E8], b"\0" * 126)

    def test_bad_nvram_is_rejected_without_modification(self):
        orig = bytearray(read_nvram(BACKUP))
        orig[0x2026A:0x2026C] = b"XX"
        with self.assertRaises(BackupError):
            blank_nvram_sn(bytes(orig))

    def test_active_product_info_only_sn_area_changes(self):
        # Use the offline extraction produced during investigation if present;
        # otherwise synthesize the one structure this pure function consumes.
        sample = bytearray(1026)
        sample[0x68:0x68 + 126] = b"SA" + b"A" * 124
        sample[0x400:0x402] = b"\xaa\xe5"
        out = blank_active_product_info(bytes(sample))
        self.assertEqual(out[0x68:0x68 + 126], b"\0" * 126)
        self.assertEqual(sum(1 for a, b in zip(sample, out) if a != b), 126)
        self.assertEqual(out[0x400:0x402], b"\xaa\xe5")


class FlowTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="dd-prov-test-"))
        self.bundle_dir = self.tmp / "images"
        self.bundle_dir.mkdir()
        self.rid = "a1b2c3d4"
        self.raw = bytes([0x5a]) + b"\xff" * (USRDATA_SIZE - 1)
        (self.bundle_dir / "bootstrap_full.ubi").write_bytes(self.raw)
        (self.bundle_dir / "base.ubifs").write_bytes(b"UBIFS-TEST")
        (self.bundle_dir / "base.ubi").write_bytes(b"UBI#TEST")
        self.bundle = ImageBundle(self.rid, self.bundle_dir / "bootstrap_full.ubi",
                                  self.bundle_dir / "base.ubifs", self.bundle_dir / "base.ubi")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def make(self, backend=None, adb=None, rew=None, dep=None, val=None, mac="3c:42:7e:10:80:b6"):
        self.be = backend or FakeBackend(BACKUP)
        self.adb = adb or FakeAdb()
        self.rew = rew or FakeRewasher()
        self.dep = dep or FakeDeployer()
        self.val = val or FakeValidator()
        self.p = Provisioner(backend=self.be, adb=self.adb, rewasher=self.rew, deployer=self.dep, validator=self.val,
                             out_dir=self.tmp / "run", bundle=self.bundle,
                             options=Options(label="004", expected_wlan_mac=mac, cold_boots=2),
                             log=lambda s: None)
        return self.p

    @unittest.skipUnless(HAS_004, "requires 004 backup")
    def test_happy_path_order_and_two_cold_boots(self):
        r = self.make().provision()
        self.assertEqual(r["state"], "DELIVERED")
        states = [x["state"] for x in r["stages"]]
        for required in ("BACKUP_OK", "RAW_WRITTEN", "ADB_READY", "KERNEL_BASE_BOOTED",
                         "APP_DEPLOYED", "COLD_BOOT_OK", "DELIVERED"):
            self.assertIn(required, states)
        self.assertLess(states.index("KERNEL_BASE_BOOTED"), states.index("APP_DEPLOYED"))
        self.assertEqual(states.count("COLD_BOOT_OK"), 2)
        self.assertEqual(self.rew.calls, [("RAWADB", self.rid)])
        self.assertEqual(self.dep.calls, ["NEWADB"])
        self.assertEqual(self.adb.reboots, 2)
        self.assertEqual([x[0] for x in self.be.ops if x[0] != "write"],
                         ["erase", "erase", "reboot"])
        self.assertTrue(r["raw_bootstrap"]["authoritative"] is False)
        self.assertEqual(r["sn_patch"]["changed_bytes"], 126)

    @unittest.skipUnless(HAS_004, "requires 004 backup")
    def test_wrong_identity_stops_before_any_write(self):
        with self.assertRaises(ProvisionError) as cm:
            self.make(mac="3c:42:7e:00:00:00").provision()
        self.assertIn("identity mismatch", str(cm.exception))
        self.assertFalse(any(op[0] in ("erase", "write", "reboot") for op in self.be.ops))
        self.assertEqual(self.rew.calls, [])

    @unittest.skipUnless(HAS_004, "requires 004 backup")
    def test_raw_readback_mismatch_never_declares_success_or_rewashes(self):
        be = FakeBackend(BACKUP, corrupt_usrdata_readback=True)
        with self.assertRaises(ProvisionError):
            self.make(backend=be).provision()
        self.assertEqual(self.rew.calls, [])
        self.assertEqual(self.dep.calls, [])
        self.assertEqual(self.val.calls, [])
        rep = json.loads((self.tmp / "run" / "provision-report.json").read_text(encoding="utf-8"))
        self.assertNotEqual(rep["state"], "DELIVERED")
        self.assertNotIn("RAW_WRITTEN", [x["state"] for x in rep["stages"]])

    @unittest.skipUnless(HAS_004, "requires 004 backup")
    def test_kernel_failure_blocks_application_deploy(self):
        with self.assertRaises(ProvisionError):
            self.make(rew=FakeRewasher(fail=True)).provision()
        self.assertEqual(self.dep.calls, [])
        self.assertEqual(self.val.calls, [])
        rep = json.loads((self.tmp / "run" / "provision-report.json").read_text(encoding="utf-8"))
        self.assertNotEqual(rep["state"], "DELIVERED")
        self.assertNotIn("KERNEL_BASE_BOOTED", [x["state"] for x in rep["stages"]])

    @unittest.skipUnless(HAS_004, "requires 004 backup")
    def test_app_failure_does_not_trigger_raw_reflash_on_resume(self):
        with self.assertRaises(ProvisionError):
            self.make(dep=FakeDeployer(fail=True)).provision()
        rep = json.loads((self.tmp / "run" / "provision-report.json").read_text(encoding="utf-8"))
        self.assertEqual([x["state"] for x in rep["stages"] if x["state"] == "RAW_WRITTEN"], ["RAW_WRITTEN"])
        self.assertIn("KERNEL_BASE_BOOTED", [x["state"] for x in rep["stages"]])
        self.assertNotEqual(rep["state"], "DELIVERED")

    @unittest.skipUnless(HAS_004, "requires 004 backup")
    def test_old_data_resident_adbd_is_refused_before_kernel_write(self):
        health = {"root": True, "adbd_tmpfs": False, "adbd_exe": "/data/usr/bin/adbd",
                  "mounted_rw": True, "authoritative": False}
        rew = FakeRewasher(raw_health=health)
        with self.assertRaises(ProvisionError) as cm:
            self.make(rew=rew).provision()
        self.assertIn("ADB_READY_UNSAFE", str(cm.exception).replace("ADB_READY_UNSAFE:", "ADB_READY_UNSAFE"))
        self.assertEqual(rew.calls, [])
        self.assertEqual(self.dep.calls, [])

    def test_dump_failure_preserves_previous_good_backup(self):
        final = self.tmp / "backup.bin"
        final.write_bytes(b"GOOD-OLD-BACKUP")
        fake = type("F", (), {"read_chunk": lambda self, o, n: (_ for _ in ()).throw(RawLKError("injected"))})()
        with self.assertRaises(RawLKError):
            dump_full(fake, final)
        self.assertEqual(final.read_bytes(), b"GOOD-OLD-BACKUP")
        self.assertFalse((final.with_suffix(".bin.part")).exists())

    def test_kernel_rewash_scripts_are_ubi_only_and_marked(self):
        a, b = script_a(self.rid), script_b(self.rid)
        self.assertIn("ubiupdatevol /dev/ubi1_0", a)
        self.assertIn("/tmp/adbd", a)
        self.assertIn("DD_REWASH_A_GUARD_FAIL", a)
        self.assertNotIn("systemctl stop android-tools-adbd", a)
        self.assertIn("EXPECT=\"kernel-base " + self.rid + "\"", a)
        self.assertIn("DD_REWASH_A_FAIL", a)
        self.assertIn("ubiformat /dev/mtd10 -y -f", b)
        self.assertIn("/usr/sbin/ubiattach -m 10", b)
        self.assertIn("DD_REWASH_B_FAIL", b)
        for s in (a, b):
            self.assertNotIn("nandwrite", s)
            self.assertNotIn("fastboot", s)
            self.assertIn("reboot", s)
            self.assertNotIn("android-tools-adbd.service", s)
            self.assertIn("cd /", s)
            self.assertIn("/bin/umount /data", s)
            self.assertNotIn("umount -l", s)
            self.assertIn("read comm", s)

    def test_health_parser_accepts_tmpfs_or_rootfs_adbd_but_not_data_adbd(self):
        from provision.kernel_ubi import _parse_health
        good = ("UIDLINE=Uid:\t0\t0\t0\t0\nSTAGE=kernel-base x\nMOUNT=ubi1_0 /data ubifs rw,relatime 0 0\n"
                "UPD=0\nBAD=0\nCORR=0\nRESERVED=20\nECC=0\nADBD_EXE=/tmp/adbd\nPROBE=OK\n")
        h = _parse_health(good)
        self.assertTrue(h["root"] and h["mounted_rw"] and h["io_probe_ok"] and h["adbd_tmpfs"] and h["adbd_safe"])
        self.assertEqual((h["upd_marker"], h["ecc_failures"], h["corrupted_peb_count"]), (0, 0, 0))
        rootfs = _parse_health(good.replace("ADBD_EXE=/tmp/adbd", "ADBD_EXE=/usr/bin/adbd"))
        self.assertTrue(rootfs["root"] and rootfs["adbd_safe"])
        self.assertFalse(rootfs["adbd_tmpfs"])
        bad = good.replace("ADBD_EXE=/tmp/adbd", "ADBD_EXE=/data/usr/bin/adbd").replace("MOUNT=ubi1_0 /data ubifs rw,relatime 0 0", "MOUNT=")
        h2 = _parse_health(bad)
        self.assertFalse(h2["adbd_tmpfs"])
        self.assertFalse(h2["adbd_safe"])
        self.assertFalse(h2["mounted_rw"])


class KernelRewasherRunRaceTests(unittest.TestCase):
    class Adb:
        def __init__(self, log_result):
            self.log_result = log_result
            self.calls = 0
        def shell(self, serial, cmd, timeout=600, check=True):
            self.calls += 1
            return self.log_result if self.calls == 2 else (0, "")
        def wait_marker(self, marker, timeout=240):
            self.marker = marker
            return "NEW"

    def _run(self, log_result):
        rw = object.__new__(KernelUbiRewasher)
        rw.adb = self.Adb(log_result)
        rw.choose_route = lambda serial: "A"
        rw.verify_kernel_base = lambda serial, rid: {"classification": "KERNEL_REWRITTEN_AND_VERIFIED"}
        return rw.run("OLD", "abc123"), rw.adb

    def test_reboot_disconnect_while_reading_log_is_not_a_failure(self):
        result, adb = self._run((1, "adb.exe: device 'OLD' not found\n"))
        self.assertTrue(result["ok"])
        self.assertTrue(result["adb_lost_during_rewash"])
        self.assertEqual(adb.marker, "kernel-base abc123")

    def test_explicit_device_fail_marker_still_raises(self):
        with self.assertRaises(KernelRewashError) as cm:
            self._run((0, "DD_REWASH_A_START\nDD_REWASH_A_FAIL\n"))
        self.assertIn("DD_REWASH_A_FAIL", str(cm.exception))


class ImageTreeContractTests(unittest.TestCase):
    def test_bootstrap_tree_has_tmpfs_adbd_wrapper_no_wifi_and_inert_factory(self):
        from provision.image_builder import _make_tree, _tar_dir
        with tempfile.TemporaryDirectory(prefix="dd-tree-test-") as d:
            root = Path(d)
            orig = root / "orig"
            (orig / "nvram" / "APCFG" / "APRDEB").mkdir(parents=True)
            wi = bytearray(514)
            wi[4:10] = bytes.fromhex("3c427e1080b6")
            (orig / "nvram" / "APCFG" / "APRDEB" / "WIFI").write_bytes(wi)
            pi = bytearray(1026)
            pi[0x68:0x68 + 126] = b"SA" + b"Z" * 124
            pi[0x400:0x402] = b"\xaa\x97"
            (orig / "nvram" / "APCFG" / "APRDEB" / "PRODUCT_INFO").write_bytes(pi)
            (orig / "misc").mkdir()
            (orig / "misc" / "bt_property").write_bytes(b"bt")
            (orig / "BT_Addr").write_bytes(b"btaddr")
            (orig / "usr" / "bin").mkdir(parents=True)
            (orig / "usr" / "bin" / "adbd").write_bytes(b"\x7fELF-STOCK-ADBD")
            (orig / "usr" / "bin" / "android-gadget-setup").write_bytes(b"#!/bin/sh\n")
            staging = root / "stage"
            _make_tree(orig, staging, role="raw-bootstrap", run_id="abc123", label="004",
                       wlan_mac="3c:42:7e:10:80:b6", repo_root=TOOLS.parent)
            wrapper = (staging / "usr" / "bin" / "adbd").read_bytes()
            self.assertIn(b"cp /data/usr/bin/adbd.real /tmp/adbd.new", wrapper)
            self.assertIn(b"exec /tmp/adbd", wrapper)
            self.assertEqual((staging / "usr" / "bin" / "adbd.real").read_bytes(), b"\x7fELF-STOCK-ADBD")
            self.assertEqual((staging / "etc" / "dd-provision-stage").read_bytes(), b"raw-bootstrap abc123\n")
            self.assertFalse((staging / "etc" / "wpa_supplicant.conf").exists())
            self.assertEqual((staging / "nvram" / "APCFG" / "APRDEB" / "PRODUCT_INFO").read_bytes()[0x68:0x68 + 126], b"\0" * 126)
            stub = (staging / "dingdong" / "factory" / "test_factory_dingdong.bin").read_bytes()
            self.assertFalse(stub.startswith(b"\x7fELF"))
            tp = root / "tree.tar"
            with tarfile.open(tp, "w", format=tarfile.PAX_FORMAT) as t:
                _tar_dir(t, staging)
            with tarfile.open(tp) as t:
                for n in ("usr/bin/adbd", "usr/bin/adbd.real", "usr/bin/android-gadget-setup"):
                    self.assertEqual(t.getmember(n).mode & 0o111, 0o111)
                self.assertEqual(t.getmember("dingdong/factory/uart").mode, 0o777)
                self.assertNotIn("etc/wpa_supplicant.conf", t.getnames())


class PayloadTests(unittest.TestCase):
    def test_release_payload_is_complete_and_has_no_device_state(self):
        from provision.payload import build_payload
        repo = TOOLS.parent
        with tempfile.TemporaryDirectory(prefix="dd-payload-test-") as d:
            out = Path(d) / "app.tar.gz"
            m = build_payload(repo, out)
            paths = {f["path"] for f in m["files"]}
            for p in ("data/xiaozhi/xiaozhi_aarch64", "data/xiaozhi/webui/dingdong_webui",
                      "data/xiaozhi/airplay/airplay-bundle.tar.gz", "data/xiaozhi/voiceprint/ubm.bin",
                      "data/xiaozhi/boot_init.sh", "data/xiaozhi/aux_auto.sh",
                      "data/xiaozhi/vendor/libvad_api.so", "data/xiaozhi/vendor/vad_lstm_2020_0110.bin"):
                self.assertIn(p, paths)
            self.assertNotIn("data/dingdong/factory/uart", paths)
            self.assertEqual(len(m["files"]), 40)
            by_path = {f["path"]: f for f in m["files"]}
            self.assertEqual(by_path["data/xiaozhi/vendor/libvad_api.so"]["sha256"],
                             "fe91bce6f2ac335fc83c60eb51345a794f3affb42c0b915c2efea69b7ccb88ae")
            self.assertEqual(by_path["data/xiaozhi/vendor/vad_lstm_2020_0110.bin"]["sha256"],
                             "a86b4703addaf6b375dd7a120a8b58a584c168ea7e0211b587fc5894e9eeab27")
            forbidden = ("state.json", "voiceprints.dat", "sendspin_identity.bin", "sendspin_pairing_psk.bin", "alarms.conf")
            self.assertFalse(any(Path(p).name in forbidden for p in paths))
            self.assertEqual(hashlib.sha256(out.read_bytes()).hexdigest(), m["sha256"])
            import tarfile
            with tarfile.open(out, "r:gz") as t:
                self.assertTrue(all(not n.startswith("/") and ".." not in Path(n).parts for n in t.getnames()))
                cfg = t.extractfile("data/xiaozhi/xiaozhi.conf").read().decode("utf-8")
                self.assertIn("vad_vendor=1", cfg)

    def test_factory_images_have_no_wifi_credential_inputs(self):
        import inspect
        from provision.image_builder import build_device_images, _make_tree
        self.assertNotIn("wifi", inspect.signature(build_device_images).parameters)
        self.assertNotIn("wifi", inspect.signature(_make_tree).parameters)
        uart = (TOOLS.parent / "deploy" / "boot" / "uart").read_text(encoding="utf-8")
        self.assertIn("wifi_configured", uart)
        self.assertIn("未配置 WiFi，跳过连接", uart)


@unittest.skipUnless(HAS_006, "requires the captured 006 original backup")
class AlternateSignedBaselineTests(unittest.TestCase):
    def test_006_auto_selects_its_own_slot_b_baseline(self):
        v = validate_backup(BACKUP_006)
        self.assertEqual(v["profile"], "dinotop2-2018-006-slotB")
        self.assertEqual(v["misc_slot"], 1)
        self.assertEqual(v["wlan_mac"], "3c:42:7e:10:80:56")
        self.assertEqual(set(v["signed_parts"]), {"TEE2", "BOOTIMG2", "ROOTFS2"})
        self.assertNotEqual(v["signed_parts"]["TEE2"]["sha256"], PROFILE_004["TEE1"][0])

    def test_006_is_not_accepted_as_004_profile(self):
        with self.assertRaises(BackupError):
            validate_backup(BACKUP_006, expected_profile="dinotop2-2018-004")


if __name__ == "__main__":
    unittest.main(verbosity=2)
