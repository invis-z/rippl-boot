/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_boot_info.h"
#include "rb_layout.h"

#include <stddef.h>

static void test_build_layout_8gb_canonical_and_alternate_capacities(void)
{
    BootInfoRecord info;
    CHECK(rb_layout_build_8gb(RB_ECHO_8GB_SEC_COUNT, RB_ECHO_8GB_DEFAULT_VOL_LBA, &info));
    CHECK(rb_boot_info_valid(&info, RB_ECHO_8GB_SEC_COUNT, BOOT_MODEL_ECHO_8GB));
    CHECK_EQ(0u, info.reserved0);
    CHECK_EQ(1u, info.sequence);
    CHECK_EQ(3u, info.region_count);

    const BootRegion *slot_a = rb_boot_info_find_region(&info, BOOT_REGION_SLOT_A);
    const BootRegion *slot_b = rb_boot_info_find_region(&info, BOOT_REGION_SLOT_B);
    const BootRegion *vol = rb_boot_info_find_region(&info, BOOT_REGION_VOLUME);
    CHECK(slot_a != NULL);
    CHECK(slot_b != NULL);
    CHECK(vol != NULL);
    CHECK_EQ(RB_ECHO_8GB_SLOT_A_LBA, slot_a->start_lba);
    CHECK_EQ(RB_ECHO_8GB_SLOT_SECTORS, slot_a->sector_count);
    CHECK_EQ(RB_ECHO_8GB_SLOT_B_LBA, slot_b->start_lba);
    CHECK_EQ(RB_ECHO_8GB_SLOT_SECTORS, slot_b->sector_count);
    CHECK_EQ(RB_ECHO_8GB_DEFAULT_VOL_LBA, vol->start_lba);
    CHECK_EQ(RB_ECHO_8GB_SEC_COUNT - RB_ECHO_8GB_DEFAULT_VOL_LBA, vol->sector_count);

    /* Alternate 8GB eMMC vendor capacity (non-erase-group-multiple SEC_COUNT). */
    uint32_t alt_sec = 0x00E8F923u;
    CHECK(rb_layout_build_8gb(alt_sec, RB_ECHO_8GB_DEFAULT_VOL_LBA, &info));
    CHECK(rb_boot_info_valid(&info, alt_sec, BOOT_MODEL_ECHO_8GB));
    vol = rb_boot_info_find_region(&info, BOOT_REGION_VOLUME);
    CHECK(vol != NULL);
    CHECK_EQ(0u, vol->sector_count % BOOT_ERASE_GROUP_SECTORS);
    CHECK(vol->start_lba + vol->sector_count <= alt_sec);
    CHECK(alt_sec - (vol->start_lba + vol->sector_count) < BOOT_ERASE_GROUP_SECTORS);
}

static void test_build_layout_8gb_rejects_invalid_inputs(void)
{
    BootInfoRecord info;
    CHECK(!rb_layout_build_8gb(RB_ECHO_8GB_SEC_COUNT, RB_ECHO_8GB_DEFAULT_VOL_LBA, NULL));
    /* Capacity below 4 GiB minimum (e.g. 512 MiB unit or truncated card). */
    CHECK(!rb_layout_build_8gb(0x00100000u, RB_ECHO_8GB_DEFAULT_VOL_LBA, &info));
    CHECK(!rb_layout_build_8gb(RB_ECHO_8GB_MIN_SEC_COUNT - 1u, RB_ECHO_8GB_DEFAULT_VOL_LBA, &info));
    /* Volume overlapping Slot B. */
    CHECK(!rb_layout_build_8gb(RB_ECHO_8GB_SEC_COUNT, RB_ECHO_8GB_SLOT_B_LBA, &info));
    /* Volume not aligned to 512 KiB erase group. */
    CHECK(!rb_layout_build_8gb(RB_ECHO_8GB_SEC_COUNT, RB_ECHO_8GB_DEFAULT_VOL_LBA + 1u, &info));
    /* Volume at/past end of device. */
    CHECK(!rb_layout_build_8gb(RB_ECHO_8GB_SEC_COUNT, RB_ECHO_8GB_SEC_COUNT, &info));
}

int main(void)
{
    RUN_TEST(test_build_layout_8gb_canonical_and_alternate_capacities);
    RUN_TEST(test_build_layout_8gb_rejects_invalid_inputs);
    return rb_test_failures == 0 ? 0 : 1;
}
