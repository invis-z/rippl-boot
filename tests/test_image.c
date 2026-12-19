/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_crc.h"
#include "rb_idb.h"
#include "rb_image.h"

#include <string.h>

enum {
    TEST_SLOT_BYTES = 16u * 1024u * 1024u
};

static BootImageHeader make_valid_firmware_header(void)
{
    BootImageHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = BOOT_IMAGE_MAGIC;
    hdr.version = BOOT_ABI_VERSION;
    hdr.model_id = BOOT_MODEL_ECHO_8GB;
    memcpy(hdr.build_tag, "694f467", 7u);
    hdr.entry_sp = 0x03004000u;
    hdr.entry_pc = 0x03050001u;
    hdr.segment_count = 2u;
    hdr.segments[0] = (BootImageSegment){512u, 0x03050000u, 0x4000u, 0x4000u};
    hdr.segments[1] = (BootImageSegment){512u + 0x4000u, 0x03004000u, 0x100u, 0x10000u};
    hdr.boot_size = 512u + 0x4100u;
    hdr.boot_crc32 = 0x9ABCDEF0u;
    hdr.image_size = hdr.boot_size + 0x10000u;
    hdr.body_crc32 = 0x12345678u;
    rb_image_header_seal(&hdr);
    return hdr;
}

static void test_firmware_header_validation(void)
{
    BootImageHeader hdr = make_valid_firmware_header();
    CHECK(rb_image_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));
    CHECK(!rb_image_header_valid(&hdr, BOOT_MODEL_ECHO_512MB, TEST_SLOT_BYTES));
    CHECK(!rb_image_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, hdr.image_size - 1u));

    /* Entry PC without Thumb bit fails. */
    BootImageHeader bad_pc = make_valid_firmware_header();
    bad_pc.entry_pc = 0x03050000u;
    rb_image_header_seal(&bad_pc);
    CHECK(!rb_image_header_valid(&bad_pc, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    /* Entry PC outside loaded segments fails. */
    BootImageHeader stray_pc = make_valid_firmware_header();
    stray_pc.entry_pc = 0x03060001u;
    rb_image_header_seal(&stray_pc);
    CHECK(!rb_image_header_valid(&stray_pc, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    /* Segment overlapping Stage 2 SRAM [0x03098000..0x030A0000) fails. */
    BootImageHeader hit_s2 = make_valid_firmware_header();
    hit_s2.segments[0].load_addr = BOOT_STAGE2_RAM_START - 0x1000u;
    hit_s2.entry_pc = hit_s2.segments[0].load_addr + 1u;
    rb_image_header_seal(&hit_s2);
    CHECK(!rb_image_header_valid(&hit_s2, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    /* A data segment starting below Core 0 SRAM fails (entry PC stays valid in segment 0). */
    BootImageHeader below = make_valid_firmware_header();
    below.segments[1].load_addr = BOOT_CORE0_RAM_START - 0x1000u;
    rb_image_header_seal(&below);
    CHECK(!rb_image_header_valid(&below, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    /* A data segment whose BSS runs into Stage 2 SRAM fails (entry PC stays valid). */
    BootImageHeader into_s2 = make_valid_firmware_header();
    into_s2.segments[1].load_addr = BOOT_STAGE2_RAM_START - 0x1000u;
    rb_image_header_seal(&into_s2);
    CHECK(!rb_image_header_valid(&into_s2, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    BootImageHeader fits = make_valid_firmware_header();
    fits.segments[1].load_addr = BOOT_STAGE2_RAM_START - fits.segments[1].mem_size;
    rb_image_header_seal(&fits);
    CHECK(rb_image_header_valid(&fits, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    /* The boot range must hold every loaded segment and lie inside the image. */
    BootImageHeader no_boot = make_valid_firmware_header();
    no_boot.boot_size = 0u;
    rb_image_header_seal(&no_boot);
    CHECK(!rb_image_header_valid(&no_boot, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    BootImageHeader boot_past_image = make_valid_firmware_header();
    boot_past_image.boot_size = boot_past_image.image_size + 512u;
    rb_image_header_seal(&boot_past_image);
    CHECK(!rb_image_header_valid(&boot_past_image, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    BootImageHeader seg_past_boot = make_valid_firmware_header();
    seg_past_boot.boot_size -= 1u;
    rb_image_header_seal(&seg_past_boot);
    CHECK(!rb_image_header_valid(&seg_past_boot, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    BootImageHeader whole = make_valid_firmware_header();
    whole.boot_size = whole.image_size;
    rb_image_header_seal(&whole);
    CHECK(rb_image_header_valid(&whole, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));

    /* Overlapping RAM segments fail. */
    BootImageHeader overlap = make_valid_firmware_header();
    overlap.segments[1].load_addr = 0x03051000u;
    rb_image_header_seal(&overlap);
    CHECK(!rb_image_header_valid(&overlap, BOOT_MODEL_ECHO_8GB, TEST_SLOT_BYTES));
}

static void test_recovery_header_validation(void)
{
    BootRecoveryHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = BOOT_RECOVERY_MAGIC;
    hdr.version = BOOT_ABI_VERSION;
    hdr.model_id = BOOT_MODEL_ECHO_8GB;
    memcpy(hdr.build_tag, "rec-0.1", 7u);
    hdr.load_addr = 0x03050000u;
    hdr.entry_sp = 0x03004000u;
    hdr.entry_pc = 0x03050009u;
    hdr.body_size = 0x4000u;
    hdr.mem_size = 0x8000u;
    hdr.body_crc32 = 0xAABBCCDDu;
    rb_recovery_header_seal(&hdr);

    CHECK(rb_recovery_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, BOOT0_COPY_BYTES));
    CHECK(!rb_recovery_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, 0x4000u));

    /* Recovery mem_size reaching into Stage 2 SRAM fails. */
    BootRecoveryHeader hit_s2 = hdr;
    hit_s2.load_addr = BOOT_STAGE2_RAM_START - 0x4000u;
    hit_s2.entry_pc = hit_s2.load_addr + 9u;
    rb_recovery_header_seal(&hit_s2);
    CHECK(!rb_recovery_header_valid(&hit_s2, BOOT_MODEL_ECHO_8GB, BOOT0_COPY_BYTES));

    hdr.header_crc32 ^= 1u;
    CHECK(!rb_recovery_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, BOOT0_COPY_BYTES));
}

static void test_stage2_self_check(void)
{
    uint8_t img[256];
    for (size_t i = 0u; i < sizeof(img); i++) {
        img[i] = (uint8_t)(i * 13u + 5u);
    }
    uint32_t off = RB_IDB_STAGE2_HEADER_OFFSET;
    BootStage2Header hdr = {BOOT_STAGE2_MAGIC, sizeof(img), 0u};
    memcpy(img + off, &hdr, sizeof(hdr));
    hdr.body_crc32 = rb_crc32_ieee(img, sizeof(img));
    memcpy(img + off, &hdr, sizeof(hdr));

    CHECK(rb_stage2_self_check(img, sizeof(img), off));
    img[200] ^= 0x80u;
    CHECK(!rb_stage2_self_check(img, sizeof(img), off));

    /* A body_size that stops short, with a CRC over only that prefix, is refused: the rest of
     * the image would run unchecked. */
    uint32_t short_size = off + (uint32_t)sizeof(hdr);
    hdr.body_size = short_size;
    hdr.body_crc32 = 0u;
    memcpy(img + off, &hdr, sizeof(hdr));
    hdr.body_crc32 = rb_crc32_ieee(img, short_size);
    memcpy(img + off, &hdr, sizeof(hdr));
    CHECK(!rb_stage2_self_check(img, sizeof(img), off));
    CHECK(rb_stage2_self_check(img, short_size, off));
}

int main(void)
{
    RUN_TEST(test_firmware_header_validation);
    RUN_TEST(test_recovery_header_validation);
    RUN_TEST(test_stage2_self_check);
    return rb_test_failures == 0 ? 0 : 1;
}
