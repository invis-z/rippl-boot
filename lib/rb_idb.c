/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_idb.h"

#include "rb_crc.h"
#include "rb_le.h"
#include "rb_rc4.h"

#include <string.h>

static bool verify_stage(const uint8_t *copy_buf, uint32_t min_sector, uint32_t end_sector,
                         uint32_t start_sector, uint32_t count, bool scrambled, bool check_self_crc)
{
    if (count == 0u || start_sector < min_sector || start_sector >= end_sector ||
        count > end_sector - start_sector) {
        return false;
    }
    uint8_t sector[BOOT_SECTOR_SIZE];
    memcpy(sector, copy_buf + (start_sector + count - 1u) * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    if (scrambled) {
        rb_rk_rc4(sector, BOOT_SECTOR_SIZE);
    }
    if (rb_read_le32(sector + BOOT_SECTOR_SIZE - 4u) != RB_IDB_STAGE_TAG) {
        return false;
    }
    if (!check_self_crc) {
        return true;
    }

    /* Stream-verify Stage 2 self-CRC reusing the single 512-byte stack buffer. */
    memcpy(sector, copy_buf + start_sector * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    if (scrambled) {
        rb_rk_rc4(sector, BOOT_SECTOR_SIZE);
    }
    uint32_t header_off = RB_IDB_STAGE2_HEADER_OFFSET;
    uint32_t magic = rb_read_le32(sector + header_off);
    uint32_t body_size = rb_read_le32(sector + header_off + 4u);
    uint32_t expected_crc = rb_read_le32(sector + header_off + 8u);
    uint32_t stage_bytes = count * BOOT_SECTOR_SIZE;
    if (magic != BOOT_STAGE2_MAGIC || body_size < header_off + sizeof(BootStage2Header) ||
        body_size > stage_bytes - 4u) {
        return false;
    }

    uint32_t crc_field_off = header_off + 8u;
    uint32_t state = 0xFFFFFFFFu;
    uint32_t remaining = body_size;
    for (uint32_t s = 0u; s < count && remaining > 0u; s++) {
        if (s > 0u) {
            memcpy(sector, copy_buf + (start_sector + s) * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
            if (scrambled) {
                rb_rk_rc4(sector, BOOT_SECTOR_SIZE);
            }
        } else {
            sector[crc_field_off + 0u] = 0u;
            sector[crc_field_off + 1u] = 0u;
            sector[crc_field_off + 2u] = 0u;
            sector[crc_field_off + 3u] = 0u;
        }
        uint32_t chunk = remaining < BOOT_SECTOR_SIZE ? remaining : BOOT_SECTOR_SIZE;
        state = rb_crc32_ieee_update(state, sector, chunk);
        remaining -= chunk;
    }
    return (~state) == expected_crc;
}

bool rb_idb_verify_rippl(const uint8_t *copy_buf, size_t length)
{
    if (copy_buf == NULL || length != RB_IDB_RIPPL_COPY_BYTES ||
        rb_read_le32(copy_buf) != RB_IDB_RAW_MAGIC) {
        return false;
    }
    uint8_t sec0[BOOT_SECTOR_SIZE];
    memcpy(sec0, copy_buf, BOOT_SECTOR_SIZE);
    rb_rk_rc4(sec0, BOOT_SECTOR_SIZE);
    if (rb_read_le32(sec0) != RB_IDB_PLAIN_MAGIC ||
        (rb_read_le32(sec0 + RB_IDB_HDR_FLAGS) & RB_IDB_FLAG_UNSCRAMBLED) != 0u) {
        return false;
    }
    if (rb_read_le32(sec0 + RB_IDB_HDR_STAGE2_SECTOR) != RB_IDB_RIPPL_STAGE2_SECTOR ||
        rb_read_le32(sec0 + RB_IDB_HDR_STAGE2_COUNT) != RB_IDB_RIPPL_STAGE2_SECTORS ||
        rb_read_le32(sec0 + RB_IDB_HDR_STAGE1_SECTOR) != RB_IDB_RIPPL_STAGE1_SECTOR ||
        rb_read_le32(sec0 + RB_IDB_HDR_STAGE1_COUNT) != 1u ||
        rb_read_le32(sec0 + RB_IDB_HDR_STAGE1_DUP_SECTOR) != 0u ||
        rb_read_le32(sec0 + RB_IDB_HDR_STAGE1_DUP_COUNT) != 0u) {
        return false;
    }
    if (rb_read_le32(sec0 + RB_IDB_HEADER_CRC_OFFSET) != RB_IDB_HEADER_CRC_MAGIC) {
        return false;
    }
    uint32_t crc = rb_crc32_ieee_update(0xFFFFFFFFu, sec0, RB_IDB_HEADER_CRC_SPAN);
    crc = rb_crc32_ieee_update(crc, copy_buf + RB_IDB_RIPPL_STAGE1_SECTOR * BOOT_SECTOR_SIZE,
                               BOOT_SECTOR_SIZE);
    if ((~crc) != rb_read_le32(sec0 + RB_IDB_HEADER_CRC_OFFSET + 4u)) {
        return false;
    }
    if (!verify_stage(copy_buf, 1u, RB_IDB_RIPPL_COPY_SECTORS, RB_IDB_RIPPL_STAGE1_SECTOR, 1u, true,
                      false)) {
        return false;
    }
    return verify_stage(copy_buf, 1u, RB_IDB_RIPPL_COPY_SECTORS, RB_IDB_RIPPL_STAGE2_SECTOR,
                        RB_IDB_RIPPL_STAGE2_SECTORS, true, true);
}

bool rb_idb_verify_stock(const uint8_t *copy_buf, size_t length)
{
    if (copy_buf == NULL || length != RB_IDB_STOCK_COPY_BYTES) {
        return false;
    }
    /* The boot ROM checks raw magic 0xFCDC8C3B before RC4-unscrambling sector +0. */
    if (rb_read_le32(copy_buf) != RB_IDB_RAW_MAGIC) {
        return false;
    }

    uint8_t sec0[BOOT_SECTOR_SIZE];
    memcpy(sec0, copy_buf, BOOT_SECTOR_SIZE);
    rb_rk_rc4(sec0, BOOT_SECTOR_SIZE);
    if (rb_read_le32(sec0) != RB_IDB_PLAIN_MAGIC) {
        return false;
    }

    bool scrambled = (rb_read_le32(sec0 + RB_IDB_HDR_FLAGS) & RB_IDB_FLAG_UNSCRAMBLED) == 0u;
    uint32_t stage2_off = rb_read_le32(sec0 + RB_IDB_HDR_STAGE2_SECTOR);
    uint32_t stage2_cnt = rb_read_le32(sec0 + RB_IDB_HDR_STAGE2_COUNT);
    uint32_t stage1_off = rb_read_le32(sec0 + RB_IDB_HDR_STAGE1_SECTOR);
    uint32_t stage1_cnt = rb_read_le32(sec0 + RB_IDB_HDR_STAGE1_COUNT);
    uint32_t stage1_dup_off = rb_read_le32(sec0 + RB_IDB_HDR_STAGE1_DUP_SECTOR);
    uint32_t stage1_dup_cnt = rb_read_le32(sec0 + RB_IDB_HDR_STAGE1_DUP_COUNT);

    if (stage1_cnt == 0u || stage1_cnt > 0x200u || stage2_cnt == 0u || stage2_cnt > 0x400u) {
        return false;
    }

    /* Sector +0 holds eight CRC-16/CCITT (init 0xFFFF) over on-disk sectors +4..+11 at +0x50. */
    for (uint32_t i = 0u; i < RB_IDB_STOCK_CRC16_COUNT; i++) {
        uint16_t stored = rb_read_le16(sec0 + RB_IDB_STOCK_CRC16_TABLE + i * 2u);
        uint16_t actual = rb_crc16_ccitt(
            0xFFFFu, copy_buf + (RB_IDB_STOCK_FIRST_STAGE_SECTOR + i) * BOOT_SECTOR_SIZE,
            BOOT_SECTOR_SIZE);
        if (stored != actual) {
            return false;
        }
    }

    /* Sector +1 (plain): check "NANO" tag and non-zero firmware area size. */
    const uint8_t *sec1 = copy_buf + BOOT_SECTOR_SIZE;
    if (rb_read_le16(sec1 + RB_IDB_STOCK_SEC1_AREA_SIZE) == 0u ||
        memcmp(sec1 + RB_IDB_STOCK_SEC1_TAG, "NANO", 4u) != 0) {
        return false;
    }

    /* Sector +2 (RC4): CRC-16s of unscrambled sec0 and plain sec1, RK CRC-32 of +4..+51. */
    uint8_t sec2[BOOT_SECTOR_SIZE];
    memcpy(sec2, copy_buf + 2u * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    rb_rk_rc4(sec2, BOOT_SECTOR_SIZE);
    if (memcmp(sec2 + RB_IDB_STOCK_SEC2_TAG, "CRC", 3u) != 0) {
        return false;
    }
    uint16_t sec0_crc = rb_read_le16(sec2 + RB_IDB_STOCK_SEC2_SEC0_CRC16);
    uint16_t sec1_crc = rb_read_le16(sec2 + RB_IDB_STOCK_SEC2_SEC1_CRC16);
    uint32_t body_crc = rb_read_le32(sec2 + RB_IDB_STOCK_SEC2_BODY_CRC32);
    if (rb_crc16_ccitt(0x0000u, sec0, BOOT_SECTOR_SIZE) != sec0_crc ||
        rb_crc16_ccitt(0x0000u, sec1, BOOT_SECTOR_SIZE) != sec1_crc ||
        rb_crc32_rk(copy_buf + RB_IDB_STOCK_FIRST_STAGE_SECTOR * BOOT_SECTOR_SIZE,
                    RB_IDB_STOCK_BODY_SECTORS * BOOT_SECTOR_SIZE) != body_crc) {
        return false;
    }

    const uint32_t end = BOOT_IDB_COPY_SECTORS - 1u;
    if (!verify_stage(copy_buf, RB_IDB_STOCK_FIRST_STAGE_SECTOR, end, stage1_off, stage1_cnt,
                      scrambled, false)) {
        return false;
    }
    if (stage1_dup_cnt > 0u && !verify_stage(copy_buf, RB_IDB_STOCK_FIRST_STAGE_SECTOR, end,
                                             stage1_dup_off, stage1_dup_cnt, scrambled, false)) {
        return false;
    }
    if (!verify_stage(copy_buf, RB_IDB_STOCK_FIRST_STAGE_SECTOR, end, stage2_off, stage2_cnt,
                      scrambled, false)) {
        return false;
    }
    uint8_t first[BOOT_SECTOR_SIZE];
    memcpy(first, copy_buf + stage2_off * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    if (scrambled) {
        rb_rk_rc4(first, BOOT_SECTOR_SIZE);
    }
    return rb_read_le32(first + RB_IDB_STAGE2_HEADER_OFFSET) != BOOT_STAGE2_MAGIC;
}
