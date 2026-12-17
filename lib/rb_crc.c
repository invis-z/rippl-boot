/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_crc.h"

/* Compact 64-byte nibble table for reflected IEEE 802.3 CRC-32 (0xEDB88320). */
static const uint32_t CRC32_IEEE_NIBBLE[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u,
    0x4DB26158u, 0x5005713Cu, 0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

uint32_t rb_crc32_ieee_update(uint32_t state, const uint8_t *data, size_t length)
{
    uint32_t crc = state;
    for (size_t i = 0u; i < length; i++) {
        crc ^= (uint32_t)data[i];
        crc = (crc >> 4) ^ CRC32_IEEE_NIBBLE[crc & 0x0Fu];
        crc = (crc >> 4) ^ CRC32_IEEE_NIBBLE[crc & 0x0Fu];
    }
    return crc;
}

uint32_t rb_crc32_ieee(const uint8_t *data, size_t length)
{
    return ~rb_crc32_ieee_update(0xFFFFFFFFu, data, length);
}

uint32_t rb_crc32_rk_update(uint32_t state, const uint8_t *data, size_t length)
{
    uint32_t crc = state;
    for (size_t i = 0u; i < length; i++) {
        crc ^= (uint32_t)data[i] << 24;
        for (int bit = 0; bit < 8; bit++) {
            if ((crc & 0x80000000u) != 0u) {
                crc = (crc << 1) ^ 0x04C10DB7u;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

uint32_t rb_crc32_rk(const uint8_t *data, size_t length)
{
    return rb_crc32_rk_update(0u, data, length);
}

uint16_t rb_crc16_ccitt(uint16_t init, const uint8_t *data, size_t length)
{
    uint32_t crc = init;
    for (size_t i = 0u; i < length; i++) {
        crc ^= (uint32_t)data[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            if ((crc & 0x8000u) != 0u) {
                crc = ((crc << 1) ^ 0x1021u) & 0xFFFFu;
            } else {
                crc = (crc << 1) & 0xFFFFu;
            }
        }
    }
    return (uint16_t)crc;
}
