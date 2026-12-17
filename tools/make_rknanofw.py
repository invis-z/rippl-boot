# SPDX-License-Identifier: GPL-2.0-or-later
"""Pack a Cortex-M3 ELF into an RKnanoFW container (HIFIECnn.IMG / MASKROM.IMG)."""

import argparse
import struct
from pathlib import Path

from make_image import parse_elf

SECTOR_SIZE = 512
RKNANOFW_MAGIC = b"RKnanoFW"
RKNANOFW_CODE_BASE = 0x03050000
RKNANOFW_DATA_BASE = 0x03004000
RKNANOFW_LOADER_START = 0x0304A000
RKNANOFW_CODE_LIMIT = 0x03088000
TABLE_CAPACITY = 91
TABLE_OFFSET = 0x208
ROW_SIZE = 16
PAYLOAD_OFFSET = TABLE_OFFSET + TABLE_CAPACITY * ROW_SIZE
CODE_OFFSET = PAYLOAD_OFFSET + TABLE_CAPACITY * ROW_SIZE
ROW0_SRC = RKNANOFW_CODE_BASE + (CODE_OFFSET - SECTOR_SIZE)  # 0x03050B68
HEADER_MAGIC = 0x76543210
SECTOR_FIELDS = (4, 0x200, 0, 0x200, 0, 0x200, 0, 0x200)
NAME_FIELD_BYTES = 8  # brand and tag fields in the outer header
MIN_FW_SIZE = 0x4000


def _pad4(blob: bytes) -> bytes:
    """Zero-pad blob to a multiple of 4 bytes."""
    return blob + bytes(-len(blob) % 4)


def _encode_name(value: str, label: str) -> bytes:
    """Encode an ASCII header name field, rejecting values that do not fit."""
    raw = value.encode("ascii")
    if len(raw) > NAME_FIELD_BYTES:
        raise ValueError(f"{label} must be at most {NAME_FIELD_BYTES} ASCII bytes, got {len(raw)}")
    return raw.ljust(NAME_FIELD_BYTES, b"\x00")


def build_rknanofw(
    code: bytes,
    data: bytes,
    bss_size: int,
    entry_sp: int,
    entry_pc: int,
    brand: str = "Rippl",
    tag: str = "RIPPL",
) -> bytes:
    """Build an RKnanoFW image matching the stock RKNanoD loader scatter-table format."""
    brand_field = _encode_name(brand, "brand")
    tag_field = _encode_name(tag, "tag")
    if not code or len(code) % 4 != 0:
        raise ValueError("code must be non-empty and 4-byte aligned")
    if len(data) % 4 != 0:
        raise ValueError("data must be 4-byte aligned")
    if bss_size < 0:
        raise ValueError("bss_size must not be negative")
    if RKNANOFW_CODE_BASE + len(code) > RKNANOFW_CODE_LIMIT:
        raise ValueError(f"code exceeds the stock loader limit {RKNANOFW_CODE_LIMIT:#010x}")
    if entry_sp != RKNANOFW_DATA_BASE or (entry_pc & 1) == 0:
        raise ValueError(
            f"entry vector must use SP={RKNANOFW_DATA_BASE:#010x} and a Thumb entry PC"
        )

    # The 8-byte entry vector sits at RKNANOFW_DATA_BASE; the stock loader jumps through it.
    vec = struct.pack("<II", entry_sp, entry_pc)
    if not data:
        data_blob = vec
    elif data[:8] == vec:
        data_blob = data
    else:
        raise ValueError(
            "non-empty .data must begin with the (entry_sp, entry_pc) vector at "
            f"{RKNANOFW_DATA_BASE:#010x}"
        )
    # The loader reads the file in at RKNANOFW_CODE_BASE before it scatters it, table and data
    # included, so all of that has to fit below the limit, not the code alone.
    if ROW0_SRC + len(code) + len(data_blob) > RKNANOFW_CODE_LIMIT:
        raise ValueError(
            f"code and data exceed the stock loader limit {RKNANOFW_CODE_LIMIT:#010x} as loaded"
        )
    if RKNANOFW_DATA_BASE + len(data_blob) + bss_size > RKNANOFW_LOADER_START:
        raise ValueError(
            f".data + .bss would overlap the stock loader at {RKNANOFW_LOADER_START:#010x}"
        )

    payload = bytes(CODE_OFFSET - PAYLOAD_OFFSET) + code + data_blob
    raw_end = PAYLOAD_OFFSET + len(payload)
    # Round fw_size up to a 512-byte sector boundary (at least 16 KiB).
    fw_size = max(MIN_FW_SIZE, ((raw_end + SECTOR_SIZE - 1) // SECTOR_SIZE) * SECTOR_SIZE)

    image = bytearray(fw_size + SECTOR_SIZE)

    # Outer 512-byte header (sector 0).
    struct.pack_into("<III", image, 0x004, 0x00010000, 0, HEADER_MAGIC)
    image[0x010:0x010 + NAME_FIELD_BYTES] = brand_field
    image[0x030:0x030 + NAME_FIELD_BYTES] = tag_field
    struct.pack_into("<8I", image, 0x050, *SECTOR_FIELDS)
    struct.pack_into("<I", image, 0x080, raw_end)
    struct.pack_into("<I", image, 0x19C, 1)
    struct.pack_into("<I", image, 0x1F4, fw_size)
    image[SECTOR_SIZE - len(RKNANOFW_MAGIC):SECTOR_SIZE] = RKNANOFW_MAGIC

    # Scatter table at 0x200: (base, 91) followed by Round 0 across rows 0 and 1.
    struct.pack_into("<II", image, SECTOR_SIZE, RKNANOFW_CODE_BASE, TABLE_CAPACITY)
    struct.pack_into(
        "<4I",
        image,
        TABLE_OFFSET,
        ROW0_SRC,
        RKNANOFW_CODE_BASE,
        len(code),
        ROW0_SRC + len(code),
    )
    struct.pack_into(
        "<4I",
        image,
        TABLE_OFFSET + ROW_SIZE,
        RKNANOFW_DATA_BASE,
        len(data_blob),
        RKNANOFW_DATA_BASE + len(data_blob),
        len(data_blob) + bss_size,
    )

    image[PAYLOAD_OFFSET:PAYLOAD_OFFSET + len(payload)] = payload
    # Exact 512-byte copy of sector 0 at offset +fw_size (checked by the stock loader).
    image[fw_size:fw_size + SECTOR_SIZE] = image[:SECTOR_SIZE]
    return bytes(image)


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack an ELF into an RKnanoFW image.")
    parser.add_argument("elf", type=Path, help="Input ARM ELF file")
    parser.add_argument("-o", "--output", type=Path, required=True, help="Output RKnanoFW image")
    parser.add_argument(
        "--sp",
        type=lambda s: int(s, 0),
        default=RKNANOFW_DATA_BASE,
        help=f"Initial stack pointer (must be {RKNANOFW_DATA_BASE:#010x})",
    )
    parser.add_argument(
        "--tag", default="RIPPL", help=f"ASCII tag, at most {NAME_FIELD_BYTES} bytes"
    )
    args = parser.parse_args()

    entry_pc, segments = parse_elf(args.elf.read_bytes())
    code = b""
    data = b""
    bss_size = 0
    seen_code = False
    seen_data = False
    for seg in segments:
        if seg.load_addr == RKNANOFW_CODE_BASE:
            if seen_code:
                parser.error(f"duplicate PT_LOAD segment at {RKNANOFW_CODE_BASE:#010x}")
            seen_code = True
            code = _pad4(seg.data)
        elif seg.load_addr == RKNANOFW_DATA_BASE:
            if seen_data:
                parser.error(f"duplicate PT_LOAD segment at {RKNANOFW_DATA_BASE:#010x}")
            seen_data = True
            data = _pad4(seg.data)
            bss_size = max(0, seg.mem_size - len(data))
        else:
            parser.error(f"unsupported PT_LOAD address {seg.load_addr:#010x}")
    try:
        img = build_rknanofw(code, data, bss_size, args.sp, entry_pc, tag=args.tag)
    except ValueError as exc:
        parser.error(str(exc))
    args.output.write_bytes(img)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
