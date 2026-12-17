/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_rc4.h"

/* Standard Rockchip ID block RC4 key (publicly documented in U-Boot tools/rkcommon.c). */
static const uint8_t RK_RC4_KEY[16] = {
    0x7Cu, 0x4Eu, 0x03u, 0x04u, 0x55u, 0x05u, 0x09u, 0x07u,
    0x2Du, 0x2Cu, 0x7Bu, 0x38u, 0x17u, 0x0Du, 0x17u, 0x11u,
};

void rb_rk_rc4(uint8_t *data, size_t length)
{
    uint8_t s[256];
    for (uint32_t i = 0u; i < 256u; i++) {
        s[i] = (uint8_t)i;
    }
    uint8_t j = 0;
    for (uint32_t i = 0u; i < 256u; i++) {
        j = (uint8_t)(j + s[i] + RK_RC4_KEY[i & 15u]);
        uint8_t tmp = s[i];
        s[i] = s[j];
        s[j] = tmp;
    }
    uint8_t i = 0;
    j = 0;
    for (size_t n = 0u; n < length; n++) {
        i = (uint8_t)(i + 1u);
        j = (uint8_t)(j + s[i]);
        uint8_t tmp = s[i];
        s[i] = s[j];
        s[j] = tmp;
        data[n] ^= s[(uint8_t)(s[i] + s[j])];
    }
}
