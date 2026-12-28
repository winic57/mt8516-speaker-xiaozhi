"""Host ADB control and target binding by per-run nonce (never by transient JYZ serial)."""
from __future__ import annotations

import subprocess
import time
from pathlib import Path

from .constants import PART_BY_NAME

MARKER = "/data/etc/dd-provision-stage"
IDENTITY = "/data/etc/dd-provision-identity.json"


class AdbError(RuntimeError):
    pass


class HostAdb:
    def __init__(self, exe: str = r"D:\adb\adb.exe"):
        self.exe = exe
        if not Path(exe).is_file():
            raise AdbError(f"adb not found: {exe}")

    def run(self, args: list[str], serial: str | None = None, timeout: int = 30, check: bool = True,
            input_bytes: bytes | None = None) -> tuple[int, str]:
        cmd = [self.exe] + (["-s", serial] if serial else []) + args
        try:
            cp = subprocess.run(cmd, input=input_bytes, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=timeout)
        except subprocess.TimeoutExpired as e:
            raise AdbError(f"adb timeout {timeout}s: {' '.join(args[:3])}") from e
        out = cp.stdout.decode("utf-8", "replace")
        if check and cp.returncode != 0:
            raise AdbError(f"adb rc={cp.returncode}: {' '.join(args[:3])}\n{out[-1000:]}")
        return cp.returncode, out

    def devices(self) -> dict[str, str]:
        _, out = self.run(["devices"], timeout=15)
        found: dict[str, str] = {}
        for line in out.splitlines()[1:]:
            parts = line.split()
            if len(parts) >= 2:
                found[parts[0]] = parts[1]
        return found

    def shell(self, serial: str, cmd: str, timeout: int = 30, check: bool = True) -> tuple[int, str]:
        return self.run(["shell", cmd], serial=serial, timeout=timeout, check=check)

    def push_verified(self, serial: str, local: str | Path, remote: str, timeout: int = 180) -> None:
        p = Path(local)
        self.run(["push", str(p), remote], serial=serial, timeout=timeout)
        _, size_out = self.shell(serial, f"wc -c < {remote}")
        try:
            got = int(size_out.strip().splitlines()[-1].strip())
        except Exception as e:
            raise AdbError(f"cannot verify pushed size for {remote}: {size_out!r}") from e
        if got != p.stat().st_size:
            raise AdbError(f"push size mismatch {remote}: local={p.stat().st_size} remote={got}")

    def read_marker(self, serial: str) -> str | None:
        rc, out = self.shell(serial, f"cat {MARKER} 2>/dev/null", check=False, timeout=12)
        return out.strip() if rc == 0 and out.strip() else None

    def wait_marker(self, expected: str, timeout: int = 180, poll: float = 2.0,
                    forbidden: set[str] | None = None) -> str:
        """Wait for the newly booted target. Never touches another ADB serial."""
        deadline = time.monotonic() + timeout
        last: list[str] = []
        while time.monotonic() < deadline:
            try:
                devs = self.devices()
            except AdbError:
                time.sleep(poll)
                continue
            last = [f"{s}:{st}" for s, st in devs.items()]
            for serial, state in devs.items():
                if state != "device" or serial in (forbidden or set()):
                    continue
                try:
                    got = self.read_marker(serial)
                except AdbError:
                    continue
                if got == expected:
                    return serial
            time.sleep(poll)
        raise AdbError(f"ADB target marker {expected!r} not found within {timeout}s; visible={last}")

    def reboot_and_wait(self, serial: str, expected_marker: str, timeout: int = 180) -> str:
        old = {serial}
        try:
            self.run(["reboot"], serial=serial, timeout=20, check=False)
        except AdbError:
            pass
        return self.wait_marker(expected_marker, timeout=timeout, forbidden=old)
