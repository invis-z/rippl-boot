/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_layout.h"

#include "rb_boot_info.h"

#include <stddef.h>
#include <string.h>

bool rb_layout_build_8gb(uint32_t sec_count, uint32_t sequence, BootInfoRecord *out)
{
    if (out == NULL || sec_count < RB_ECHO_8GB_MIN_SEC_COUNT) {
        return false;
    }
    uint32_t vol_sectors = ((sec_count - RB_ECHO_8GB_VOLUME_LBA) / BOOT_ERASE_GROUP_SECTORS) *
                           BOOT_ERASE_GROUP_SECTORS;

    memset(out, 0, sizeof(*out));
    out->magic = BOOT_INFO_MAGIC;
    out->version = BOOT_ABI_VERSION;
    out->model_id = BOOT_MODEL_ECHO_8GB;
    out->region_count = 3u;
    out->sequence = sequence;
    out->sec_count = sec_count;

    out->regions[0].type = BOOT_REGION_SLOT_A;
    out->regions[0].start_lba = RB_ECHO_8GB_SLOT_A_LBA;
    out->regions[0].sector_count = RB_ECHO_8GB_SLOT_SECTORS;

    out->regions[1].type = BOOT_REGION_SLOT_B;
    out->regions[1].start_lba = RB_ECHO_8GB_SLOT_B_LBA;
    out->regions[1].sector_count = RB_ECHO_8GB_SLOT_SECTORS;

    out->regions[2].type = BOOT_REGION_VOLUME;
    out->regions[2].start_lba = RB_ECHO_8GB_VOLUME_LBA;
    out->regions[2].sector_count = vol_sectors;

    rb_boot_info_seal(out);
    return rb_boot_info_valid(out, sec_count, BOOT_MODEL_ECHO_8GB);
}

bool rb_layout_same(const BootInfoRecord *a, const BootInfoRecord *b)
{
    return a->region_count == b->region_count &&
           memcmp(a->regions, b->regions, a->region_count * sizeof(a->regions[0])) == 0;
}
