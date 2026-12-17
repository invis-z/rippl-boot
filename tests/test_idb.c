/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_crc.h"
#include "rb_idb.h"
#include "rb_rc4.h"

#include <string.h>

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t stock_body_crc(const uint8_t *copy)
{
    return rb_crc32_rk(copy + RB_IDB_STOCK_FIRST_STAGE_SECTOR * BOOT_SECTOR_SIZE,
                       RB_IDB_STOCK_BODY_SECTORS * BOOT_SECTOR_SIZE);
}

static void build_stock_idb(uint8_t copy[RB_IDB_STOCK_COPY_BYTES])
{
    memset(copy, 0, RB_IDB_STOCK_COPY_BYTES);

    /* Stage 1 (4 sectors at +4 and +12) */
    uint8_t st1[4u * BOOT_SECTOR_SIZE];
    memset(st1, 0xFF, sizeof(st1));
    put_le32(st1 + 0u, 0x03002000u);
    put_le32(st1 + 4u, 0x03000009u);
    put_le32(st1 + sizeof(st1) - 4u, RB_IDB_STAGE_TAG);
    for (uint32_t s = 0u; s < 4u; s++) {
        rb_rk_rc4(st1 + s * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    }
    memcpy(copy + 4u * BOOT_SECTOR_SIZE, st1, sizeof(st1));
    memcpy(copy + 12u * BOOT_SECTOR_SIZE, st1, sizeof(st1));

    /* Stage 2 (32 sectors at +20) */
    static uint8_t st2[32u * BOOT_SECTOR_SIZE];
    memset(st2, 0xFF, sizeof(st2));
    uint32_t body_size = 1024u;
    for (uint32_t i = 0u; i < body_size; i++) {
        st2[i] = (uint8_t)(i ^ 0x5Au);
    }
    put_le32(st2 + sizeof(st2) - 4u, RB_IDB_STAGE_TAG);
    for (uint32_t s = 0u; s < 32u; s++) {
        rb_rk_rc4(st2 + s * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    }
    memcpy(copy + 20u * BOOT_SECTOR_SIZE, st2, sizeof(st2));

    /* Sector +0 */
    uint8_t sec0[BOOT_SECTOR_SIZE];
    memset(sec0, 0, sizeof(sec0));
    put_le32(sec0 + 0x00u, RB_IDB_PLAIN_MAGIC);
    put_le32(sec0 + RB_IDB_HDR_STAGE2_SECTOR, 20u);
    put_le32(sec0 + RB_IDB_HDR_STAGE2_COUNT, 32u);
    put_le32(sec0 + RB_IDB_HDR_STAGE1_SECTOR, 4u);
    put_le32(sec0 + RB_IDB_HDR_STAGE1_COUNT, 4u);
    put_le32(sec0 + RB_IDB_HDR_STAGE1_DUP_SECTOR, 12u);
    put_le32(sec0 + RB_IDB_HDR_STAGE1_DUP_COUNT, 4u);
    for (uint32_t i = 0u; i < RB_IDB_STOCK_CRC16_COUNT; i++) {
        uint16_t c =
            rb_crc16_ccitt(0xFFFFu, copy + (RB_IDB_STOCK_FIRST_STAGE_SECTOR + i) * BOOT_SECTOR_SIZE,
                           BOOT_SECTOR_SIZE);
        put_le16(sec0 + RB_IDB_STOCK_CRC16_TABLE + i * 2u, c);
    }
    uint8_t sec0_plain[BOOT_SECTOR_SIZE];
    memcpy(sec0_plain, sec0, sizeof(sec0));
    rb_rk_rc4(sec0, sizeof(sec0));
    memcpy(copy, sec0, sizeof(sec0));

    /* Sector +1 (plain) */
    uint8_t *sec1 = copy + BOOT_SECTOR_SIZE;
    put_le16(sec1 + 0x00u, 0x000Cu);
    put_le16(sec1 + RB_IDB_STOCK_SEC1_AREA_SIZE, 68u);
    memcpy(sec1 + RB_IDB_STOCK_SEC1_TAG, "NANO", 4u);

    /* Sector +2 (RC4) */
    uint8_t sec2[BOOT_SECTOR_SIZE];
    memset(sec2, 0, sizeof(sec2));
    put_le16(sec2 + RB_IDB_STOCK_SEC2_SEC0_CRC16,
             rb_crc16_ccitt(0x0000u, sec0_plain, BOOT_SECTOR_SIZE));
    put_le16(sec2 + RB_IDB_STOCK_SEC2_SEC1_CRC16, rb_crc16_ccitt(0x0000u, sec1, BOOT_SECTOR_SIZE));
    put_le32(sec2 + RB_IDB_STOCK_SEC2_BODY_CRC32, stock_body_crc(copy));
    memcpy(sec2 + RB_IDB_STOCK_SEC2_TAG, "CRC", 3u);
    rb_rk_rc4(sec2, sizeof(sec2));
    memcpy(copy + 2u * BOOT_SECTOR_SIZE, sec2, sizeof(sec2));
}

static void reseal_stock_crcs(uint8_t *copy)
{
    uint8_t sec2[BOOT_SECTOR_SIZE];
    memcpy(sec2, copy + 2u * BOOT_SECTOR_SIZE, sizeof(sec2));
    rb_rk_rc4(sec2, sizeof(sec2));
    put_le32(sec2 + RB_IDB_STOCK_SEC2_BODY_CRC32, stock_body_crc(copy));
    rb_rk_rc4(sec2, sizeof(sec2));
    memcpy(copy + 2u * BOOT_SECTOR_SIZE, sec2, sizeof(sec2));
}

static void test_stock_idb_passes_and_single_bit_corruption_fails(void)
{
    static uint8_t copy[RB_IDB_STOCK_COPY_BYTES];
    build_stock_idb(copy);
    CHECK(rb_idb_verify_stock(copy, sizeof(copy)));
    CHECK(!rb_idb_verify_rippl(copy, RB_IDB_RIPPL_COPY_BYTES));

    copy[20u * BOOT_SECTOR_SIZE + 100u] ^= 0x01u;
    CHECK(!rb_idb_verify_stock(copy, sizeof(copy)));

    build_stock_idb(copy);
    copy[BOOT_SECTOR_SIZE + 0x20u] ^= 0x10u;
    CHECK(!rb_idb_verify_stock(copy, sizeof(copy)));

    build_stock_idb(copy);
    copy[4u * BOOT_SECTOR_SIZE + 8u] ^= 0x04u;
    CHECK(!rb_idb_verify_stock(copy, sizeof(copy)));

    build_stock_idb(copy);
    rb_rk_rc4(copy + 20u * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    put_le32(copy + 20u * BOOT_SECTOR_SIZE + RB_IDB_STAGE2_HEADER_OFFSET, 0u);
    rb_rk_rc4(copy + 20u * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    reseal_stock_crcs(copy);
    CHECK(rb_idb_verify_stock(copy, sizeof(copy)));
    rb_rk_rc4(copy + 20u * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    put_le32(copy + 20u * BOOT_SECTOR_SIZE + RB_IDB_STAGE2_HEADER_OFFSET, BOOT_STAGE2_MAGIC);
    rb_rk_rc4(copy + 20u * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    reseal_stock_crcs(copy);
    CHECK(!rb_idb_verify_stock(copy, sizeof(copy)));
}

static void build_rippl_idb(uint8_t copy[RB_IDB_RIPPL_COPY_BYTES])
{
    memset(copy, 0, RB_IDB_RIPPL_COPY_BYTES);
    uint8_t *st1 = copy + BOOT_SECTOR_SIZE;
    memset(st1, 0xFF, BOOT_SECTOR_SIZE);
    put_le32(st1 + 0u, 0x03002000u);
    put_le32(st1 + 4u, 0x03000009u);
    put_le32(st1 + BOOT_SECTOR_SIZE - 4u, RB_IDB_STAGE_TAG);
    rb_rk_rc4(st1, BOOT_SECTOR_SIZE);

    uint8_t *st2 = copy + 2u * BOOT_SECTOR_SIZE;
    uint32_t st2_bytes = RB_IDB_RIPPL_STAGE2_SECTORS * BOOT_SECTOR_SIZE;
    memset(st2, 0xFF, st2_bytes);
    uint32_t body_size = 5000u;
    for (uint32_t i = 0u; i < body_size; i++) {
        st2[i] = (uint8_t)(i * 13u + 1u);
    }
    put_le32(st2 + RB_IDB_STAGE2_HEADER_OFFSET + 0u, BOOT_STAGE2_MAGIC);
    put_le32(st2 + RB_IDB_STAGE2_HEADER_OFFSET + 4u, body_size);
    put_le32(st2 + RB_IDB_STAGE2_HEADER_OFFSET + 8u, 0u);
    put_le32(st2 + RB_IDB_STAGE2_HEADER_OFFSET + 8u, rb_crc32_ieee(st2, body_size));
    put_le32(st2 + st2_bytes - 4u, RB_IDB_STAGE_TAG);
    for (uint32_t s = 0u; s < RB_IDB_RIPPL_STAGE2_SECTORS; s++) {
        rb_rk_rc4(st2 + s * BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    }

    uint8_t sec0[BOOT_SECTOR_SIZE];
    memset(sec0, 0, sizeof(sec0));
    put_le32(sec0 + 0x00u, RB_IDB_PLAIN_MAGIC);
    put_le32(sec0 + RB_IDB_HDR_STAGE2_SECTOR, RB_IDB_RIPPL_STAGE2_SECTOR);
    put_le32(sec0 + RB_IDB_HDR_STAGE2_COUNT, RB_IDB_RIPPL_STAGE2_SECTORS);
    put_le32(sec0 + RB_IDB_HDR_STAGE1_SECTOR, RB_IDB_RIPPL_STAGE1_SECTOR);
    put_le32(sec0 + RB_IDB_HDR_STAGE1_COUNT, 1u);
    uint32_t crc = rb_crc32_ieee_update(0xFFFFFFFFu, sec0, RB_IDB_HEADER_CRC_SPAN);
    crc = rb_crc32_ieee_update(crc, st1, BOOT_SECTOR_SIZE);
    put_le32(sec0 + RB_IDB_HEADER_CRC_OFFSET, RB_IDB_HEADER_CRC_MAGIC);
    put_le32(sec0 + RB_IDB_HEADER_CRC_OFFSET + 4u, ~crc);
    rb_rk_rc4(sec0, sizeof(sec0));
    memcpy(copy, sec0, sizeof(sec0));
}

static void reseal_rippl_header(uint8_t *copy, uint32_t off, uint32_t value)
{
    uint8_t sec0[BOOT_SECTOR_SIZE];
    memcpy(sec0, copy, sizeof(sec0));
    rb_rk_rc4(sec0, sizeof(sec0));
    put_le32(sec0 + off, value);
    uint32_t crc = rb_crc32_ieee_update(0xFFFFFFFFu, sec0, RB_IDB_HEADER_CRC_SPAN);
    crc = rb_crc32_ieee_update(crc, copy + BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE);
    put_le32(sec0 + RB_IDB_HEADER_CRC_OFFSET + 4u, ~crc);
    rb_rk_rc4(sec0, sizeof(sec0));
    memcpy(copy, sec0, sizeof(sec0));
}

static void test_rippl_idb_passes_and_any_corruption_fails(void)
{
    static uint8_t copy[RB_IDB_RIPPL_COPY_BYTES];
    build_rippl_idb(copy);
    CHECK(rb_idb_verify_rippl(copy, sizeof(copy)));
    CHECK(!rb_idb_verify_rippl(copy, sizeof(copy) - BOOT_SECTOR_SIZE));
    CHECK(!rb_idb_verify_stock(copy, sizeof(copy)));

    static const uint32_t flips[] = {RB_IDB_HDR_FLAGS,
                                     RB_IDB_HDR_STAGE2_SECTOR,
                                     RB_IDB_HDR_STAGE1_COUNT,
                                     RB_IDB_HDR_STAGE1_DUP_COUNT,
                                     0x55u,
                                     BOOT_SECTOR_SIZE + 3u,
                                     2u * BOOT_SECTOR_SIZE + 0x44u,
                                     9u * BOOT_SECTOR_SIZE + 77u,
                                     RB_IDB_RIPPL_COPY_BYTES - 1u};
    for (size_t i = 0u; i < sizeof(flips) / sizeof(flips[0]); i++) {
        build_rippl_idb(copy);
        copy[flips[i]] ^= 0x01u;
        CHECK(!rb_idb_verify_rippl(copy, sizeof(copy)));
    }

    build_rippl_idb(copy);
    copy[2u * BOOT_SECTOR_SIZE + 6000u] ^= 0x01u;
    CHECK(rb_idb_verify_rippl(copy, sizeof(copy)));

    static const uint32_t fields[][2] = {{RB_IDB_HDR_FLAGS, RB_IDB_FLAG_UNSCRAMBLED},
                                         {RB_IDB_HDR_STAGE2_SECTOR, 3u},
                                         {RB_IDB_HDR_STAGE2_COUNT, 31u},
                                         {RB_IDB_HDR_STAGE1_SECTOR, 2u},
                                         {RB_IDB_HDR_STAGE1_COUNT, 4u},
                                         {RB_IDB_HDR_STAGE1_DUP_SECTOR, 12u},
                                         {RB_IDB_HDR_STAGE1_DUP_COUNT, 4u}};
    for (size_t i = 0u; i < sizeof(fields) / sizeof(fields[0]); i++) {
        build_rippl_idb(copy);
        reseal_rippl_header(copy, fields[i][0], fields[i][1]);
        CHECK(!rb_idb_verify_rippl(copy, sizeof(copy)));
    }
    build_rippl_idb(copy);
    reseal_rippl_header(copy, 0x100u, 0xDEADBEEFu);
    CHECK(rb_idb_verify_rippl(copy, sizeof(copy)));
}

static void test_rejects_stage_wraparound_and_flash_info_overlap(void)
{
    static uint8_t copy[RB_IDB_STOCK_COPY_BYTES];
    build_stock_idb(copy);

    /* Craft sec0 with a wrapping Stage 2 sector of 0xFFFFFFF0, count = 32, and reseal sec2 CRCs. */
    uint8_t sec0[BOOT_SECTOR_SIZE];
    memcpy(sec0, copy, sizeof(sec0));
    rb_rk_rc4(sec0, sizeof(sec0));
    put_le32(sec0 + RB_IDB_HDR_STAGE2_SECTOR, 0xFFFFFFF0u);
    put_le32(sec0 + RB_IDB_HDR_STAGE2_COUNT, 32u);
    uint8_t sec0_plain[BOOT_SECTOR_SIZE];
    memcpy(sec0_plain, sec0, sizeof(sec0));
    rb_rk_rc4(sec0, sizeof(sec0));
    memcpy(copy, sec0, sizeof(sec0));

    uint8_t sec2[BOOT_SECTOR_SIZE];
    memcpy(sec2, copy + 2u * BOOT_SECTOR_SIZE, sizeof(sec2));
    rb_rk_rc4(sec2, sizeof(sec2));
    put_le16(sec2 + RB_IDB_STOCK_SEC2_SEC0_CRC16,
             rb_crc16_ccitt(0x0000u, sec0_plain, BOOT_SECTOR_SIZE));
    rb_rk_rc4(sec2, sizeof(sec2));
    memcpy(copy + 2u * BOOT_SECTOR_SIZE, sec2, sizeof(sec2));

    CHECK(!rb_idb_verify_stock(copy, sizeof(copy)));

    /* Craft sec0 with Stage 2 overlapping flash-info sector +52 (start=21, count=32 -> end=53). */
    build_stock_idb(copy);
    memcpy(sec0, copy, sizeof(sec0));
    rb_rk_rc4(sec0, sizeof(sec0));
    put_le32(sec0 + RB_IDB_HDR_STAGE2_SECTOR, 21u);
    put_le32(sec0 + RB_IDB_HDR_STAGE2_COUNT, 32u);
    memcpy(sec0_plain, sec0, sizeof(sec0));
    rb_rk_rc4(sec0, sizeof(sec0));
    memcpy(copy, sec0, sizeof(sec0));

    memcpy(sec2, copy + 2u * BOOT_SECTOR_SIZE, sizeof(sec2));
    rb_rk_rc4(sec2, sizeof(sec2));
    put_le16(sec2 + RB_IDB_STOCK_SEC2_SEC0_CRC16,
             rb_crc16_ccitt(0x0000u, sec0_plain, BOOT_SECTOR_SIZE));
    rb_rk_rc4(sec2, sizeof(sec2));
    memcpy(copy + 2u * BOOT_SECTOR_SIZE, sec2, sizeof(sec2));

    CHECK(!rb_idb_verify_stock(copy, sizeof(copy)));
}

int main(void)
{
    RUN_TEST(test_stock_idb_passes_and_single_bit_corruption_fails);
    RUN_TEST(test_rippl_idb_passes_and_any_corruption_fails);
    RUN_TEST(test_rejects_stage_wraparound_and_flash_info_overlap);
    return rb_test_failures == 0 ? 0 : 1;
}
