# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify every first-party source file carries an SPDX-License-Identifier header."""

import sys
from pathlib import Path

SKIP_DIRS = {".git", "build", "third_party", "__pycache__"}
CHECK_SUFFIXES = {".c", ".h", ".S", ".s", ".inc", ".ld", ".py", ".cmake"}
CHECK_NAMES = {"CMakeLists.txt"}
ALLOWED = (
    "SPDX-License-Identifier: GPL-2.0-or-later",
    "SPDX-License-Identifier: MIT",
)


def main() -> int:
    root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(".")
    missing = []
    for path in sorted(root.rglob("*")):
        if any(part in SKIP_DIRS for part in path.relative_to(root).parts):
            continue
        if not path.is_file():
            continue
        if path.suffix not in CHECK_SUFFIXES and path.name not in CHECK_NAMES:
            continue
        first_lines = path.read_text(encoding="utf-8", errors="replace").splitlines()[:3]
        if not any(any(tag in line for tag in ALLOWED) for line in first_lines):
            missing.append(str(path.relative_to(root)))
    if missing:
        print("Missing SPDX-License-Identifier header:")
        for item in missing:
            print(f"  {item}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
