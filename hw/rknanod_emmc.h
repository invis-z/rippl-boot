/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_RKNANOD_EMMC_H
#define RB_RKNANOD_EMMC_H

#include <stdbool.h>
#include <stdint.h>

typedef enum RbEmmcPart {
    RB_EMMC_PART_USER = 0,
    RB_EMMC_PART_BOOT0 = 1,
    RB_EMMC_PART_BOOT1 = 2
} RbEmmcPart;

/* Initialise the DW-MMC controller and identify the eMMC, returning EXT_CSD SEC_COUNT. Tries
 * up to 3 times on an 8-bit bus, each proven by a test block read at the final width and clock,
 * then once more on a 1-bit bus. */
bool rb_emmc_init(uint32_t *sec_count_out);

/* Return size of each eMMC hardware boot partition (boot0/boot1) in 512-byte sectors. */
uint32_t rb_emmc_boot_sectors(void);

/* Switch active eMMC hardware partition via CMD6 PARTITION_CONFIG (EXT_CSD[179]). */
bool rb_emmc_select_part(RbEmmcPart part);

/* Read count 512-byte sectors starting at lba into buf (must be 4-byte aligned), a CMD17 each. */
bool rb_emmc_read_sectors(uint32_t lba, uint32_t count, void *buf);

enum {
    RB_EMMC_RUN_MAX_SECTORS = 64u
};

/*
 * Read count (at most RB_EMMC_RUN_MAX_SECTORS) consecutive sectors with one CMD18 and a CMD12.
 * Faster than rb_emmc_read_sectors() for long reads; only recovery's image check uses it, so
 * Stage 2 and RAM-run link no multi-block code.
 */
bool rb_emmc_read_run(uint32_t lba, uint32_t count, void *buf);

#endif
