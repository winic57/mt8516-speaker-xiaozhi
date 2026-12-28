"""Mandatory device-kernel UBI rewrite after the raw bootstrap.

The raw bootstrap runs the stock adbd bytes from /tmp/adbd via a tiny
/data/usr/bin/adbd wrapper. Consequently ADB and this helper do not hold an
executable mapping on /data while ubiupdatevol overwrites its UBI volume.

Raw-bootstrap health is only a reachability check. Even a mounted, writable
raw image is never accepted as delivered: the kernel must rewrite it once,
reboot into the kernel-base marker, and pass post-rewrite health + I/O tests.
"""
from __future__ import annotations

import hashlib
import re
import time
from pathlib import Path

from .adb_host import HostAdb, AdbError
from .constants import UBI_TOOL_MD5

REMOTE_DIR = "/tmp/dd-provision"
MAX_EXPECTED_BAD_PEBS = 8


class KernelRewashError(RuntimeError):
    pass


def script_a(run_id: str, attempts: int = 3) -> str:
    if not run_id.isalnum():
        raise ValueError("unsafe run id")
    return f"""#!/bin/sh
P={REMOTE_DIR}
EXPECT="kernel-base {run_id}"
LOG=/tmp/dd-rewash.log
RESULT=/tmp/dd-rewash-result
exec >"$LOG" 2>&1
echo "DD_REWASH_A_START"
cd / || exit 2
# ADB MUST survive the update. The bootstrap wrapper exec'd /tmp/adbd, so
# no running executable pins the UBIFS volume. Refuse rather than stopping
# ADB if an old image is still executing adbd from /data.
APID=$(pidof adbd)
EXE=$(readlink /proc/$APID/exe 2>/dev/null)
echo "adbd_pid=$APID adbd_exe=$EXE"
case "$EXE" in
  /data/*|"") echo "DD_REWASH_A_GUARD_FAIL"; echo "DD_REWASH_A_GUARD_FAIL" > "$RESULT"; exit 2 ;;
  *) echo "ADBD_OUTSIDE_DATA_OK exe=$EXE" ;;
esac
# Stop users and the systemd mount units. The old 2026-09-15 successful
# route stopped these units in this child-to-parent order. Lazy unmount
# alone leaves a zombie UBIFS instance and UBI_IOCVOLUP gets EBUSY.
systemctl stop production_test.service >/dev/null 2>&1
killall -9 uart wpa_supplicant udhcpc 2>/dev/null
# syslogd holds /var/log/messages; its socket respawns it after a plain
# killall. Stop the socket and both logging units before any unmount.
systemctl stop syslog.socket busybox-syslog.service busybox-klogd.service >/dev/null 2>&1
systemctl stop systemd-journald.service systemd-journald.socket systemd-journald-dev-log.socket systemd-journald-audit.socket >/dev/null 2>&1
sleep 2
for u in data-var-volatile.mount var-volatile.mount var.mount data.mount; do
  systemctl stop "$u" >/dev/null 2>&1
  echo "stop_unit=$u rc=$?"
done
sleep 1
# The factory userland has services outside the logging stack (udev/logind,
# connectivity daemons, appmainprog/wpa respawns) which retain kernel-side
# references even when no /proc/<pid>/fd or cwd points under /data. In this
# temporary raw-bootstrap only PID1, the tmpfs adbd and this helper need to
# live. Repeatedly kill every other userland process until the normal
# unmount succeeds; never fall back to lazy unmount (it leaves a zombie UBIFS
# volume and UBI_IOCVOLUP keeps failing with EBUSY).
round=0
while [ $round -lt 8 ]; do
  round=$((round+1))
  for p in /proc/[0-9]*; do
    pid=${{p#/proc/}}
    [ "$pid" = "1" ] && continue
    [ "$pid" = "$$" ] && continue
    [ "$pid" = "$APID" ] && continue
    read comm < "$p/comm" 2>/dev/null || continue
    [ "$comm" = "adbd" ] && continue
    kill -9 "$pid" >/dev/null 2>&1
  done
  sleep 0.2
done
sleep 1
/bin/umount /data >/dev/null 2>&1
sleep 1
if grep -q 'ubi1_0 /data ' /proc/mounts 2>/dev/null; then
  echo "DD_REWASH_A_MOUNT_STILL_ACTIVE"; echo "DD_REWASH_A_FAIL" > "$RESULT"; exit 3
fi
sync
i=1
while [ $i -le {attempts} ]; do
  echo "===== DD_REWASH_A attempt $i ====="
  echo "before bad_peb=$(cat /sys/class/ubi/ubi1/bad_peb_count 2>/dev/null) ecc=$(cat /sys/class/mtd/mtd10/ecc_failures 2>/dev/null)"
  # Standard mtd-utils ioctl path. Do not use the old crashing ubiupd binary.
  $P/ubiupdatevol /dev/ubi1_0 $P/base.ubifs
  echo "ubiupdatevol_rc=$?"
  sync
  mount -t ubifs ubi1_0 /data
  echo "mount_rc=$?"
  if grep -q "ubi1_0 /data " /proc/mounts 2>/dev/null && [ "$(cat /data/etc/dd-provision-stage 2>/dev/null)" = "$EXPECT" ]; then
    echo "DD_REWASH_A_OK attempt=$i"
    echo "DD_REWASH_A_OK attempt=$i" > "$RESULT"
    sync
    sleep 2
    reboot
    exit 0
  fi
  echo "DD_REWASH_A_RETRY after bad_peb=$(cat /sys/class/ubi/ubi1/bad_peb_count 2>/dev/null) ecc=$(cat /sys/class/mtd/mtd10/ecc_failures 2>/dev/null)"
  i=$((i+1))
  sleep 2
done
echo "DD_REWASH_A_FAIL"
echo "DD_REWASH_A_FAIL" > "$RESULT"
exit 1
"""


def script_b(run_id: str) -> str:
    if not run_id.isalnum():
        raise ValueError("unsafe run id")
    return f"""#!/bin/sh
P={REMOTE_DIR}
EXPECT="kernel-base {run_id}"
LOG=/tmp/dd-rewash.log
RESULT=/tmp/dd-rewash-result
exec >"$LOG" 2>&1
echo "DD_REWASH_B_START"
cd / || exit 2
APID=$(pidof adbd)
EXE=$(readlink /proc/$APID/exe 2>/dev/null)
echo "adbd_pid=$APID adbd_exe=$EXE"
case "$EXE" in
  /data/*|"") echo "DD_REWASH_B_GUARD_FAIL"; echo "DD_REWASH_B_GUARD_FAIL" > "$RESULT"; exit 2 ;;
  *) echo "ADBD_OUTSIDE_DATA_OK exe=$EXE" ;;
esac
systemctl stop production_test.service >/dev/null 2>&1
killall -9 uart wpa_supplicant udhcpc 2>/dev/null
systemctl stop syslog.socket busybox-syslog.service busybox-klogd.service >/dev/null 2>&1
systemctl stop systemd-journald.service systemd-journald.socket systemd-journald-dev-log.socket systemd-journald-audit.socket >/dev/null 2>&1
sleep 2
for u in data-var-volatile.mount var-volatile.mount var.mount data.mount; do
  systemctl stop "$u" >/dev/null 2>&1
  echo "stop_unit=$u rc=$?"
done
sleep 1
round=0
while [ $round -lt 8 ]; do
  round=$((round+1))
  for p in /proc/[0-9]*; do
    pid=${{p#/proc/}}
    [ "$pid" = "1" ] && continue
    [ "$pid" = "$$" ] && continue
    [ "$pid" = "$APID" ] && continue
    read comm < "$p/comm" 2>/dev/null || continue
    [ "$comm" = "adbd" ] && continue
    kill -9 "$pid" >/dev/null 2>&1
  done
  sleep 0.2
done
sleep 1
/bin/umount /data >/dev/null 2>&1
sleep 1
if grep -q 'ubi1_0 /data ' /proc/mounts 2>/dev/null; then
  echo "DD_REWASH_B_MOUNT_STILL_ACTIVE"; echo "DD_REWASH_B_FAIL" > "$RESULT"; exit 3
fi
sync
echo "===== DD_REWASH_B ====="
if [ -e /dev/ubi1_0 ]; then
  $P/ubidetach -m 10
  echo "ubidetach_rc=$?"
fi
if [ -e /dev/ubi1_0 ]; then
  echo "DD_REWASH_B_DETACH_BUSY"
  echo "DD_REWASH_B_FAIL" > "$RESULT"
  exit 1
fi
$P/ubiformat /dev/mtd10 -y -f $P/base.ubi
rc=$?
echo "ubiformat_rc=$rc"
if [ $rc -ne 0 ]; then
  echo "DD_REWASH_B_FAIL"
  echo "DD_REWASH_B_FAIL" > "$RESULT"
  exit 1
fi
if ! /usr/sbin/ubiattach -m 10 >/dev/null 2>&1; then
  $P/ubiattach -m 10
  rc=$?
  echo "ubiattach_fallback_rc=$rc"
  if [ $rc -ne 0 ]; then
    echo "DD_REWASH_B_FAIL"
    echo "DD_REWASH_B_FAIL" > "$RESULT"
    exit 1
  fi
fi
sync
mount -t ubifs ubi1_0 /data
rc=$?
echo "mount_rc=$rc"
if [ $rc -eq 0 ] && grep -q "ubi1_0 /data " /proc/mounts 2>/dev/null && [ "$(cat /data/etc/dd-provision-stage 2>/dev/null)" = "$EXPECT" ]; then
  echo "DD_REWASH_B_OK"
  echo "DD_REWASH_B_OK" > "$RESULT"
  sync
  sleep 2
  reboot
  exit 0
fi
echo "DD_REWASH_B_FAIL"
echo "DD_REWASH_B_FAIL" > "$RESULT"
exit 1
"""


def _kv(output: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in output.splitlines():
        if "=" in line and not line.startswith(" "):
            k, v = line.split("=", 1)
            if re.fullmatch(r"[A-Z_]+", k.strip()):
                out[k.strip()] = v.strip()
    return out


def _health_command(marker: str) -> str:
    return (
        "echo UIDLINE=$(grep '^Uid:' /proc/self/status 2>/dev/null); "
        f"echo STAGE=$(cat /data/etc/dd-provision-stage 2>/dev/null); "
        "echo MOUNT=$(grep 'ubi1_0 /data ' /proc/mounts 2>/dev/null); "
        "echo UPD=$(cat /sys/class/ubi/ubi1_0/upd_marker 2>/dev/null || echo NA); "
        "echo BAD=$(cat /sys/class/ubi/ubi1/bad_peb_count 2>/dev/null || echo NA); "
        "echo CORR=$(cat /sys/class/ubi/ubi1_0/corrupted 2>/dev/null || echo NA); "
        "echo RESERVED=$(cat /sys/class/ubi/ubi1/reserved_for_bad 2>/dev/null || echo NA); "
        "echo ECC=$(cat /sys/class/mtd/mtd10/ecc_failures 2>/dev/null || echo NA); "
        "echo ADBD_EXE=$(readlink /proc/$(pidof adbd)/exe 2>/dev/null); "
        "rm -f /data/.dd-probe /tmp/.dd-probe; "
        "if dd if=/dev/urandom of=/data/.dd-probe bs=4096 count=32 2>/dev/null && sync && "
        "cp /data/.dd-probe /tmp/.dd-probe && cmp -s /data/.dd-probe /tmp/.dd-probe; then echo PROBE=OK; else echo PROBE=FAIL; fi; "
        "rm -f /data/.dd-probe /tmp/.dd-probe; sync"
    )


def _parse_health(out: str) -> dict:
    kv = _kv(out)
    def num(k: str):
        try:
            return int(kv.get(k, "NA"))
        except ValueError:
            return None
    mount_fields = (kv.get("MOUNT") or "").split()
    mounted_rw = (len(mount_fields) >= 4 and mount_fields[0].endswith("ubi1_0")
                  and mount_fields[1] == "/data" and mount_fields[2] == "ubifs"
                  and mount_fields[3].split(",")[0] == "rw")
    uid_match = re.match(r"Uid:\s+(\d+)\s+(\d+)", kv.get("UIDLINE", ""))
    exe = kv.get("ADBD_EXE") or ""
    return {
        "root": bool(uid_match and uid_match.group(1) == "0" and uid_match.group(2) == "0"),
        "stage": kv.get("STAGE"), "mount": kv.get("MOUNT"),
        "mounted_rw": mounted_rw,
        "upd_marker": num("UPD"), "bad_peb_count": num("BAD"), "corrupted_peb_count": num("CORR"),
        "reserved_for_bad": num("RESERVED"), "ecc_failures": num("ECC"),
        "adbd_exe": exe, "adbd_tmpfs": exe.startswith("/tmp/adbd"),
        # Safe means the running daemon cannot pin /data: either our legacy
        # firmware wrapper copied it to tmpfs, or a newer rootfs ships its own
        # /usr/bin/adbd. An executable under /data is always unsafe.
        "adbd_safe": bool(exe) and not exe.startswith("/data/"),
        "io_probe_ok": kv.get("PROBE") == "OK",
    }


class KernelUbiRewasher:
    def __init__(self, adb: HostAdb, tools_dir: str | Path, work_dir: str | Path):
        self.adb = adb
        self.tools_dir = Path(tools_dir)
        self.work_dir = Path(work_dir)
        self.work_dir.mkdir(parents=True, exist_ok=True)
        for name, want in UBI_TOOL_MD5.items():
            p = self.tools_dir / name
            if not p.is_file():
                raise KernelRewashError(f"missing device UBI helper: {p}")
            got = hashlib.md5(p.read_bytes()).hexdigest()
            if got != want:
                raise KernelRewashError(f"device UBI helper hash mismatch: {name} {got} != {want}")

    def push_payload(self, serial: str, run_id: str, base_ubifs: str | Path, base_ubi: str | Path) -> str:
        self.adb.shell(serial, f"mkdir -p {REMOTE_DIR} && chmod 755 {REMOTE_DIR}")
        for name in UBI_TOOL_MD5:
            self.adb.push_verified(serial, self.tools_dir / name, f"{REMOTE_DIR}/{name}")
        self.adb.push_verified(serial, base_ubifs, f"{REMOTE_DIR}/base.ubifs", timeout=240)
        self.adb.push_verified(serial, base_ubi, f"{REMOTE_DIR}/base.ubi", timeout=240)
        self.adb.shell(serial, f"chmod 755 {REMOTE_DIR}/*")
        sa = self.work_dir / "rewash_a.sh"
        sb = self.work_dir / "rewash_b.sh"
        sa.write_bytes(script_a(run_id).encode("ascii"))
        sb.write_bytes(script_b(run_id).encode("ascii"))
        self.adb.push_verified(serial, sa, f"{REMOTE_DIR}/rewash_a.sh")
        self.adb.push_verified(serial, sb, f"{REMOTE_DIR}/rewash_b.sh")
        self.adb.shell(serial, f"chmod 755 {REMOTE_DIR}/rewash_*.sh")
        return REMOTE_DIR

    def choose_route(self, serial: str) -> str:
        cmd = (
            "if [ -c /dev/ubi1_0 ]; then echo ROUTE_A; "
            "else /usr/sbin/ubiattach -m 10 >/tmp/dd-attach.log 2>&1 || true; "
            "if [ -c /dev/ubi1_0 ]; then echo ROUTE_A; else echo ROUTE_B; fi; fi"
        )
        _, out = self.adb.shell(serial, cmd, timeout=60)
        if "ROUTE_A" in out:
            return "A"
        if "ROUTE_B" in out:
            return "B"
        raise KernelRewashError(f"cannot classify UBI state: {out!r}")

    def assess_raw(self, serial: str, run_id: str) -> dict:
        """Read-only-ish health probe of the temporary raw bootstrap.

        Its result is recorded for diagnosis but can never authorize delivery.
        """
        _, out = self.adb.shell(serial, _health_command("raw"), timeout=40)
        h = _parse_health(out)
        h["classification"] = "RAW_MOUNTED_APPEARS_USABLE" if (
            h["root"] and h["stage"] == f"raw-bootstrap {run_id}" and h["mounted_rw"]
            and h["io_probe_ok"] and h["upd_marker"] == 0 and h["adbd_safe"]
        ) else "RAW_DEGRADED_OR_UNSAFE"
        h["authoritative"] = False
        return h

    def verify_kernel_base(self, serial: str, run_id: str, timeout: int = 45) -> dict:
        """Post-rewrite proof from the rebooted kernel-written base."""
        deadline = time.monotonic() + timeout
        last = ""
        while time.monotonic() < deadline:
            try:
                _, last = self.adb.shell(serial, _health_command("kernel"), timeout=40)
            except AdbError as e:
                last = str(e)
                time.sleep(2)
                continue
            h = _parse_health(last)
            if h["root"] and h["stage"] == f"kernel-base {run_id}" and h["mounted_rw"]:
                if h["upd_marker"] != 0:
                    raise KernelRewashError(f"kernel-base upd_marker={h['upd_marker']} (update incomplete)")
                if not h["io_probe_ok"]:
                    raise KernelRewashError("kernel-base mount exists but 128KiB sync/readback probe failed")
                if h["ecc_failures"] not in (0,):
                    raise KernelRewashError(f"kernel-base mtd10 ecc_failures={h['ecc_failures']}")
                if h["corrupted_peb_count"] not in (0, None):
                    raise KernelRewashError(f"kernel-base corrupted_peb_count={h['corrupted_peb_count']}")
                if h["bad_peb_count"] is None or h["bad_peb_count"] > MAX_EXPECTED_BAD_PEBS:
                    raise KernelRewashError(f"kernel-base bad_peb_count={h['bad_peb_count']} exceeds normal reserve gate")
                if not h["adbd_safe"]:
                    raise KernelRewashError(f"kernel-base adbd is pinned under /data: {h['adbd_exe']}")
                h["classification"] = "KERNEL_REWRITTEN_AND_VERIFIED"
                h["authoritative"] = True
                return h
            time.sleep(2)
        raise KernelRewashError(f"kernel-base health verification timed out: {last[-1400:]}")

    def run(self, serial: str, run_id: str) -> dict:
        """Force rewrite, then require proof from the rebooted kernel-base."""
        route = self.choose_route(serial)
        script = "rewash_a.sh" if route == "A" else "rewash_b.sh"
        out, adb_lost = "", False
        try:
            # check=False: a remote helper exit(1) is a normal diagnostic result
            # and must not be mistaken for transport loss (nor hide its log).
            rc, out = self.adb.shell(serial, f"sh {REMOTE_DIR}/{script}", timeout=600, check=False)
        except AdbError as e:
            adb_lost = True
            rc = None
            out = str(e)
        ok_marker = "DD_REWASH_A_OK" if route == "A" else "DD_REWASH_B_OK"
        fail_marker = "DD_REWASH_A_FAIL" if route == "A" else "DD_REWASH_B_FAIL"
        guard_marker = "DD_REWASH_A_GUARD_FAIL" if route == "A" else "DD_REWASH_B_GUARD_FAIL"
        # Helper writes its persistent log under /tmp (exec >LOG), leaving adb
        # stdout empty. If ADB is still reachable, read that log. On a
        # successful helper the device reboots while we read it: adb can exit
        # nonzero with "device not found" here even though the update and
        # reboot succeeded. That is transport uncertainty, never a failure;
        # only an explicit FAIL/GUARD marker is terminal. Proof still comes
        # exclusively from the rebooted kernel-base marker + health probe.
        device_log = out
        log_rc = None
        if not adb_lost:
            try:
                log_rc, dl = self.adb.shell(serial, "cat /tmp/dd-rewash.log 2>/dev/null", timeout=15, check=False)
                device_log = out + "\n" + dl
            except AdbError as e:
                adb_lost = True
                device_log = out + "\n" + str(e)
        explicit_fail = (fail_marker in device_log or guard_marker in device_log
                         or "DD_REWASH_B_DETACH_BUSY" in device_log)
        if explicit_fail:
            raise KernelRewashError(f"kernel rewrite route {route} failed; device log:\n{device_log[-3000:]}")
        if ok_marker not in device_log:
            # rc!=0 from either command can be the reboot disconnecting adb;
            # wait_marker below is the authoritative arbiter.
            if (not adb_lost) and rc == 0 and log_rc == 0:
                raise KernelRewashError(f"kernel rewrite route {route} returned without OK/FAIL:\n{device_log[-2000:]}")
            adb_lost = True
        try:
            new_serial = self.adb.wait_marker(f"kernel-base {run_id}", timeout=240)
        except AdbError as e:
            diag = ""
            try:
                _, diag = self.adb.shell(serial, "cat /tmp/dd-rewash.log 2>/dev/null", timeout=15, check=False)
            except Exception:
                pass
            raise KernelRewashError(f"kernel rewrite route {route} not confirmed after reboot: {e}\n{diag[-2500:]}") from e
        health = self.verify_kernel_base(new_serial, run_id)
        return {"route": route, "ok": True, "rebooted_serial": new_serial, "adb_lost_during_rewash": adb_lost,
                "helper_output_tail": device_log[-1200:], "kernel_health": health}
