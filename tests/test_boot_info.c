/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_boot_info.h"
#include "rb_layout.h"

#include <string.h>

static BootInfoRecord make_valid_info(uint32_t seq)
{
    BootInfoRecord rec;
    memset(&rec, 0, sizeof(rec));
    rec.magic = BOOT_INFO_MAGIC;
    rec.version = BOOT_ABI_VERSION;
    rec.model_id = BOOT_MODEL_ECHO_8GB;
    rec.sequence = seq;
    rec.sec_count = RB_ECHO_8GB_SEC_COUNT;
    rec.region_count = 3u;
    rec.regions[0] = (BootRegion){BOOT_REGION_SLOT_A, 0u, 0x2000u, 0x8000u};
    rec.regions[1] = (BootRegion){BOOT_REGION_SLOT_B, 0u, 0xA000u, 0x8000u};
    rec.regions[2] =
        (BootRegion){BOOT_REGION_VOLUME, 0u, 0x24000u, RB_ECHO_8GB_SEC_COUNT - 0x24000u};
    rb_boot_info_seal(&rec);
    return rec;
}

static void test_valid_info_and_region_lookup(void)
{
    BootInfoRecord rec = make_valid_info(1u);
    CHECK(rb_boot_info_valid(&rec, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));
    CHECK(!rb_boot_info_valid(&rec, RB_ECHO_8GB_SEC_COUNT - 1u, BOOT_MODEL_ECHO_8GB));
    CHECK(!rb_boot_info_valid(&rec, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_512MB));

    const BootRegion *slot_b = rb_boot_info_find_region(&rec, BOOT_REGION_SLOT_B);
    CHECK(slot_b != NULL);
    CHECK_EQ(0xA000u, slot_b->start_lba);
}

static void test_rejects_overlap_misalignment_and_boot_area_intrusion(void)
{
    BootInfoRecord overlap = make_valid_info(1u);
    overlap.regions[1].start_lba = 0x9C00u; /* overlaps SLOT_A (0x2000..0xA000) */
    rb_boot_info_seal(&overlap);
    CHECK(!rb_boot_info_valid(&overlap, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));

    BootInfoRecord unaligned = make_valid_info(1u);
    unaligned.regions[0].start_lba = 0x2001u;
    rb_boot_info_seal(&unaligned);
    CHECK(!rb_boot_info_valid(&unaligned, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));

    BootInfoRecord in_idb = make_valid_info(1u);
    in_idb.regions[0].start_lba = 0x1000u; /* below BOOT_IDB_RESERVED_END_SECTOR */
    rb_boot_info_seal(&in_idb);
    CHECK(!rb_boot_info_valid(&in_idb, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));

    BootInfoRecord past_end = make_valid_info(1u);
    past_end.regions[2].sector_count += BOOT_ERASE_GROUP_SECTORS;
    rb_boot_info_seal(&past_end);
    CHECK(!rb_boot_info_valid(&past_end, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));

    BootInfoRecord missing_b = make_valid_info(1u);
    missing_b.region_count = 2u;
    missing_b.regions[1] = missing_b.regions[2];
    rb_boot_info_seal(&missing_b);
    CHECK(!rb_boot_info_valid(&missing_b, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));
}

static void test_dual_copy_arbitration_and_wraparound(void)
{
    BootInfoRecord copy_a = make_valid_info(5u);
    BootInfoRecord copy_b = make_valid_info(6u);
    CHECK_EQ(RB_INFO_COPY_B,
             rb_boot_info_choose(&copy_a, &copy_b, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));

    /* Corrupt copy B -> fall back to copy A. */
    copy_b.crc32 ^= 1u;
    CHECK_EQ(RB_INFO_COPY_A,
             rb_boot_info_choose(&copy_a, &copy_b, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));

    /* Corrupt both -> RB_INFO_NONE. */
    copy_a.crc32 ^= 1u;
    CHECK_EQ(RB_INFO_NONE,
             rb_boot_info_choose(&copy_a, &copy_b, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));

    /* Sequence wraparound: 0xFFFFFFFF -> 0x00000000. */
    BootInfoRecord old_wrap = make_valid_info(0xFFFFFFFFu);
    BootInfoRecord new_wrap = make_valid_info(0u);
    CHECK_EQ(RB_INFO_COPY_B,
             rb_boot_info_choose(&old_wrap, &new_wrap, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));
}

int main(void)
{
    RUN_TEST(test_valid_info_and_region_lookup);
    RUN_TEST(test_rejects_overlap_misalignment_and_boot_area_intrusion);
    RUN_TEST(test_dual_copy_arbitration_and_wraparound);
    return rb_test_failures == 0 ? 0 : 1;
}
