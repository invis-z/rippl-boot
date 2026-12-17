/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_IDB_H
#define RB_IDB_H

#include "rippl_boot/boot_abi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RB_IDB_RAW_MAGIC 0xFCDC8C3Bu
#define RB_IDB_PLAIN_MAGIC 0x0FF0AA55u
#define RB_IDB_STAGE_TAG 0x36324B52u /* "RK26" little-endian */

#define RB_IDB_HEADER_CRC_MAGIC 0x31434252u /* "RBC1" */

enum {
    RB_IDB_STOCK_COPY_BYTES = BOOT_IDB_COPY_SECTORS * BOOT_SECTOR_SIZE,
    RB_IDB_RIPPL_STAGE1_SECTOR = 1u,
    RB_IDB_RIPPL_STAGE2_SECTOR = 2u,
    RB_IDB_RIPPL_STAGE2_SECTORS = 32u,
    RB_IDB_RIPPL_COPY_SECTORS = RB_IDB_RIPPL_STAGE2_SECTOR + RB_IDB_RIPPL_STAGE2_SECTORS,
    RB_IDB_RIPPL_COPY_BYTES = RB_IDB_RIPPL_COPY_SECTORS * BOOT_SECTOR_SIZE,
    RB_IDB_HEADER_CRC_OFFSET = 0x50u,
    RB_IDB_HEADER_CRC_SPAN = 0x50u,
    RB_IDB_STAGE2_HEADER_OFFSET = 0x40u,

    /* Unscrambled sector +0 (ID block header) field offsets; sector and count fields are
     * relative to the start of the copy */
    RB_IDB_HDR_FLAGS = 0x08u,
    RB_IDB_HDR_STAGE2_SECTOR = 0x38u,
    RB_IDB_HDR_STAGE2_COUNT = 0x3Cu,
    RB_IDB_HDR_STAGE1_SECTOR = 0x40u,
    RB_IDB_HDR_STAGE1_COUNT = 0x44u,
    RB_IDB_HDR_STAGE1_DUP_SECTOR = 0x48u,
    RB_IDB_HDR_STAGE1_DUP_COUNT = 0x4Cu,
    RB_IDB_FLAG_UNSCRAMBLED = 1u, /* RB_IDB_HDR_FLAGS bit 0: stages are stored without RC4 */

    /* Stock ID block layout */
    RB_IDB_STOCK_CRC16_TABLE = 0x50u, /* sector +0: eight CRC-16s, one per sector from +4 */
    RB_IDB_STOCK_CRC16_COUNT = 8u,
    RB_IDB_STOCK_SEC1_AREA_SIZE = 0x02u, /* sector +1: firmware area size (non-zero) */
    RB_IDB_STOCK_SEC1_TAG = 0x0Au,       /* sector +1: "NANO" */
    RB_IDB_STOCK_SEC2_SEC0_CRC16 = 0x1EEu,
    RB_IDB_STOCK_SEC2_SEC1_CRC16 = 0x1F0u,
    RB_IDB_STOCK_SEC2_BODY_CRC32 = 0x1F2u,
    RB_IDB_STOCK_SEC2_TAG = 0x1FAu, /* sector +2: "CRC" */
    RB_IDB_STOCK_FIRST_STAGE_SECTOR = 4u,
    RB_IDB_STOCK_BODY_SECTORS = 48u /* sectors +4..+51 covered by the Rockchip CRC-32 */
};

/* Verify a compact rippl-boot ID block copy: raw and plain header magics, the scrambled flag
 * (stages must be RC4-scrambled), the exact stage layout (Stage 1 at +1, Stage 2 at +2..+33,
 * no Stage 1 duplicate), the header CRC over the header fields and the on-disk Stage 1 sector,
 * the RK26 stage tags, and the Stage 2 self-check CRC. */
bool rb_idb_verify_rippl(const uint8_t *copy_buf, size_t length);

/* Verify a 53-sector stock ID block copy before restoring it:
 * - raw header magic 0xFCDC8C3B and unscrambled 0x0FF0AA55
 * - sector +1 "NANO" tag and firmware area size != 0
 * - sector +0 eight CRC-16/CCITT (init 0xFFFF) over on-disk sectors +4..+11
 * - sector +2 CRC-16 (init 0) over unscrambled sector +0, sector +1, and Rockchip CRC-32 over
 *   on-disk sectors +4..+51
 * - RK26 tags at the end of every stage
 * - no rippl-boot Stage 2 (RBS2), so a backup taken after install is never restored as stock */
bool rb_idb_verify_stock(const uint8_t *copy_buf, size_t length);

#endif
