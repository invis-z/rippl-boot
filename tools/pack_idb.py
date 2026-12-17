# SPDX-License-Identifier: GPL-2.0-or-later
"""Pack a compact 34-sector RKNanoD ID block copy for rippl-boot."""

import argparse
import struct
from pathlib import Path

from idb_layout import (
    HDR_STAGE1_OFFSET,
    HDR_STAGE2_OFFSET,
    HEADER_CRC_MAGIC,
    HEADER_CRC_OFFSET,
    HEADER_CRC_SPAN,
    IDB_PLAIN_MAGIC,
    IDB_STAGE_TAG,
    RIPPL_STAGE1_SECTOR,
    RIPPL_STAGE1_SECTORS,
    RIPPL_STAGE2_SECTOR,
    RIPPL_STAGE2_SECTORS,
    SECTOR_SIZE,
    STAGE2_HEADER_OFFSET,
    STAGE2_MAGIC,
)
from rk_crypto import crc32_ieee, rk_rc4


def pad_stage(code: bytes, sectors: int) -> bytes:
    """Pad a stage image with 0xFF and append the trailing 'RK26' ROM tag."""
    total = sectors * SECTOR_SIZE
    limit = total - len(IDB_STAGE_TAG)
    if len(code) > limit:
        raise ValueError(f"stage ({len(code)} bytes) exceeds {limit} bytes")
    return code + bytes([0xFF] * (limit - len(code))) + IDB_STAGE_TAG


def stamp_stage2_self_crc(code: bytes, header_offset: int = STAGE2_HEADER_OFFSET) -> bytes:
    """Stamp BootStage2Header (magic, body_size, body_crc32) inside a Stage 2 binary."""
    if len(code) < header_offset + 12:
        raise ValueError("Stage 2 binary too short for self-check header")
    buf = bytearray(code)
    struct.pack_into("<III", buf, header_offset, STAGE2_MAGIC, len(buf), 0)
    crc = crc32_ieee(bytes(buf))
    struct.pack_into("<I", buf, header_offset + 8, crc)
    return bytes(buf)


def scramble_sectors(data: bytes) -> bytes:
    """RC4-scramble each 512-byte sector independently (as the RKNanoD boot ROM expects)."""
    if len(data) % SECTOR_SIZE != 0:
        raise ValueError(f"stage data must be a multiple of {SECTOR_SIZE} bytes")
    out = bytearray()
    for offset in range(0, len(data), SECTOR_SIZE):
        out += rk_rc4(data[offset:offset + SECTOR_SIZE])
    return bytes(out)


def header_crc(sec0_plain: bytes, stage1_disk: bytes) -> int:
    """CRC-32 over the plain header fields the ROM reads and the on-disk Stage 1 sector."""
    return crc32_ieee(bytes(sec0_plain[:HEADER_CRC_SPAN]) + stage1_disk)


def pack_idb_copy(stage1_code: bytes, stage2_code: bytes, stamp_self_crc: bool = True) -> bytes:
    """Build a compact ID block copy: header +0, Stage 1 +1, Stage 2 +2..+33."""
    if stamp_self_crc:
        stage2_code = stamp_stage2_self_crc(stage2_code)

    stage1_disk = scramble_sectors(pad_stage(stage1_code, RIPPL_STAGE1_SECTORS))
    stage2_disk = scramble_sectors(pad_stage(stage2_code, RIPPL_STAGE2_SECTORS))

    sec0 = bytearray(SECTOR_SIZE)
    struct.pack_into("<I", sec0, 0x00, IDB_PLAIN_MAGIC)
    struct.pack_into("<II", sec0, HDR_STAGE2_OFFSET, RIPPL_STAGE2_SECTOR, RIPPL_STAGE2_SECTORS)
    struct.pack_into("<II", sec0, HDR_STAGE1_OFFSET, RIPPL_STAGE1_SECTOR, RIPPL_STAGE1_SECTORS)
    struct.pack_into(
        "<II", sec0, HEADER_CRC_OFFSET, HEADER_CRC_MAGIC, header_crc(sec0, stage1_disk)
    )

    return rk_rc4(bytes(sec0)) + stage1_disk + stage2_disk


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack a compact RKNanoD ID block copy.")
    parser.add_argument("--stage1", type=Path, required=True, help="Stage 1 raw binary")
    parser.add_argument("--stage2", type=Path, required=True, help="Stage 2 raw binary")
    parser.add_argument(
        "--no-self-crc", action="store_true", help="Do not stamp the Stage 2 self-check CRC"
    )
    parser.add_argument("-o", "--output", type=Path, required=True, help="Output ID block copy")
    args = parser.parse_args()

    copy = pack_idb_copy(
        args.stage1.read_bytes(),
        args.stage2.read_bytes(),
        stamp_self_crc=not args.no_self_crc,
    )
    args.output.write_bytes(copy)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
