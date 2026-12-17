/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_uf2_drive.h"

#include <string.h>

typedef struct MockSink {
    uint8_t storage[2048];
    uint32_t starts;
    uint32_t completes;
    uint32_t errors;
    uint32_t warnings;
    RbDriveTarget last_target;
    uint32_t last_total_bytes;
} MockSink;

static void mock_start(void *ctx, RbDriveTarget target, uint32_t total_blocks)
{
    MockSink *s = ctx;
    (void)total_blocks;
    s->starts++;
    s->last_target = target;
}

static bool mock_write(void *ctx, RbDriveTarget target, uint32_t offset, const uint8_t *data,
                       uint32_t length)
{
    MockSink *s = ctx;
    (void)target;
    if (offset + length > sizeof(s->storage)) {
        return false;
    }
    memcpy(s->storage + offset, data, length);
    return true;
}

static bool mock_complete(void *ctx, RbDriveTarget target, uint32_t total_bytes)
{
    MockSink *s = ctx;
    s->completes++;
    s->last_target = target;
    s->last_total_bytes = total_bytes;
    return true;
}

static void mock_error(void *ctx, const char *msg)
{
    MockSink *s = ctx;
    (void)msg;
    s->errors++;
}

static void mock_warning(void *ctx, const char *msg)
{
    MockSink *s = ctx;
    CHECK(strlen(msg) <= 45u);
    s->warnings++;
}

static void put_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void make_uf2_block(uint8_t out[RB_UF2_BLOCK_BYTES], uint32_t family, uint32_t addr,
                           uint32_t len, uint32_t bno, uint32_t nblk, uint8_t fill)
{
    memset(out, 0, RB_UF2_BLOCK_BYTES);
    put_le32(out + 0u, RB_UF2_MAGIC_START0);
    put_le32(out + 4u, RB_UF2_MAGIC_START1);
    put_le32(out + 8u, RB_UF2_FLAG_FAMILY_ID);
    put_le32(out + 12u, addr);
    put_le32(out + 16u, len);
    put_le32(out + 20u, bno);
    put_le32(out + 24u, nblk);
    put_le32(out + 28u, family);
    memset(out + 32u, fill, len);
    put_le32(out + 508u, RB_UF2_MAGIC_END);
}

static void test_virtual_fat16_exposes_info_index_and_optional_failed(void)
{
    static RbUf2Drive drive;
    const char *info = "UF2 Bootloader rippl-boot\r\n";
    const char *fail = "E: CRC mismatch\r\n";
    RbDriveCallbacks cb = {0};
    rb_uf2_drive_init(&drive, BOOT_MODEL_ECHO_8GB, 4096u, 4096u, info, (uint32_t)strlen(info), fail,
                      (uint32_t)strlen(fail), cb);

    uint8_t sec[RB_DRIVE_SECTOR_SIZE];
    rb_uf2_drive_read_sector(&drive, 0u, sec);
    CHECK_EQ(0x55u, sec[510]);
    CHECK_EQ(0xAAu, sec[511]);
    CHECK_EQ(8u, sec[13]); /* 8 sectors (4 KiB) per cluster */
    CHECK_EQ(0x80u, sec[36]);
    CHECK(memcmp(sec + 54u, "FAT16   ", 8u) == 0);
    uint32_t tot_sec = (uint32_t)sec[32] | ((uint32_t)sec[33] << 8) | ((uint32_t)sec[34] << 16) |
                       ((uint32_t)sec[35] << 24);
    CHECK_EQ(RB_DRIVE_TOTAL_SECTORS, tot_sec);
    uint32_t clusters = (tot_sec - 161u) / 8u;
    CHECK(clusters >= 4085u && clusters < 65525u);

    /* Root dir at LBA 129 lists volume label, INFO_UF2.TXT, INDEX.HTM, and FAILED.TXT. */
    rb_uf2_drive_read_sector(&drive, 129u, sec);
    CHECK(memcmp(sec + 32u, "INFO_UF2TXT", 11u) == 0);
    CHECK_EQ(0x21u, sec[32u + 24u]); /* valid non-zero FAT write date (2026-01-01 = 0x5C21) */
    CHECK_EQ(0x5Cu, sec[32u + 25u]);
    CHECK(memcmp(sec + 64u, "INDEX   HTM", 11u) == 0);
    uint16_t index_cluster = (uint16_t)((uint16_t)sec[64u + 26u] | ((uint16_t)sec[64u + 27u] << 8));
    uint32_t index_size = (uint32_t)sec[64u + 28u] | ((uint32_t)sec[64u + 29u] << 8) |
                          ((uint32_t)sec[64u + 30u] << 16) | ((uint32_t)sec[64u + 31u] << 24);
    CHECK_EQ(3u, index_cluster);
    CHECK(index_size > 1000u);
    CHECK(memcmp(sec + 96u, "FAILED  TXT", 11u) == 0);
    uint16_t failed_cluster =
        (uint16_t)((uint16_t)sec[96u + 26u] | ((uint16_t)sec[96u + 27u] << 8));
    CHECK(failed_cluster >= 4u);

    /* INFO_UF2.TXT at cluster 2 (LBA 161), INDEX.HTM at cluster 3 (LBA 169), FAILED.TXT after. */
    rb_uf2_drive_read_sector(&drive, 161u, sec);
    CHECK(memcmp(sec, info, strlen(info)) == 0);
    rb_uf2_drive_read_sector(&drive, 161u + ((uint32_t)(index_cluster - 2u) * 8u), sec);
    CHECK(memcmp(sec, "<!doctype html>", 15u) == 0);
    rb_uf2_drive_read_sector(&drive, 161u + ((uint32_t)(failed_cluster - 2u) * 8u), sec);
    CHECK(memcmp(sec, fail, strlen(fail)) == 0);
}

static void test_uf2_drive_accepts_firmware_and_ignores_bootloader_and_os_noise(void)
{
    static RbUf2Drive drive;
    static MockSink sink;
    memset(&sink, 0, sizeof(sink));
    RbDriveCallbacks cb = {
        .ctx = &sink,
        .on_session_start = mock_start,
        .write_chunk = mock_write,
        .on_complete = mock_complete,
        .on_error = mock_error,
    };
    rb_uf2_drive_init(&drive, BOOT_MODEL_ECHO_8GB, 2048u, 2048u, "info", 4u, NULL, 0u, cb);

    /* Non-UF2 OS metadata, FILE_CONTAINER, and bootloader UF2 must be silently ignored. */
    uint8_t noise[RB_DRIVE_SECTOR_SIZE];
    memset(noise, 0x42, sizeof(noise));
    rb_uf2_drive_write_sector(&drive, 257u, noise);

    uint8_t ignored_blk[RB_UF2_BLOCK_BYTES];
    make_uf2_block(ignored_blk, BOOT_UF2_FAMILY_8GB_BOOTLOADER, 0u, 256u, 0u, 1u, 0xEE);
    rb_uf2_drive_write_sector(&drive, 300u, ignored_blk);
    make_uf2_block(ignored_blk, BOOT_UF2_FAMILY_8GB_REVERTER, 0u, 256u, 0u, 1u, 0xDD);
    rb_uf2_drive_write_sector(&drive, 300u, ignored_blk);
    make_uf2_block(ignored_blk, BOOT_UF2_FAMILY_8GB_FIRMWARE, 0u, 256u, 0u, 1u, 0xCC);
    put_le32(ignored_blk + 8u, RB_UF2_FLAG_FAMILY_ID | RB_UF2_FLAG_FILE_CONTAINER);
    rb_uf2_drive_write_sector(&drive, 300u, ignored_blk);
    CHECK_EQ(0u, sink.starts);
    CHECK_EQ(0u, sink.completes);

    /* Valid 2-block firmware UF2 (256 + 100 bytes) written out of order completes cleanly. */
    uint8_t b0[RB_UF2_BLOCK_BYTES];
    uint8_t b1[RB_UF2_BLOCK_BYTES];
    make_uf2_block(b0, BOOT_UF2_FAMILY_8GB_FIRMWARE, 0u, 256u, 0u, 2u, 0x11);
    make_uf2_block(b1, BOOT_UF2_FAMILY_8GB_FIRMWARE, 256u, 100u, 1u, 2u, 0x22);
    rb_uf2_drive_write_sector(&drive, 301u, b1);
    rb_uf2_drive_write_sector(&drive, 302u, b0);

    CHECK_EQ(1u, sink.starts);
    CHECK_EQ(1u, sink.completes);
    CHECK_EQ(0u, sink.errors);
    CHECK_EQ(RB_DRIVE_TARGET_FIRMWARE, sink.last_target);
    CHECK_EQ(356u, sink.last_total_bytes);
    CHECK_EQ(0x11u, sink.storage[0]);
    CHECK_EQ(0x11u, sink.storage[255]);
    CHECK_EQ(0x22u, sink.storage[256]);
    CHECK_EQ(0x22u, sink.storage[355]);
    CHECK(drive.completed);

    /* Out-of-range LBA reads must return all zeros without wrapping into virtual files. */
    uint8_t oob[RB_DRIVE_SECTOR_SIZE];
    uint8_t zeros[RB_DRIVE_SECTOR_SIZE];
    memset(zeros, 0, sizeof(zeros));
    memset(oob, 0xAA, sizeof(oob));
    rb_uf2_drive_read_sector(&drive, RB_DRIVE_TOTAL_SECTORS, oob);
    CHECK(memcmp(oob, zeros, sizeof(zeros)) == 0);
    memset(oob, 0xAA, sizeof(oob));
    rb_uf2_drive_read_sector(&drive, 0xFFFFFFFFu, oob);
    CHECK(memcmp(oob, zeros, sizeof(zeros)) == 0);
}

static void test_uf2_drive_warns_once_about_another_image_type(void)
{
    static RbUf2Drive drive;
    static MockSink sink;
    memset(&sink, 0, sizeof(sink));
    RbDriveCallbacks cb = {
        .ctx = &sink,
        .on_session_start = mock_start,
        .write_chunk = mock_write,
        .on_complete = mock_complete,
        .on_error = mock_error,
        .on_warning = mock_warning,
    };
    rb_uf2_drive_init(&drive, BOOT_MODEL_ECHO_8GB, 2048u, 2048u, "info", 4u, NULL, 0u, cb);

    uint8_t fw0[RB_UF2_BLOCK_BYTES];
    uint8_t fw1[RB_UF2_BLOCK_BYTES];
    uint8_t rec[RB_UF2_BLOCK_BYTES];
    make_uf2_block(fw0, BOOT_UF2_FAMILY_8GB_FIRMWARE, 0u, 256u, 0u, 2u, 0x11);
    make_uf2_block(fw1, BOOT_UF2_FAMILY_8GB_FIRMWARE, 256u, 16u, 1u, 2u, 0x22);
    make_uf2_block(rec, BOOT_UF2_FAMILY_8GB_RECOVERY, 0u, 256u, 0u, 1u, 0x33);

    /* During the firmware session and after it, recovery blocks are skipped with one warning. */
    rb_uf2_drive_write_sector(&drive, 300u, fw0);
    rb_uf2_drive_write_sector(&drive, 301u, rec);
    rb_uf2_drive_write_sector(&drive, 302u, fw1);
    rb_uf2_drive_write_sector(&drive, 303u, rec);
    CHECK(drive.completed);
    CHECK_EQ(1u, sink.starts);
    CHECK_EQ(1u, sink.completes);
    CHECK_EQ(0u, sink.errors);
    CHECK_EQ(1u, sink.warnings);
    CHECK_EQ(RB_DRIVE_TARGET_FIRMWARE, sink.last_target);
    CHECK_EQ(0x11u, sink.storage[0]);
}

int main(void)
{
    RUN_TEST(test_virtual_fat16_exposes_info_index_and_optional_failed);
    RUN_TEST(test_uf2_drive_accepts_firmware_and_ignores_bootloader_and_os_noise);
    RUN_TEST(test_uf2_drive_warns_once_about_another_image_type);
    return rb_test_failures == 0 ? 0 : 1;
}
