# SPDX-License-Identifier: GPL-2.0-or-later
"""Unicorn Cortex-M3 emulation and fault-injection suite for Stage 1 and Stage 2."""

import os
import struct
import unittest
from pathlib import Path

from unicorn import (
    UC_ARCH_ARM,
    UC_ERR_INSN_INVALID,
    UC_HOOK_CODE,
    UC_HOOK_INTR,
    UC_MODE_MCLASS,
    UC_MODE_THUMB,
    Uc,
    UcError,
)
from unicorn.arm_const import (
    UC_ARM_REG_LR,
    UC_ARM_REG_PC,
    UC_ARM_REG_R0,
    UC_ARM_REG_R1,
    UC_ARM_REG_SP,
    UC_ARM_REG_XPSR,
)

import idb_layout
import make_fault_tests
import make_image
from make_image import (
    BOOT0_COPY_A_SECTOR,
    BOOT0_COPY_B_SECTOR,
    BOOT0_INFO_A_SECTOR,
    BOOT0_INFO_B_SECTOR,
    DEFAULT_ENTRY_SP,
    IMAGE_BODY_CRC_OFFSET,
    MASKROM_MAX_CODE_BYTES,
    RECOVERY_LOAD_ADDR_OFFSET,
    ROM_LOAD_ADDR,
    SECTOR_SIZE,
)
from rk_crypto import crc32_ieee

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_DEVICE_DIR = REPO_ROOT / "build" / "device"

SEC_COUNT = 0x00E90000  # Echo Mini 8GB user area

ROM_BASE = 0x00000000
ROM_SIZE = 0x4000
ROM_MASKROM_ADDR = 0x0816  # BOOT_ROM_MASKROM_ADDR
ROM_INITIAL_SP = 0x03051000
ROM_PRIV_RAM = 0x03050000  # boot ROM state: cpu_mhz word, then zeroed state up to +0x40
ROM_PRIV_RAM_BYTES = 0x40

SRAM_BASE = ROM_LOAD_ADDR
SRAM_SIZE = 0x000A0000

PERIPH_40_BASE = 0x40000000
PERIPH_40_SIZE = 0x00200000
PERIPH_50_BASE = 0x50000000
PERIPH_50_SIZE = 0x00100000
PERIPH_60_BASE = 0x60000000
PERIPH_60_SIZE = 0x00100000
SCS_BASE = 0xE0000000
SCS_SIZE = 0x00010000

# Register addresses (C names with the RB_ prefix dropped; tests/py/test_c_constants.py checks
# them against hw/rknanod_regmap.h)
SARADC_DATA = 0x400D0000
SARADC_CTRL = 0x400D0008
WDT_CR = 0x40120000
WDT_TORR = 0x40120004
WDT_CRR = 0x4012000C
CRU_PLL_CON0 = 0x40180000
CRU_PLL_CON1 = 0x40180004
CRU_MODE_CON = 0x40180010
CRU_CLKSEL0 = 0x40180014
CRU_CLKSEL1 = 0x40180018
CRU_WDT_RESET = 0x401800C4
# Every register in the clock unit (CRU) and watchdog blocks.
CLOCK_AND_WDT_REGS = frozenset(range(0x40180000, 0x40180100)) | frozenset(
    range(0x40120000, 0x40120100)
)
GRF_VBUS_STATUS = 0x500100E8
GRF_VREF_CON = 0x500100CC
GRF_VREF_SETUP = 0x007F0057  # write mask, bandgap 5, trim 3, reference on
CRU_SARADC_DIV = 0x4018002C
CRU_SARADC_DIV_1MHZ = 0x00FF0017
PMU_HANDOFF = 0x5002004C
GPIO2_DATA = 0x50030000
GPIO2_DIR = 0x50030004
GPIO2_EXT_PORT = 0x50030050
DWMMC_BASE = 0x60030000
DWMMC_END = 0x60040000
DWMMC_CTRL = 0x60030000
DWMMC_CTYPE = 0x60030018
DWMMC_CMDARG = 0x60030028
DWMMC_CMD = 0x6003002C
DWMMC_RESP0 = 0x60030030
DWMMC_RINTSTS = 0x60030044
DWMMC_STATUS = 0x60030048
DWMMC_FIFO = 0x60030200
USB_DCTL = 0x60080804
SYSTICK_CTRL = 0xE000E010
SCB_AIRCR = 0xE000ED0C

WDT_CR_STOP = 0x14
WDT_CR_RUN = 0x15
GPIO2_POWER_KEY_BIT = 1 << 5
GPIO2_POWER_HOLD_BIT = 1 << 6
SYSTICK_CTRL_START = 0x7
AIRCR_SYSRESETREQ = 0x05FA0004

# Key ADC readings: the Menu band (RB_SARADC_KEY_MENU_MIN/MAX), and one value per key
ADC_MENU_MIN = 320
ADC_MENU_MAX = 409
ADC_LEFT = 0x08
ADC_LEFT_MAX = 69
ADC_PLAY = 260
ADC_MENU = 360
ADC_RELEASED = 0x3FF

# eMMC partitions as selected by EXT_CSD PARTITION_CONFIG
PART_USER = 0
PART_BOOT0 = 1
PART_BOOT1 = 2

# eMMC commands
MMC_SWITCH = 6
MMC_READ_SINGLE_BLOCK = 17
MMC_WRITE_COMMANDS = {
    24: "WRITE_BLOCK",
    25: "WRITE_MULTIPLE_BLOCK",
    35: "ERASE_GROUP_START",
    36: "ERASE_GROUP_END",
    38: "ERASE",
}
EXT_CSD_PARTITION_CONFIG = 179
EXT_CSD_BUS_WIDTH = 183
EXT_CSD_SWITCH_TARGETS = {EXT_CSD_PARTITION_CONFIG, EXT_CSD_BUS_WIDTH}

BOOT_PMU_MAGIC_UPDATE = 0x5255  # "RU": firmware asks Stage 2 for recovery
RETIRED_PMU_MAGIC_RA = 0x5241  # "RA": retired "boot the other slot" request; Stage 2 ignores it

# Stage 2 -> firmware handoff in r0/r1 (mirrors BOOT_HANDOFF_* in boot_abi.h)
BOOT_HANDOFF_MAGIC = 0x52480000
BOOT_HANDOFF_MAGIC_MASK = 0xFFFF0000
BOOT_HANDOFF_SLOT_B = 0x00000001
BOOT_HANDOFF_FALLBACK = 0x00000002
BOOT_HANDOFF_REASON_SHIFT = 8
BOOT_HANDOFF_REASON_MASK = 0x00000F00
BOOT_HANDOFF_REASON_MISSING = 1
BOOT_HANDOFF_REASON_READ = 2
BOOT_HANDOFF_REASON_HEADER = 3
BOOT_HANDOFF_REASON_CRC = 4

# Stage 2 -> recovery handoff in r0 (mirrors BOOT_RECOVERY_HANDOFF_* in boot_abi.h)
BOOT_RECOVERY_HANDOFF_MAGIC = 0x52520000
BOOT_RECOVERY_HANDOFF_MENU_KEY = 0x00000001
BOOT_RECOVERY_HANDOFF_FIRMWARE_ASKED = 0x00000002
BOOT_RECOVERY_HANDOFF_NO_FIRMWARE = 0x00000003

BOOT_REGION_SLOT_A = 1
BOOT_REGION_SLOT_B = 2
BOOT_REGION_VOLUME = 3

STAGE2_RUN_ADDR = make_fault_tests.STAGE2_RUN_ADDR
STAGE2_STACK_TOP = make_image.CORE0_RAM_END

# A synthetic, smaller slot layout keeps the emulated disk small; production uses
# RB_ECHO_8GB_SLOT_* (Slot B at 0x11000, 0xF000 sectors each). Stage 2 reads the layout from
# the info record, so any valid layout works.
SLOT_A_LBA = 0x2000
SLOT_B_LBA = 0xA000
SLOT_SECTORS = 0x8000
VOLUME_LBA = 0x24000

# Entry points of the synthetic firmware and recovery images in _install_standard_disk
SLOT_A_ENTRY = 0x03050000
SLOT_B_ENTRY = 0x03060000
RECOVERY_A_ENTRY = 0x03070000
RECOVERY_B_ENTRY = 0x03072000
FIRMWARE_TARGETS = (SLOT_A_ENTRY, SLOT_B_ENTRY)
ALL_TARGETS = (SLOT_A_ENTRY, SLOT_B_ENTRY, RECOVERY_A_ENTRY, RECOVERY_B_ENTRY)

# Cortex-M3 exception model as the tests drive it
VECTOR_HARDFAULT = 3
VECTOR_SYSTICK = 15
EXC_RETURN_THREAD_MSP = 0xFFFFFFF9
EXC_RETURN_HANDLER_MSP = 0xFFFFFFF1
XPSR_THUMB = 0x01000000
UC_INTR_EXCEPTION_EXIT = 8  # Unicorn's EXCP_EXCEPTION_EXIT for an EXC_RETURN branch
FRAME_SP = 0x0309FF00  # where the tests place a fake exception frame
FRAME_BYTES = 32
THREAD_PC = STAGE2_RUN_ADDR + 0x200  # interrupted Thread-mode PC in the fake frame
EXPECTED_FRAME_SP = STAGE2_STACK_TOP - FRAME_BYTES  # the handlers rebuild the frame here
SYSTICK_TIMEOUT_TICKS = 64  # after the switch to 96 MHz
SYSTICK_TIMEOUT_TICKS_24MHZ = 16  # before it, during the key read


def jump(addr: int) -> str:
    """Outcome string the emulator records for a jump to one of its target addresses."""
    return f"jump:{addr:#010x}"


def vector(image: bytes, number: int) -> int:
    """Entry number of a Cortex-M vector table at the start of image."""
    return struct.unpack_from("<I", image, number * 4)[0]


def exception_frame(pc: int) -> bytes:
    """An 8-word Cortex-M exception frame (r0-r3, r12, lr, pc, xPSR) returning to pc."""
    return struct.pack("<8I", 0, 0, 0, 0, 0, 0, pc, XPSR_THUMB)


def make_boot_info(
    seq: int,
    sec_count: int = SEC_COUNT,
    regions: list[tuple[int, int, int]] | None = None,
) -> bytes:
    """A sealed BootInfoRecord with the given (type, start_lba, sector_count) regions."""
    if regions is None:
        regions = [
            (BOOT_REGION_SLOT_A, SLOT_A_LBA, SLOT_SECTORS),
            (BOOT_REGION_SLOT_B, SLOT_B_LBA, SLOT_SECTORS),
            (BOOT_REGION_VOLUME, VOLUME_LBA, sec_count - VOLUME_LBA),
        ]
    buf = bytearray(SECTOR_SIZE)
    struct.pack_into(
        "<IHHIIBBH",
        buf,
        0,
        make_image.INFO_MAGIC,
        make_image.ABI_VERSION,
        make_image.MODELS["8gb"],
        seq,
        sec_count,
        0,
        len(regions),
        0,
    )
    for idx, (rtype, start, count) in enumerate(regions):
        struct.pack_into("<IIII", buf, 20 + idx * 16, rtype, 0, start, count)
    struct.pack_into("<I", buf, SECTOR_SIZE - 4, crc32_ieee(bytes(buf[:-4])))
    return bytes(buf)


def _apply_hi16_mask(cur: int, value: int) -> int:
    """Apply a Rockchip write-masked register write (upper 16 bits enable the lower 16)."""
    mask = (value >> 16) & 0xFFFF
    return (cur & ~mask) | (value & mask)


class RKNanoDEmulator:
    """Minimal Cortex-M3 + RKNanoD peripheral/eMMC model for Stage 1 and Stage 2 checks."""

    def __init__(
        self,
        *,
        vbus: bool = False,
        power_key: bool = False,
        adc_value: int = ADC_RELEASED,
        adc_values: list[int] | None = None,
        power_key_values: list[bool] | None = None,
        pmu_handoff: int = 0,
        emmc_broken: bool = False,
        emmc_timeout: bool = False,
        pll_lock_broken: bool = False,
        target_addrs: tuple[int, ...] = (),
        read_errors: dict[tuple[int, int], int] | None = None,
        width_switch_never_ready: bool = False,
        busy_after_cmd1: bool = False,
        probe_addr: int = -1,
        stop_on_write: int = -1,
    ):
        """Create the emulator.

        target_addrs: addresses whose execution ends the run as outcome "jump:<addr>".
        read_errors: {(partition, lba): count} fails CMD17 for that sector count times
            (a negative count fails it every time).
        probe_addr: record SP the first time this address executes (probe_sp).
        stop_on_write: stop the run (outcome stays None) when this register is written.
        adc_values, power_key_values: per-conversion readings (the first conversion is the
            one Stage 2 discards); the last value repeats. They override adc_value/power_key.
        """
        self.mu = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        self.vbus = vbus
        self.power_key = power_key
        self.adc_value = adc_value
        self.adc_values = list(adc_values or [])
        self.power_key_values = list(power_key_values or [])
        self.conversions = 0
        self.stop_on_write = stop_on_write
        self.clock_or_wdt_touched = False
        self.vref_con_writes = 0
        self.vref_con_value: int | None = None
        self.vref_con_conversions: int | None = None  # conversions done when it was written
        self.saradc_div: int | None = None
        self.pmu_handoff = pmu_handoff
        self.emmc_broken = emmc_broken
        self.emmc_timeout = emmc_timeout
        self.pll_lock_broken = pll_lock_broken
        self.target_addrs = set(target_addrs)
        self.read_errors: dict[tuple[int, int], int] = dict(read_errors or {})
        self.handoff = (0, 0)
        self.width_switch_never_ready = width_switch_never_ready
        self.busy_after_cmd1 = busy_after_cmd1
        self.card_busy = False
        self.switch_pending = False
        self.width_switches = 0
        self.ctype_writes: list[int] = []
        self.mmc_commands: list[tuple[int, int]] = []  # (command index, argument)
        self.probe_addr = probe_addr
        self.probe_sp: int | None = None

        self.gpio2_data = 0
        self.gpio2_dir = 0
        self.wdt_cr = WDT_CR_STOP
        self.wdt_torr = 0
        self.wdt_in_reset = False
        self.wdt_kicks = 0
        self.cru_pll_con0 = 0
        self.cru_pll_con1 = 1 << 14  # powered down at reset
        self.cru_mode_con = 0
        self.cru_clksel0 = 0
        self.cru_clksel1 = 0
        self.saradc_ctrl = 0
        self.usb_dctl = 0
        self.emmc_part = PART_USER
        self.emmc_accesses = 0
        self.emmc_cmdarg = 0
        self.emmc_resp0 = 0
        self.emmc_rintsts = 0
        self.emmc_fifo: list[int] = []
        self.sectors: dict[int, dict[int, bytes]] = {PART_USER: {}, PART_BOOT0: {}, PART_BOOT1: {}}
        self.ext_csd = bytearray(SECTOR_SIZE)
        struct.pack_into("<I", self.ext_csd, 212, SEC_COUNT)
        self.ext_csd[226] = 32  # BOOT_SIZE_MULT: 32 x 128 KiB = 4 MiB

        self.outcome: str | None = None
        self.outcome_pc = 0
        self.outcome_sp = 0

        self.mu.mem_map(ROM_BASE, ROM_SIZE)
        self.mu.mem_map(SRAM_BASE, SRAM_SIZE)
        self.mu.mem_map(SCS_BASE, SCS_SIZE)

        rom = bytearray(ROM_SIZE)
        struct.pack_into("<I", rom, 0, ROM_INITIAL_SP)
        rom[ROM_MASKROM_ADDR:ROM_MASKROM_ADDR + 2] = b"\x00\xBF"
        self.mu.mem_write(ROM_BASE, bytes(rom))

        for base, size in (
            (PERIPH_40_BASE, PERIPH_40_SIZE),
            (PERIPH_50_BASE, PERIPH_50_SIZE),
            (PERIPH_60_BASE, PERIPH_60_SIZE),
        ):
            self.mu.mmio_map(base, size, self._read, base, self._write, base)

        self.mu.hook_add(UC_HOOK_CODE, self._hook_code)

    def put_bytes(self, part: int, start_lba: int, data: bytes) -> None:
        """Store data on an eMMC partition from start_lba, zero-padding the last sector."""
        padded = data + bytes((-len(data)) % SECTOR_SIZE)
        for idx in range(0, len(padded), SECTOR_SIZE):
            self.sectors[part][start_lba + idx // SECTOR_SIZE] = padded[idx:idx + SECTOR_SIZE]

    def corrupt(self, part: int, lba: int, byte_offset: int, xor: int = 0xFF) -> None:
        """Flip bits in one stored sector (an unwritten sector reads as zeroes)."""
        buf = bytearray(self.sectors[part].get(lba, bytes(SECTOR_SIZE)))
        buf[byte_offset] ^= xor
        self.sectors[part][lba] = bytes(buf)

    def read_u32(self, addr: int) -> int:
        """Read a little-endian word from emulated memory."""
        return struct.unpack("<I", bytes(self.mu.mem_read(addr, 4)))[0]

    def _hook_code(self, uc: Uc, address: int, _size: int, _user_data) -> None:
        if address == ROM_MASKROM_ADDR:
            self.outcome = "maskrom"
            self.outcome_pc = address
            self.outcome_sp = uc.reg_read(UC_ARM_REG_SP)
            uc.emu_stop()
        elif address in self.target_addrs:
            self.outcome = jump(address)
            self.outcome_pc = address
            self.outcome_sp = uc.reg_read(UC_ARM_REG_SP)
            self.handoff = (uc.reg_read(UC_ARM_REG_R0), uc.reg_read(UC_ARM_REG_R1))
            uc.emu_stop()
        elif address == self.probe_addr and self.probe_sp is None:
            self.probe_sp = uc.reg_read(UC_ARM_REG_SP)

    def _read(self, _uc: Uc, offset: int, _size: int, base: int) -> int:
        addr = base + offset
        if addr == SARADC_DATA:
            return self._sample(self.adc_values, self.adc_value) & 0x3FF
        if addr == SARADC_CTRL:
            return self.saradc_ctrl
        if addr == WDT_CR:
            return self.wdt_cr
        if addr == WDT_TORR:
            return self.wdt_torr
        if addr == CRU_PLL_CON0:
            return self.cru_pll_con0
        if addr == CRU_PLL_CON1:
            return self.cru_pll_con1
        if addr == CRU_MODE_CON:
            return self.cru_mode_con
        if addr == CRU_CLKSEL0:
            return self.cru_clksel0
        if addr == CRU_CLKSEL1:
            return self.cru_clksel1
        if addr == GRF_VBUS_STATUS:
            return (1 << 1) if self.vbus else 0
        if addr == PMU_HANDOFF:
            return self.pmu_handoff & 0xFFFF
        if addr == GPIO2_DATA:
            return self.gpio2_data
        if addr == GPIO2_DIR:
            return self.gpio2_dir
        if addr == GPIO2_EXT_PORT:
            pressed = self._sample(self.power_key_values, self.power_key)
            return GPIO2_POWER_KEY_BIT if pressed else 0
        if addr == USB_DCTL:
            return self.usb_dctl
        if DWMMC_BASE <= addr < DWMMC_END:
            self.emmc_accesses += 1
            if self.emmc_timeout:
                return 0xFFFFFFFF if addr in (DWMMC_CTRL, DWMMC_CMD) else 0
            if addr == DWMMC_CTRL:
                return 0
            if addr == DWMMC_CMD:
                return 0
            if addr == DWMMC_RESP0:
                return self.emmc_resp0
            if addr == DWMMC_RINTSTS:
                return self.emmc_rintsts
            if addr == DWMMC_STATUS:
                fifo_empty = (1 << 2) if not self.emmc_fifo else 0
                return fifo_empty | ((1 << 9) if self.card_busy else 0)
            if addr == DWMMC_FIFO:
                return self.emmc_fifo.pop(0) if self.emmc_fifo else 0
        return 0

    def _sample(self, values: list, default):
        """The reading for the latest conversion from values, or default if none given."""
        if not values:
            return default
        return values[min(max(self.conversions - 1, 0), len(values) - 1)]

    def _write(self, uc: Uc, offset: int, _size: int, value: int, base: int) -> None:
        addr = base + offset
        if addr == self.stop_on_write:
            uc.emu_stop()
        if addr in CLOCK_AND_WDT_REGS:
            self.clock_or_wdt_touched = True
        if addr == GRF_VREF_CON:
            self.vref_con_writes += 1
            self.vref_con_value = value
            self.vref_con_conversions = self.conversions
        if addr == CRU_SARADC_DIV:
            self.saradc_div = value
        if addr == SARADC_CTRL:
            # Mark conversion immediately ready when START is written.
            if value & (1 << 4):
                self.conversions += 1
            self.saradc_ctrl = (value | (1 << 6)) if (value & (1 << 4)) else value
        elif addr == CRU_PLL_CON0:
            self.cru_pll_con0 = _apply_hi16_mask(self.cru_pll_con0, value)
        elif addr == CRU_PLL_CON1:
            self.cru_pll_con1 = _apply_hi16_mask(self.cru_pll_con1, value)
            if not self.pll_lock_broken and (self.cru_pll_con1 & (1 << 14)) == 0:
                self.cru_pll_con1 |= 1 << 10  # PLL locked
            else:
                self.cru_pll_con1 &= ~(1 << 10)
        elif addr == CRU_MODE_CON:
            self.cru_mode_con = _apply_hi16_mask(self.cru_mode_con, value)
        elif addr == CRU_CLKSEL0:
            self.cru_clksel0 = _apply_hi16_mask(self.cru_clksel0, value)
        elif addr == CRU_CLKSEL1:
            self.cru_clksel1 = _apply_hi16_mask(self.cru_clksel1, value)
        elif addr == CRU_WDT_RESET and (value & (1 << 31)):
            self.wdt_in_reset = bool(value & (1 << 15))
            if self.wdt_in_reset:
                self.wdt_cr &= ~1
        elif addr == WDT_CR:
            if not self.wdt_in_reset:
                # DesignWare APB WDT_EN (bit 0) cannot be cleared by software once set.
                self.wdt_cr = value | (self.wdt_cr & 1)
        elif addr == WDT_TORR:
            self.wdt_torr = value & 0xFF
        elif addr == WDT_CRR and (value & 0xFF) == 0x76:
            self.wdt_kicks += 1
        elif addr == PMU_HANDOFF:
            self.pmu_handoff = _apply_hi16_mask(self.pmu_handoff, value)
        elif addr == GPIO2_DATA:
            self.gpio2_data = value
        elif addr == GPIO2_DIR:
            self.gpio2_dir = value
        elif addr == USB_DCTL:
            self.usb_dctl = value
        elif DWMMC_BASE <= addr < DWMMC_END:
            self.emmc_accesses += 1
            if addr == DWMMC_CMDARG:
                self.emmc_cmdarg = value
            elif addr == DWMMC_CTYPE:
                self.ctype_writes.append(value)
            elif addr == DWMMC_RINTSTS:
                self.emmc_rintsts &= ~value
            elif addr == DWMMC_CMD and (value & (1 << 31)):
                self._exec_mmc_cmd(value)

    def _exec_mmc_cmd(self, cmd_reg: int) -> None:
        if cmd_reg & (1 << 21):  # UPDATE_CLK: a controller clock update, not a card command
            return
        idx = cmd_reg & 0x3F
        self.mmc_commands.append((idx, self.emmc_cmdarg))
        if self.emmc_timeout:
            return
        if self.emmc_broken:
            self.emmc_rintsts = (1 << 2) | (1 << 8)  # CD + RTO error
            return
        self.emmc_rintsts = 1 << 2  # CD
        self.emmc_resp0 = 0
        if idx == 0:
            self.switch_pending = False
        if idx == 1:  # CMD1 SEND_OP_COND
            self.emmc_resp0 = 0xC0FF8000
            self.card_busy = self.busy_after_cmd1
        elif idx == MMC_SWITCH:
            reg_idx = (self.emmc_cmdarg >> 16) & 0xFF
            reg_val = (self.emmc_cmdarg >> 8) & 0xFF
            if reg_idx == EXT_CSD_PARTITION_CONFIG:
                self.emmc_part = reg_val & 0x7
            elif reg_idx == EXT_CSD_BUS_WIDTH:
                self.width_switches += 1
                self.switch_pending = self.width_switch_never_ready
        elif idx == 8:  # CMD8 SEND_EXT_CSD
            self.emmc_fifo = list(struct.unpack("<128I", self.ext_csd))
            self.emmc_rintsts |= 1 << 3  # DTO
        elif idx == 13:  # CMD13 SEND_STATUS
            self.emmc_resp0 = (7 << 9) if self.switch_pending else (4 << 9) | (1 << 8)
        elif (
            idx == MMC_READ_SINGLE_BLOCK
            and self.read_errors.get((self.emmc_part, self.emmc_cmdarg), 0) != 0
        ):
            key = (self.emmc_part, self.emmc_cmdarg)
            if self.read_errors[key] > 0:
                self.read_errors[key] -= 1
            self.emmc_fifo = []
            self.emmc_rintsts |= (1 << 7) | (1 << 3)
        elif idx == MMC_READ_SINGLE_BLOCK:
            block = self.sectors[self.emmc_part].get(self.emmc_cmdarg, bytes(SECTOR_SIZE))
            self.emmc_fifo = list(struct.unpack("<128I", block))
            self.emmc_rintsts |= 1 << 3  # DTO


class Stage1AndStage2EmulationTest(unittest.TestCase):
    stage1_bin: bytes
    stage2_elf: bytes
    idb_copy: bytes
    recovery_bin: bytes
    ramrun_bin: bytes
    ramrun_elf: bytes
    maskrom_img: bytes
    stage2_rom_bytes: bytes

    @classmethod
    def setUpClass(cls):
        device_dir = Path(os.environ.get("RIPPL_BOOT_DEVICE_DIR", DEFAULT_DEVICE_DIR))
        cls.stage1_bin = (device_dir / "stage1.bin").read_bytes()
        cls.stage2_elf = (device_dir / "stage2.elf").read_bytes()
        cls.idb_copy = (device_dir / "idb_copy.bin").read_bytes()
        cls.recovery_bin = (device_dir / "recovery_8gb.bin").read_bytes()
        cls.ramrun_bin = (device_dir / "ramrun.bin").read_bytes()
        cls.ramrun_elf = (device_dir / "ramrun.elf").read_bytes()
        cls.maskrom_img = (device_dir / "MASKROM.IMG").read_bytes()
        # The unscrambled Stage 2 from the real packed ID block copy, exactly as the boot ROM
        # loads it.
        cls.stage2_rom_bytes = make_fault_tests.extract_stage2_from_idb(cls.idb_copy)

    # -- helpers -------------------------------------------------------------------------

    def assert_emmc_read_only(self, emu: RKNanoDEmulator) -> None:
        """No eMMC write or erase command was issued; CMD6 only selected partition/bus width."""
        for idx, arg in emu.mmc_commands:
            self.assertNotIn(
                idx, MMC_WRITE_COMMANDS, f"CMD{idx} ({MMC_WRITE_COMMANDS.get(idx)}) issued"
            )
            if idx == MMC_SWITCH:
                self.assertIn(
                    (arg >> 16) & 0xFF,
                    EXT_CSD_SWITCH_TARGETS,
                    f"CMD6 to EXT_CSD register {(arg >> 16) & 0xFF} (argument {arg:#010x})",
                )

    def _start(self, emu: RKNanoDEmulator, begin: int, count: int, until: int = 0) -> None:
        """Run the emulator, then check that the code never wrote or erased eMMC."""
        emu.mu.emu_start(begin, until, count=count)
        self.assert_emmc_read_only(emu)

    def _run_stage2(
        self, emu: RKNanoDEmulator, stage2_bytes: bytes | None = None, count: int = 4_000_000
    ) -> None:
        """Load a Stage 2 image where the boot ROM puts it and run it from its reset vector."""
        raw = self.stage2_rom_bytes if stage2_bytes is None else stage2_bytes
        emu.mu.mem_write(SRAM_BASE, raw)
        sp, reset_vec = struct.unpack_from("<II", raw, 0)
        emu.mu.reg_write(UC_ARM_REG_SP, sp)
        self._start(emu, reset_vec, count)

    def _resume_thread_mode(self, emu: RKNanoDEmulator, frame_sp: int, pc: int) -> None:
        """Finish an exception return by hand (unstack into Thread mode) and run on from pc."""
        emu.mu.reg_write(UC_ARM_REG_XPSR, XPSR_THUMB)
        emu.mu.reg_write(UC_ARM_REG_SP, frame_sp + FRAME_BYTES)
        self._start(emu, pc | 1, 2_000)

    def _systick_until_maskrom(self, emu: RKNanoDEmulator, image: bytes) -> int:
        """Fire SysTick until the handler redirects the stacked PC; run on; return the ticks.

        Each tick enters the handler from a fake Thread-mode frame at FRAME_SP. Once the timeout
        expires the handler rebuilds the frame at EXPECTED_FRAME_SP with a new PC, which the
        test then runs (it must end in ROM maskrom).
        """
        systick_vec = vector(image, VECTOR_SYSTICK)
        self.assertEqual(1, systick_vec & 1)
        emu.mu.mem_write(FRAME_SP, exception_frame(THREAD_PC))
        intnos: list[int] = []

        def _on_intr(uc: Uc, intno: int, _ud) -> None:
            intnos.append(intno)
            uc.emu_stop()

        hook = emu.mu.hook_add(UC_HOOK_INTR, _on_intr)
        ticks = 0
        redirected_pc = THREAD_PC
        cur_sp = FRAME_SP
        try:
            while redirected_pc == THREAD_PC and ticks < SYSTICK_TIMEOUT_TICKS + 6:
                ticks += 1
                intnos.clear()
                emu.mu.reg_write(UC_ARM_REG_SP, FRAME_SP)
                emu.mu.reg_write(UC_ARM_REG_LR, EXC_RETURN_THREAD_MSP)
                emu.mu.reg_write(UC_ARM_REG_XPSR, XPSR_THUMB | VECTOR_SYSTICK)
                self._start(emu, systick_vec, 200)
                self.assertEqual([UC_INTR_EXCEPTION_EXIT], intnos)
                cur_sp = emu.mu.reg_read(UC_ARM_REG_SP)
                redirected_pc = emu.read_u32(cur_sp + 24)
        finally:
            emu.mu.hook_del(hook)
        self.assertNotEqual(THREAD_PC, redirected_pc)
        self.assertEqual(EXPECTED_FRAME_SP, cur_sp)
        self._resume_thread_mode(emu, cur_sp, redirected_pc)
        return ticks

    def _install_standard_disk(self, emu: RKNanoDEmulator) -> tuple[int, int]:
        """Write info records, Slot A/B firmware and recovery Copy A/B; return Slot A/B CRCs."""
        emu.put_bytes(PART_BOOT0, BOOT0_INFO_A_SECTOR, make_boot_info(seq=10))
        emu.put_bytes(PART_BOOT0, BOOT0_INFO_B_SECTOR, make_boot_info(seq=9))

        # Slot A firmware: code at SLOT_A_ENTRY, data + .bss at 0x03004000
        fw_a = make_image.build_firmware_image(
            [
                make_image.LoadSegment(SLOT_A_ENTRY, b"\x00\xBF\x00\xBF" + b"SLOTA_OK", 12),
                make_image.LoadSegment(DEFAULT_ENTRY_SP, b"\xDE\xAD\xBE\xEF", 32),
            ],
            entry_sp=DEFAULT_ENTRY_SP,
            entry_pc=SLOT_A_ENTRY | 1,
            model_id=make_image.MODELS["8gb"],
            build_tag="slot-a",
        )
        emu.put_bytes(PART_USER, SLOT_A_LBA, fw_a)

        # Slot B firmware: code at SLOT_B_ENTRY
        fw_b = make_image.build_firmware_image(
            [make_image.LoadSegment(SLOT_B_ENTRY, b"\x00\xBF\x00\xBF" + b"SLOTB_OK", 12)],
            entry_sp=DEFAULT_ENTRY_SP,
            entry_pc=SLOT_B_ENTRY | 1,
            model_id=make_image.MODELS["8gb"],
            build_tag="slot-b",
        )
        emu.put_bytes(PART_USER, SLOT_B_LBA, fw_b)

        # boot0 recovery Copy A and Copy B
        rec_a = make_image.build_recovery_image(
            RECOVERY_A_ENTRY,
            b"\x00\xBF\x00\xBFRECA",
            64,
            DEFAULT_ENTRY_SP,
            RECOVERY_A_ENTRY | 1,
            make_image.MODELS["8gb"],
            "rec-a",
        )
        rec_b = make_image.build_recovery_image(
            RECOVERY_B_ENTRY,
            b"\x00\xBF\x00\xBFRECB",
            64,
            DEFAULT_ENTRY_SP,
            RECOVERY_B_ENTRY | 1,
            make_image.MODELS["8gb"],
            "rec-b",
        )
        emu.put_bytes(PART_BOOT0, BOOT0_COPY_A_SECTOR, rec_a)
        emu.put_bytes(PART_BOOT0, BOOT0_COPY_B_SECTOR, rec_b)

        crc_a = struct.unpack_from("<I", fw_a, IMAGE_BODY_CRC_OFFSET)[0]
        crc_b = struct.unpack_from("<I", fw_b, IMAGE_BODY_CRC_OFFSET)[0]
        return crc_a, crc_b

    def _assert_boot_rom_state_reset(self, emu: RKNanoDEmulator) -> None:
        """The maskrom jump put the CPU back on 24 MHz and reset the boot ROM's private RAM."""
        self.assertEqual(0, emu.cru_mode_con & 1)  # back on the 24 MHz crystal
        self.assertEqual(24, emu.read_u32(ROM_PRIV_RAM))
        self.assertEqual(
            bytes(ROM_PRIV_RAM_BYTES - 4),
            bytes(emu.mu.mem_read(ROM_PRIV_RAM + 4, ROM_PRIV_RAM_BYTES - 4)),
        )

    def _assert_reason_not_missing(self, emu: RKNanoDEmulator) -> None:
        """A firmware handoff never reports Slot A as missing: a valid record always has it."""
        r0 = emu.handoff[0]
        if r0 & BOOT_HANDOFF_MAGIC_MASK == BOOT_HANDOFF_MAGIC:
            reason = (r0 & BOOT_HANDOFF_REASON_MASK) >> BOOT_HANDOFF_REASON_SHIFT
            self.assertNotEqual(BOOT_HANDOFF_REASON_MISSING, reason)

    # -- tests ---------------------------------------------------------------------------

    def test_stage1_is_noop_and_returns_to_rom(self):
        # Stage 1 is a minimal no-op: leaves GPIO2.6 and SysTick untouched and returns to ROM.
        sp, reset_vec = struct.unpack_from("<II", self.stage1_bin, 0)
        return_trap = ROM_BASE + 0x100
        for vbus in (False, True):
            emu = RKNanoDEmulator(vbus=vbus)
            emu.mu.mem_write(SRAM_BASE, self.stage1_bin)
            emu.mu.reg_write(UC_ARM_REG_SP, sp)
            emu.mu.reg_write(UC_ARM_REG_LR, return_trap | 1)
            self._start(emu, reset_vec, 10_000, until=return_trap)
            self.assertEqual(return_trap, emu.mu.reg_read(UC_ARM_REG_PC))
            self.assertEqual(0, emu.gpio2_data & GPIO2_POWER_HOLD_BIT)
            self.assertEqual(0, emu.gpio2_dir & GPIO2_POWER_HOLD_BIT)
            self.assertEqual(0, emu.read_u32(SYSTICK_CTRL))
            self.assertEqual([], emu.mmc_commands)

    def test_healthy_boot_loads_slot_a_and_zeroes_bss(self):
        emu = RKNanoDEmulator(target_addrs=ALL_TARGETS)
        crc_a, _ = self._install_standard_disk(emu)
        # Pre-poison .bss area to check that Stage 2 zeroes it.
        emu.mu.mem_write(DEFAULT_ENTRY_SP + 4, b"\xAA" * 28)
        self._run_stage2(emu)

        self.assertEqual(jump(SLOT_A_ENTRY), emu.outcome)
        self.assertEqual(DEFAULT_ENTRY_SP, emu.outcome_sp)
        self.assertTrue(emu.wdt_in_reset)  # DesignWare WDT disarmed via CRU reset before handoff
        self.assertEqual(WDT_CR_STOP, emu.wdt_cr)  # watchdog stopped before handoff
        self.assertEqual(0x0E, emu.wdt_torr)  # 2^30 cycles @ 48 MHz PCLK (~22.4 s)
        self.assertNotEqual(0, emu.gpio2_data & GPIO2_POWER_HOLD_BIT)
        self.assertEqual(1, emu.cru_mode_con & 1)  # switched to the 96 MHz PLL
        self.assertEqual(0x1078, emu.cru_pll_con0 & 0xFFFF)
        self.assertEqual(0x1146, emu.cru_pll_con1 & 0x11FF)
        self.assertEqual(0x0100, emu.cru_clksel1 & 0x0300)  # PCLK = HCLK/2 (48 MHz)
        # The ADC is set up once, before any key is read: 1 MHz clock, then the reference on
        # with trim 3 and bandgap 5.
        self.assertEqual(1, emu.vref_con_writes)
        self.assertEqual(GRF_VREF_SETUP, emu.vref_con_value)
        self.assertEqual(CRU_SARADC_DIV_1MHZ, emu.saradc_div)
        self.assertEqual(0, emu.vref_con_conversions)
        self.assertEqual(b"SLOTA_OK", bytes(emu.mu.mem_read(SLOT_A_ENTRY + 4, 8)))
        self.assertEqual(
            b"\xDE\xAD\xBE\xEF" + bytes(28), bytes(emu.mu.mem_read(DEFAULT_ENTRY_SP, 32))
        )
        self.assertEqual((BOOT_HANDOFF_MAGIC, crc_a), emu.handoff)
        # The command log really sees the reads and the partition switches.
        commands = [idx for idx, _ in emu.mmc_commands]
        self.assertIn(MMC_READ_SINGLE_BLOCK, commands)
        self.assertIn(
            EXT_CSD_PARTITION_CONFIG,
            [(arg >> 16) & 0xFF for idx, arg in emu.mmc_commands if idx == MMC_SWITCH],
        )

    def test_stage2_usb_power_hold_and_pll_lock_fallback(self):
        # USB-only plug-in (vbus=True, power_key=False): leaves GPIO2.6 LOW for charge-only mode.
        emu_chg = RKNanoDEmulator(vbus=True, power_key=False, target_addrs=ALL_TARGETS)
        self._install_standard_disk(emu_chg)
        self._run_stage2(emu_chg)
        self.assertEqual(jump(SLOT_A_ENTRY), emu_chg.outcome)
        self.assertEqual(0, emu_chg.gpio2_data & GPIO2_POWER_HOLD_BIT)
        self.assertEqual(0, emu_chg.gpio2_dir & GPIO2_POWER_HOLD_BIT)

        # USB + Power held: latches GPIO2.6 HIGH.
        emu_pwr = RKNanoDEmulator(vbus=True, power_key=True, target_addrs=ALL_TARGETS)
        self._install_standard_disk(emu_pwr)
        self._run_stage2(emu_pwr)
        self.assertEqual(jump(SLOT_A_ENTRY), emu_pwr.outcome)
        self.assertNotEqual(0, emu_pwr.gpio2_data & GPIO2_POWER_HOLD_BIT)

        # Broken PLL lock: falls back cleanly to the 24 MHz crystal and still boots Slot A.
        emu_nopll = RKNanoDEmulator(pll_lock_broken=True, target_addrs=ALL_TARGETS)
        self._install_standard_disk(emu_nopll)
        self._run_stage2(emu_nopll)
        self.assertEqual(jump(SLOT_A_ENTRY), emu_nopll.outcome)
        self.assertEqual(0, emu_nopll.cru_mode_con & 1)
        self.assertEqual(0x0D, emu_nopll.wdt_torr)  # 2^29 cycles @ 24 MHz PCLK (~22.4 s)

    def test_corrupt_slot_a_falls_back_to_slot_b_with_reason(self):
        fallback = BOOT_HANDOFF_MAGIC | BOOT_HANDOFF_SLOT_B | BOOT_HANDOFF_FALLBACK

        emu = RKNanoDEmulator(target_addrs=ALL_TARGETS)
        _, crc_b = self._install_standard_disk(emu)
        emu.corrupt(PART_USER, SLOT_A_LBA + 1, 5, xor=0x01)
        self._run_stage2(emu)
        self.assertEqual(jump(SLOT_B_ENTRY), emu.outcome)
        self.assertEqual(b"SLOTB_OK", bytes(emu.mu.mem_read(SLOT_B_ENTRY + 4, 8)))
        reason = BOOT_HANDOFF_REASON_CRC << BOOT_HANDOFF_REASON_SHIFT
        self.assertEqual((fallback | reason, crc_b), emu.handoff)

        emu_hdr = RKNanoDEmulator(target_addrs=ALL_TARGETS)
        _, crc_b = self._install_standard_disk(emu_hdr)
        emu_hdr.sectors[PART_USER][SLOT_A_LBA] = bytes(SECTOR_SIZE)
        self._run_stage2(emu_hdr)
        self.assertEqual(jump(SLOT_B_ENTRY), emu_hdr.outcome)
        reason = BOOT_HANDOFF_REASON_HEADER << BOOT_HANDOFF_REASON_SHIFT
        self.assertEqual((fallback | reason, crc_b), emu_hdr.handoff)

        emu_rd = RKNanoDEmulator(
            target_addrs=ALL_TARGETS, read_errors={(PART_USER, SLOT_A_LBA + 1): -1}
        )
        _, crc_b = self._install_standard_disk(emu_rd)
        self._run_stage2(emu_rd)
        self.assertEqual(jump(SLOT_B_ENTRY), emu_rd.outcome)
        reason = BOOT_HANDOFF_REASON_READ << BOOT_HANDOFF_REASON_SHIFT
        self.assertEqual((fallback | reason, crc_b), emu_rd.handoff)

    def _install_payload_slot_a(self, emu: RKNanoDEmulator, payload_bytes: int) -> bytes:
        """Replace Slot A with a firmware image carrying an unloaded payload; return the image."""
        self._install_standard_disk(emu)
        fw = make_image.build_firmware_image(
            [make_image.LoadSegment(SLOT_A_ENTRY, b"\x00\xBF\x00\xBF" + b"SLOTA_OK", 12)],
            entry_sp=DEFAULT_ENTRY_SP,
            entry_pc=SLOT_A_ENTRY | 1,
            model_id=make_image.MODELS["8gb"],
            build_tag="slot-a-payload",
            payload=bytes((i * 7) & 0xFF for i in range(payload_bytes)),
        )
        emu.put_bytes(PART_USER, SLOT_A_LBA, fw)
        return fw

    def _slot_reads(self, emu: RKNanoDEmulator, first_lba: int) -> list[int]:
        return [
            arg
            for idx, arg in emu.mmc_commands
            if idx == MMC_READ_SINGLE_BLOCK and first_lba <= arg < first_lba + SLOT_SECTORS
        ]

    def test_stage2_reads_and_checks_only_the_boot_range(self):
        emu = RKNanoDEmulator(target_addrs=ALL_TARGETS)
        fw = self._install_payload_slot_a(emu, 64 * 1024)
        boot_size = struct.unpack_from("<I", fw, make_image.IMAGE_BOOT_SIZE_OFFSET)[0]
        boot_sectors = (boot_size + SECTOR_SIZE - 1) // SECTOR_SIZE
        # A damaged payload is the firmware's to find: Stage 2 neither reads nor checks it.
        emu.corrupt(PART_USER, SLOT_A_LBA + boot_sectors + 3, 9)
        self._run_stage2(emu)
        self.assertEqual(jump(SLOT_A_ENTRY), emu.outcome)
        body_crc = struct.unpack_from("<I", fw, IMAGE_BODY_CRC_OFFSET)[0]
        self.assertEqual((BOOT_HANDOFF_MAGIC, body_crc), emu.handoff)
        self.assertEqual(
            list(range(SLOT_A_LBA, SLOT_A_LBA + boot_sectors)), self._slot_reads(emu, SLOT_A_LBA)
        )

        # Damage inside the boot range still fails Slot A's check.
        emu_bad = RKNanoDEmulator(target_addrs=ALL_TARGETS)
        self._install_payload_slot_a(emu_bad, 64 * 1024)
        emu_bad.corrupt(PART_USER, SLOT_A_LBA + 1, 5, xor=0x01)
        self._run_stage2(emu_bad)
        self.assertEqual(jump(SLOT_B_ENTRY), emu_bad.outcome)
        reason = BOOT_HANDOFF_REASON_CRC << BOOT_HANDOFF_REASON_SHIFT
        self.assertEqual(
            BOOT_HANDOFF_MAGIC | BOOT_HANDOFF_SLOT_B | BOOT_HANDOFF_FALLBACK | reason,
            emu_bad.handoff[0],
        )

    def test_large_payload_does_not_slow_the_boot(self):
        # A firmware the size of rippl's (8 MiB, nearly all of it unloaded payload) costs Stage 2
        # one header read plus the boot range, not 16k sector reads.
        emu = RKNanoDEmulator(target_addrs=ALL_TARGETS)
        self._install_payload_slot_a(emu, 8 * 1024 * 1024 - 1024)
        self._run_stage2(emu)
        self.assertEqual(jump(SLOT_A_ENTRY), emu.outcome)
        self.assertEqual(2, len(self._slot_reads(emu, SLOT_A_LBA)))

    def test_info_record_without_slot_a_is_rejected(self):
        # rb_boot_info_valid requires both slots, so a record without Slot A is invalid and a
        # firmware handoff can never report BOOT_HANDOFF_REASON_MISSING. With both copies
        # like that, Stage 2 starts recovery.
        only_b = [
            (BOOT_REGION_SLOT_B, SLOT_B_LBA, SLOT_SECTORS),
            (BOOT_REGION_VOLUME, VOLUME_LBA, SEC_COUNT - VOLUME_LBA),
        ]
        emu = RKNanoDEmulator(target_addrs=ALL_TARGETS)
        self._install_standard_disk(emu)
        emu.put_bytes(PART_BOOT0, BOOT0_INFO_A_SECTOR, make_boot_info(seq=10, regions=only_b))
        emu.put_bytes(PART_BOOT0, BOOT0_INFO_B_SECTOR, make_boot_info(seq=9, regions=only_b))
        self._run_stage2(emu)
        self.assertEqual(jump(RECOVERY_A_ENTRY), emu.outcome)
        self.assertEqual(
            (BOOT_RECOVERY_HANDOFF_MAGIC | BOOT_RECOVERY_HANDOFF_NO_FIRMWARE, 0), emu.handoff
        )

        # One copy without Slot A: Stage 2 uses the other, valid copy and boots Slot A.
        emu_one = RKNanoDEmulator(target_addrs=ALL_TARGETS)
        crc_a, _ = self._install_standard_disk(emu_one)
        emu_one.put_bytes(
            PART_BOOT0, BOOT0_INFO_A_SECTOR, make_boot_info(seq=11, regions=only_b)
        )
        self._run_stage2(emu_one)
        self.assertEqual(jump(SLOT_A_ENTRY), emu_one.outcome)
        self.assertEqual((BOOT_HANDOFF_MAGIC, crc_a), emu_one.handoff)

    def test_transient_read_error_is_retried_without_fallback(self):
        emu = RKNanoDEmulator(
            target_addrs=ALL_TARGETS, read_errors={(PART_USER, SLOT_A_LBA + 1): 1}
        )
        crc_a, _ = self._install_standard_disk(emu)
        self._run_stage2(emu)
        self.assertEqual(jump(SLOT_A_ENTRY), emu.outcome)
        self.assertEqual((BOOT_HANDOFF_MAGIC, crc_a), emu.handoff)
        self.assertEqual({(PART_USER, SLOT_A_LBA + 1): 0}, emu.read_errors)

        emu_rec = RKNanoDEmulator(
            vbus=True,
            adc_value=ADC_MENU,
            target_addrs=ALL_TARGETS,
            read_errors={(PART_BOOT0, BOOT0_COPY_A_SECTOR + 1): 1},
        )
        self._install_standard_disk(emu_rec)
        self._run_stage2(emu_rec)
        self.assertEqual(jump(RECOVERY_A_ENTRY), emu_rec.outcome)
        self.assertEqual(
            (BOOT_RECOVERY_HANDOFF_MAGIC | BOOT_RECOVERY_HANDOFF_MENU_KEY, 0), emu_rec.handoff
        )
        self.assertEqual({(PART_BOOT0, BOOT0_COPY_A_SECTOR + 1): 0}, emu_rec.read_errors)

    def test_stage2_sets_own_stack_whatever_sp_the_rom_leaves(self):
        main_addr = make_fault_tests.parse_elf32_symbols(self.stage2_elf)["stage2_main"]
        reset_vec = vector(self.stage2_rom_bytes, 1)
        for rom_sp in (ROM_INITIAL_SP, ROM_PRIV_RAM + 0x10, 0x0309F000):
            with self.subTest(sp=hex(rom_sp)):
                emu = RKNanoDEmulator(target_addrs=FIRMWARE_TARGETS, probe_addr=main_addr)
                self._install_standard_disk(emu)
                emu.mu.mem_write(SRAM_BASE, self.stage2_rom_bytes)
                emu.mu.reg_write(UC_ARM_REG_SP, rom_sp)
                self._start(emu, reset_vec, 4_000_000)
                self.assertEqual(jump(SLOT_A_ENTRY), emu.outcome)
                self.assertEqual(b"SLOTA_OK", bytes(emu.mu.mem_read(SLOT_A_ENTRY + 4, 8)))
                self.assertEqual(STAGE2_STACK_TOP, emu.probe_sp)

    def test_both_slots_corrupt_falls_back_to_recovery_copy_a(self):
        emu = RKNanoDEmulator(target_addrs=ALL_TARGETS)
        self._install_standard_disk(emu)
        emu.sectors[PART_USER][SLOT_A_LBA] = bytes(SECTOR_SIZE)
        emu.sectors[PART_USER][SLOT_B_LBA] = bytes(SECTOR_SIZE)
        self._run_stage2(emu)

        self.assertEqual(jump(RECOVERY_A_ENTRY), emu.outcome)
        self.assertEqual(
            (BOOT_RECOVERY_HANDOFF_MAGIC | BOOT_RECOVERY_HANDOFF_NO_FIRMWARE, 0), emu.handoff
        )
        self.assertEqual(PART_USER, emu.emmc_part)  # back on the user area before handoff

    def test_corrupt_recovery_copy_a_falls_back_to_copy_b_then_maskrom(self):
        # Copy A damaged -> boots Copy B (Menu key held).
        targets = (RECOVERY_A_ENTRY, RECOVERY_B_ENTRY)
        emu = RKNanoDEmulator(vbus=True, adc_value=ADC_MENU, target_addrs=targets)
        self._install_standard_disk(emu)
        emu.sectors[PART_BOOT0][BOOT0_COPY_A_SECTOR + 1] = bytes(SECTOR_SIZE)
        self._run_stage2(emu)
        self.assertEqual(jump(RECOVERY_B_ENTRY), emu.outcome)
        self.assertEqual(
            (BOOT_RECOVERY_HANDOFF_MAGIC | BOOT_RECOVERY_HANDOFF_MENU_KEY, 0), emu.handoff
        )

        # Both copies damaged -> jumps to ROM maskrom.
        emu2 = RKNanoDEmulator(vbus=True, adc_value=ADC_MENU, target_addrs=targets)
        self._install_standard_disk(emu2)
        emu2.sectors[PART_BOOT0][BOOT0_COPY_A_SECTOR + 1] = bytes(SECTOR_SIZE)
        emu2.sectors[PART_BOOT0][BOOT0_COPY_B_SECTOR + 1] = bytes(SECTOR_SIZE)
        self._run_stage2(emu2)
        self.assertEqual("maskrom", emu2.outcome)
        self.assertEqual(ROM_INITIAL_SP, emu2.outcome_sp)

    def test_key_left_with_usb_jumps_to_maskrom_without_touching_emmc(self):
        emu = RKNanoDEmulator(vbus=True, power_key=False, adc_value=ADC_LEFT)
        # Pre-poison boot ROM private RAM to check that stage2_jump_maskrom initialises it.
        emu.mu.mem_write(ROM_PRIV_RAM, b"\xAA" * ROM_PRIV_RAM_BYTES)
        self._run_stage2(emu)
        self.assertEqual("maskrom", emu.outcome)
        self.assertEqual(0, emu.emmc_accesses)
        self.assertTrue(emu.wdt_in_reset)
        self.assertEqual(WDT_CR_STOP, emu.wdt_cr)
        # The shortcut runs on the first key read, before the ADC set-up, the clock switch and
        # the watchdog start.
        self.assertEqual(9, emu.conversions)
        self.assertEqual(0, emu.vref_con_writes)
        self.assertEqual(0, emu.cru_pll_con0)
        self.assertEqual(0, emu.cru_mode_con & 1)
        self.assertEqual(0, emu.wdt_torr)
        self._assert_boot_rom_state_reset(emu)

    def test_key_read_needs_five_of_eight_readings(self):
        # With USB, Stage 2 reads the keys twice: first for any key below Menu (maskrom), then,
        # after the ADC set-up, for ◀ (maskrom) and Menu (recovery). Each read discards one
        # conversion, then takes 8 readings.
        r, left, menu = ADC_RELEASED, ADC_LEFT, ADC_MENU
        idle = [r] * 9
        low_menu = ADC_MENU_MIN - 1
        cases = [
            # (conversions, expected outcome, conversions taken)
            ([r, left, r, left, r, left, r, left, left], "maskrom", 9),  # 3 glitches
            ([r] + [left] * 4 + [r] * 4 + idle, jump(SLOT_A_ENTRY), 18),  # only 4 of 8
            (idle + [r, menu, r, menu, menu, r, menu, r, menu], jump(RECOVERY_A_ENTRY), 18),
            (idle + [r] + [menu] * 4 + [r] * 4, jump(SLOT_A_ENTRY), 18),
            ([r] + [menu] * 8 + idle, jump(SLOT_A_ENTRY), 18),  # Menu counts only after
            # In the second read only ◀ means maskrom: ▶, Play and a low Menu do not.
            (idle + [r] + [left] * 8, "maskrom", 18),
            (idle + [r] + [ADC_LEFT_MAX] * 8, "maskrom", 18),
            (idle + [r, left, r, left, r, left, r, left, r], jump(SLOT_A_ENTRY), 18),  # 4 of 8
            (idle + [r] + [ADC_LEFT_MAX + 1] * 8, jump(SLOT_A_ENTRY), 18),
            (idle + [r] + [ADC_PLAY] * 8, jump(SLOT_A_ENTRY), 18),
            (idle + [r] + [low_menu] * 8, jump(SLOT_A_ENTRY), 18),
            ([r] + [ADC_PLAY] * 8, "maskrom", 9),  # the first read takes any key below Menu
            ([r] + [low_menu] * 8, "maskrom", 9),
        ]
        for readings, expected, conversions in cases:
            with self.subTest(readings=readings):
                emu = RKNanoDEmulator(vbus=True, adc_values=readings, target_addrs=ALL_TARGETS)
                self._install_standard_disk(emu)
                self._run_stage2(emu)
                self.assertEqual(expected, emu.outcome)
                self.assertEqual(conversions, emu.conversions)
                # The ADC is set up between the two reads, never before the first.
                self.assertEqual(9 if conversions == 18 else None, emu.vref_con_conversions)
                if conversions == 18:
                    self.assertEqual(GRF_VREF_SETUP, emu.vref_con_value)

    def test_without_usb_left_does_nothing_and_only_menu_is_read(self):
        emu = RKNanoDEmulator(
            vbus=False, power_key=True, adc_value=ADC_LEFT, target_addrs=ALL_TARGETS
        )
        self._install_standard_disk(emu)
        self._run_stage2(emu)
        self.assertEqual(jump(SLOT_A_ENTRY), emu.outcome)
        self.assertEqual(9, emu.conversions)

    def test_pmu_update_handoff_clears_register_and_enters_recovery(self):
        emu = RKNanoDEmulator(pmu_handoff=BOOT_PMU_MAGIC_UPDATE, target_addrs=ALL_TARGETS)
        self._install_standard_disk(emu)
        self._run_stage2(emu)
        self.assertEqual(jump(RECOVERY_A_ENTRY), emu.outcome)
        self.assertEqual(0, emu.pmu_handoff)
        self.assertEqual(
            (BOOT_RECOVERY_HANDOFF_MAGIC | BOOT_RECOVERY_HANDOFF_FIRMWARE_ASKED, 0), emu.handoff
        )

    def test_menu_key_wins_over_a_firmware_update_request(self):
        emu = RKNanoDEmulator(
            vbus=True,
            adc_value=ADC_MENU,
            pmu_handoff=BOOT_PMU_MAGIC_UPDATE,
            target_addrs=ALL_TARGETS,
        )
        self._install_standard_disk(emu)
        self._run_stage2(emu)
        self.assertEqual(jump(RECOVERY_A_ENTRY), emu.outcome)
        self.assertEqual(
            (BOOT_RECOVERY_HANDOFF_MAGIC | BOOT_RECOVERY_HANDOFF_MENU_KEY, 0), emu.handoff
        )

    def test_retired_alt_slot_handoff_is_ignored(self):
        emu = RKNanoDEmulator(pmu_handoff=RETIRED_PMU_MAGIC_RA, target_addrs=ALL_TARGETS)
        crc_a, _ = self._install_standard_disk(emu)
        self._run_stage2(emu)
        self.assertEqual(jump(SLOT_A_ENTRY), emu.outcome)
        self.assertEqual((BOOT_HANDOFF_MAGIC, crc_a), emu.handoff)

    def test_boot1_is_left_to_the_firmware(self):
        # Neither a start nor recovery's looks at boot1, whatever the firmware keeps there.
        for extra, outcome in (({}, SLOT_A_ENTRY), ({"adc_value": ADC_MENU}, RECOVERY_A_ENTRY)):
            emu = RKNanoDEmulator(target_addrs=ALL_TARGETS, **extra)
            self._install_standard_disk(emu)
            self._run_stage2(emu)
            self.assertEqual(jump(outcome), emu.outcome)
            selected = [
                (arg >> 8) & 0x7
                for idx, arg in emu.mmc_commands
                if idx == MMC_SWITCH and (arg >> 16) & 0xFF == EXT_CSD_PARTITION_CONFIG
            ]
            self.assertNotIn(PART_BOOT1, selected)

    def test_both_boot0_info_corrupt_enters_recovery(self):
        emu = RKNanoDEmulator(target_addrs=(SLOT_A_ENTRY, SLOT_B_ENTRY, RECOVERY_A_ENTRY))
        self._install_standard_disk(emu)
        emu.sectors[PART_BOOT0][BOOT0_INFO_A_SECTOR] = bytes(SECTOR_SIZE)
        emu.sectors[PART_BOOT0][BOOT0_INFO_B_SECTOR] = bytes(SECTOR_SIZE)
        self._run_stage2(emu)
        self.assertEqual(jump(RECOVERY_A_ENTRY), emu.outcome)
        self.assertEqual(
            (BOOT_RECOVERY_HANDOFF_MAGIC | BOOT_RECOVERY_HANDOFF_NO_FIRMWARE, 0), emu.handoff
        )

    def test_stage2_self_crc_failure_jumps_directly_to_maskrom(self):
        corrupted = bytearray(self.stage2_rom_bytes)
        corrupted[0x500] ^= 0x01
        emu = RKNanoDEmulator()
        self._run_stage2(emu, stage2_bytes=bytes(corrupted))
        self.assertEqual("maskrom", emu.outcome)
        self.assertEqual(0, emu.emmc_accesses)

    def test_stage2_body_size_must_cover_the_whole_image(self):
        # A header that claims a short body, with a CRC over only that prefix, leaves the rest
        # of Stage 2 unchecked; Stage 2 must refuse it and go to maskrom.
        image = bytearray(self.stage2_rom_bytes)
        off = idb_layout.STAGE2_HEADER_OFFSET
        short = off + 12
        struct.pack_into("<II", image, off + 4, short, 0)
        struct.pack_into("<I", image, off + 8, crc32_ieee(bytes(image[:short])))
        emu = RKNanoDEmulator()
        self._run_stage2(emu, stage2_bytes=bytes(image))
        self.assertEqual("maskrom", emu.outcome)
        self.assertEqual(0, emu.emmc_accesses)

    def test_emmc_command_error_or_stuck_controller_goes_to_maskrom(self):
        for case in ("broken", "timeout"):
            with self.subTest(case=case):
                emu = RKNanoDEmulator(
                    emmc_broken=case == "broken", emmc_timeout=case == "timeout"
                )
                self._run_stage2(emu)
                self.assertEqual("maskrom", emu.outcome)

    def test_unconfirmed_bus_width_switch_falls_back_to_1bit(self):
        emu = RKNanoDEmulator(width_switch_never_ready=True, target_addrs=FIRMWARE_TARGETS)
        self._install_standard_disk(emu)
        self._run_stage2(emu, count=40_000_000)
        self.assertEqual(jump(SLOT_A_ENTRY), emu.outcome)
        self.assertEqual(3, emu.width_switches)
        self.assertNotIn(1 << 16, emu.ctype_writes)
        self.assertEqual(0, emu.ctype_writes[-1])

        ok = RKNanoDEmulator(target_addrs=FIRMWARE_TARGETS)
        self._install_standard_disk(ok)
        self._run_stage2(ok)
        self.assertEqual(1, ok.width_switches)
        self.assertEqual(1 << 16, ok.ctype_writes[-1])

    def test_card_stuck_busy_after_cmd1_ends_in_maskrom_via_systick(self):
        emu = RKNanoDEmulator(vbus=True, busy_after_cmd1=True)
        self._install_standard_disk(emu)
        self._run_stage2(emu, count=3_000_000)
        self.assertIsNone(emu.outcome)
        self.assertTrue(emu.card_busy)
        self.assertEqual(PART_USER, emu.emmc_part)
        self.assertEqual(SYSTICK_CTRL_START, emu.read_u32(SYSTICK_CTRL))
        ticks = self._systick_until_maskrom(emu, self.stage2_rom_bytes)
        self.assertEqual(SYSTICK_TIMEOUT_TICKS, ticks)
        self.assertEqual("maskrom", emu.outcome)

    def test_stage2_systick_timeout_jumps_to_maskrom(self):
        # On battery (vbus=False): the SysTick failsafe is NOT armed.
        emu_bat = RKNanoDEmulator(vbus=False)
        self._run_stage2(emu_bat, count=10_000)
        self.assertEqual(0, emu_bat.read_u32(SYSTICK_CTRL))

        # On USB (vbus=True): SysTick arms before the key read with the 24 MHz count and, on
        # expiry, redirects the Thread-mode return PC to ROM maskrom.
        emu = RKNanoDEmulator(vbus=True)
        self._run_stage2(emu, count=16_000)  # still inside the key read
        self.assertEqual(SYSTICK_CTRL_START, emu.read_u32(SYSTICK_CTRL))
        self.assertFalse(emu.clock_or_wdt_touched)
        ticks = self._systick_until_maskrom(emu, self.stage2_rom_bytes)
        self.assertEqual(SYSTICK_TIMEOUT_TICKS_24MHZ, ticks)
        self.assertEqual("maskrom", emu.outcome)

        # After the switch to 96 MHz (stopped as wdt_start resets the watchdog) the count is
        # rescaled to 64 ticks.
        emu = RKNanoDEmulator(vbus=True, stop_on_write=CRU_WDT_RESET)
        self._install_standard_disk(emu)
        self._run_stage2(emu)
        self.assertIsNone(emu.outcome)
        self.assertEqual(1, emu.cru_mode_con & 1)
        emu.stop_on_write = -1  # let the maskrom jump run to the end
        ticks = self._systick_until_maskrom(emu, self.stage2_rom_bytes)
        self.assertEqual(SYSTICK_TIMEOUT_TICKS, ticks)
        self.assertEqual("maskrom", emu.outcome)
        self.assertEqual(ROM_INITIAL_SP, emu.outcome_sp)

    def test_stage2_fault_exits_handler_mode_to_maskrom(self):
        hardfault_vec = vector(self.stage2_rom_bytes, VECTOR_HARDFAULT)
        self.assertEqual(1, hardfault_vec & 1)

        for label, init_sp in (
            ("normal", FRAME_SP),
            ("code_sram", STAGE2_RUN_ADDR),
            ("stack_overflow", SRAM_BASE - FRAME_BYTES),
        ):
            with self.subTest(case=label):
                emu = RKNanoDEmulator(vbus=True)
                emu.mu.mem_write(STAGE2_RUN_ADDR, self.stage2_rom_bytes)
                emu.mu.mem_write(ROM_PRIV_RAM, b"\xAA" * ROM_PRIV_RAM_BYTES)
                emu.cru_mode_con = 1  # Simulate a fault while running on the 96 MHz PLL
                if init_sp == FRAME_SP:
                    emu.mu.mem_write(init_sp, exception_frame(THREAD_PC))
                emu.mu.reg_write(UC_ARM_REG_SP, init_sp)
                emu.mu.reg_write(UC_ARM_REG_LR, EXC_RETURN_THREAD_MSP)
                emu.mu.reg_write(UC_ARM_REG_XPSR, XPSR_THUMB | VECTOR_HARDFAULT)
                intnos: list[int] = []

                def _on_intr(uc: Uc, intno: int, _ud, out: list[int] = intnos) -> None:
                    out.append(intno)
                    uc.emu_stop()

                hook = emu.mu.hook_add(UC_HOOK_INTR, _on_intr)
                self._start(emu, hardfault_vec, 200)
                emu.mu.hook_del(hook)
                # `bx 0xFFFFFFF9` leaving Handler mode raises Unicorn's EXCP_EXCEPTION_EXIT.
                self.assertEqual([UC_INTR_EXCEPTION_EXIT], intnos)
                self.assertEqual(EXPECTED_FRAME_SP, emu.mu.reg_read(UC_ARM_REG_SP))
                redirected_pc = emu.read_u32(EXPECTED_FRAME_SP + 24)
                redirected_xpsr = emu.read_u32(EXPECTED_FRAME_SP + 28)
                self.assertNotEqual(THREAD_PC, redirected_pc)
                self.assertEqual(XPSR_THUMB, redirected_xpsr)
                # Complete the hardware unstack into Thread mode (IPSR=0) and run to maskrom.
                self._resume_thread_mode(emu, EXPECTED_FRAME_SP, redirected_pc)
                self.assertEqual("maskrom", emu.outcome)
                self.assertEqual(0, emu.mu.reg_read(UC_ARM_REG_XPSR) & 0x1FF)
                self.assertTrue(emu.wdt_in_reset)
                self._assert_boot_rom_state_reset(emu)
                self.assertEqual(ROM_INITIAL_SP, emu.outcome_sp)

        # Nested-IRQ HardFault (EXC_RETURN = 0xFFFFFFF1, bit 3 == 0): must request SYSRESETREQ
        # via SCB->AIRCR rather than attempting an INVPC-triggering return to Thread mode.
        emu_nested = RKNanoDEmulator(vbus=True)
        emu_nested.mu.mem_write(STAGE2_RUN_ADDR, self.stage2_rom_bytes)
        emu_nested.mu.reg_write(UC_ARM_REG_SP, FRAME_SP)
        emu_nested.mu.reg_write(UC_ARM_REG_LR, EXC_RETURN_HANDLER_MSP)
        emu_nested.mu.reg_write(UC_ARM_REG_XPSR, XPSR_THUMB | VECTOR_HARDFAULT)
        self._start(emu_nested, hardfault_vec, 2_000)
        self.assertEqual(AIRCR_SYSRESETREQ, emu_nested.read_u32(SCB_AIRCR))
        self.assertEqual("maskrom", emu_nested.outcome)

    def test_real_recovery_image_boots_from_boot0(self):
        load_addr, entry_sp, entry_pc, body_size, _mem_size = struct.unpack_from(
            "<5I", self.recovery_bin, RECOVERY_LOAD_ADDR_OFFSET
        )
        self.assertEqual(0x03050000, load_addr)
        self.assertEqual(DEFAULT_ENTRY_SP, entry_sp)
        self.assertEqual(1, entry_pc & 1)
        target_pc = entry_pc & ~1

        emu = RKNanoDEmulator(vbus=False, adc_value=ADC_MENU, target_addrs=(target_pc,))
        self._install_standard_disk(emu)
        emu.put_bytes(PART_BOOT0, BOOT0_COPY_A_SECTOR, self.recovery_bin)
        # Pre-poison the .bss tail to check that Stage 2 zeroes it before jumping to recovery.
        bss_probe = load_addr + body_size
        emu.mu.mem_write(bss_probe, b"\xA5" * 64)
        self._run_stage2(emu)

        self.assertEqual(jump(target_pc), emu.outcome)
        self.assertEqual(entry_sp, emu.outcome_sp)
        self.assertEqual(
            self.recovery_bin[SECTOR_SIZE:SECTOR_SIZE + 64], bytes(emu.mu.mem_read(load_addr, 64))
        )
        self.assertEqual(bytes(64), bytes(emu.mu.mem_read(bss_probe, 64)))

    def test_real_ramrun_image_size_and_startup(self):
        self.assertLessEqual(len(self.ramrun_bin), MASKROM_MAX_CODE_BYTES)
        sp, reset_vec = struct.unpack_from("<II", self.ramrun_bin, 0)
        usb_irq_vec = vector(self.ramrun_bin, 16 + 5)
        self.assertEqual(0x03040000, sp)
        self.assertEqual(1, reset_vec & 1)
        self.assertEqual(1, usb_irq_vec & 1)

        syms = make_fault_tests.parse_elf32_symbols(self.ramrun_elf)
        bss_start, bss_end = syms["__bss_start"], syms["__bss_end"]
        self.assertGreater(bss_end, bss_start)
        emu = RKNanoDEmulator()
        emu.mu.mem_write(SRAM_BASE, self.ramrun_bin)
        emu.mu.mem_write(bss_start, b"\x5A" * (bss_end - bss_start))
        emu.mu.reg_write(UC_ARM_REG_SP, sp)
        emu.mu.emu_start(reset_vec, 0, count=4 * (bss_end - bss_start) + 40_000)
        self.assertEqual(bytes(4), bytes(emu.mu.mem_read(bss_start, 4)))
        self.assertEqual(bytes(4), bytes(emu.mu.mem_read(bss_end - 4, 4)))
        self.assertNotEqual(0, emu.gpio2_data & GPIO2_POWER_HOLD_BIT)
        self.assertNotEqual(0, emu.gpio2_dir & GPIO2_POWER_HOLD_BIT)

    def test_real_maskrom_img_framing_and_jump_to_rom_maskrom(self):
        # Check the RKnanoFW container framing and scatter table, then run MASKROM.IMG.
        self.assertEqual(b"RKnanoFW", self.maskrom_img[0x1F8:0x200])
        fw_size = struct.unpack_from("<I", self.maskrom_img, 0x1F4)[0]
        self.assertEqual(
            self.maskrom_img[:SECTOR_SIZE], self.maskrom_img[fw_size:fw_size + SECTOR_SIZE]
        )
        base, _cap = struct.unpack_from("<II", self.maskrom_img, 0x200)
        self.assertEqual(0x03050000, base)
        row0_src, row0_dst, row0_len, row1_src = struct.unpack_from(
            "<4I", self.maskrom_img, 0x208
        )
        row1_dst, row1_len, _, _ = struct.unpack_from("<4I", self.maskrom_img, 0x218)
        code_off = (row0_src - base) + SECTOR_SIZE
        data_off = (row1_src - base) + SECTOR_SIZE
        code = self.maskrom_img[code_off:code_off + row0_len]
        data = self.maskrom_img[data_off:data_off + row1_len]
        entry_sp, entry_pc = struct.unpack_from("<II", data, 0)
        self.assertEqual(DEFAULT_ENTRY_SP, entry_sp)
        self.assertEqual(0x03050101, entry_pc)

        emu = RKNanoDEmulator(vbus=True)
        emu.cru_mode_con = 1  # Simulate the stock loader's PLL before MASKROM.IMG runs
        emu.mu.mem_write(row0_dst, code)
        emu.mu.mem_write(row1_dst, data)
        emu.mu.reg_write(UC_ARM_REG_SP, entry_sp)
        self._start(emu, entry_pc, 2_000)

        self.assertEqual("maskrom", emu.outcome)
        self.assertEqual(0, emu.emmc_accesses)
        self.assertNotEqual(0, emu.gpio2_data & GPIO2_POWER_HOLD_BIT)
        self._assert_boot_rom_state_reset(emu)
        self.assertEqual(ROM_INITIAL_SP, emu.outcome_sp)

    def test_fault_binaries_bail_out_and_recovery_wrapper_starts_recovery(self):
        bins = make_fault_tests.build_stage2_fault_tests(self.idb_copy, self.stage2_elf)
        self.assertEqual(self.stage2_rom_bytes, bins["stage2_prod.bin"])

        # 1. badcrc -> the self-check jumps straight to maskrom without touching eMMC.
        emu_crc = RKNanoDEmulator(vbus=True)
        self._run_stage2(emu_crc, stage2_bytes=bins["stage2_badcrc_test.bin"])
        self.assertEqual("maskrom", emu_crc.outcome)
        self.assertEqual(0, emu_crc.emmc_accesses)

        # 2. badboot0 -> holding Menu fails both recovery copies and jumps to maskrom.
        emu_b0 = RKNanoDEmulator(vbus=True, adc_value=ADC_MENU)
        self._install_standard_disk(emu_b0)
        self._run_stage2(emu_b0, stage2_bytes=bins["stage2_badboot0_test.bin"])
        self.assertEqual("maskrom", emu_b0.outcome)

        # 3. hang -> passes the key read, reaches 96 MHz, the watchdog and the self-CRC,
        #    spins at rb_emmc_init, then 64 SysTick ticks -> maskrom (before the watchdog).
        emu_hang = RKNanoDEmulator(vbus=True)
        self._run_stage2(emu_hang, stage2_bytes=bins["stage2_hang_test.bin"], count=3_000_000)
        self.assertIsNone(emu_hang.outcome)
        self.assertEqual(1, emu_hang.cru_mode_con & 1)
        self.assertEqual(WDT_CR_RUN, emu_hang.wdt_cr)  # watchdog running while hung
        self.assertEqual(0, emu_hang.emmc_accesses)
        self.assertEqual(
            SYSTICK_TIMEOUT_TICKS,
            self._systick_until_maskrom(emu_hang, bins["stage2_hang_test.bin"]),
        )
        self.assertEqual("maskrom", emu_hang.outcome)

        # 4. fault -> hits udf #0 in read_key_adc, the first thing Stage 2 does (before the
        #    clock switch and the watchdog). A HardFault on a real Cortex-M3; Unicorn reports
        #    an invalid instruction.
        emu_flt = RKNanoDEmulator(vbus=True)
        with self.assertRaises(UcError) as ctx:
            self._run_stage2(emu_flt, stage2_bytes=bins["stage2_fault_test.bin"], count=300_000)
        self.assertEqual(UC_ERR_INSN_INVALID, ctx.exception.errno)
        self.assert_emmc_read_only(emu_flt)
        self.assertFalse(emu_flt.clock_or_wdt_touched)

        # 5. recovery_prod_ramrun.bin -> copies production recovery_8gb.bin to its load
        #    address and jumps to its entry point.
        load_addr, entry_sp, entry_pc, body_size, _ = struct.unpack_from(
            "<5I", self.recovery_bin, RECOVERY_LOAD_ADDR_OFFSET
        )
        wrapped = make_fault_tests.build_recovery_ramrun_wrapper(self.recovery_bin)
        self.assertLessEqual(len(wrapped), MASKROM_MAX_CODE_BYTES)
        emu_rec = RKNanoDEmulator(vbus=True, target_addrs=(entry_pc & ~1,))
        emu_rec.mu.mem_write(SRAM_BASE, wrapped)
        w_sp, w_reset = struct.unpack_from("<II", wrapped, 0)
        emu_rec.mu.reg_write(UC_ARM_REG_SP, w_sp)
        self._start(emu_rec, w_reset, 200_000)
        self.assertEqual(jump(entry_pc & ~1), emu_rec.outcome)
        self.assertEqual(entry_sp, emu_rec.outcome_sp)
        body = self.recovery_bin[SECTOR_SIZE:SECTOR_SIZE + body_size]
        self.assertEqual(body[:64], bytes(emu_rec.mu.mem_read(load_addr, 64)))
        self.assertEqual(
            body[-64:], bytes(emu_rec.mu.mem_read(load_addr + body_size - 64, 64))
        )

    def test_key_adc_sweep_selects_maskrom_recovery_or_slot_a(self):
        for vbus in (False, True):
            for power_key in (False, True):
                for adc_val in (
                    0,
                    69,
                    120,
                    260,
                    ADC_MENU_MIN - 1,
                    ADC_MENU_MIN,
                    ADC_MENU,
                    ADC_MENU_MAX,
                    ADC_MENU_MAX + 1,
                    500,
                    ADC_RELEASED,
                ):
                    with self.subTest(vbus=vbus, power_key=power_key, adc=adc_val):
                        emu = RKNanoDEmulator(
                            vbus=vbus,
                            power_key=power_key,
                            adc_value=adc_val,
                            target_addrs=ALL_TARGETS,
                        )
                        self._install_standard_disk(emu)
                        self._run_stage2(emu)
                        if vbus and adc_val < ADC_MENU_MIN:
                            self.assertEqual("maskrom", emu.outcome)
                            self.assertEqual(0, emu.emmc_accesses)
                        elif ADC_MENU_MIN <= adc_val <= ADC_MENU_MAX:
                            self.assertEqual(jump(RECOVERY_A_ENTRY), emu.outcome)
                        else:
                            self.assertEqual(jump(SLOT_A_ENTRY), emu.outcome)

    def test_fault_injection_boots_exactly_the_first_intact_image(self):
        # Corrupt combinations across the boot0 info records, its recovery copies and
        # the firmware slots: (partition, lba, byte offset) and the one right outcome. A bad
        # info copy falls back to the other; a bad image falls to the next in boot order.
        slots_and_rec_a = [
            (PART_USER, SLOT_A_LBA, 4),
            (PART_USER, SLOT_B_LBA, 4),
            (PART_BOOT0, BOOT0_COPY_A_SECTOR, 8),
        ]
        fault_cases = [
            ([(PART_BOOT0, BOOT0_INFO_A_SECTOR, 0)], jump(SLOT_A_ENTRY)),
            ([(PART_BOOT0, BOOT0_INFO_B_SECTOR, 12)], jump(SLOT_A_ENTRY)),
            (
                [(PART_BOOT0, BOOT0_INFO_A_SECTOR, 0), (PART_BOOT0, BOOT0_INFO_B_SECTOR, 0)],
                jump(RECOVERY_A_ENTRY),
            ),
            ([(PART_USER, SLOT_A_LBA, 4)], jump(SLOT_B_ENTRY)),
            ([(PART_USER, SLOT_A_LBA, 4), (PART_USER, SLOT_B_LBA, 4)], jump(RECOVERY_A_ENTRY)),
            (slots_and_rec_a, jump(RECOVERY_B_ENTRY)),
            (slots_and_rec_a + [(PART_BOOT0, BOOT0_COPY_B_SECTOR, 8)], "maskrom"),
            (
                # Body bytes, not headers (the test recovery body is 8 bytes long).
                [
                    (PART_USER, SLOT_A_LBA + 1, 4),
                    (PART_USER, SLOT_B_LBA + 1, 4),
                    (PART_BOOT0, BOOT0_COPY_A_SECTOR + 1, 4),
                    (PART_BOOT0, BOOT0_COPY_B_SECTOR + 1, 4),
                ],
                "maskrom",
            ),
        ]
        for mutations, expected in fault_cases:
            with self.subTest(mutations=mutations):
                emu = RKNanoDEmulator(target_addrs=ALL_TARGETS)
                self._install_standard_disk(emu)
                for part, lba, byte_off in mutations:
                    emu.corrupt(part, lba, byte_off)
                self._run_stage2(emu)
                self.assertEqual(expected, emu.outcome)
                self._assert_reason_not_missing(emu)


if __name__ == "__main__":
    unittest.main()
