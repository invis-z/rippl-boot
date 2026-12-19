/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_RKNANOD_EMMC_WRITE_H
#define RB_RKNANOD_EMMC_WRITE_H

#include "rippl_boot/boot_abi.h"
#include "rknanod_emmc.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Accumulates UF2 payload chunks (1..476 bytes at arbitrary 4-byte-aligned offsets, including
 * writes straddling 512-byte boundaries) into aligned 512-byte eMMC sector writes, performing
 * read-modify-write only when a sector is partially written before flushing.
 *
 * The sector at base_lba, the image's header, goes to the card last. The first flush wipes the
 * header already there; the new one is kept in head_buf until rb_sector_stream_commit(). Stage 2
 * boots a firmware slot on its header and boot range alone, so a slot must not carry a valid
 * header before the rest of the image is written: a stream that stops leaves the slot invalid.
 */
typedef struct RbSectorStream {
    RbEmmcPart part;
    uint32_t base_lba;
    uint32_t pending_lba;
    uint16_t pending_count; /* 0 = clean, 1..511 = partial (RMW on flush), 512 = full */
    uint8_t pending_dirty[BOOT_SECTOR_SIZE / 8u]; /* 1 bit per byte of pending_buf */
    uint8_t pending_buf[BOOT_SECTOR_SIZE] __attribute__((aligned(4)));
    bool head_wiped; /* the sector at base_lba has been zeroed on the card */
    bool head_held;  /* head_buf holds the new header, not yet on the card */
    uint8_t head_buf[BOOT_SECTOR_SIZE] __attribute__((aligned(4)));
} RbSectorStream;

/*
 * Write count 512-byte sectors starting at lba on the currently selected partition.
 * Refuses unless expected_part matches the last successful rb_emmc_select_part().
 * When RB_ALLOW_IDB_WRITE is not defined, refuses user-area writes below
 * BOOT_IDB_RESERVED_END_SECTOR (the ID block area). A failed block write runs the
 * controller/card recovery sequence (rb_emmc_recover_after_error) before returning false.
 */
bool rb_emmc_write_sectors(RbEmmcPart expected_part, uint32_t lba, uint32_t count, const void *buf);

/* Initialise a byte-chunk-to-512-byte sector stream targeting part at base_lba. */
void rb_sector_stream_init(RbSectorStream *s, RbEmmcPart part, uint32_t base_lba);

/* Discard any buffered partial sector without writing to eMMC. */
void rb_sector_stream_reset(RbSectorStream *s);

/* Buffer an arbitrary payload chunk (handling cross-sector splits) and flush completed sectors. */
bool rb_sector_stream_write(RbSectorStream *s, uint32_t offset, const uint8_t *data,
                            uint32_t length);

/* Flush any buffered partial sector via read-modify-write. The header sector is not written
 * here but kept for rb_sector_stream_commit(). */
bool rb_sector_stream_flush(RbSectorStream *s);

/* End the stream: flush, then write the header sector. False if no header was streamed. */
bool rb_sector_stream_commit(RbSectorStream *s);

#if defined(RB_ALLOW_IDB_WRITE) && RB_ALLOW_IDB_WRITE
/*
 * Write all 5 RKNanoD ID block copies (0x40 + k * 0x400), one copy at a time with
 * full read-back verification before advancing to the next copy. Each copy's header
 * is zeroed first and written last, so an interrupted copy is skipped by the ROM.
 * Compiled only into the RAM-run maskrom repair build.
 */
bool rb_emmc_write_idb_copies(const uint8_t *copy_bytes, size_t copy_len);
#endif

#endif
