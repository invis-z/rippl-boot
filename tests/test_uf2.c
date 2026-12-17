/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_uf2.h"
#include "rippl_boot/boot_abi.h"

#include <string.h>

static void put_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void build_block(uint8_t out[RB_UF2_BLOCK_BYTES], uint32_t flags, uint32_t target,
                        uint32_t payload_size, uint32_t block_no, uint32_t num_blocks,
                        uint32_t family_id, uint8_t fill)
{
    memset(out, 0, RB_UF2_BLOCK_BYTES);
    put_le32(out + 0u, RB_UF2_MAGIC_START0);
    put_le32(out + 4u, RB_UF2_MAGIC_START1);
    put_le32(out + 8u, flags);
    put_le32(out + 12u, target);
    put_le32(out + 16u, payload_size);
    put_le32(out + 20u, block_no);
    put_le32(out + 24u, num_blocks);
    put_le32(out + 28u, family_id);
    memset(out + 32u, fill, payload_size);
    put_le32(out + 508u, RB_UF2_MAGIC_END);
}

static void test_out_of_order_and_duplicate_blocks_complete_once(void)
{
    static RbUf2Session session;
    rb_uf2_session_init(&session, BOOT_UF2_FAMILY_8GB_FIRMWARE, 1024u);

    uint8_t b0[RB_UF2_BLOCK_BYTES];
    uint8_t b1[RB_UF2_BLOCK_BYTES];
    uint8_t b2[RB_UF2_BLOCK_BYTES];
    build_block(b0, RB_UF2_FLAG_FAMILY_ID, 0u, 256u, 0u, 3u, BOOT_UF2_FAMILY_8GB_FIRMWARE, 0xAA);
    build_block(b1, RB_UF2_FLAG_FAMILY_ID, 256u, 256u, 1u, 3u, BOOT_UF2_FAMILY_8GB_FIRMWARE, 0xBB);
    build_block(b2, RB_UF2_FLAG_FAMILY_ID, 512u, 128u, 2u, 3u, BOOT_UF2_FAMILY_8GB_FIRMWARE, 0xCC);

    RbUf2Block parsed;
    /* Feed out of order + duplicate block 2. */
    CHECK_EQ(RB_UF2_ACCEPTED, rb_uf2_session_feed(&session, b2, &parsed));
    CHECK_EQ(128u, parsed.payload_size);
    CHECK_EQ(0xCCu, parsed.data[0]);
    CHECK_EQ(RB_UF2_ACCEPTED, rb_uf2_session_feed(&session, b2, &parsed));
    CHECK_EQ(1u, session.received);
    CHECK_EQ(RB_UF2_ACCEPTED, rb_uf2_session_feed(&session, b0, &parsed));
    CHECK_EQ(RB_UF2_COMPLETE, rb_uf2_session_feed(&session, b1, &parsed));
    CHECK_EQ(3u, session.received);
    /* Duplicate block after completion must be ignored instead of completing twice. */
    CHECK_EQ(RB_UF2_IGNORED, rb_uf2_session_feed(&session, b1, &parsed));
}

static void test_ignores_wrong_family_and_non_uf2_and_rejects_oob(void)
{
    static RbUf2Session session;
    rb_uf2_session_init(&session, BOOT_UF2_FAMILY_8GB_RECOVERY, 512u);

    uint8_t junk[RB_UF2_BLOCK_BYTES];
    memset(junk, 0x55, sizeof(junk));
    CHECK_EQ(RB_UF2_IGNORED, rb_uf2_session_feed(&session, junk, NULL));

    uint8_t wrong_fam[RB_UF2_BLOCK_BYTES];
    build_block(wrong_fam, RB_UF2_FLAG_FAMILY_ID, 0u, 256u, 0u, 1u, BOOT_UF2_FAMILY_8GB_FIRMWARE,
                0x11);
    CHECK_EQ(RB_UF2_IGNORED, rb_uf2_session_feed(&session, wrong_fam, NULL));

    uint8_t not_flash[RB_UF2_BLOCK_BYTES];
    build_block(not_flash, RB_UF2_FLAG_FAMILY_ID | RB_UF2_FLAG_NOT_MAIN_FLASH, 0u, 256u, 0u, 1u,
                BOOT_UF2_FAMILY_8GB_RECOVERY, 0x11);
    CHECK_EQ(RB_UF2_IGNORED, rb_uf2_session_feed(&session, not_flash, NULL));

    uint8_t file_container[RB_UF2_BLOCK_BYTES];
    build_block(file_container, RB_UF2_FLAG_FAMILY_ID | RB_UF2_FLAG_FILE_CONTAINER, 0u, 256u, 0u,
                1u, BOOT_UF2_FAMILY_8GB_RECOVERY, 0x11);
    CHECK_EQ(RB_UF2_IGNORED, rb_uf2_session_feed(&session, file_container, NULL));

    uint8_t oob[RB_UF2_BLOCK_BYTES];
    build_block(oob, RB_UF2_FLAG_FAMILY_ID, 512u, 256u, 0u, 1u, BOOT_UF2_FAMILY_8GB_RECOVERY, 0x22);
    CHECK_EQ(RB_UF2_ERROR, rb_uf2_session_feed(&session, oob, NULL));
    CHECK(!session.started);

    uint8_t unaligned[RB_UF2_BLOCK_BYTES];
    build_block(unaligned, RB_UF2_FLAG_FAMILY_ID, 2u, 112u, 0u, 1u, BOOT_UF2_FAMILY_8GB_RECOVERY,
                0x33);
    CHECK_EQ(RB_UF2_ERROR, rb_uf2_session_feed(&session, unaligned, NULL));
    CHECK(!session.started);

    uint8_t too_big[RB_UF2_BLOCK_BYTES];
    build_block(too_big, RB_UF2_FLAG_FAMILY_ID, 0u, 476u, 0u, 1u, BOOT_UF2_FAMILY_8GB_RECOVERY,
                0x44);
    put_le32(too_big + 16u, 477u);
    CHECK_EQ(RB_UF2_ERROR, rb_uf2_session_feed(&session, too_big, NULL));
    CHECK(!session.started);
}

static void test_block_n_must_hold_bytes_from_n_times_256(void)
{
    static RbUf2Session session;
    uint8_t blk[RB_UF2_BLOCK_BYTES];
    const uint32_t fam = BOOT_UF2_FAMILY_8GB_FIRMWARE;

    /* A non-last block must carry exactly 256 bytes. */
    rb_uf2_session_init(&session, fam, 4096u);
    build_block(blk, RB_UF2_FLAG_FAMILY_ID, 0u, 128u, 0u, 2u, fam, 0x11);
    CHECK_EQ(RB_UF2_ERROR, rb_uf2_session_feed(&session, blk, NULL));

    /* Block n must start at n * 256: a block 1 at 300 or a block 2 past a gap is refused. */
    build_block(blk, RB_UF2_FLAG_FAMILY_ID, 300u, 256u, 1u, 3u, fam, 0x22);
    CHECK_EQ(RB_UF2_ERROR, rb_uf2_session_feed(&session, blk, NULL));
    build_block(blk, RB_UF2_FLAG_FAMILY_ID, 0x800u, 256u, 2u, 3u, fam, 0x33);
    CHECK_EQ(RB_UF2_ERROR, rb_uf2_session_feed(&session, blk, NULL));

    /* The last block may be short, but not longer than 256 bytes. */
    build_block(blk, RB_UF2_FLAG_FAMILY_ID, 256u, 257u, 1u, 2u, fam, 0x44);
    CHECK_EQ(RB_UF2_ERROR, rb_uf2_session_feed(&session, blk, NULL));
    CHECK(!session.started);

    RbUf2Block parsed;
    build_block(blk, RB_UF2_FLAG_FAMILY_ID, 256u, 1u, 1u, 2u, fam, 0x55);
    CHECK_EQ(RB_UF2_ACCEPTED, rb_uf2_session_feed(&session, blk, &parsed));
    CHECK_EQ(1u, parsed.payload_size);
    build_block(blk, RB_UF2_FLAG_FAMILY_ID, 0u, 256u, 0u, 2u, fam, 0x66);
    CHECK_EQ(RB_UF2_COMPLETE, rb_uf2_session_feed(&session, blk, &parsed));
    CHECK_EQ(0u, parsed.target_addr);
}

int main(void)
{
    RUN_TEST(test_out_of_order_and_duplicate_blocks_complete_once);
    RUN_TEST(test_ignores_wrong_family_and_non_uf2_and_rejects_oob);
    RUN_TEST(test_block_n_must_hold_bytes_from_n_times_256);
    return rb_test_failures == 0 ? 0 : 1;
}
