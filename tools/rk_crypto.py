# SPDX-License-Identifier: GPL-2.0-or-later
"""Rockchip RC4 and CRC helpers shared by the rippl-boot host tools.

CRC variants: IEEE 802.3 CRC-32, Rockchip MSB-first CRC-32 and CRC-16/CCITT.
"""

import zlib

RK_RC4_KEY = bytes((
    0x7C, 0x4E, 0x03, 0x04, 0x55, 0x05, 0x09, 0x07,
    0x2D, 0x2C, 0x7B, 0x38, 0x17, 0x0D, 0x17, 0x11,
))
RK_CRC32_POLY = 0x04C10DB7
CRC16_CCITT_POLY = 0x1021


def rk_rc4(data: bytes) -> bytes:
    """Apply Rockchip's standard 16-byte ID block RC4 stream cipher."""
    s = list(range(256))
    j = 0
    for i in range(256):
        j = (j + s[i] + RK_RC4_KEY[i & 15]) & 0xFF
        s[i], s[j] = s[j], s[i]
    out = bytearray(len(data))
    i = 0
    j = 0
    for idx, b in enumerate(data):
        i = (i + 1) & 0xFF
        j = (j + s[i]) & 0xFF
        s[i], s[j] = s[j], s[i]
        out[idx] = b ^ s[(s[i] + s[j]) & 0xFF]
    return bytes(out)


def crc32_ieee(data: bytes) -> int:
    """Standard IEEE 802.3 CRC-32."""
    return zlib.crc32(data) & 0xFFFFFFFF


def _make_rk_crc32_table() -> tuple[int, ...]:
    """Build the MSB-first lookup table for crc32_rk (polynomial 0x04C10DB7)."""
    table = []
    for i in range(256):
        v = i << 24
        for _ in range(8):
            v = ((v << 1) ^ RK_CRC32_POLY) if (v & 0x80000000) else (v << 1)
            v &= 0xFFFFFFFF
        table.append(v)
    return tuple(table)


_RK_CRC32_TABLE = _make_rk_crc32_table()


def crc32_rk(data: bytes, init: int = 0) -> int:
    """Rockchip MSB-first CRC-32 (polynomial 0x04C10DB7, initial 0, no final XOR)."""
    crc = init & 0xFFFFFFFF
    for b in data:
        crc = ((crc << 8) & 0xFFFFFFFF) ^ _RK_CRC32_TABLE[((crc >> 24) ^ b) & 0xFF]
    return crc


def crc16_ccitt(data: bytes, init: int = 0xFFFF) -> int:
    """MSB-first CRC-16/CCITT (polynomial 0x1021)."""
    crc = init & 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ CRC16_CCITT_POLY) if (crc & 0x8000) else (crc << 1)
            crc &= 0xFFFF
    return crc
