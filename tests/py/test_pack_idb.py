# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for tools/pack_idb.py."""

import struct
import unittest

import idb_layout as L
import pack_idb
from rk_crypto import crc32_ieee, rk_rc4

SECTOR = L.SECTOR_SIZE


class PackIdbTest(unittest.TestCase):
    def _pack(self):
        stage1 = b"\x00\x20\x00\x03\x09\x00\x00\x03\x70\x47"
        stage2 = bytes((i * 7 + 3) & 0xFF for i in range(5000))
        return stage1, stage2, pack_idb.pack_idb_copy(stage1, stage2)

    def test_compact_layout_header_crc_and_rk26_tags(self):
        stage1, stage2, copy = self._pack()
        self.assertEqual(34 * SECTOR, len(copy))
        self.assertEqual(L.RIPPL_COPY_BYTES, len(copy))
        self.assertEqual(L.IDB_RAW_MAGIC, struct.unpack_from("<I", copy, 0)[0])

        sec0 = rk_rc4(copy[0:SECTOR])
        self.assertEqual(L.IDB_PLAIN_MAGIC, struct.unpack_from("<I", sec0, 0)[0])
        self.assertEqual(0, struct.unpack_from("<I", sec0, L.HDR_FLAGS_OFFSET)[0] & 1)
        self.assertEqual(
            (L.RIPPL_STAGE2_SECTOR, L.RIPPL_STAGE2_SECTORS),
            struct.unpack_from("<II", sec0, L.HDR_STAGE2_OFFSET),
        )
        self.assertEqual(
            (L.RIPPL_STAGE1_SECTOR, L.RIPPL_STAGE1_SECTORS),
            struct.unpack_from("<II", sec0, L.HDR_STAGE1_OFFSET),
        )
        self.assertEqual((0, 0), struct.unpack_from("<II", sec0, L.HDR_STAGE1_DUP_OFFSET))
        self.assertEqual(b"RBC1", bytes(sec0[L.HEADER_CRC_OFFSET:L.HEADER_CRC_OFFSET + 4]))
        crc = struct.unpack_from("<I", sec0, L.HEADER_CRC_OFFSET + 4)[0]
        stage1_disk = copy[L.RIPPL_STAGE1_SECTOR * SECTOR:(L.RIPPL_STAGE1_SECTOR + 1) * SECTOR]
        self.assertEqual(crc32_ieee(sec0[:L.HEADER_CRC_SPAN] + stage1_disk), crc)
        self.assertEqual(bytes(SECTOR - (L.HEADER_CRC_OFFSET + 8)), sec0[L.HEADER_CRC_OFFSET + 8:])

        st1_plain = rk_rc4(stage1_disk)
        self.assertEqual(stage1, st1_plain[: len(stage1)])
        self.assertEqual(L.IDB_STAGE_TAG, st1_plain[-4:])

        first = L.RIPPL_STAGE2_SECTOR
        st2_plain = b"".join(
            rk_rc4(copy[(first + s) * SECTOR:(first + s + 1) * SECTOR])
            for s in range(L.RIPPL_STAGE2_SECTORS)
        )
        self.assertEqual(L.IDB_STAGE_TAG, st2_plain[-4:])
        magic, body_size, stored_crc = struct.unpack_from(
            "<III", st2_plain, L.STAGE2_HEADER_OFFSET
        )
        self.assertEqual(L.STAGE2_MAGIC, magic)
        self.assertEqual(len(stage2), body_size)
        zeroed = bytearray(st2_plain[:body_size])
        struct.pack_into("<I", zeroed, L.STAGE2_HEADER_OFFSET + 8, 0)
        self.assertEqual(crc32_ieee(bytes(zeroed)), stored_crc)

    def test_oversized_stages_are_rejected(self):
        pack_idb.pack_idb_copy(bytes(L.RIPPL_STAGE1_MAX_BYTES), bytes(1024))
        with self.assertRaises(ValueError):
            pack_idb.pack_idb_copy(bytes(L.RIPPL_STAGE1_MAX_BYTES + 1), bytes(1024))
        pack_idb.pack_idb_copy(bytes(10), bytes(L.RIPPL_STAGE2_MAX_BYTES))
        with self.assertRaises(ValueError):
            pack_idb.pack_idb_copy(bytes(10), bytes(L.RIPPL_STAGE2_MAX_BYTES + 1))


if __name__ == "__main__":
    unittest.main()
