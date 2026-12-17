# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for tools/make_rknanofw.py."""

import struct
import unittest

import make_rknanofw as R

ENTRY_PC = R.RKNANOFW_CODE_BASE + 9


class MakeRknanofwTest(unittest.TestCase):
    def test_build_rknanofw_header_table_and_trailer_match(self):
        vec = struct.pack("<II", R.RKNANOFW_DATA_BASE, ENTRY_PC)
        code = vec + b"\x00\xBF" * 300
        data = vec + b"\x11\x22\x33\x44"
        img = R.build_rknanofw(
            code, data, bss_size=256, entry_sp=R.RKNANOFW_DATA_BASE, entry_pc=ENTRY_PC
        )
        self.assertEqual(R.RKNANOFW_MAGIC, img[R.SECTOR_SIZE - 8:R.SECTOR_SIZE])
        fw_size = struct.unpack_from("<I", img, 0x1F4)[0]
        self.assertEqual(len(img) - R.SECTOR_SIZE, fw_size)
        self.assertEqual(img[:R.SECTOR_SIZE], img[fw_size:fw_size + R.SECTOR_SIZE])
        self.assertEqual(b"RIPPL\x00\x00\x00", img[0x030:0x038])

        base, count = struct.unpack_from("<II", img, R.SECTOR_SIZE)
        self.assertEqual(R.RKNANOFW_CODE_BASE, base)
        self.assertEqual(R.TABLE_CAPACITY, count)
        r0 = struct.unpack_from("<4I", img, R.TABLE_OFFSET)
        r1 = struct.unpack_from("<4I", img, R.TABLE_OFFSET + R.ROW_SIZE)
        self.assertEqual(0x03050B68, R.ROW0_SRC)
        self.assertEqual((R.ROW0_SRC, R.RKNANOFW_CODE_BASE, len(code), R.ROW0_SRC + len(code)), r0)
        self.assertEqual(
            (R.RKNANOFW_DATA_BASE, len(data), R.RKNANOFW_DATA_BASE + len(data), len(data) + 256),
            r1,
        )
        self.assertEqual(code, img[R.CODE_OFFSET:R.CODE_OFFSET + len(code)])
        data_off = R.CODE_OFFSET + len(code)
        self.assertEqual(data, img[data_off:data_off + len(data)])

    def test_rejects_non_empty_data_without_vector_prefix(self):
        code = b"\x00\xBF" * 32
        with self.assertRaises(ValueError):
            R.build_rknanofw(
                code,
                b"\x11\x22\x33\x44",
                bss_size=0,
                entry_sp=R.RKNANOFW_DATA_BASE,
                entry_pc=ENTRY_PC,
            )

    def test_rejects_negative_bss_and_a_file_too_big_to_load(self):
        vec = struct.pack("<II", R.RKNANOFW_DATA_BASE, ENTRY_PC)
        code = b"\x00\xBF" * 32
        with self.assertRaisesRegex(ValueError, "bss_size"):
            R.build_rknanofw(
                code, b"", bss_size=-4, entry_sp=R.RKNANOFW_DATA_BASE, entry_pc=ENTRY_PC
            )
        # The code alone fits below the limit, but not once the table before it and the data
        # after it are loaded with it.
        room = R.RKNANOFW_CODE_LIMIT - R.ROW0_SRC
        for size, fits in ((room - len(vec), True), (room - len(vec) + 4, False)):
            with self.subTest(size=size):
                big = bytes(size)
                self.assertLessEqual(R.RKNANOFW_CODE_BASE + size, R.RKNANOFW_CODE_LIMIT)
                kwargs = dict(bss_size=0, entry_sp=R.RKNANOFW_DATA_BASE, entry_pc=ENTRY_PC)
                if fits:
                    R.build_rknanofw(big, b"", **kwargs)
                else:
                    with self.assertRaisesRegex(ValueError, "as loaded"):
                        R.build_rknanofw(big, b"", **kwargs)

    def test_rejects_over_long_tag_and_brand(self):
        code = b"\x00\xBF" * 32
        args = dict(bss_size=0, entry_sp=R.RKNANOFW_DATA_BASE, entry_pc=ENTRY_PC)
        R.build_rknanofw(code, b"", tag="12345678", **args)
        with self.assertRaisesRegex(ValueError, "tag must be at most 8"):
            R.build_rknanofw(code, b"", tag="123456789", **args)
        with self.assertRaisesRegex(ValueError, "brand must be at most 8"):
            R.build_rknanofw(code, b"", brand="123456789", **args)

    def test_pad4(self):
        self.assertEqual(b"", R._pad4(b""))
        self.assertEqual(b"\x01\x00\x00\x00", R._pad4(b"\x01"))
        self.assertEqual(b"\x01\x02\x03\x04", R._pad4(b"\x01\x02\x03\x04"))


if __name__ == "__main__":
    unittest.main()
