/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_LAYOUT_H
#define RB_LAYOUT_H

#include "rippl_boot/boot_abi.h"

#include <stdbool.h>
#include <stdint.h>

enum {
    RB_ECHO_8GB_SEC_COUNT = 0x00E90000u,
    RB_ECHO_8GB_MIN_SEC_COUNT = 0x00800000u, /* 4 GiB minimum to distinguish from 512 MiB units */
    RB_ECHO_8GB_SLOT_A_LBA = 0x00002000u,
    RB_ECHO_8GB_SLOT_B_LBA = 0x00011000u,
    RB_ECHO_8GB_SLOT_SECTORS = 0x0000F000u, /* 30 MiB */
    RB_ECHO_8GB_VOLUME_LBA = 0x00020000u,
    RB_BOOTAREA_SECTORS = BOOT_IDB_RESERVED_END_SECTOR /* First 4 MiB of user area */
};

/*
 * Build the Echo Mini 8GB BootInfoRecord with the given sequence number:
 * Slot A = 4..34 MiB and Slot B = 34..64 MiB, mirrors of one firmware image,
 * Volume = 64 MiB .. erase-group-aligned end of eMMC (accepts >= 4 GiB eMMC).
 */
bool rb_layout_build_8gb(uint32_t sec_count, uint32_t sequence, BootInfoRecord *out);

/* True when both records have the same regions. */
bool rb_layout_same(const BootInfoRecord *a, const BootInfoRecord *b);

#endif
