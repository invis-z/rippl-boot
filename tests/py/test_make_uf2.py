# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for tools/make_uf2.py."""

import struct
import unittest

import make_uf2

BLOCK = make_uf2.UF2_BLOCK_BYTES
PAYLOAD = make_uf2.UF2_PAYLOAD_BYTES


class MakeUf2Test(unittest.TestCase):
    def test_pack_uf2_splits_256_byte_payloads_with_family_id(self):
        payload = bytes((i * 19 + 5) & 0xFF for i in range(600))
        fam = make_uf2.FAMILY_IDS[("8gb", "firmware")]
        uf2 = make_uf2.pack_uf2(payload, fam)
        self.assertEqual(3 * BLOCK, len(uf2))

        rebuilt = bytearray()
        for idx in range(3):
            block = uf2[idx * BLOCK:(idx + 1) * BLOCK]
            m0, m1, flags, addr, psz, bno, nblk, fid = struct.unpack_from("<IIIIIIII", block, 0)
            mend = struct.unpack_from("<I", block, make_uf2.UF2_MAGIC_END_OFFSET)[0]
            self.assertEqual(
                (make_uf2.UF2_MAGIC_START0, make_uf2.UF2_MAGIC_START1, make_uf2.UF2_MAGIC_END),
                (m0, m1, mend),
            )
            self.assertEqual(
                (make_uf2.UF2_FLAG_FAMILY_ID, idx * PAYLOAD, idx, 3, fam),
                (flags, addr, bno, nblk, fid),
            )
            header = make_uf2.UF2_HEADER_BYTES
            rebuilt += block[header:header + psz]
        self.assertEqual(payload, bytes(rebuilt))

    def test_pack_uf2_rejects_empty_and_oversized_payload(self):
        fam = make_uf2.FAMILY_IDS[("8gb", "firmware")]
        with self.assertRaises(ValueError):
            make_uf2.pack_uf2(b"", fam)
        with self.assertRaises(ValueError):
            make_uf2.pack_uf2(bytes(make_uf2.UF2_MAX_BLOCKS * PAYLOAD + 1), fam)

    def test_family_ids_are_distinct_and_cover_every_model_and_kind(self):
        self.assertEqual(
            {(m, k) for m in make_uf2.UF2_MODELS for k in make_uf2.UF2_KINDS},
            set(make_uf2.FAMILY_IDS),
        )
        self.assertEqual(len(make_uf2.FAMILY_IDS), len(set(make_uf2.FAMILY_IDS.values())))


if __name__ == "__main__":
    unittest.main()
