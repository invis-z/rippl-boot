# SPDX-License-Identifier: GPL-2.0-or-later
"""Build maskrom RAM-run fault-injection binaries from the production Stage 2 and recovery.

The Stage 2 variants are patched copies of the Stage 2 inside idb_copy.bin and never write
eMMC. The recovery wrapper runs the unmodified recovery_8gb.bin, whose start-up repair may
rewrite a damaged recovery copy or firmware slot from its mirror.
"""

import argparse
import io
import struct
from pathlib import Path

from elftools.common.exceptions import ELFError
from elftools.elf.elffile import ELFFile
from elftools.elf.sections import SymbolTableSection

import idb_layout
import pack_idb
from make_image import (
    MASKROM_MAX_CODE_BYTES,
    RECOVERY_LOAD_ADDR_OFFSET,
    RECOVERY_MAGIC,
    ROM_LOAD_ADDR,
    SECTOR_SIZE,
    STAGE2_RAM_START,
)
from rk_crypto import rk_rc4

STAGE2_RUN_ADDR = STAGE2_RAM_START  # Stage 2 relocates itself here and runs from here

# 16-bit Thumb instructions injected at exact production symbol entries:
THUMB_BRANCH_SELF = struct.pack("<H", 0xE7FE)  # b . (infinite hang -> SysTick timeout)
THUMB_UDF0 = struct.pack("<H", 0xDE00)         # udf #0 (HardFault -> RB_FAULT_TO_MASKROM)
# movs r0, #0; bx lr: return 0 at once without reading eMMC, so every recovery copy "fails"
# (Stage 2 ignores the value and moves on to the next copy, then to maskrom).
THUMB_RETURN_ZERO = struct.pack("<HH", 0x2000, 0x4770)

RECOVERY_WRAPPER_STUB_BYTES = 64
RECOVERY_WRAPPER_SP = 0x03040000


def parse_elf32_symbols(elf_bytes: bytes) -> dict[str, int]:
    """Return {symbol_name: address_with_thumb_cleared} from an ARM ELF32 .symtab."""
    try:
        ef = ELFFile(io.BytesIO(elf_bytes))
    except ELFError as exc:
        raise ValueError("not a valid ELF file") from exc
    if ef.elfclass != 32 or not ef.little_endian:
        raise ValueError("expected 32-bit little-endian ELF")
    symbols: dict[str, int] = {}
    for sec in ef.iter_sections():
        if not isinstance(sec, SymbolTableSection):
            continue
        for sym in sec.iter_symbols():
            if sym.name:
                symbols[sym.name] = int(sym["st_value"]) & ~1
    return symbols


def find_symbol_offset(symbols: dict[str, int], prefix: str) -> int:
    """Locate a symbol by exact name or GCC IPA-clone prefix (e.g. foo.isra.0)."""
    if prefix in symbols:
        return symbols[prefix] - STAGE2_RUN_ADDR
    matches = sorted(
        (name, addr) for name, addr in symbols.items() if name.startswith(prefix + ".")
    )
    # Prefer .isra.0 (caller entry) over .part.0 (cold split tail).
    for name, addr in matches:
        if ".isra." in name:
            return addr - STAGE2_RUN_ADDR
    if matches:
        return matches[0][1] - STAGE2_RUN_ADDR
    raise KeyError(f"symbol '{prefix}' not found in stage2.elf")


def extract_stage2_from_idb(idb_copy: bytes) -> bytes:
    """Extract and unscramble the 32-sector Stage 2 binary from idb_copy.bin."""
    if len(idb_copy) != idb_layout.RIPPL_COPY_BYTES:
        raise ValueError(
            f"expected {idb_layout.RIPPL_COPY_BYTES}-byte idb_copy.bin, got {len(idb_copy)}"
        )
    first = idb_layout.RIPPL_STAGE2_SECTOR
    return b"".join(
        rk_rc4(idb_copy[(first + s) * SECTOR_SIZE:(first + s + 1) * SECTOR_SIZE])
        for s in range(idb_layout.RIPPL_STAGE2_SECTORS)
    )


def build_stage2_fault_tests(idb_copy: bytes, stage2_elf: bytes) -> dict[str, bytes]:
    """Build RAM-run Stage 2 test binaries (no eMMC writes) patched from the production Stage 2."""
    prod_padded = extract_stage2_from_idb(idb_copy)
    magic, body_size, _crc = struct.unpack_from(
        "<III", prod_padded, idb_layout.STAGE2_HEADER_OFFSET
    )
    if magic != idb_layout.STAGE2_MAGIC or body_size > len(prod_padded):
        raise ValueError("invalid RBS2 header in idb_copy.bin Stage 2")
    prod_body = prod_padded[:body_size]

    syms = parse_elf32_symbols(stage2_elf)
    adc_off = find_symbol_offset(syms, "read_key_adc")  # runs first, before the watchdog
    emmc_off = find_symbol_offset(syms, "rb_emmc_init")  # runs after the watchdog, at 96 MHz
    rec_off = find_symbol_offset(syms, "load_recovery_copy")
    fw_off = find_symbol_offset(syms, "load_firmware_slot")

    def _patch_and_restamp(offset: int, insns: bytes) -> bytes:
        """Patch insns in at offset and re-stamp the self-check CRC so the patch runs."""
        buf = bytearray(prod_body)
        buf[offset:offset + len(insns)] = insns
        return pack_idb.pad_stage(
            pack_idb.stamp_stage2_self_crc(bytes(buf)), idb_layout.RIPPL_STAGE2_SECTORS
        )

    badcrc = bytearray(prod_padded)
    badcrc[fw_off] ^= 0x01

    return {
        "stage2_prod.bin": prod_padded,
        # The hang comes after the watchdog starts, so SysTick (~11 s) must beat it (~22 s).
        "stage2_hang_test.bin": _patch_and_restamp(emmc_off, THUMB_BRANCH_SELF),
        "stage2_fault_test.bin": _patch_and_restamp(adc_off, THUMB_UDF0),
        "stage2_badcrc_test.bin": bytes(badcrc),
        "stage2_badboot0_test.bin": _patch_and_restamp(rec_off, THUMB_RETURN_ZERO),
    }


def build_recovery_ramrun_wrapper(recovery_bin: bytes) -> bytes:
    """Wrap an unmodified production recovery_8gb.bin (RBRC) so ROM maskrom can run it.

    A 64-byte Cortex-M3 stub at 0x03000000 copies the RBRC payload to load_addr (0x03050000),
    sets SP = entry_sp (0x03004000) and jumps to entry_pc (recovery_reset), which zeroes its
    own .bss and runs recovery_main exactly as Stage 2 would start it, start-up repair included.
    """
    if len(recovery_bin) < SECTOR_SIZE or recovery_bin[:4] != struct.pack("<I", RECOVERY_MAGIC):
        raise ValueError("expected an RBRC recovery image")
    load_addr, entry_sp, entry_pc, body_size, _mem_size = struct.unpack_from(
        "<5I", recovery_bin, RECOVERY_LOAD_ADDR_OFFSET
    )
    payload = recovery_bin[SECTOR_SIZE:SECTOR_SIZE + body_size]
    if len(payload) != body_size:
        raise ValueError("truncated recovery image body")
    payload += bytes(-len(payload) % 4)
    stub_size = RECOVERY_WRAPPER_STUB_BYTES
    if stub_size + len(payload) > MASKROM_MAX_CODE_BYTES:
        raise ValueError(
            f"wrapped recovery exceeds the {MASKROM_MAX_CODE_BYTES:,}-byte maskrom limit"
        )

    # Thumb copy stub at 0x03000000 (vectors +0..+7, code +8..+43, literals +44..+63):
    #   +0x00: SP = 0x03040000, +0x04: Reset = 0x03000009
    #   0x08: 0xB672        cpsid i
    #   0x0A: 0x4808        ldr r0, [pc, #32] -> (0x0C + 32 = 0x2C) = src (0x03000040)
    #   0x0C: 0x4908        ldr r1, [pc, #32] -> (0x10 + 32 = 0x30) = dst (load_addr)
    #   0x0E: 0x4A09        ldr r2, [pc, #36] -> (0x10 + 36 = 0x34) = src_end
    #   0x10: 0x4290        cmp r0, r2
    #   0x12: 0xD203        bhs 0x1C
    #   0x14: 0xC808        ldmia r0!, {r3}
    #   0x16: 0xC108        stmia r1!, {r3}
    #   0x18: 0xE7FA        b 0x10
    #   0x1A: 0xBF00        nop
    #   0x1C: 0x4806        ldr r0, [pc, #24] -> (0x20 + 24 = 0x38) = entry_sp
    #   0x1E: 0x4907        ldr r1, [pc, #28] -> (0x20 + 28 = 0x3C) = entry_pc
    #   0x20: 0xF380 0x8808 msr msp, r0
    #   0x24: 0xF3BF 0x8F4F dsb
    #   0x28: 0x4708        bx r1
    #   0x2A: 0xBF00        nop
    #   0x2C..0x3F: literals (src, load_addr, src_end, entry_sp, entry_pc)
    stub = bytearray(stub_size)
    struct.pack_into("<II", stub, 0x00, RECOVERY_WRAPPER_SP, ROM_LOAD_ADDR + 0x08 + 1)
    code_hw = (
        0xB672,
        0x4808,
        0x4908,
        0x4A09,
        0x4290,
        0xD203,
        0xC808,
        0xC108,
        0xE7FA,
        0xBF00,
        0x4806,
        0x4907,
        0xF380,
        0x8808,
        0xF3BF,
        0x8F4F,
        0x4708,
        0xBF00,
    )
    struct.pack_into(f"<{len(code_hw)}H", stub, 0x08, *code_hw)
    src_addr = ROM_LOAD_ADDR + stub_size
    struct.pack_into(
        "<5I", stub, 0x2C, src_addr, load_addr, src_addr + len(payload), entry_sp, entry_pc
    )
    return bytes(stub) + payload


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Build maskrom RAM-run fault-injection binaries from the production Stage 2 "
        "(and optionally recovery) for tools/run_maskrom_tests.py."
    )
    parser.add_argument("--idb", type=Path, required=True, help="Path to the built idb_copy.bin")
    parser.add_argument(
        "--stage2-elf", type=Path, required=True, help="Path to the built stage2.elf"
    )
    parser.add_argument(
        "--recovery-bin",
        type=Path,
        help="recovery_8gb.bin to wrap as recovery_prod_ramrun.bin for a maskrom RAM-run",
    )
    parser.add_argument(
        "--out-dir", type=Path, required=True, help="Output directory for the test binaries"
    )
    args = parser.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    binaries = build_stage2_fault_tests(args.idb.read_bytes(), args.stage2_elf.read_bytes())
    if args.recovery_bin:
        binaries["recovery_prod_ramrun.bin"] = build_recovery_ramrun_wrapper(
            args.recovery_bin.read_bytes()
        )
    for name, data in binaries.items():
        out_path = args.out_dir / name
        out_path.write_bytes(data)
        print(f"Wrote {out_path} ({len(data)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
