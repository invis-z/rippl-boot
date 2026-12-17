/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_BOOT_INFO_H
#define RB_BOOT_INFO_H

#include "rippl_boot/boot_abi.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum RbInfoPick {
    RB_INFO_NONE = -1,
    RB_INFO_COPY_A = 0,
    RB_INFO_COPY_B = 1
} RbInfoPick;

/* Encode/seal a BootInfoRecord with its IEEE CRC-32. */
void rb_boot_info_seal(BootInfoRecord *record);

/* Validate CRC, magic, version, model, SEC_COUNT, alignment, bounds and non-overlap. A valid
 * record has both a Slot A and a Slot B region (at most one of each type). */
bool rb_boot_info_valid(const BootInfoRecord *record, uint32_t device_sec_count,
                        uint16_t expected_model);

/* Pick the valid copy with the higher sequence number (or RB_INFO_NONE if both are invalid). */
RbInfoPick rb_boot_info_choose(const BootInfoRecord *copy_a, const BootInfoRecord *copy_b,
                               uint32_t device_sec_count, uint16_t expected_model);

/* Look up a region by type (e.g. BOOT_REGION_SLOT_A, BOOT_REGION_SLOT_B, BOOT_REGION_VOLUME). */
const BootRegion *rb_boot_info_find_region(const BootInfoRecord *record, uint32_t region_type);

#endif
