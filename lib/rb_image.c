/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_image.h"

#include "rb_crc.h"
#include "rb_le.h"

static bool ram_range_valid(uint32_t addr, uint32_t size)
{
    if (size == 0u) {
        return false;
    }
    if (addr < BOOT_CORE0_RAM_START || addr >= BOOT_STAGE2_RAM_START) {
        return false;
    }
    return size <= BOOT_STAGE2_RAM_START - addr;
}

static bool segments_overlap(const BootImageSegment *a, const BootImageSegment *b)
{
    uint64_t a_start = a->load_addr;
    uint64_t a_end = a_start + a->mem_size;
    uint64_t b_start = b->load_addr;
    uint64_t b_end = b_start + b->mem_size;
    return a_start < b_end && b_start < a_end;
}

static bool valid_entry_vector(uint32_t sp, uint32_t pc)
{
    /* Stack pointer must be 8-byte aligned inside Core 0 SRAM; PC must be Thumb below Stage 2. */
    bool sp_ok = (sp & 7u) == 0u && sp > BOOT_CORE0_RAM_START && sp <= BOOT_CORE0_RAM_END;
    uint32_t pc_even = pc & ~1u;
    bool pc_ok =
        (pc & 1u) != 0u && pc_even >= BOOT_CORE0_RAM_START && pc_even < BOOT_STAGE2_RAM_START;
    return sp_ok && pc_ok;
}

void rb_image_header_seal(BootImageHeader *header)
{
    header->header_crc32 =
        rb_crc32_ieee((const uint8_t *)header, sizeof(*header) - sizeof(header->header_crc32));
}

bool rb_image_header_valid(const BootImageHeader *header, uint16_t expected_model,
                           uint32_t slot_bytes)
{
    if (header == NULL || slot_bytes <= BOOT_SECTOR_SIZE) {
        return false;
    }
    if (header->magic != BOOT_IMAGE_MAGIC || header->version != BOOT_ABI_VERSION ||
        header->model_id != expected_model) {
        return false;
    }
    if (header->segment_count == 0u || header->segment_count > BOOT_MAX_SEGMENTS) {
        return false;
    }
    if (header->image_size <= BOOT_SECTOR_SIZE || header->image_size > slot_bytes) {
        return false;
    }
    if (header->boot_size <= BOOT_SECTOR_SIZE || header->boot_size > header->image_size) {
        return false;
    }
    if (header->build_tag[BOOT_BUILD_TAG_BYTES - 1u] != '\0') {
        return false;
    }
    if (!valid_entry_vector(header->entry_sp, header->entry_pc)) {
        return false;
    }
    uint32_t expected_crc =
        rb_crc32_ieee((const uint8_t *)header, sizeof(*header) - sizeof(header->header_crc32));
    if (header->header_crc32 != expected_crc) {
        return false;
    }

    uint32_t pc_even = header->entry_pc & ~1u;
    bool pc_in_loaded_segment = false;

    for (uint32_t i = 0u; i < header->segment_count; i++) {
        const BootImageSegment *s = &header->segments[i];
        if (s->mem_size == 0u || s->file_size > s->mem_size) {
            return false;
        }
        if ((s->load_addr & 3u) != 0u || !ram_range_valid(s->load_addr, s->mem_size)) {
            return false;
        }
        if (s->file_size > 0u) {
            if (s->file_offset < BOOT_SECTOR_SIZE || s->file_offset >= header->boot_size ||
                s->file_size > header->boot_size - s->file_offset) {
                return false;
            }
            if (pc_even >= s->load_addr && pc_even - s->load_addr < s->file_size) {
                pc_in_loaded_segment = true;
            }
        }
        for (uint32_t j = 0u; j < i; j++) {
            if (segments_overlap(s, &header->segments[j])) {
                return false;
            }
        }
    }

    return pc_in_loaded_segment;
}

void rb_recovery_header_seal(BootRecoveryHeader *header)
{
    header->header_crc32 =
        rb_crc32_ieee((const uint8_t *)header, sizeof(*header) - sizeof(header->header_crc32));
}

bool rb_recovery_header_valid(const BootRecoveryHeader *header, uint16_t expected_model,
                              uint32_t copy_bytes)
{
    if (header == NULL || copy_bytes <= BOOT_SECTOR_SIZE) {
        return false;
    }
    if (header->magic != BOOT_RECOVERY_MAGIC || header->version != BOOT_ABI_VERSION ||
        header->model_id != expected_model) {
        return false;
    }
    if (header->build_tag[BOOT_BUILD_TAG_BYTES - 1u] != '\0') {
        return false;
    }
    if (header->body_size == 0u || header->body_size > header->mem_size ||
        header->body_size > copy_bytes - BOOT_SECTOR_SIZE) {
        return false;
    }
    if ((header->load_addr & 3u) != 0u || !ram_range_valid(header->load_addr, header->mem_size)) {
        return false;
    }
    if (!valid_entry_vector(header->entry_sp, header->entry_pc)) {
        return false;
    }
    uint32_t pc_even = header->entry_pc & ~1u;
    if (pc_even < header->load_addr || pc_even - header->load_addr >= header->body_size) {
        return false;
    }
    uint32_t expected_crc =
        rb_crc32_ieee((const uint8_t *)header, sizeof(*header) - sizeof(header->header_crc32));
    return header->header_crc32 == expected_crc;
}

bool rb_stage2_self_check(const uint8_t *image, size_t image_size, uint32_t header_offset)
{
    size_t header_end = (size_t)header_offset + sizeof(BootStage2Header);
    if (image == NULL || header_offset > image_size || header_end > image_size ||
        (header_offset & 3u) != 0u) {
        return false;
    }
    uint32_t magic = rb_read_le32(image + header_offset);
    uint32_t body_size = rb_read_le32(image + header_offset + 4u);
    uint32_t expected_crc = rb_read_le32(image + header_offset + 8u);
    /* The CRC must cover the whole image: a shorter body_size would leave code unchecked. */
    if (magic != BOOT_STAGE2_MAGIC || body_size != image_size) {
        return false;
    }
    /* Compute CRC-32 over [0..body_size) with the 4-byte body_crc32 slot treated as zero. */
    uint32_t crc_field_offset = header_offset + 8u;
    uint8_t zeros[4] = {0u, 0u, 0u, 0u};
    uint32_t state = 0xFFFFFFFFu;
    state = rb_crc32_ieee_update(state, image, crc_field_offset);
    state = rb_crc32_ieee_update(state, zeros, sizeof(zeros));
    state = rb_crc32_ieee_update(state, image + crc_field_offset + 4u,
                                 body_size - (crc_field_offset + 4u));
    return (~state) == expected_crc;
}
