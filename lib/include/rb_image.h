/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_IMAGE_H
#define RB_IMAGE_H

#include "rippl_boot/boot_abi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Seal a BootImageHeader's header_crc32. */
void rb_image_header_seal(BootImageHeader *header);

/* Validate firmware image header fields, segment bounds, non-overlap, entry vector, and CRC.
 * slot_bytes is the byte capacity of the eMMC slot holding this image. Every loaded segment
 * must lie inside the boot range [512, boot_size), and boot_size must not exceed image_size. */
bool rb_image_header_valid(const BootImageHeader *header, uint16_t expected_model,
                           uint32_t slot_bytes);

/* Seal and validate a boot0 recovery module header. */
void rb_recovery_header_seal(BootRecoveryHeader *header);
bool rb_recovery_header_valid(const BootRecoveryHeader *header, uint16_t expected_model,
                              uint32_t copy_bytes);

/* Validate a Stage 2 loader's self-check header: body_size must equal image_size, and the
 * body CRC must match. */
bool rb_stage2_self_check(const uint8_t *image, size_t image_size, uint32_t header_offset);

#endif
