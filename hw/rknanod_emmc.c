/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rknanod_emmc.h"

#include "rippl_boot/boot_abi.h"
#include "rknanod_emmc_internal.h"

#include <stddef.h>

enum {
    POLL_OP_COND = 4000u,
    INIT_ATTEMPTS = 3u
};

typedef enum EmmcInitResult {
    EMMC_INIT_OK = 0,
    EMMC_INIT_FAILED,
    EMMC_INIT_WIDTH_UNKNOWN
} EmmcInitResult;

static uint8_t current_part = RB_EMMC_PART_UNKNOWN;
static uint8_t saved_part_cfg = 0u; /* Upper bits [7:3] of EXT_CSD[179] PARTITION_CONFIG */
static uint32_t user_part_sectors = 0u;
static uint32_t boot_part_sectors = 0u;

static void emmc_spin(uint32_t loops)
{
    loops *= rb_emmc_poll_scale();
    for (volatile uint32_t i = 0u; i < loops; i++) {
        __asm__ volatile("nop");
    }
}

static bool dwmmc_update_clock(void)
{
    rb_reg_write(RB_DWMMC_CMDARG, 0u);
    rb_reg_write(RB_DWMMC_CMD,
                 RB_DWMMC_CMD_START | RB_DWMMC_CMD_UPDATE_CLK | RB_DWMMC_CMD_WAIT_PRVDATA);
    return rb_emmc_wait_clear_short(RB_DWMMC_CMD, RB_DWMMC_CMD_START);
}

static bool dwmmc_set_clock(uint32_t div)
{
    rb_reg_write(RB_DWMMC_CLKENA, 0u);
    if (!dwmmc_update_clock()) {
        return false;
    }
    rb_reg_write(RB_DWMMC_CLKDIV, div);
    rb_reg_write(RB_DWMMC_CLKSRC, 0u);
    if (!dwmmc_update_clock()) {
        return false;
    }
    rb_reg_write(RB_DWMMC_CLKENA, 0x00010001u);
    return dwmmc_update_clock();
}

/*
 * Send a command at once and wait for its response. dwmmc_cmd() is the usual way in. This alone
 * is for a command that has to go out while the card may still be sending or holding DAT0, as
 * Linux dw_mmc sends a status or a stop: without waiting for DAT0 first and without
 * WAIT_PRVDATA, which would hold a stop back behind the very transfer it is there to end.
 */
static bool dwmmc_send(uint32_t index, uint32_t arg, uint32_t flags, uint32_t *resp0)
{
    rb_reg_write(RB_DWMMC_RINTSTS, 0xFFFFFFFFu);
    rb_reg_write(RB_DWMMC_CMDARG, arg);
    rb_reg_write(RB_DWMMC_CMD, RB_DWMMC_CMD_START | RB_DWMMC_CMD_USE_HOLD |
                                   (index & RB_DWMMC_CMD_INDEX_MASK) | flags);
    if (!rb_emmc_wait_clear_short(RB_DWMMC_CMD, RB_DWMMC_CMD_START)) {
        return false;
    }
    /* A stop cuts a transfer short, which can raise data-path bits that mean nothing here. */
    uint32_t err_mask = (flags & RB_DWMMC_CMD_STOP_ABORT) != 0u ? RB_DWMMC_RINT_CMD_ERR_MASK
                                                                : RB_DWMMC_RINT_ERR_MASK;
    if ((flags & RB_DWMMC_CMD_CHECK_CRC) == 0u) {
        err_mask &= ~(uint32_t)RB_DWMMC_RINT_RCRC;
    }
    const uint32_t polls = RB_EMMC_POLL_CMD * rb_emmc_poll_scale();
    for (uint32_t i = 0u; i < polls; i++) {
        uint32_t rint = rb_reg_read(RB_DWMMC_RINTSTS);
        if ((rint & RB_DWMMC_RINT_CD) != 0u) {
            if ((rint & err_mask) != 0u) {
                return false;
            }
            if (resp0 != NULL) {
                *resp0 = rb_reg_read(RB_DWMMC_RESP0);
            }
            return true;
        }
    }
    return false;
}

static bool dwmmc_cmd(uint32_t index, uint32_t arg, uint32_t flags, uint32_t *resp0)
{
    if (!rb_emmc_wait_not_busy()) {
        return false;
    }
    return dwmmc_send(index, arg, flags | RB_DWMMC_CMD_WAIT_PRVDATA, resp0);
}

static bool dwmmc_read_blocks(uint32_t cmd_index, uint32_t arg, uint32_t count, uint32_t *dst_words)
{
    if (!rb_emmc_wait_not_busy()) {
        return false;
    }
    rb_reg_write(RB_DWMMC_CTRL, rb_reg_read(RB_DWMMC_CTRL) | RB_DWMMC_CTRL_FIFO_RESET);
    if (!rb_emmc_wait_clear_short(RB_DWMMC_CTRL, RB_DWMMC_CTRL_FIFO_RESET)) {
        return false;
    }
    rb_reg_write(RB_DWMMC_RINTSTS, 0xFFFFFFFFu);
    rb_reg_write(RB_DWMMC_BLKSIZ, BOOT_SECTOR_SIZE);
    rb_reg_write(RB_DWMMC_BYTCNT, count * BOOT_SECTOR_SIZE);
    rb_reg_write(RB_DWMMC_CMDARG, arg);
    rb_reg_write(RB_DWMMC_CMD, RB_DWMMC_CMD_START | RB_DWMMC_CMD_USE_HOLD |
                                   RB_DWMMC_CMD_WAIT_PRVDATA | RB_DWMMC_CMD_DATA_EXPECTED |
                                   RB_DWMMC_CMD_CHECK_CRC | RB_DWMMC_CMD_RESP_EXP |
                                   (cmd_index & RB_DWMMC_CMD_INDEX_MASK));
    if (!rb_emmc_wait_clear_short(RB_DWMMC_CMD, RB_DWMMC_CMD_START)) {
        return false;
    }

    bool cmd_checked = false;
    uint32_t words_read = 0u;
    const uint32_t total_words = count * (BOOT_SECTOR_SIZE / 4u);
    const uint32_t polls = RB_EMMC_POLL_DATA * rb_emmc_poll_scale();
    for (uint32_t iter = 0u; iter < polls * count && words_read < total_words; iter++) {
        uint32_t rint = rb_reg_read(RB_DWMMC_RINTSTS);
        if ((rint & RB_DWMMC_RINT_ERR_MASK) != 0u) {
            return false;
        }
        if (!cmd_checked && (rint & RB_DWMMC_RINT_CD) != 0u) {
            cmd_checked = true;
            if ((rb_reg_read(RB_DWMMC_RESP0) & RB_MMC_R1_ERR_MASK) != 0u) {
                return false;
            }
        }
        while (words_read < total_words &&
               (rb_reg_read(RB_DWMMC_STATUS) & RB_DWMMC_STATUS_FIFO_EMPTY) == 0u) {
            dst_words[words_read++] = rb_reg_read(RB_DWMMC_FIFO);
        }
    }
    if (words_read != total_words) {
        return false;
    }
    for (uint32_t iter = 0u; iter < polls; iter++) {
        uint32_t rint = rb_reg_read(RB_DWMMC_RINTSTS);
        if ((rint & RB_DWMMC_RINT_ERR_MASK) != 0u) {
            return false;
        }
        if (!cmd_checked && (rint & RB_DWMMC_RINT_CD) != 0u) {
            cmd_checked = true;
            if ((rb_reg_read(RB_DWMMC_RESP0) & RB_MMC_R1_ERR_MASK) != 0u) {
                return false;
            }
        }
        if ((rint & RB_DWMMC_RINT_DTO) != 0u) {
            return cmd_checked || (rb_reg_read(RB_DWMMC_RESP0) & RB_MMC_R1_ERR_MASK) == 0u;
        }
    }
    return false;
}

static bool dwmmc_read_one_block(uint32_t cmd_index, uint32_t arg, uint32_t *dst_words)
{
    return dwmmc_read_blocks(cmd_index, arg, 1u, dst_words);
}

/*
 * CMD18 for count sectors, then CMD12 whether or not the read went well, then DAT0 idle. The
 * stop goes out at once (dwmmc_send): the card is still sending, so DAT0 says nothing about busy.
 */
static bool dwmmc_read_run(uint32_t lba, uint32_t count, uint32_t *dst_words)
{
    bool read = dwmmc_read_blocks(RB_MMC_READ_MULTIPLE, lba, count, dst_words);
    bool stopped =
        dwmmc_send(RB_MMC_STOP_TRANSMISSION, 0u,
                   RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC | RB_DWMMC_CMD_STOP_ABORT, NULL) &&
        rb_emmc_wait_not_busy();
    return read && stopped;
}

uint8_t rb_emmc_current_part(void)
{
    return current_part;
}

uint32_t rb_emmc_user_sectors(void)
{
    return user_part_sectors;
}

uint32_t rb_emmc_boot_sectors(void)
{
    return boot_part_sectors;
}

bool rb_emmc_wait_ready(void)
{
    for (uint32_t i = 0u; i < RB_EMMC_POLL_READY; i++) {
        rb_wdt_kick();
        uint32_t st = 0u;
        if (!dwmmc_cmd(RB_MMC_SEND_STATUS, RB_MMC_RCA_ARG,
                       RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC, &st)) {
            return false;
        }
        if ((st & RB_MMC_R1_ERR_MASK) != 0u) {
            return false;
        }
        uint32_t state = RB_MMC_R1_STATE(st);
        if ((st & RB_MMC_STATUS_READY) != 0u && state == RB_MMC_STATE_TRAN) {
            return true;
        }
    }
    return false;
}

bool rb_emmc_recover_after_error(void)
{
    rb_reg_write(RB_DWMMC_CTRL, rb_reg_read(RB_DWMMC_CTRL) | RB_DWMMC_CTRL_RESET_ALL);
    if (!rb_emmc_wait_clear_short(RB_DWMMC_CTRL, RB_DWMMC_CTRL_RESET_ALL)) {
        return false;
    }
    rb_reg_write(RB_DWMMC_RINTSTS, 0xFFFFFFFFu);
    if (!dwmmc_update_clock()) {
        return false;
    }
    /* The card may be stuck mid-transfer with DAT0 low: ask and stop without waiting for it. */
    uint32_t st = 0u;
    bool answered = dwmmc_send(RB_MMC_SEND_STATUS, RB_MMC_RCA_ARG,
                               RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC, &st);
    uint32_t state = RB_MMC_R1_STATE(st);
    /* No answer means the state is not known: stop it then too, as a stuck card is the worse. */
    if (!answered || state == RB_MMC_STATE_DATA || state == RB_MMC_STATE_RCV) {
        (void)dwmmc_send(RB_MMC_STOP_TRANSMISSION, 0u,
                         RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC | RB_DWMMC_CMD_STOP_ABORT,
                         NULL);
        /* A card that was idle after all takes the stop for an illegal command and says so in
         * its next status. Read that off here, so the wait below does not take it for a fault. */
        (void)dwmmc_send(RB_MMC_SEND_STATUS, RB_MMC_RCA_ARG,
                         RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC, NULL);
    }
    return rb_emmc_wait_ready();
}

static EmmcInitResult emmc_init_once(bool bus_8bit, uint32_t *sec_count_out)
{
    current_part = RB_EMMC_PART_UNKNOWN;
    saved_part_cfg = 0u;
    user_part_sectors = 0u;
    boot_part_sectors = 0u;
    rb_wdt_kick();

    /* Open eMMC bus & card clocks, release reset, configure IOMUX for 8-bit eMMC pins. */
    rb_cru_clock_gate(0x19u, true);
    rb_cru_clock_gate(0x6Cu, true);
    rb_cru_soft_reset(0x11u, false);
    rb_reg_write(RB_CRU_EMMC_DIV, 0x9F009F00u);
    rb_reg_write(RB_GRF_EMMC_IOMUX0, 0xFFFF5555u);
    rb_reg_write(RB_GRF_EMMC_IOMUX1, 0x003F0015u);
    rb_reg_write(RB_GRF_EMMC_IOMUX2, 0x00C00040u);
    emmc_spin(1000u);

    rb_reg_write(RB_DWMMC_CTRL, RB_DWMMC_CTRL_RESET_ALL);
    if (!rb_emmc_wait_clear_short(RB_DWMMC_CTRL, RB_DWMMC_CTRL_RESET_ALL)) {
        return EMMC_INIT_FAILED;
    }
    rb_reg_write(RB_DWMMC_INTMASK, 0u);
    rb_reg_write(RB_DWMMC_RINTSTS, 0xFFFFFFFFu);
    rb_reg_write(RB_DWMMC_TMOUT, 0xFFFFFF40u);
    rb_reg_write(RB_DWMMC_FIFOTH, 0x300F0010u);
    rb_reg_write(RB_DWMMC_CTYPE, 0u); /* Start 1-bit for identification */
    if (!dwmmc_set_clock(1u)) {
        return EMMC_INIT_FAILED;
    }

    rb_reg_write(RB_DWMMC_PWREN, 0u);
    emmc_spin(2000u);
    rb_reg_write(RB_DWMMC_PWREN, 1u);
    emmc_spin(4000u);

    /* Sent at once: a card left mid-transfer may hold DAT0 low, and this is what resets it. */
    if (!dwmmc_send(RB_MMC_GO_IDLE, 0u, RB_DWMMC_CMD_INIT_SEQ, NULL)) {
        return EMMC_INIT_FAILED;
    }
    emmc_spin(2000u);

    /* CMD1: poll OCR until eMMC powers up (bounded), requiring sector-addressing mode (HCS). */
    uint32_t ocr = 0u;
    bool ready = false;
    for (uint32_t i = 0u; i < POLL_OP_COND; i++) {
        rb_wdt_kick();
        if (dwmmc_cmd(RB_MMC_SEND_OP_COND, RB_MMC_OCR_HCS, RB_DWMMC_CMD_RESP_EXP, &ocr) &&
            (ocr & RB_MMC_OCR_READY) != 0u) {
            ready = true;
            break;
        }
        emmc_spin(2000u);
    }
    if (!ready || (ocr & RB_MMC_OCR_SECTOR_MODE) == 0u) {
        return EMMC_INIT_FAILED;
    }

    if (!dwmmc_cmd(RB_MMC_ALL_SEND_CID, 0u,
                   RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_LONG_RESP | RB_DWMMC_CMD_CHECK_CRC, NULL)) {
        return EMMC_INIT_FAILED;
    }
    if (!dwmmc_cmd(RB_MMC_SET_REL_ADDR, RB_MMC_RCA_ARG,
                   RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC, NULL)) {
        return EMMC_INIT_FAILED;
    }
    if (!dwmmc_cmd(RB_MMC_SELECT_CARD, RB_MMC_RCA_ARG,
                   RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC, NULL)) {
        return EMMC_INIT_FAILED;
    }
    if (!dwmmc_cmd(RB_MMC_SET_BLOCKLEN, BOOT_SECTOR_SIZE,
                   RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC, NULL)) {
        return EMMC_INIT_FAILED;
    }

    /* Read EXT_CSD (512 B): SEC_COUNT, PARTITION_CONFIG and BOOT_SIZE_MULT. */
    uint32_t ext_csd[BOOT_SECTOR_SIZE / 4u];
    if (!dwmmc_read_one_block(RB_MMC_SEND_EXT_CSD, 0u, ext_csd)) {
        return EMMC_INIT_FAILED;
    }
    uint32_t sec_count = ext_csd[RB_EXT_CSD_SEC_COUNT / 4u];
    if (sec_count == 0u) {
        return EMMC_INIT_FAILED;
    }
    const uint8_t *ext_bytes = (const uint8_t *)ext_csd;
    saved_part_cfg = (uint8_t)(ext_bytes[RB_EXT_CSD_PARTITION_CONFIG] & 0xF8u);
    uint8_t initial_part = (uint8_t)(ext_bytes[RB_EXT_CSD_PARTITION_CONFIG] & 0x07u);
    boot_part_sectors = (uint32_t)ext_bytes[RB_EXT_CSD_BOOT_SIZE_MULT] * 256u; /* 128 KiB units */

    /* Switch to 8-bit bus (CMD6 BUS_WIDTH = 2); an unconfirmed switch leaves the width unknown. */
    if (bus_8bit) {
        if (!dwmmc_cmd(RB_MMC_SWITCH,
                       RB_MMC_SWITCH_ARG(RB_EXT_CSD_BUS_WIDTH, RB_EXT_CSD_BUS_WIDTH_8BIT),
                       RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC, NULL) ||
            !rb_emmc_wait_ready()) {
            return EMMC_INIT_WIDTH_UNKNOWN;
        }
        rb_reg_write(RB_DWMMC_CTYPE, 1u << 16);
    }
    rb_reg_write(RB_DWMMC_CLKENA, 0u);
    if (!dwmmc_update_clock()) {
        return EMMC_INIT_FAILED;
    }
    rb_reg_write(RB_CRU_EMMC_DIV, 0x9F008000u);
    if (!dwmmc_set_clock(0u)) {
        return bus_8bit ? EMMC_INIT_WIDTH_UNKNOWN : EMMC_INIT_FAILED;
    }
    /* Prove the data lines at the final width and clock with one real block read. */
    if (!dwmmc_read_one_block(RB_MMC_SEND_EXT_CSD, 0u, ext_csd)) {
        return bus_8bit ? EMMC_INIT_WIDTH_UNKNOWN : EMMC_INIT_FAILED;
    }

    user_part_sectors = sec_count;
    current_part =
        initial_part <= (uint8_t)RB_EMMC_PART_BOOT1 ? initial_part : (uint8_t)RB_EMMC_PART_UNKNOWN;
    *sec_count_out = sec_count;
    return EMMC_INIT_OK;
}

bool rb_emmc_init(uint32_t *sec_count_out)
{
    if (sec_count_out == NULL) {
        return false;
    }
    for (uint32_t attempt = 0u; attempt < INIT_ATTEMPTS; attempt++) {
        if (emmc_init_once(true, sec_count_out) == EMMC_INIT_OK) {
            return true;
        }
    }
    return emmc_init_once(false, sec_count_out) == EMMC_INIT_OK;
}

bool rb_emmc_select_part(RbEmmcPart part)
{
    /* Not before a good init: saved_part_cfg would be 0 and clear the card's boot settings. */
    if ((uint32_t)part > (uint32_t)RB_EMMC_PART_BOOT1 || user_part_sectors == 0u) {
        return false;
    }
    if (current_part == (uint8_t)part) {
        return true;
    }
    uint32_t access = (uint32_t)part;
    /* CMD6: write EXT_CSD[179] (PARTITION_CONFIG), preserving upper bits [7:3]. */
    uint32_t cfg_val = (uint32_t)saved_part_cfg | access;
    uint32_t arg = RB_MMC_SWITCH_ARG(RB_EXT_CSD_PARTITION_CONFIG, cfg_val);
    if (!dwmmc_cmd(RB_MMC_SWITCH, arg, RB_DWMMC_CMD_RESP_EXP | RB_DWMMC_CMD_CHECK_CRC, NULL) ||
        !rb_emmc_wait_ready()) {
        current_part = RB_EMMC_PART_UNKNOWN;
        return false;
    }
    current_part = (uint8_t)part;
    return true;
}

bool rb_emmc_read_sectors(uint32_t lba, uint32_t count, void *buf)
{
    if (current_part == RB_EMMC_PART_UNKNOWN || buf == NULL || count == 0u ||
        ((uintptr_t)buf & 3u) != 0u || count - 1u > 0xFFFFFFFFu - lba) {
        return false;
    }
    uint32_t part_limit =
        (current_part == (uint8_t)RB_EMMC_PART_USER) ? user_part_sectors : boot_part_sectors;
    if (lba >= part_limit || count > part_limit - lba) {
        return false;
    }
    uint32_t *words = buf;
    for (uint32_t i = 0u; i < count; i++) {
        rb_wdt_kick();
        if (!dwmmc_read_one_block(RB_MMC_READ_SINGLE, lba + i,
                                  words + i * (BOOT_SECTOR_SIZE / 4u))) {
            (void)rb_emmc_recover_after_error();
            return false;
        }
    }
    return true;
}

bool rb_emmc_read_run(uint32_t lba, uint32_t count, void *buf)
{
    if (current_part == RB_EMMC_PART_UNKNOWN || buf == NULL || count == 0u ||
        count > RB_EMMC_RUN_MAX_SECTORS || ((uintptr_t)buf & 3u) != 0u ||
        count - 1u > 0xFFFFFFFFu - lba) {
        return false;
    }
    uint32_t part_limit =
        (current_part == (uint8_t)RB_EMMC_PART_USER) ? user_part_sectors : boot_part_sectors;
    if (lba >= part_limit || count > part_limit - lba) {
        return false;
    }
    rb_wdt_kick();
    if (!dwmmc_read_run(lba, count, buf)) {
        (void)rb_emmc_recover_after_error();
        return false;
    }
    return true;
}
