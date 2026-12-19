# SPDX-License-Identifier: GPL-2.0-or-later
"""Pack an ARM Cortex-M3 ELF into a minimal RBFW firmware image or RBRC recovery module."""

import argparse
import io
import struct
from dataclasses import dataclass
from pathlib import Path

from rk_crypto import crc32_ieee

SECTOR_SIZE = 512
ABI_VERSION = 1
MAX_SEGMENTS = 4
BUILD_TAG_BYTES = 16

# Little-endian 4-byte ASCII magics (the bytes on disk spell the name).
INFO_MAGIC = 0x4E494252      # "RBIN": boot1 info record
LOG_MAGIC = 0x474C4252       # "RBLG": boot1 recovery session log
IMAGE_MAGIC = 0x57464252     # "RBFW": firmware image
RECOVERY_MAGIC = 0x43524252  # "RBRC": recovery module

MODELS = {
    "8gb": 1,
    "512mb": 2,
}

# RKNanoD Core 0 SRAM: images load below Stage 2, which runs from the top 32 KiB.
CORE0_RAM_START = 0x03000000
STAGE2_RAM_START = 0x03098000
CORE0_RAM_END = 0x030A0000
ROM_LOAD_ADDR = 0x03000000  # where the boot ROM loads Stage 1/2 and maskrom downloads
DEFAULT_ENTRY_SP = 0x03004000
MASKROM_MAX_CODE_BYTES = 65533  # ROM maskrom download limit (65,535 bytes with the CRC-16)

# eMMC boot0: recovery Copy A and Copy B, 512 KiB each. eMMC boot1: info record copies A and B.
BOOT0_COPY_A_SECTOR = 0x0000
BOOT0_COPY_B_SECTOR = 0x0400
BOOT0_COPY_SECTORS = 0x0400
BOOT0_COPY_BYTES = BOOT0_COPY_SECTORS * SECTOR_SIZE  # largest recovery image (header included)
BOOT1_INFO_A_SECTOR = 0x0000
BOOT1_INFO_B_SECTOR = 0x0400

# BootImageHeader field offsets.
IMAGE_BODY_CRC_OFFSET = 44
IMAGE_SEGMENTS_OFFSET = 48
IMAGE_SEGMENT_BYTES = 16
IMAGE_BOOT_SIZE_OFFSET = IMAGE_SEGMENTS_OFFSET + MAX_SEGMENTS * IMAGE_SEGMENT_BYTES
IMAGE_BOOT_CRC_OFFSET = IMAGE_BOOT_SIZE_OFFSET + 4

# BootRecoveryHeader field offsets (load_addr, entry_sp, entry_pc, body_size, mem_size follow
# each other as five little-endian words from RECOVERY_LOAD_ADDR_OFFSET).
RECOVERY_LOAD_ADDR_OFFSET = 24
RECOVERY_BODY_CRC_OFFSET = 44

# Both headers end in a CRC-32 over the rest of the 512-byte header.
HEADER_CRC_OFFSET = SECTOR_SIZE - 4


@dataclass(frozen=True)
class LoadSegment:
    load_addr: int
    data: bytes
    mem_size: int


def parse_elf(elf: bytes) -> tuple[int, list[LoadSegment]]:
    """Extract entry PC and PT_LOAD segments from a 32-bit little-endian ELF."""
    # Imported here so maskrom_repair.py can use this module's constants without pyelftools.
    from elftools.common.exceptions import ELFError
    from elftools.elf.elffile import ELFFile

    try:
        ef = ELFFile(io.BytesIO(elf))
    except ELFError as exc:
        raise ValueError("not a valid ELF file") from exc
    if ef.elfclass != 32 or not ef.little_endian:
        raise ValueError("not a 32-bit little-endian ELF")
    entry_pc = int(ef.header["e_entry"])
    segments: list[LoadSegment] = []
    for seg in ef.iter_segments():
        if seg["p_type"] != "PT_LOAD":
            continue
        p_filesz = int(seg["p_filesz"])
        p_memsz = int(seg["p_memsz"])
        p_offset = int(seg["p_offset"])
        if p_memsz == 0:
            continue
        if p_filesz > p_memsz or p_offset + p_filesz > len(elf):
            raise ValueError("invalid ELF PT_LOAD segment")
        p_paddr = int(seg["p_paddr"])
        p_vaddr = int(seg["p_vaddr"])
        addr = p_paddr if p_paddr != 0 else p_vaddr
        segments.append(LoadSegment(addr, seg.data(), p_memsz))
    if not segments:
        raise ValueError("ELF contains no PT_LOAD segments")
    return entry_pc, segments


def encode_build_tag(tag: str) -> bytes:
    """Encode an ASCII build tag as a NUL-padded BUILD_TAG_BYTES field (always NUL-terminated)."""
    raw = tag.encode("ascii")
    if len(raw) >= BUILD_TAG_BYTES:
        raise ValueError(f"build tag must be fewer than {BUILD_TAG_BYTES} ASCII bytes")
    return raw + bytes(BUILD_TAG_BYTES - len(raw))


def _validate_ram_range(addr: int, size: int, label: str) -> None:
    """Reject a load range that is unaligned or not inside loadable Core 0 SRAM."""
    if size <= 0 or (addr & 3) != 0 or addr < CORE0_RAM_START or addr + size > STAGE2_RAM_START:
        raise ValueError(
            f"{label} [{addr:#010x}..{addr + size:#010x}) outside loadable Core 0 SRAM "
            f"[{CORE0_RAM_START:#010x}..{STAGE2_RAM_START:#010x}) or unaligned"
        )


def _validate_entry_vector(entry_sp: int, entry_pc: int) -> int:
    """Check the entry SP and Thumb entry PC; return the PC with the Thumb bit cleared."""
    if (entry_sp & 7) != 0 or not (CORE0_RAM_START < entry_sp <= CORE0_RAM_END):
        raise ValueError(
            f"invalid entry_sp {entry_sp:#010x} (must be 8-byte aligned in Core 0 SRAM)"
        )
    pc_even = entry_pc & ~1
    if (entry_pc & 1) == 0 or not (CORE0_RAM_START <= pc_even < STAGE2_RAM_START):
        raise ValueError(
            f"invalid entry_pc {entry_pc:#010x} (must be Thumb address below Stage 2 SRAM)"
        )
    return pc_even


def build_firmware_image(
    segments: list[LoadSegment],
    entry_sp: int,
    entry_pc: int,
    model_id: int,
    build_tag: str,
    flags: int = 0,
    payload: bytes = b"",
) -> bytes:
    """Build a 512-byte BootImageHeader, the packed segments, then payload.

    The segments form the boot range that Stage 2 loads and checks at every boot. payload follows
    it unloaded: recovery installs, mirrors and checks it with the rest of the image, and the
    firmware reads it from its slot itself.
    """
    if not 1 <= len(segments) <= MAX_SEGMENTS:
        raise ValueError(f"need 1..{MAX_SEGMENTS} segments, got {len(segments)}")
    pc_even = _validate_entry_vector(entry_sp, entry_pc)
    pc_in_loaded = False
    ranges: list[tuple[int, int]] = []
    for idx, seg in enumerate(segments):
        if len(seg.data) > seg.mem_size:
            raise ValueError(f"segment {idx} file_size exceeds mem_size")
        _validate_ram_range(seg.load_addr, seg.mem_size, f"segment {idx}")
        s_start, s_end = seg.load_addr, seg.load_addr + seg.mem_size
        for o_start, o_end in ranges:
            if s_start < o_end and o_start < s_end:
                raise ValueError(f"segment {idx} overlaps another segment in Core 0 SRAM")
        ranges.append((s_start, s_end))
        if seg.data and s_start <= pc_even < s_start + len(seg.data):
            pc_in_loaded = True
    if not pc_in_loaded:
        raise ValueError(f"entry_pc {entry_pc:#010x} is not inside any loaded segment")

    body = bytearray()
    seg_records = []
    for seg in segments:
        while len(body) % 4 != 0:
            body.append(0)
        file_offset = SECTOR_SIZE + len(body) if seg.data else 0
        body += seg.data
        seg_records.append((file_offset, seg.load_addr, len(seg.data), seg.mem_size))

    boot_size = SECTOR_SIZE + len(body)
    boot_crc = crc32_ieee(bytes(body))
    body += payload
    image_size = SECTOR_SIZE + len(body)
    body_crc = crc32_ieee(bytes(body))

    header = bytearray(SECTOR_SIZE)
    struct.pack_into(
        "<IHHI16sIIIII",
        header,
        0,
        IMAGE_MAGIC,
        ABI_VERSION,
        model_id,
        flags,
        encode_build_tag(build_tag),
        entry_sp,
        entry_pc,
        len(seg_records),
        image_size,
        body_crc,
    )
    for idx, rec in enumerate(seg_records):
        struct.pack_into(
            "<IIII", header, IMAGE_SEGMENTS_OFFSET + idx * IMAGE_SEGMENT_BYTES, *rec
        )
    struct.pack_into("<II", header, IMAGE_BOOT_SIZE_OFFSET, boot_size, boot_crc)
    header_crc = crc32_ieee(bytes(header[:HEADER_CRC_OFFSET]))
    struct.pack_into("<I", header, HEADER_CRC_OFFSET, header_crc)
    return bytes(header) + bytes(body)


def build_recovery_image(
    load_addr: int,
    body: bytes,
    mem_size: int,
    entry_sp: int,
    entry_pc: int,
    model_id: int,
    build_tag: str,
) -> bytes:
    """Build a 512-byte BootRecoveryHeader + flat recovery module payload."""
    if not body or len(body) > mem_size:
        raise ValueError("invalid recovery body/mem size")
    if SECTOR_SIZE + len(body) > BOOT0_COPY_BYTES:
        raise ValueError(
            f"recovery image of {SECTOR_SIZE + len(body)} bytes exceeds a boot0 copy "
            f"({BOOT0_COPY_BYTES} bytes)"
        )
    _validate_ram_range(load_addr, mem_size, "recovery")
    pc_even = _validate_entry_vector(entry_sp, entry_pc)
    if not (load_addr <= pc_even < load_addr + len(body)):
        raise ValueError(f"recovery entry_pc {entry_pc:#010x} outside loaded body")
    body_crc = crc32_ieee(body)
    header = bytearray(SECTOR_SIZE)
    struct.pack_into(
        "<IHH16sIIIIII",
        header,
        0,
        RECOVERY_MAGIC,
        ABI_VERSION,
        model_id,
        encode_build_tag(build_tag),
        load_addr,
        entry_sp,
        entry_pc,
        len(body),
        mem_size,
        body_crc,
    )
    header_crc = crc32_ieee(bytes(header[:HEADER_CRC_OFFSET]))
    struct.pack_into("<I", header, HEADER_CRC_OFFSET, header_crc)
    return bytes(header) + body


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack an ELF into an RBFW or RBRC boot image.")
    parser.add_argument("elf", type=Path, help="Input ARM ELF file")
    parser.add_argument("-o", "--output", type=Path, required=True, help="Output image file")
    parser.add_argument(
        "--kind",
        choices=("firmware", "recovery"),
        default="firmware",
        help="Image type: RBFW firmware or RBRC recovery module (default: firmware)",
    )
    parser.add_argument(
        "--model", choices=tuple(MODELS), default="8gb", help="Target model (default: 8gb)"
    )
    parser.add_argument(
        "--tag", default="dev", help=f"ASCII build tag, fewer than {BUILD_TAG_BYTES} bytes"
    )
    parser.add_argument(
        "--sp",
        type=lambda s: int(s, 0),
        default=DEFAULT_ENTRY_SP,
        help=f"Initial stack pointer (default: {DEFAULT_ENTRY_SP:#010x})",
    )
    parser.add_argument(
        "--payload",
        type=Path,
        help="firmware only: file appended after the loaded segments, outside the boot range",
    )
    args = parser.parse_args()

    entry_pc, segments = parse_elf(args.elf.read_bytes())
    model_id = MODELS[args.model]
    if args.kind == "recovery":
        if len(segments) != 1:
            parser.error("a recovery module ELF must have exactly one PT_LOAD segment")
        seg = segments[0]
        if args.payload is not None:
            parser.error("--payload is for firmware images only")
        image = build_recovery_image(
            seg.load_addr, seg.data, seg.mem_size, args.sp, entry_pc, model_id, args.tag
        )
    else:
        payload = args.payload.read_bytes() if args.payload is not None else b""
        image = build_firmware_image(
            segments, args.sp, entry_pc, model_id, args.tag, payload=payload
        )
    args.output.write_bytes(image)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
