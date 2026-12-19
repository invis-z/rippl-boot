/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_RKNANOD_EMMC_INTERNAL_H
#define RB_RKNANOD_EMMC_INTERNAL_H

#include "rknanod_emmc.h"
#include "rknanod_regs.h"

#include <stdbool.h>
#include <stdint.h>

#define RB_DWMMC_CMD_START (1u << 31)
#define RB_DWMMC_CMD_USE_HOLD (1u << 29)
#define RB_MMC_R1_ERR_MASK 0xFDF90080u
#define RB_MMC_OCR_READY (1u << 31)
#define RB_MMC_OCR_SECTOR_MODE (1u << 30)

/* R1 CURRENT_STATE (bits 12:9) */
#define RB_MMC_R1_STATE(r1) (((r1) >> 9) & 0xFu)

/* CMD6 SWITCH argument: write one EXT_CSD byte (access mode 3 = write byte) */
#define RB_MMC_SWITCH_ARG(index, value)                                                            \
    ((3u << 24) | ((uint32_t)(index) << 16) | ((uint32_t)(value) << 8))

enum {
    RB_EMMC_POLL_SHORT = 40000u,
    RB_EMMC_POLL_CMD = 400000u,
    RB_EMMC_POLL_DATA = 800000u,
    RB_EMMC_POLL_BUSY_ROUNDS = 60u, /* 60 x 400k polls (~2.5+ s @ 96 MHz) for eMMC program/GC */
    RB_EMMC_POLL_READY = 20000u,

    RB_DWMMC_CTRL_FIFO_RESET = 0x2u,
    RB_DWMMC_CTRL_RESET_ALL = 0x7u, /* controller, FIFO and DMA reset */
    RB_DWMMC_CMD_UPDATE_CLK = 1u << 21,
    RB_DWMMC_CMD_INIT_SEQ = 1u << 15,
    RB_DWMMC_CMD_STOP_ABORT = 1u << 14,
    RB_DWMMC_CMD_WAIT_PRVDATA = 1u << 13,
    RB_DWMMC_CMD_WRITE_DIR = 1u << 10,
    RB_DWMMC_CMD_DATA_EXPECTED = 1u << 9,
    RB_DWMMC_CMD_CHECK_CRC = 1u << 8,
    RB_DWMMC_CMD_LONG_RESP = 1u << 7,
    RB_DWMMC_CMD_RESP_EXP = 1u << 6,
    RB_DWMMC_CMD_INDEX_MASK = 0x3Fu,

    RB_DWMMC_RINT_CD = 1u << 2,
    RB_DWMMC_RINT_DTO = 1u << 3,
    RB_DWMMC_RINT_RCRC = 1u << 6,
    /* RE(1) | RCRC(6) | DCRC(7) | RTO(8) | DRTO(9) | HTO(10) |
     * FRUN(11) | HLE(12) | SBE(13) | EBE(15) */
    RB_DWMMC_RINT_ERR_MASK = 0xBFC2u,
    /* The command's own errors, RE | RCRC | RTO | HLE: all that count for a stop */
    RB_DWMMC_RINT_CMD_ERR_MASK = 0x1142u,

    RB_DWMMC_STATUS_FIFO_EMPTY = 1u << 2,
    RB_DWMMC_STATUS_FIFO_FULL = 1u << 3,
    RB_DWMMC_STATUS_DATA_BUSY = 1u << 9,

    /* eMMC (JESD84) command indices */
    RB_MMC_GO_IDLE = 0u,
    RB_MMC_SEND_OP_COND = 1u,
    RB_MMC_ALL_SEND_CID = 2u,
    RB_MMC_SET_REL_ADDR = 3u,
    RB_MMC_SWITCH = 6u,
    RB_MMC_SELECT_CARD = 7u,
    RB_MMC_SEND_EXT_CSD = 8u,
    RB_MMC_STOP_TRANSMISSION = 12u,
    RB_MMC_SEND_STATUS = 13u,
    RB_MMC_SET_BLOCKLEN = 16u,
    RB_MMC_READ_SINGLE = 17u,
    RB_MMC_READ_MULTIPLE = 18u,
    RB_MMC_WRITE_SINGLE = 24u,

    RB_MMC_RCA_ARG = 0x00010000u,
    RB_MMC_OCR_HCS = 0x40FF8000u,
    RB_MMC_STATUS_READY = 1u << 8,
    RB_MMC_STATE_TRAN = 4u,
    RB_MMC_STATE_DATA = 5u,
    RB_MMC_STATE_RCV = 6u,

    /* EXT_CSD byte indices */
    RB_EXT_CSD_PARTITION_CONFIG = 179u,
    RB_EXT_CSD_BUS_WIDTH = 183u,
    RB_EXT_CSD_SEC_COUNT = 212u, /* 4 bytes, little-endian */
    RB_EXT_CSD_BOOT_SIZE_MULT = 226u,
    RB_EXT_CSD_BUS_WIDTH_8BIT = 2u
};

static inline bool rb_emmc_wait_clear(uint32_t addr, uint32_t mask, uint32_t limit)
{
    for (uint32_t i = 0u; i < limit; i++) {
        if ((rb_reg_read(addr) & mask) == 0u) {
            return true;
        }
    }
    return false;
}

/*
 * The poll limits and spin counts are sized for 96 MHz. Recovery, which runs Core 0 at 200 MHz,
 * is built with RB_EMMC_SCALE_WITH_CLOCK and multiplies them by this to wait as long (1 at
 * 96 MHz and below, so also on its crystal fallback). Stage 2 and RAM-run never run faster than
 * 96 MHz: for them it is the constant 1, and they carry no clock arithmetic here.
 */
#if defined(RB_EMMC_SCALE_WITH_CLOCK) && RB_EMMC_SCALE_WITH_CLOCK
static inline uint32_t rb_emmc_poll_scale(void)
{
    uint32_t khz = rb_core_khz();
    return khz > 96000u ? (khz + 95999u) / 96000u : 1u;
}
#else
static inline uint32_t rb_emmc_poll_scale(void)
{
    return 1u;
}
#endif

/* Wait for a controller bit that clears by itself (a reset, or CMD.START taken). */
static inline bool rb_emmc_wait_clear_short(uint32_t addr, uint32_t mask)
{
    return rb_emmc_wait_clear(addr, mask, RB_EMMC_POLL_SHORT * rb_emmc_poll_scale());
}

/* Wait for DAT0 busy to clear with periodic watchdog kicks (~2.5+ s budget at 96 MHz). */
static inline bool rb_emmc_wait_not_busy(void)
{
    uint32_t rounds = RB_EMMC_POLL_BUSY_ROUNDS * rb_emmc_poll_scale();
    for (uint32_t r = 0u; r < rounds; r++) {
        rb_wdt_kick();
        if (rb_emmc_wait_clear(RB_DWMMC_STATUS, RB_DWMMC_STATUS_DATA_BUSY, RB_EMMC_POLL_CMD)) {
            return true;
        }
    }
    return false;
}

enum {
    RB_EMMC_PART_UNKNOWN = 0xFFu
};

/* Return the current hardware partition (RbEmmcPart), or RB_EMMC_PART_UNKNOWN before a
 * successful init or after a failed switch. */
uint8_t rb_emmc_current_part(void);

/* Return eMMC user-area sector count from EXT_CSD SEC_COUNT (0 if uninitialised). */
uint32_t rb_emmc_user_sectors(void);

/* Poll CMD13 until the card is READY_FOR_DATA in TRAN state with no R1 error bits. */
bool rb_emmc_wait_ready(void);

/* After a failed data command: reset the controller, stop a card left in DATA/RCV with CMD12,
 * and wait for TRAN. */
bool rb_emmc_recover_after_error(void);

#endif
