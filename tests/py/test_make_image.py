# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for tools/make_image.py."""

import struct
import unittest

import make_image
from make_image import (
    DEFAULT_ENTRY_SP,
    HEADER_CRC_OFFSET,
    IMAGE_BODY_CRC_OFFSET,
    IMAGE_SEGMENT_BYTES,
    IMAGE_SEGMENTS_OFFSET,
    RECOVERY_BODY_CRC_OFFSET,
    RECOVERY_LOAD_ADDR_OFFSET,
    SECTOR_SIZE,
)
from rk_crypto import crc32_ieee

CODE_ADDR = 0x03050000
MODEL_8GB = make_image.MODELS["8gb"]


class MakeImageTest(unittest.TestCase):
    def test_build_firmware_image_header_and_crcs(self):
        segs = [
            make_image.LoadSegment(CODE_ADDR, b"\x01\x02\x03\x04\x05", 8),
            make_image.LoadSegment(DEFAULT_ENTRY_SP, b"\xAA\xBB", 0x100),
        ]
        img = make_image.build_firmware_image(
            segs,
            entry_sp=DEFAULT_ENTRY_SP,
            entry_pc=CODE_ADDR | 1,
            model_id=MODEL_8GB,
            build_tag="abc1234",
        )
        magic, ver, model, flags, tag, sp, pc, count, size, body_crc = struct.unpack_from(
            "<IHHI16sIIIII", img, 0
        )
        self.assertEqual(make_image.IMAGE_MAGIC, magic)
        self.assertEqual(b"RBFW", img[:4])
        self.assertEqual((make_image.ABI_VERSION, MODEL_8GB, 0), (ver, model, flags))
        self.assertEqual(b"abc1234", tag.rstrip(b"\x00"))
        self.assertEqual((DEFAULT_ENTRY_SP, CODE_ADDR | 1, 2), (sp, pc, count))
        self.assertEqual(len(img), size)
        self.assertEqual(
            body_crc, struct.unpack_from("<I", img, IMAGE_BODY_CRC_OFFSET)[0]
        )
        self.assertEqual(crc32_ieee(img[SECTOR_SIZE:]), body_crc)
        self.assertEqual(
            crc32_ieee(img[:HEADER_CRC_OFFSET]),
            struct.unpack_from("<I", img, HEADER_CRC_OFFSET)[0],
        )

        # The second segment is 4-byte aligned in the image body.
        off1, addr1, fsz1, msz1 = struct.unpack_from(
            "<IIII", img, IMAGE_SEGMENTS_OFFSET + IMAGE_SEGMENT_BYTES
        )
        self.assertEqual(0, off1 % 4)
        self.assertEqual((DEFAULT_ENTRY_SP, 2, 0x100), (addr1, fsz1, msz1))
        self.assertEqual(b"\xAA\xBB", img[off1:off1 + fsz1])

        # Without a payload the boot range is the whole image.
        boot_size, boot_crc = struct.unpack_from("<II", img, make_image.IMAGE_BOOT_SIZE_OFFSET)
        self.assertEqual((len(img), body_crc), (boot_size, boot_crc))

    def test_payload_follows_the_boot_range(self):
        segs = [make_image.LoadSegment(CODE_ADDR, b"\x01\x02\x03\x04", 4)]
        payload = bytes(range(256)) * 3
        img = make_image.build_firmware_image(
            segs, DEFAULT_ENTRY_SP, CODE_ADDR | 1, MODEL_8GB, "p", payload=payload
        )
        size, body_crc = struct.unpack_from("<II", img, 40)
        boot_size, boot_crc = struct.unpack_from("<II", img, make_image.IMAGE_BOOT_SIZE_OFFSET)
        self.assertEqual(SECTOR_SIZE + 4, boot_size)
        self.assertEqual(crc32_ieee(img[SECTOR_SIZE:boot_size]), boot_crc)
        self.assertEqual(payload, img[boot_size:])
        self.assertEqual(len(img), size)
        self.assertEqual(crc32_ieee(img[SECTOR_SIZE:]), body_crc)
        self.assertLessEqual(make_image.IMAGE_BOOT_SIZE_OFFSET + 8, HEADER_CRC_OFFSET)

    def test_build_recovery_image_header_and_crcs(self):
        body = bytes(range(256))
        img = make_image.build_recovery_image(
            load_addr=CODE_ADDR,
            body=body,
            mem_size=0x1000,
            entry_sp=DEFAULT_ENTRY_SP,
            entry_pc=CODE_ADDR + 9,
            model_id=MODEL_8GB,
            build_tag="rec-0.1",
        )
        self.assertEqual(SECTOR_SIZE + len(body), len(img))
        self.assertEqual(make_image.RECOVERY_MAGIC, struct.unpack_from("<I", img, 0)[0])
        self.assertEqual(b"RBRC", img[:4])
        self.assertEqual(
            (CODE_ADDR, DEFAULT_ENTRY_SP, CODE_ADDR + 9, len(body), 0x1000),
            struct.unpack_from("<5I", img, RECOVERY_LOAD_ADDR_OFFSET),
        )
        self.assertEqual(
            crc32_ieee(body), struct.unpack_from("<I", img, RECOVERY_BODY_CRC_OFFSET)[0]
        )
        self.assertEqual(
            crc32_ieee(img[:HEADER_CRC_OFFSET]),
            struct.unpack_from("<I", img, HEADER_CRC_OFFSET)[0],
        )

    def test_recovery_image_must_fit_a_boot0_copy(self):
        load_addr = make_image.CORE0_RAM_START
        limit = make_image.BOOT0_COPY_BYTES - make_image.SECTOR_SIZE
        for size, fits in ((limit, True), (limit + 4, False)):
            with self.subTest(size=size):
                args = (load_addr, bytes(size), size, DEFAULT_ENTRY_SP, load_addr | 1, MODEL_8GB)
                if fits:
                    img = make_image.build_recovery_image(*args, "rec-big")
                    self.assertEqual(make_image.BOOT0_COPY_BYTES, len(img))
                else:
                    with self.assertRaisesRegex(ValueError, "exceeds a boot0 copy"):
                        make_image.build_recovery_image(*args, "rec-big")

    def test_rejects_invalid_entry_bounds_and_overlaps(self):
        good = [make_image.LoadSegment(CODE_ADDR, b"\x00\xBF" * 8, 16)]
        # Non-Thumb entry PC
        with self.assertRaises(ValueError):
            make_image.build_firmware_image(good, DEFAULT_ENTRY_SP, CODE_ADDR, 1, "badpc")
        # Unaligned entry SP
        with self.assertRaises(ValueError):
            make_image.build_firmware_image(good, DEFAULT_ENTRY_SP + 4, CODE_ADDR | 1, 1, "badsp")
        # Entry PC outside the loaded segment
        with self.assertRaises(ValueError):
            make_image.build_firmware_image(good, DEFAULT_ENTRY_SP, 0x03060001, 1, "stray")
        # Overlapping segments
        overlap = [
            make_image.LoadSegment(CODE_ADDR, b"\x00\xBF" * 8, 0x100),
            make_image.LoadSegment(CODE_ADDR + 0x80, b"\xAA\xBB", 0x100),
        ]
        with self.assertRaises(ValueError):
            make_image.build_firmware_image(overlap, DEFAULT_ENTRY_SP, CODE_ADDR | 1, 1, "ovlp")
        # Segment overlapping Stage 2 SRAM [0x03098000..0x030A0000)
        start = make_image.STAGE2_RAM_START - 0x100
        hit_s2 = [make_image.LoadSegment(start, b"\x00\xBF" * 8, 0x200)]
        with self.assertRaises(ValueError):
            make_image.build_firmware_image(hit_s2, DEFAULT_ENTRY_SP, start | 1, 1, "s2ovl")
        # Segment past the end of Core 0 SRAM
        start = make_image.CORE0_RAM_END - 0x100
        oob = [make_image.LoadSegment(start, b"\x00\xBF" * 8, 0x200)]
        with self.assertRaises(ValueError):
            make_image.build_firmware_image(oob, DEFAULT_ENTRY_SP, start | 1, 1, "oob")

    def test_magics_spell_their_names_on_disk(self):
        for value, name in (
            (make_image.INFO_MAGIC, b"RBIN"),
            (make_image.LOG_MAGIC, b"RBLG"),
            (make_image.IMAGE_MAGIC, b"RBFW"),
            (make_image.RECOVERY_MAGIC, b"RBRC"),
        ):
            self.assertEqual(name, struct.pack("<I", value))


if __name__ == "__main__":
    unittest.main()
