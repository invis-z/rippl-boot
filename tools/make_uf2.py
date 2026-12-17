# SPDX-License-Identifier: GPL-2.0-or-later
"""Pack a binary into a rippl-boot UF2 file: 512-byte blocks, each with a 256-byte payload.

Every block carries the family ID for its model and image type (FAMILY_IDS).
"""

import argparse
import struct
from pathlib import Path

UF2_MAGIC_START0 = 0x0A324655
UF2_MAGIC_START1 = 0x9E5D5157
UF2_MAGIC_END = 0x0AB16F30
UF2_FLAG_FAMILY_ID = 0x00002000
UF2_BLOCK_BYTES = 512
UF2_PAYLOAD_BYTES = 256
UF2_MAX_BLOCKS = 139264
UF2_HEADER_BYTES = 32  # eight little-endian words before the payload
UF2_FAMILY_ID_OFFSET = 28
UF2_MAGIC_END_OFFSET = UF2_BLOCK_BYTES - 4

UF2_MODELS = ("8gb", "512mb")
UF2_KINDS = ("firmware", "recovery", "bootloader", "reverter")

FAMILY_IDS = {
    ("8gb", "firmware"): 0xA7BA167B,
    ("8gb", "recovery"): 0xA89FD6E9,
    ("8gb", "bootloader"): 0xA29F2831,
    ("8gb", "reverter"): 0x82406606,
    ("512mb", "firmware"): 0x86E2C541,
    ("512mb", "recovery"): 0x2F920C60,
    ("512mb", "bootloader"): 0xFD643CFF,
    ("512mb", "reverter"): 0x44B47222,
}


def pack_uf2(payload: bytes, family_id: int) -> bytes:
    """Encode payload into 512-byte UF2 blocks; block n holds payload bytes from n * 256."""
    if not payload:
        raise ValueError("UF2 payload must not be empty")
    num_blocks = (len(payload) + UF2_PAYLOAD_BYTES - 1) // UF2_PAYLOAD_BYTES
    if num_blocks > UF2_MAX_BLOCKS:
        raise ValueError(
            f"UF2 payload exceeds {UF2_MAX_BLOCKS} blocks "
            f"({UF2_MAX_BLOCKS * UF2_PAYLOAD_BYTES} bytes)"
        )
    out = bytearray(num_blocks * UF2_BLOCK_BYTES)
    for block_no in range(num_blocks):
        start = block_no * UF2_PAYLOAD_BYTES
        chunk = payload[start:start + UF2_PAYLOAD_BYTES]
        off = block_no * UF2_BLOCK_BYTES
        struct.pack_into(
            "<IIIIIIII",
            out,
            off,
            UF2_MAGIC_START0,
            UF2_MAGIC_START1,
            UF2_FLAG_FAMILY_ID,
            start,
            len(chunk),
            block_no,
            num_blocks,
            family_id,
        )
        out[off + UF2_HEADER_BYTES:off + UF2_HEADER_BYTES + len(chunk)] = chunk
        struct.pack_into("<I", out, off + UF2_MAGIC_END_OFFSET, UF2_MAGIC_END)
    return bytes(out)


def main() -> int:
    parser = argparse.ArgumentParser(description="Convert a binary image to a rippl-boot UF2 file.")
    parser.add_argument("input", type=Path, help="Input binary file")
    parser.add_argument("-o", "--output", type=Path, required=True, help="Output .uf2 file")
    parser.add_argument(
        "--model",
        choices=UF2_MODELS,
        default="8gb",
        help="Target model; selects the family ID together with --kind (default: 8gb)",
    )
    parser.add_argument(
        "--kind",
        choices=UF2_KINDS,
        default="firmware",
        help=(
            "Image type: firmware (RBFW), recovery (RBRC), bootloader (rippl ID block copy) or "
            "reverter (stock ID block copy) (default: firmware)"
        ),
    )
    args = parser.parse_args()

    family_id = FAMILY_IDS[(args.model, args.kind)]
    args.output.write_bytes(pack_uf2(args.input.read_bytes(), family_id))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
