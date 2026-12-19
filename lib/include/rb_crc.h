/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_CRC_H
#define RB_CRC_H

#include <stddef.h>
#include <stdint.h>

/* Standard IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320, init/final XOR 0xFFFFFFFF) */
uint32_t rb_crc32_ieee_update(uint32_t state, const uint8_t *data, size_t length);
uint32_t rb_crc32_ieee(const uint8_t *data, size_t length);
/* The same CRC from a 1 KiB byte table (rb_crc_table.c), for checking whole images */
uint32_t rb_crc32_ieee_update_fast(uint32_t state, const uint8_t *data, size_t length);

/* Rockchip CRC-32 (MSB-first polynomial 0x04C10DB7, initial value 0, no final XOR) */
uint32_t rb_crc32_rk_update(uint32_t state, const uint8_t *data, size_t length);
uint32_t rb_crc32_rk(const uint8_t *data, size_t length);

/* CRC-16/CCITT (MSB-first polynomial 0x1021, caller-specified init: 0xFFFF or 0x0000) */
uint16_t rb_crc16_ccitt(uint16_t init, const uint8_t *data, size_t length);

#endif
