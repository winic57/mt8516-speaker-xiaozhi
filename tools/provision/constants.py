"""Verified geometry and release contracts for DingDong mini2 / LS-TOP2."""
from __future__ import annotations

from dataclasses import dataclass

NAND_SIZE = 0x07F00000
NAND_PAGE = 2048
NAND_PEB = 0x20000
GPT_HEADER_OFF = 0x40800
GPT_ENTRY_OFF = 0x41000
MAX_GPT_ENTRIES = 128
ENTRY_SIZE = 128

USRDATA_OFF = 0x06BC0000
USRDATA_SIZE = 0x01320000
USRDATA_END = USRDATA_OFF + USRDATA_SIZE       # 0x07EE0000
NAND_RESERVED_OFF = 0x07EE0000
NAND_RESERVED_END = 0x07F00000

NVRAM_OFF = 0x00140000
NVRAM_SIZE = 0x00100000
NVRAM_SN_OFF = 0x0002026A
NVRAM_SN_LEN = 126
NVRAM_WLAN_MAC_OFF = 0x00020004
NVRAM_BT_ADDR_OFF = 0x00020604
DATA_PRODUCT_INFO_OFF = 0x68

# SHA-256/MD5 of the one patched LK proven on this hardware generation.
LK_V6_SIZE = 184216
LK_V6_MD5 = "e4295b7f0d5bbe2a7c6ed890bc3740c4"

# mtkclient/GitHub hardware gate values used only as read-only identity
# fingerprints. No GitHub flashing code is used by this package.
EXPECTED_UBOOT_PREFIX_LEN = 188924
EXPECTED_UBOOT_PREFIX_SHA256 = (
    "fe396a0eba3ec0d185b576027a583a92277570410fa90571b84505b23768b347"
)

@dataclass(frozen=True)
class Partition:
    name: str
    offset: int
    size: int

# Runtime GPT as observed on 004 and on the LS-TOP2 production devices.
RUNTIME_PARTS = (
    Partition("UBOOT", 0x000C0000, 0x00080000),
    Partition("NVRAM", NVRAM_OFF, NVRAM_SIZE),
    Partition("BOOTIMG1", 0x00240000, 0x005C0000),
    Partition("BOOTIMG2", 0x00800000, 0x005C0000),
    Partition("SEC_RO", 0x00DC0000, 0x00080000),
    Partition("MISC", 0x00E40000, 0x00080000),
    Partition("TEE1", 0x00EC0000, 0x00180000),
    Partition("TEE2", 0x01040000, 0x00180000),
    Partition("ROOTFS1", 0x011C0000, 0x02D00000),
    Partition("ROOTFS2", 0x03EC0000, 0x02D00000),
    Partition("USRDATA", USRDATA_OFF, USRDATA_SIZE),
)
PART_BY_NAME = {p.name: p for p in RUNTIME_PARTS}

# Read-only signed-baseline fingerprints verified against 004's own backup.
PROFILE_004 = {
    "name": "dinotop2-2018-004",
    "slot": 0,
    "uboot_prefix_sha256": EXPECTED_UBOOT_PREFIX_SHA256,
    "TEE1": ("384ac08885c0e963f6b35eb37251ff57acef48d50bb8ce5e74952c384db509d1", 1310720),
    "BOOTIMG1": ("972c9fe91a5717836b9bfcbda20e21348c5e5a8206b2dbd388f1086c3a3564db", 4849664),
    "ROOTFS1": ("d94e2df34d5774597d553b2f3e03359cdfedfa9d46943ea21968fc7cc1b02e31", 38273024),
}

# 006 arrived from the factory with a different signed firmware build and
# MISC selecting slot B. These are the actual hashes from its own first raw
# backup (never written before capture); UBOOT RSA/hardware prefix is the same
# aud8516 baseline. Kept as a separate profile: never loosen 004's gate.
PROFILE_006_SLOTB = {
    "name": "dinotop2-2018-006-slotB",
    "slot": 1,
    "uboot_prefix_sha256": EXPECTED_UBOOT_PREFIX_SHA256,
    "TEE2": ("136dfef9ecd8bad0ad771f13236c3410c202665a1dba631a6ff21c6178e93948", 1310720),
    "BOOTIMG2": ("f30482b3397b6ad8304bbbf09170ae6a24de3e0e3d50a09d10edaab9bf5eb436", 4849664),
    "ROOTFS2": ("97291a32772e4ad78ac848786a675d2e8a5aa87799ecd3ac8d556dc984603bd5", 38273024),
}

SUPPORTED_PROFILES = (PROFILE_004, PROFILE_006_SLOTB)

# Pinned device-side binaries (already used and verified on this hardware).
UBI_TOOL_MD5 = {
    "ubiupdatevol": "7dabf0139c107345c65dfc52d7a7e3d5",
    "ubiformat": "7e676bfb716b0c138341817fe583c92c",
    "ubidetach": "311713b7381586a69ea8d1f7681beb86",
    "ubiattach": "6de36eea6e6869f019d789d84f235153",
    "ubinfo": "035e836c3999d2109dee0e1e4681c50c",
}

STAGES = (
    "PLANNED",
    "BACKUP_OK",
    "RAW_WRITTEN",          # deliberately NOT usable as a success state
    "ADB_READY",
    "KERNEL_REWASH_REQUESTED",
    "KERNEL_BASE_BOOTED",
    "APP_DEPLOYED",
    "COLD_BOOT_OK",
    "DELIVERED",
)

SUCCESS_FINAL = "DELIVERED"
