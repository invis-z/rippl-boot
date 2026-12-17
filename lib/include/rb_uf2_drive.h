/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_UF2_DRIVE_H
#define RB_UF2_DRIVE_H

#include "rb_uf2.h"
#include "rippl_boot/boot_abi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    RB_DRIVE_SECTOR_SIZE = 512u,
    /* 128 MiB virtual FAT16 drive (fits full 34 MiB / 68 MiB UF2 files cleanly) */
    RB_DRIVE_TOTAL_SECTORS = 262144u,
    RB_DRIVE_INFO_MAX_BYTES = 1024u,
    RB_DRIVE_FAILED_MAX_BYTES = 4096u
};

typedef enum RbDriveTarget {
    RB_DRIVE_TARGET_NONE = 0,
    RB_DRIVE_TARGET_FIRMWARE = 1,
    RB_DRIVE_TARGET_RECOVERY = 2
} RbDriveTarget;

typedef struct RbDriveCallbacks {
    void *ctx;
    /* Called once when the first valid UF2 block of a session arrives. */
    void (*on_session_start)(void *ctx, RbDriveTarget target, uint32_t total_blocks);
    /* Write a UF2 payload chunk (1..256 bytes at offset block_no * 256) to the target. */
    bool (*write_chunk)(void *ctx, RbDriveTarget target, uint32_t offset, const uint8_t *data,
                        uint32_t length);
    /* Called when all blocks of a UF2 transfer have arrived; return true once the written side
     * is flushed (its verify and the mirror copy run later, outside this callback). */
    bool (*on_complete)(void *ctx, RbDriveTarget target, uint32_t total_bytes);
    /* Called on protocol or write error with a <=45-char diagnostic line. */
    void (*on_error)(void *ctx, const char *message);
    /* Called once with a <=45-char line when the UF2 also holds another image type. */
    void (*on_warning)(void *ctx, const char *message);
} RbDriveCallbacks;

typedef struct RbUf2Drive {
    uint16_t model_id;
    uint32_t fw_max_bytes;
    uint32_t rec_max_bytes;
    RbDriveCallbacks cb;

    /* Static virtual files prepared at mount time (never mutated while mounted). */
    char info_txt[RB_DRIVE_INFO_MAX_BYTES];
    uint32_t info_len;
    char failed_txt[RB_DRIVE_FAILED_MAX_BYTES];
    uint32_t failed_len;

    RbDriveTarget active_target;
    uint32_t total_bytes;
    bool completed;
    bool failed;
    bool other_warned;
    RbUf2Session uf2;
} RbUf2Drive;

/* Initialise virtual FAT16 UF2 drive with static INFO_UF2.TXT and optional FAILED.TXT content. */
void rb_uf2_drive_init(RbUf2Drive *drive, uint16_t model_id, uint32_t fw_max_bytes,
                       uint32_t rec_max_bytes, const char *info_txt, uint32_t info_len,
                       const char *failed_txt, uint32_t failed_len, RbDriveCallbacks cb);

/* Read one 512-byte virtual FAT16 sector (boot sector, FAT, root dir, or static file data). */
void rb_uf2_drive_read_sector(const RbUf2Drive *drive, uint32_t lba,
                              uint8_t out[RB_DRIVE_SECTOR_SIZE]);

/* Process one 512-byte sector written by the host OS. Non-UF2 sectors are silently ignored. */
void rb_uf2_drive_write_sector(RbUf2Drive *drive, uint32_t lba,
                               const uint8_t in[RB_DRIVE_SECTOR_SIZE]);

#endif
