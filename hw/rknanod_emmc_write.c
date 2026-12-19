/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rknanod_emmc_write.h"

#include "rippl_boot/boot_abi.h"
#include "rknanod_emmc_internal.h"

#include <string.h>

static bool write_one_block_raw(uint32_t lba, const uint32_t *src_words)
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
    rb_reg_write(RB_DWMMC_BYTCNT, BOOT_SECTOR_SIZE);
    rb_reg_write(RB_DWMMC_CMDARG, lba);
    rb_reg_write(RB_DWMMC_CMD, RB_DWMMC_CMD_START | RB_DWMMC_CMD_USE_HOLD |
                                   RB_DWMMC_CMD_WAIT_PRVDATA | RB_DWMMC_CMD_WRITE_DIR |
                                   RB_DWMMC_CMD_DATA_EXPECTED | RB_DWMMC_CMD_CHECK_CRC |
                                   RB_DWMMC_CMD_RESP_EXP | RB_MMC_WRITE_SINGLE);
    if (!rb_emmc_wait_clear_short(RB_DWMMC_CMD, RB_DWMMC_CMD_START)) {
        return false;
    }
    const uint32_t scale = rb_emmc_poll_scale();
    bool cmd_done = false;
    for (uint32_t iter = 0u; iter < RB_EMMC_POLL_CMD * scale; iter++) {
        uint32_t rint = rb_reg_read(RB_DWMMC_RINTSTS);
        if ((rint & RB_DWMMC_RINT_ERR_MASK) != 0u) {
            return false;
        }
        if ((rint & RB_DWMMC_RINT_CD) != 0u) {
            if ((rb_reg_read(RB_DWMMC_RESP0) & RB_MMC_R1_ERR_MASK) != 0u) {
                return false;
            }
            cmd_done = true;
            break;
        }
    }
    if (!cmd_done) {
        return false;
    }

    uint32_t written = 0u;
    const uint32_t total_words = BOOT_SECTOR_SIZE / 4u;
    for (uint32_t iter = 0u; iter < RB_EMMC_POLL_DATA * scale && written < total_words; iter++) {
        uint32_t rint = rb_reg_read(RB_DWMMC_RINTSTS);
        if ((rint & RB_DWMMC_RINT_ERR_MASK) != 0u) {
            return false;
        }
        while (written < total_words &&
               (rb_reg_read(RB_DWMMC_STATUS) & RB_DWMMC_STATUS_FIFO_FULL) == 0u) {
            rb_reg_write(RB_DWMMC_FIFO, src_words[written++]);
        }
    }
    if (written != total_words) {
        return false;
    }
    /* The card programs the block here: the same budget as rb_emmc_wait_not_busy(). */
    for (uint32_t r = 0u; r < RB_EMMC_POLL_BUSY_ROUNDS * scale; r++) {
        rb_wdt_kick();
        for (uint32_t iter = 0u; iter < RB_EMMC_POLL_CMD; iter++) {
            uint32_t rint = rb_reg_read(RB_DWMMC_RINTSTS);
            if ((rint & RB_DWMMC_RINT_ERR_MASK) != 0u) {
                return false;
            }
            if ((rint & RB_DWMMC_RINT_DTO) != 0u) {
                return rb_emmc_wait_ready();
            }
        }
    }
    return false;
}

static bool write_one_block(uint32_t lba, const uint32_t *src_words)
{
    if (write_one_block_raw(lba, src_words)) {
        return true;
    }
    (void)rb_emmc_recover_after_error();
    return false;
}

bool rb_emmc_write_sectors(RbEmmcPart expected_part, uint32_t lba, uint32_t count, const void *buf)
{
    if (buf == NULL || count == 0u || ((uintptr_t)buf & 3u) != 0u ||
        count - 1u > 0xFFFFFFFFu - lba) {
        return false;
    }
    /* Defence in depth: refuse if the caller's expected partition disagrees with the hardware. */
    if ((uint32_t)expected_part > (uint32_t)RB_EMMC_PART_BOOT1 ||
        rb_emmc_current_part() != (uint8_t)expected_part) {
        return false;
    }
    uint32_t part_limit =
        (expected_part == RB_EMMC_PART_USER) ? rb_emmc_user_sectors() : rb_emmc_boot_sectors();
    if (lba >= part_limit || count > part_limit - lba) {
        return false;
    }
#if !defined(RB_ALLOW_IDB_WRITE) || !RB_ALLOW_IDB_WRITE
    /* Defence in depth: recovery builds can never write into the user-area ID block region. */
    if (expected_part == RB_EMMC_PART_USER && lba < BOOT_IDB_RESERVED_END_SECTOR) {
        return false;
    }
#endif
    const uint32_t *words = buf;
    for (uint32_t i = 0u; i < count; i++) {
        rb_wdt_kick();
        if (!write_one_block(lba + i, words + i * (BOOT_SECTOR_SIZE / 4u))) {
            return false;
        }
    }
    return true;
}

void rb_sector_stream_init(RbSectorStream *s, RbEmmcPart part, uint32_t base_lba)
{
    if (s == NULL) {
        return;
    }
    s->part = part;
    s->base_lba = base_lba;
    s->pending_lba = 0xFFFFFFFFu;
    s->pending_count = 0u;
    memset(s->pending_dirty, 0, sizeof(s->pending_dirty));
    s->head_wiped = false;
    s->head_held = false;
}

void rb_sector_stream_reset(RbSectorStream *s)
{
    if (s == NULL) {
        return;
    }
    s->pending_lba = 0xFFFFFFFFu;
    s->pending_count = 0u;
    memset(s->pending_dirty, 0, sizeof(s->pending_dirty));
}

bool rb_sector_stream_flush(RbSectorStream *s)
{
    if (s == NULL) {
        return false;
    }
    if (s->pending_count == 0u) {
        return true;
    }
    if (!rb_emmc_select_part(s->part)) {
        rb_sector_stream_reset(s);
        return false;
    }
    uint8_t rmw_buf[BOOT_SECTOR_SIZE] __attribute__((aligned(4)));
    if (!s->head_wiped) {
        /* Before any of the new image is on the card, the old header goes. */
        memset(rmw_buf, 0, sizeof(rmw_buf));
        if (!rb_emmc_write_sectors(s->part, s->base_lba, 1u, rmw_buf)) {
            rb_sector_stream_reset(s);
            return false;
        }
        s->head_wiped = true;
    }
    if (s->pending_lba == s->base_lba) {
        /* The header is kept back: lay what has come of it over what is held (zeroes at first,
         * as on the card). */
        if (!s->head_held) {
            memset(s->head_buf, 0, sizeof(s->head_buf));
            s->head_held = true;
        }
        for (uint32_t i = 0u; i < BOOT_SECTOR_SIZE; i++) {
            if ((s->pending_dirty[i >> 3] & (uint8_t)(1u << (i & 7u))) != 0u) {
                s->head_buf[i] = s->pending_buf[i];
            }
        }
        rb_sector_stream_reset(s);
        return true;
    }
    const uint8_t *src = s->pending_buf;
    if (s->pending_count < BOOT_SECTOR_SIZE) {
        if (!rb_emmc_read_sectors(s->pending_lba, 1u, rmw_buf)) {
            rb_sector_stream_reset(s);
            return false;
        }
        for (uint32_t i = 0u; i < BOOT_SECTOR_SIZE; i++) {
            if ((s->pending_dirty[i >> 3] & (uint8_t)(1u << (i & 7u))) != 0u) {
                rmw_buf[i] = s->pending_buf[i];
            }
        }
        src = rmw_buf;
    }
    bool ok = rb_emmc_write_sectors(s->part, s->pending_lba, 1u, src);
    rb_sector_stream_reset(s);
    return ok;
}

bool rb_sector_stream_commit(RbSectorStream *s)
{
    if (!rb_sector_stream_flush(s) || !s->head_held) {
        return false;
    }
    s->head_held = false;
    return rb_emmc_select_part(s->part) &&
           rb_emmc_write_sectors(s->part, s->base_lba, 1u, s->head_buf);
}

bool rb_sector_stream_write(RbSectorStream *s, uint32_t offset, const uint8_t *data,
                            uint32_t length)
{
    if (s == NULL || data == NULL || length == 0u || length > 0xFFFFFFFFu - offset) {
        return false;
    }
    while (length > 0u) {
        uint32_t rel_sec = offset / BOOT_SECTOR_SIZE;
        if (rel_sec > 0xFFFFFFFFu - s->base_lba) {
            return false;
        }
        uint32_t lba = s->base_lba + rel_sec;
        uint32_t in_sec = offset % BOOT_SECTOR_SIZE;
        uint32_t chunk = BOOT_SECTOR_SIZE - in_sec;
        if (chunk > length) {
            chunk = length;
        }
        if (s->pending_count != 0u && lba != s->pending_lba && !rb_sector_stream_flush(s)) {
            return false;
        }
        if (s->pending_count == 0u) {
            memset(s->pending_buf, 0, sizeof(s->pending_buf));
            memset(s->pending_dirty, 0, sizeof(s->pending_dirty));
            s->pending_lba = lba;
        }
        for (uint32_t i = 0u; i < chunk; i++) {
            uint32_t pos = in_sec + i;
            s->pending_buf[pos] = data[i];
            uint8_t mask = (uint8_t)(1u << (pos & 7u));
            if ((s->pending_dirty[pos >> 3] & mask) == 0u) {
                s->pending_dirty[pos >> 3] |= mask;
                s->pending_count++;
            }
        }
        if (s->pending_count == BOOT_SECTOR_SIZE && !rb_sector_stream_flush(s)) {
            return false;
        }
        offset += chunk;
        data += chunk;
        length -= chunk;
    }
    return true;
}

#if defined(RB_ALLOW_IDB_WRITE) && RB_ALLOW_IDB_WRITE
bool rb_emmc_write_idb_copies(const uint8_t *copy_bytes, size_t copy_len)
{
    /* Checked before anything is wiped: an unaligned copy would fail after the first header. */
    if (copy_bytes == NULL || copy_len != BOOT_IDB_COPY_SECTORS * BOOT_SECTOR_SIZE ||
        ((uintptr_t)copy_bytes & 3u) != 0u) {
        return false;
    }
    if (!rb_emmc_select_part(RB_EMMC_PART_USER)) {
        return false;
    }
    uint32_t verify_buf[BOOT_SECTOR_SIZE / 4u];
    for (uint32_t copy = 0u; copy < BOOT_IDB_COPIES; copy++) {
        uint32_t base_lba = BOOT_IDB_FIRST_SECTOR + copy * BOOT_IDB_STRIDE_SECTORS;
        /*
         * Zero the header first and write the real one last. Until then the copy has no
         * valid magic, so after a power cut the ROM skips it and boots another copy.
         */
        memset(verify_buf, 0, sizeof(verify_buf));
        if (!rb_emmc_write_sectors(RB_EMMC_PART_USER, base_lba, 1u, verify_buf) ||
            !rb_emmc_write_sectors(RB_EMMC_PART_USER, base_lba + 1u, BOOT_IDB_COPY_SECTORS - 1u,
                                   copy_bytes + BOOT_SECTOR_SIZE) ||
            !rb_emmc_write_sectors(RB_EMMC_PART_USER, base_lba, 1u, copy_bytes)) {
            return false;
        }
        /* Read back and verify every sector of this copy before touching the next copy. */
        for (uint32_t s = 0u; s < BOOT_IDB_COPY_SECTORS; s++) {
            if (!rb_emmc_read_sectors(base_lba + s, 1u, verify_buf)) {
                return false;
            }
            if (memcmp(verify_buf, copy_bytes + s * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE) != 0) {
                return false;
            }
        }
    }
    return true;
}
#endif
