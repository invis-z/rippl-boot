/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_LE_H
#define RB_LE_H

#include <stdint.h>

/* Little-endian loads from byte buffers of any alignment (internal helper for lib/). */

static inline uint16_t rb_read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rb_read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

#endif
