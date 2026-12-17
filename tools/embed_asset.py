# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate a C header embedding a binary or text asset as a static const unsigned char array."""

import argparse
from pathlib import Path


def format_c_array(data: bytes, symbol: str, source_name: str) -> str:
    """Format raw bytes as a C header holding a static const unsigned char array."""
    lines = [
        "/* SPDX-License-Identifier: GPL-2.0-or-later */",
        f"/* Generated from {source_name} by tools/embed_asset.py; do not edit. */",
        "",
        f"static const unsigned char {symbol}[] = {{",
    ]
    for off in range(0, len(data), 16):
        chunk = data[off:off + 16]
        lines.append("    " + ", ".join(f"0x{b:02X}u" for b in chunk) + ",")
    lines.append("};")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Embed a file as a C byte-array header.")
    parser.add_argument("input", type=Path, help="Input asset file")
    parser.add_argument("-o", "--output", type=Path, required=True, help="Output C header path")
    parser.add_argument("--symbol", required=True, help="C array symbol name")
    parser.add_argument(
        "--replace",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help="Replace @KEY@ placeholders with VALUE before embedding",
    )
    args = parser.parse_args()

    raw = args.input.read_bytes()
    if not raw:
        parser.error(f"{args.input} is empty")
    if args.replace:
        text = raw.decode("utf-8")
        for item in args.replace:
            if "=" not in item:
                parser.error(f"invalid --replace entry (expected KEY=VALUE): {item!r}")
            key, value = item.split("=", 1)
            text = text.replace(f"@{key}@", value)
        raw = text.encode("utf-8")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(format_c_array(raw, args.symbol, args.input.name), encoding="ascii")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
