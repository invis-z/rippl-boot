/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_boot_info.h"

#include "rb_crc.h"

#include <stddef.h>

static bool regions_overlap(const BootRegion *a, const BootRegion *b)
{
    uint64_t a_start = a->start_lba;
    uint64_t a_end = a_start + a->sector_count;
    uint64_t b_start = b->start_lba;
    uint64_t b_end = b_start + b->sector_count;
    return a_start < b_end && b_start < a_end;
}

static bool valid_region_type(uint32_t type)
{
    return type == BOOT_REGION_SLOT_A || type == BOOT_REGION_SLOT_B || type == BOOT_REGION_VOLUME;
}

void rb_boot_info_seal(BootInfoRecord *record)
{
    record->crc32 = rb_crc32_ieee((const uint8_t *)record, sizeof(*record) - sizeof(record->crc32));
}

bool rb_boot_info_valid(const BootInfoRecord *record, uint32_t device_sec_count,
                        uint16_t expected_model)
{
    if (record == NULL || device_sec_count <= BOOT_IDB_RESERVED_END_SECTOR) {
        return false;
    }
    if (record->magic != BOOT_INFO_MAGIC || record->version != BOOT_ABI_VERSION ||
        record->model_id != expected_model) {
        return false;
    }
    if (record->sec_count != device_sec_count || record->region_count < 2u ||
        record->region_count > BOOT_MAX_REGIONS) {
        return false;
    }
    uint32_t expected_crc =
        rb_crc32_ieee((const uint8_t *)record, sizeof(*record) - sizeof(record->crc32));
    if (record->crc32 != expected_crc) {
        return false;
    }

    bool has_slot_a = false;
    bool has_slot_b = false;
    bool has_volume = false;

    for (uint8_t i = 0u; i < record->region_count; i++) {
        const BootRegion *r = &record->regions[i];
        if (!valid_region_type(r->type) || r->sector_count == 0u) {
            return false;
        }
        /* Regions must stay above the ID block / boot area and be erase-group aligned. */
        if (r->start_lba < BOOT_IDB_RESERVED_END_SECTOR ||
            (r->start_lba % BOOT_ERASE_GROUP_SECTORS) != 0u ||
            (r->sector_count % BOOT_ERASE_GROUP_SECTORS) != 0u) {
            return false;
        }
        if (r->start_lba >= device_sec_count || r->sector_count > device_sec_count - r->start_lba) {
            return false;
        }
        if (r->type == BOOT_REGION_SLOT_A) {
            if (has_slot_a) {
                return false;
            }
            has_slot_a = true;
        } else if (r->type == BOOT_REGION_SLOT_B) {
            if (has_slot_b) {
                return false;
            }
            has_slot_b = true;
        } else if (r->type == BOOT_REGION_VOLUME) {
            if (has_volume) {
                return false;
            }
            has_volume = true;
        }
        for (uint8_t j = 0u; j < i; j++) {
            if (regions_overlap(r, &record->regions[j])) {
                return false;
            }
        }
    }

    return has_slot_a && has_slot_b;
}

RbInfoPick rb_boot_info_choose(const BootInfoRecord *copy_a, const BootInfoRecord *copy_b,
                               uint32_t device_sec_count, uint16_t expected_model)
{
    bool valid_a = rb_boot_info_valid(copy_a, device_sec_count, expected_model);
    bool valid_b = rb_boot_info_valid(copy_b, device_sec_count, expected_model);
    if (valid_a && valid_b) {
        /* Signed wrap-safe comparison: copy B wins when strictly ahead of copy A. */
        return (int32_t)(copy_b->sequence - copy_a->sequence) > 0 ? RB_INFO_COPY_B : RB_INFO_COPY_A;
    }
    if (valid_a) {
        return RB_INFO_COPY_A;
    }
    if (valid_b) {
        return RB_INFO_COPY_B;
    }
    return RB_INFO_NONE;
}

const BootRegion *rb_boot_info_find_region(const BootInfoRecord *record, uint32_t region_type)
{
    if (record == NULL || record->region_count > BOOT_MAX_REGIONS) {
        return NULL;
    }
    for (uint8_t i = 0u; i < record->region_count; i++) {
        if (record->regions[i].type == region_type) {
            return &record->regions[i];
        }
    }
    return NULL;
}
