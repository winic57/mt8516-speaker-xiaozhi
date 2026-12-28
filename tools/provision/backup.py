"""Offline backup validation and identity-safe NVRAM SN blanking."""
from __future__ import annotations

import hashlib
import mmap
import struct
from dataclasses import dataclass, asdict
from pathlib import Path
from typing import Any

from .constants import (
    NAND_SIZE, GPT_HEADER_OFF, GPT_ENTRY_OFF, MAX_GPT_ENTRIES, ENTRY_SIZE,
    RUNTIME_PARTS, USRDATA_END, NAND_RESERVED_OFF, NAND_RESERVED_END,
    NVRAM_OFF, NVRAM_SIZE, NVRAM_SN_OFF, NVRAM_SN_LEN, NVRAM_WLAN_MAC_OFF,
    NVRAM_BT_ADDR_OFF, SUPPORTED_PROFILES, DATA_PRODUCT_INFO_OFF, NAND_PEB,
)


class BackupError(RuntimeError):
    pass


def _sha256_range(mm: mmap.mmap, off: int, length: int) -> str:
    h = hashlib.sha256()
    pos = off
    end = off + length
    while pos < end:
        chunk = mm[pos:min(pos + 1 << 20, end)]
        h.update(chunk)
        pos += len(chunk)
    return h.hexdigest()


def _hash_file(path: Path, algo: str) -> str:
    h = hashlib.new(algo)
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


@dataclass
class GptEntry:
    name: str
    offset: int
    size: int


def parse_runtime_gpt(blob: bytes) -> list[GptEntry]:
    """Strictly parse the single runtime GPT. Reject ambiguity, never guess."""
    offs = []
    pos = 0
    while True:
        i = blob.find(b"EFI PART", pos)
        if i < 0:
            break
        offs.append(i)
        pos = i + 1
    if offs != [GPT_HEADER_OFF]:
        raise BackupError(f"expected exactly one GPT header at 0x{GPT_HEADER_OFF:x}, got {[hex(x) for x in offs]}")
    out = []
    for i in range(MAX_GPT_ENTRIES):
        o = GPT_ENTRY_OFF + i * ENTRY_SIZE
        if blob[o:o + 16] == b"\0" * 16:
            break
        first, last = struct.unpack_from("<QQ", blob, o + 0x20)
        if last < first or last * 2048 + 2048 > NAND_SIZE:
            raise BackupError(f"invalid GPT extent at entry {i}")
        raw = blob[o + 0x38:o + 0x38 + 72]
        name = raw.decode("utf-16-le", "replace").split("\0", 1)[0]
        if not name:
            raise BackupError(f"empty GPT name at entry {i}")
        out.append(GptEntry(name, first * 2048, (last - first + 1) * 2048))
    return out


def validate_backup(path: str | Path, expected_profile: str = "auto") -> dict[str, Any]:
    """Validate a completed raw backup without modifying it.

    Reads via mmap to avoid another 127 MiB allocation. Does not trust file
    names or a stale aggregate report: only bytes from this file.
    """
    p = Path(path)
    if not p.is_file():
        raise BackupError(f"backup missing: {p}")
    size = p.stat().st_size
    if size != NAND_SIZE:
        raise BackupError(f"backup size 0x{size:x} != expected 0x{NAND_SIZE:x}")
    md5 = _hash_file(p, "md5")
    sha256 = _hash_file(p, "sha256")
    with p.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as mm:
        parsed = parse_runtime_gpt(bytes(mm[0:GPT_ENTRY_OFF + MAX_GPT_ENTRIES * ENTRY_SIZE]))
        expected = [(x.name, x.offset, x.size) for x in RUNTIME_PARTS]
        got = [(x.name, x.offset, x.size) for x in parsed]
        if got != expected:
            raise BackupError(f"runtime GPT mismatch:\n got={got}\n expected={expected}")
        if mm[NAND_RESERVED_OFF:NAND_RESERVED_END] == b"\xff" * (NAND_RESERVED_END - NAND_RESERVED_OFF):
            raise BackupError("reserved NAND metadata PEB is erased; refusing profile")
        if b"BOOTLOADER!" not in mm[NAND_RESERVED_OFF:NAND_RESERVED_OFF + NAND_PEB]:
            raise BackupError("reserved NAND metadata signature missing")
        uboot = mm[0x000C0000:0x000C0000 + 188924]
        uboot_sha = hashlib.sha256(uboot).hexdigest()
        if uboot_sha != SUPPORTED_PROFILES[0]["uboot_prefix_sha256"]:
            raise BackupError("UBOOT hardware/RSA prefix gate mismatch")
        misc_slot = struct.unpack_from("<I", mm, 0x00E40000)[0]
        if misc_slot not in (0, 1):
            raise BackupError(f"MISC active slot is {misc_slot}, expected 0 or 1")
        # Fingerprint the active slot only. 004 normally boots slot A; 006
        # shipped from the factory with a newer signed build in slot B.
        offs = {0: {"TEE": 0x00EC0000, "BOOTIMG": 0x00240000, "ROOTFS": 0x011C0000},
                1: {"TEE": 0x01040000, "BOOTIMG": 0x00800000, "ROOTFS": 0x03EC0000}}
        if expected_profile in ("auto", None):
            candidates = [p for p in SUPPORTED_PROFILES if p["slot"] == misc_slot]
        else:
            candidates = [p for p in SUPPORTED_PROFILES if p["name"] == expected_profile]
            if not candidates:
                raise BackupError(f"unsupported expected profile: {expected_profile}")
        actual = {}
        for role, off in offs[misc_slot].items():
            n = {"TEE": 1310720, "BOOTIMG": 4849664, "ROOTFS": 38273024}[role]
            actual[role] = {"sha256": _sha256_range(mm, off, n), "bytes": n}
        profile = None
        checks = {}
        for candidate in candidates:
            if candidate["slot"] != misc_slot:
                continue
            checks = {}
            for role in ("TEE", "BOOTIMG", "ROOTFS"):
                suffix = str(misc_slot + 1)
                want = candidate[role + suffix][0]
                if actual[role]["sha256"] != want:
                    break
                checks[role + suffix] = actual[role]
            else:
                profile = candidate
                break
        if profile is None:
            raise BackupError(
                f"active slot {misc_slot} signed-baseline fingerprint mismatch; "
                f"actual={ {k: v['sha256'] for k, v in actual.items()} }; "
                f"supported={[p['name'] for p in candidates]}"
            )
        # Slot B is deliberately NOT inspected for "all FF" and is never
        # reclaimed or written by this provisioner. Its first bytes can look
        # erased while later PEBs contain factory reserve data.
        nv = bytes(mm[NVRAM_OFF:NVRAM_OFF + NVRAM_SIZE])
        sn = nv[NVRAM_SN_OFF:NVRAM_SN_OFF + NVRAM_SN_LEN]
        if not sn.startswith(b"SA") or not all(sn):
            raise BackupError("NVRAM SN region has unexpected format; refuse blind SN edit")
        mac = nv[NVRAM_WLAN_MAC_OFF:NVRAM_WLAN_MAC_OFF + 6]
        bt = nv[NVRAM_BT_ADDR_OFF:NVRAM_BT_ADDR_OFF + 6]
        if mac[0] & 1 or mac[:3] != b"\x3c\x42\x7e" or mac == b"\0" * 6:
            raise BackupError("NVRAM WLAN MAC is not a plausible fleet unicast address")
        if bt not in (mac[:-1] + bytes([(mac[-1] - 1) & 0xff]),):
            raise BackupError("NVRAM BT/WLAN address relation is not the expected one")
        reserved = bytes(mm[NAND_RESERVED_OFF:NAND_RESERVED_END])
    return {
        "path": str(p), "size": size, "md5": md5, "sha256": sha256,
        "profile": profile["name"], "gpt": got, "signed_parts": checks,
        "misc_slot": misc_slot, "wlan_mac": mac.hex(":"), "bt_addr": bt.hex(":"),
        "nvram_sha256": hashlib.sha256(nv).hexdigest(),
        "reserved_peb_sha256": hashlib.sha256(reserved).hexdigest(),
        "sn_format": "SA* / 126 non-zero bytes",
    }


def read_nvram(path: str | Path) -> bytes:
    with Path(path).open("rb") as f:
        f.seek(NVRAM_OFF)
        b = f.read(NVRAM_SIZE)
    if len(b) != NVRAM_SIZE:
        raise BackupError("short NVRAM read")
    return b


def blank_nvram_sn(original: bytes) -> tuple[bytes, dict[str, Any]]:
    """Return a new NVRAM partition image with only the 126-byte SN/UUID data cleared.

    Raw NVRAM is not a UBI volume. This routine is deliberately offline and
    asserts every unchanged byte, preventing identity/calibration corruption.
    """
    if len(original) != NVRAM_SIZE:
        raise BackupError("NVRAM image is not 1 MiB")
    region = original[NVRAM_SN_OFF:NVRAM_SN_OFF + NVRAM_SN_LEN]
    if len(region) != NVRAM_SN_LEN or not region.startswith(b"SA") or not all(region):
        raise BackupError("unexpected SN region; refusing to modify")
    out = bytearray(original)
    out[NVRAM_SN_OFF:NVRAM_SN_OFF + NVRAM_SN_LEN] = b"\0" * NVRAM_SN_LEN
    changed = [i for i, (a, b) in enumerate(zip(original, out)) if a != b]
    expected = list(range(NVRAM_SN_OFF, NVRAM_SN_OFF + NVRAM_SN_LEN))
    if changed != expected:
        raise AssertionError("internal error: NVRAM diff is not exactly the SN region")
    result = bytes(out)
    meta = {
        "changed_bytes": len(changed), "change_start": NVRAM_SN_OFF,
        "change_end": NVRAM_SN_OFF + NVRAM_SN_LEN,
        "original_md5": hashlib.md5(original).hexdigest(),
        "patched_md5": hashlib.md5(result).hexdigest(),
        "wlan_mac_preserved": original[NVRAM_WLAN_MAC_OFF:NVRAM_WLAN_MAC_OFF + 6]
                              == result[NVRAM_WLAN_MAC_OFF:NVRAM_WLAN_MAC_OFF + 6],
        "bt_addr_preserved": original[NVRAM_BT_ADDR_OFF:NVRAM_BT_ADDR_OFF + 6]
                             == result[NVRAM_BT_ADDR_OFF:NVRAM_BT_ADDR_OFF + 6],
    }
    if not (meta["wlan_mac_preserved"] and meta["bt_addr_preserved"]):
        raise AssertionError("MAC preservation invariant failed")
    return result, meta


def verify_nvram_readback(original: bytes, patched: bytes, readback: bytes) -> dict[str, Any]:
    if readback != patched:
        raise BackupError("NVRAM readback differs from patched source")
    _, meta = blank_nvram_sn(original)
    if readback != patched:
        raise BackupError("NVRAM readback differs")
    return meta


def blank_active_product_info(original: bytes) -> bytes:
    """Sanitize the active /data/nvram PRODUCT_INFO copy (1026 bytes)."""
    if len(original) != 1026:
        raise BackupError(f"PRODUCT_INFO length {len(original)} != 1026")
    region = original[DATA_PRODUCT_INFO_OFF:DATA_PRODUCT_INFO_OFF + NVRAM_SN_LEN]
    if not region.startswith(b"SA") or not all(region):
        raise BackupError("active PRODUCT_INFO SN region unexpected")
    out = bytearray(original)
    out[DATA_PRODUCT_INFO_OFF:DATA_PRODUCT_INFO_OFF + NVRAM_SN_LEN] = b"\0" * NVRAM_SN_LEN
    changed = [i for i, (a, b) in enumerate(zip(original, out)) if a != b]
    if changed != list(range(DATA_PRODUCT_INFO_OFF, DATA_PRODUCT_INFO_OFF + NVRAM_SN_LEN)):
        raise AssertionError("active PRODUCT_INFO diff escaped its SN area")
    return bytes(out)
