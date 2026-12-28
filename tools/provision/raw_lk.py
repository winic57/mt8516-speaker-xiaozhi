"""Thin, fail-closed adapter around the locally proven patched-LK v6 tools.

Only two raw writes are permitted by the provisioner:
  * NVRAM (identity defaults, not a UBI volume);
  * the temporary raw bootstrap in USRDATA.
The orchestrator never treats a successful raw USRDATA write as final data.
"""
from __future__ import annotations

import hashlib
import importlib.util
import os
import subprocess
import sys
import time
from pathlib import Path
from typing import Callable, Protocol

from .constants import NAND_SIZE, NVRAM_OFF, NVRAM_SIZE, PART_BY_NAME, RUNTIME_PARTS, USRDATA_OFF, USRDATA_SIZE


class RawLKError(RuntimeError):
    pass


class RawBackend(Protocol):
    def erase(self, part: str) -> None: ...
    def read_chunk(self, off: int, n: int) -> bytes: ...
    def write(self, off: int, data: bytes, progress: Callable[[int, int], None] | None = None) -> None: ...
    def reboot(self) -> None: ...
    def close(self) -> None: ...


class HardwareRawBackend:
    """Uses the existing fbtool/nand_dump/write_test low-level implementation."""

    def __init__(self, tool_dir: str, log_path: str | Path, boot_timeout: int = 300, fastboot_timeout: int = 120,
                 attach_existing: bool = False, full_restore_mode: bool = False):
        self.tool_dir = Path(tool_dir)
        self.log_path = Path(log_path)
        self.log_path.parent.mkdir(parents=True, exist_ok=True)
        self.dev = None
        # Off by default: provisioning may only raw-write NVRAM/bootstrap.
        # Explicit whole-backup recovery opts in and may erase/write every
        # GPT runtime partition from the operator's verified backup.
        self.full_restore_mode = full_restore_mode
        self._enter(boot_timeout, fastboot_timeout, attach_existing)

    def _enter(self, boot_timeout: int, fastboot_timeout: int, attach_existing: bool) -> None:
        # Fail fast before touching BROM when launched with an interpreter
        # that lacks the bundled libusb backend (e.g. plain system Python313).
        # Otherwise the legacy FastbootDev retry loop hides the real cause for
        # its whole timeout and merely looks "stuck with no output".
        if importlib.util.find_spec("libusb") is None:
            raise RawLKError(
                "this Python has no libusb backend; run with the documented venv Python: "
                r"$DINGDONG_PROVISION_PYTHON (or another Python with USB backend)"
            )
        fbtool = self.tool_dir / "fbtool.py"
        ini = self.tool_dir / "dl_addr_test.ini"
        if not fbtool.is_file() or not ini.is_file():
            raise RawLKError(f"patched-LK host tools missing under {self.tool_dir}")
        cmd = [sys.executable, str(fbtool), "-f", ini.name]
        env = dict(os.environ, PYTHONIOENCODING="utf-8", PYTHONUNBUFFERED="1")
        if attach_existing:
            self.log_path.write_text("attach_existing=True: patched LK already resident; skip fbtool/BROM\n", encoding="ascii")
        else:
            try:
                cp = subprocess.run(cmd, cwd=str(self.tool_dir), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    timeout=boot_timeout, env=env)
            except subprocess.TimeoutExpired as e:
                out = (e.stdout or b"") if isinstance(e.stdout, bytes) else (e.stdout or "").encode()
                self.log_path.write_bytes(out)
                raise RawLKError(f"fbtool did not reach Jump da within {boot_timeout}s") from e
            self.log_path.write_bytes(cp.stdout)
            text = cp.stdout.decode("utf-8", "replace")
            if cp.returncode != 0 or "Jump da" not in text:
                raise RawLKError(f"fbtool failed rc={cp.returncode}; see {self.log_path}")
        # The 004 incident: Jump da was logged, but fastboot had not finished
        # re-enumerating when nand_dump was launched. Wait here, do not abort
        # on the first miss.
        sys.path.insert(0, str(self.tool_dir))
        try:
            from write_test import Dev  # type: ignore
        except Exception as e:
            raise RawLKError(f"cannot import legacy pyusb client: {e}") from e
        deadline = time.monotonic() + fastboot_timeout
        last = ""
        while time.monotonic() < deadline:
            try:
                d = Dev()
                d.drain(100)
                self.dev = d
                return
            except BaseException as e:
                last = f"{type(e).__name__}: {e}"
                time.sleep(1.0)
        raise RawLKError(f"patched LK loaded but fastboot 0e8d:201c did not become usable in {fastboot_timeout}s ({last})")

    def close(self) -> None:
        self.dev = None

    def reboot(self) -> None:
        assert self.dev is not None
        try:
            self.dev.ep_out.write(b"reboot", 5000)
        except BaseException:
            # A reboot may reset the USB endpoint before another read completes.
            return

    def erase(self, part: str) -> None:
        allowed = PART_BY_NAME if self.full_restore_mode else {"NVRAM": None, "USRDATA": None}
        if part not in allowed:
            raise RawLKError(f"raw erase forbidden for {part}")
        assert self.dev is not None
        self.dev.drain(200)
        self.dev.ep_out.write(("erase:%s" % part).encode(), 10000)
        r = self.dev._read_exact(128, 600000)
        if b"OKAY" not in r:
            raise RawLKError(f"erase:{part} failed: {r[:48]!r}")

    def read_chunk(self, off: int, n: int) -> bytes:
        assert self.dev is not None
        if off < 0 or n <= 0 or off + n > NAND_SIZE:
            raise RawLKError("raw read outside NAND")
        last = None
        for attempt in range(4):
            try:
                d = self.dev.cmd("oem nandump %d %d" % (off, n), expect=n, retries=0)
                if d is not None and len(d) == n:
                    return bytes(d)
                last = f"short={None if d is None else len(d)}"
            except BaseException as e:
                last = f"{type(e).__name__}: {e}"
            try:
                self.dev.drain(300)
            except Exception:
                pass
            time.sleep(0.25 * (attempt + 1))
        raise RawLKError(f"nandump failed at 0x{off:x}+0x{n:x}: {last}")

    def write(self, off: int, data: bytes, progress: Callable[[int, int], None] | None = None) -> None:
        assert self.dev is not None
        allowed = [(NVRAM_OFF, NVRAM_SIZE), (USRDATA_OFF, USRDATA_SIZE)]
        if self.full_restore_mode:
            allowed += [(p.offset, p.size) for p in RUNTIME_PARTS]
        if not any(off == a and len(data) == b for a, b in allowed):
            raise RawLKError("raw write target/length outside the two permitted regions")
        done = 0
        while done < len(data):
            chunk = data[done:done + 0x100000]
            ok, msg = self.dev.download(chunk)
            if not ok:
                raise RawLKError(f"download failed at 0x{off + done:x}: {msg}")
            cur = off + done
            self.dev.ep_out.write(("oem nandwrite %d %d" % (cur, len(chunk))).encode(), 10000)
            resp = self.dev._read_exact(32, 180000)
            if not resp.startswith(b"OKAY"):
                raise RawLKError(f"nandwrite no OKAY at 0x{cur:x}: {resp[:16]!r}")
            ret = int.from_bytes(resp[4:8], "little", signed=True)
            if ret != len(chunk):
                raise RawLKError(f"short raw write at 0x{cur:x}: {ret} != {len(chunk)}")
            done += len(chunk)
            if progress:
                progress(done, len(data))


def read_exact_backend(be: RawBackend, off: int, size: int, chunk: int = 0x8000) -> bytes:
    out = bytearray()
    while len(out) < size:
        n = min(chunk, size - len(out))
        b = be.read_chunk(off + len(out), n)
        if len(b) != n:
            raise RawLKError("short read")
        out += b
    return bytes(out)


def dump_full(be: RawBackend, final_path: str | Path, progress: Callable[[int, int], None] | None = None) -> dict:
    """Atomic full dump: a failed run never replaces a previous good backup."""
    final = Path(final_path)
    final.parent.mkdir(parents=True, exist_ok=True)
    tmp = final.with_suffix(final.suffix + ".part")
    h_md5, h_sha = hashlib.md5(), hashlib.sha256()
    done = 0
    try:
        with tmp.open("wb") as f:
            while done < NAND_SIZE:
                n = min(0x8000, NAND_SIZE - done)
                b = be.read_chunk(done, n)
                if len(b) != n:
                    raise RawLKError(f"short backup chunk at 0x{done:x}")
                f.write(b)
                h_md5.update(b)
                h_sha.update(b)
                done += n
                if progress:
                    progress(done, NAND_SIZE)
            f.flush()
            os.fsync(f.fileno())
        if tmp.stat().st_size != NAND_SIZE:
            raise RawLKError("backup size mismatch before commit")
        os.replace(tmp, final)
        return {"size": NAND_SIZE, "md5": h_md5.hexdigest(), "sha256": h_sha.hexdigest()}
    except BaseException:
        # Preserve a failed partial as diagnostic evidence, never under final name.
        if tmp.exists():
            failed = final.with_suffix(final.suffix + f".failed-{int(time.time())}.part")
            try:
                os.replace(tmp, failed)
            except OSError:
                pass
        raise


def write_verified(be: RawBackend, off: int, size: int, data: bytes,
                   progress: Callable[[int, int], None] | None = None) -> dict:
    """Write one allowed raw region and compare every byte on readback.

    Return value is evidence only. For USRDATA this is still bootstrap-only.
    """
    if len(data) != size:
        raise RawLKError("raw payload length mismatch")
    be.write(off, data, progress)
    back = read_exact_backend(be, off, size)
    if back != data:
        first = next(i for i, (a, b) in enumerate(zip(data, back)) if a != b)
        raise RawLKError(f"raw readback mismatch at region+0x{first:x}")
    return {"offset": off, "size": size, "sha256": hashlib.sha256(data).hexdigest(), "readback": "byte-exact"}
