/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_boot_log.h"

#include "rb_crc.h"

#include <string.h>

static void copy_last_error(char dst[BOOT_LOG_LAST_ERROR_BYTES], const char *src)
{
    memset(dst, 0, BOOT_LOG_LAST_ERROR_BYTES);
    if (src == NULL) {
        return;
    }
    /* Cap at BOOT_LOG_LINE_MAX (45 chars) so the line always fits unwrapped on screen. */
    size_t out = 0u;
    for (size_t i = 0u; src[i] != '\0' && out < BOOT_LOG_LINE_MAX; i++) {
        char c = src[i];
        if (c == '\r' || c == '\n') {
            break;
        }
        dst[out++] = (c >= 0x20 && c <= 0x7E) ? c : '?';
    }
    dst[out] = '\0';
}

static uint32_t header_crc(const BootLogHeader *header)
{
    return rb_crc32_ieee((const uint8_t *)header, sizeof(*header) - sizeof(header->header_crc32));
}

void rb_boot_log_start(BootLogHeader *header, uint32_t session_id)
{
    memset(header, 0, sizeof(*header));
    header->magic = BOOT_LOG_MAGIC;
    header->version = BOOT_ABI_VERSION;
    header->status = BOOT_LOG_STATUS_RUNNING;
    header->session_id = session_id;
    header->byte_length = 0u;
    header->body_crc32 = rb_crc32_ieee(NULL, 0u);
    header->header_crc32 = header_crc(header);
}

void rb_boot_log_finish(BootLogHeader *header, uint16_t status, const uint8_t *body,
                        uint32_t body_len, const char *last_error)
{
    uint32_t clamped =
        body_len > RB_BOOT_LOG_MAX_BODY_BYTES ? RB_BOOT_LOG_MAX_BODY_BYTES : body_len;
    if (body == NULL) {
        clamped = 0u;
    }
    header->magic = BOOT_LOG_MAGIC;
    header->version = BOOT_ABI_VERSION;
    header->status = status;
    header->byte_length = clamped;
    header->body_crc32 = rb_crc32_ieee(body, clamped);
    copy_last_error(header->last_error, status == BOOT_LOG_STATUS_FAILED ? last_error : NULL);
    header->header_crc32 = header_crc(header);
}

bool rb_boot_log_header_valid(const BootLogHeader *header)
{
    if (header == NULL || header->magic != BOOT_LOG_MAGIC || header->version != BOOT_ABI_VERSION) {
        return false;
    }
    if (header->status != BOOT_LOG_STATUS_RUNNING && header->status != BOOT_LOG_STATUS_OK &&
        header->status != BOOT_LOG_STATUS_FAILED) {
        return false;
    }
    if (header->byte_length > RB_BOOT_LOG_MAX_BODY_BYTES) {
        return false;
    }
    if (header->last_error[BOOT_LOG_LAST_ERROR_BYTES - 1u] != '\0') {
        return false;
    }
    return header->header_crc32 == header_crc(header);
}

bool rb_boot_log_valid(const BootLogHeader *header, const uint8_t *body, size_t body_cap)
{
    if (!rb_boot_log_header_valid(header)) {
        return false;
    }
    if (header->byte_length > body_cap) {
        return false;
    }
    if (header->byte_length > 0u && body == NULL) {
        return false;
    }
    return rb_crc32_ieee(body, header->byte_length) == header->body_crc32;
}

bool rb_boot_log_failed(const BootLogHeader *header)
{
    if (!rb_boot_log_header_valid(header)) {
        return false;
    }
    /* Both an explicit failure and a RUNNING header left behind by power loss count as failed. */
    return header->status != BOOT_LOG_STATUS_OK;
}
