/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_layout.h"

#include "rb_boot_info.h"

#include <stddef.h>
#include <string.h>

bool rb_layout_build_8gb(uint32_t sec_count, uint32_t volume_start_lba, BootInfoRecord *out)
{
    if (out == NULL || sec_count < RB_ECHO_8GB_MIN_SEC_COUNT) {
        return false;
    }
    if (volume_start_lba < RB_ECHO_8GB_DEFAULT_VOL_LBA || volume_start_lba >= sec_count ||
        (volume_start_lba % BOOT_ERASE_GROUP_SECTORS) != 0u) {
        return false;
    }
    uint32_t vol_sectors =
        ((sec_count - volume_start_lba) / BOOT_ERASE_GROUP_SECTORS) * BOOT_ERASE_GROUP_SECTORS;
    if (vol_sectors == 0u) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->magic = BOOT_INFO_MAGIC;
    out->version = BOOT_ABI_VERSION;
    out->model_id = BOOT_MODEL_ECHO_8GB;
    out->region_count = 3u;
    out->sequence = 1u;
    out->sec_count = sec_count;

    out->regions[0].type = BOOT_REGION_SLOT_A;
    out->regions[0].start_lba = RB_ECHO_8GB_SLOT_A_LBA;
    out->regions[0].sector_count = RB_ECHO_8GB_SLOT_SECTORS;

    out->regions[1].type = BOOT_REGION_SLOT_B;
    out->regions[1].start_lba = RB_ECHO_8GB_SLOT_B_LBA;
    out->regions[1].sector_count = RB_ECHO_8GB_SLOT_SECTORS;

    out->regions[2].type = BOOT_REGION_VOLUME;
    out->regions[2].start_lba = volume_start_lba;
    out->regions[2].sector_count = vol_sectors;

    rb_boot_info_seal(out);
    return rb_boot_info_valid(out, sec_count, BOOT_MODEL_ECHO_8GB);
}
