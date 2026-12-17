/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_BOOT_LOG_H
#define RB_BOOT_LOG_H

#include "rippl_boot/boot_abi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    RB_BOOT_LOG_MAX_BODY_BYTES = (BOOT1_LOG_SECTORS - 1u) * BOOT_SECTOR_SIZE
};

/* Initialise a fresh running log header for a new session. */
void rb_boot_log_start(BootLogHeader *header, uint32_t session_id);

/* Finalise a session header (BOOT_LOG_STATUS_OK or BOOT_LOG_STATUS_FAILED), sealing CRCs. */
void rb_boot_log_finish(BootLogHeader *header, uint16_t status, const uint8_t *body,
                        uint32_t body_len, const char *last_error);

/* Validate header magic, version, status, bounds, and header_crc32. */
bool rb_boot_log_header_valid(const BootLogHeader *header);

/* Validate both header and body CRC-32. */
bool rb_boot_log_valid(const BootLogHeader *header, const uint8_t *body, size_t body_cap);

/* Return true if the header represents a failed or power-interrupted session. */
bool rb_boot_log_failed(const BootLogHeader *header);

#endif
