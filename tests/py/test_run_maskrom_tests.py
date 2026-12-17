# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for tools/run_maskrom_tests.py."""

import unittest
from pathlib import Path

import run_maskrom_tests

SUITE = [
    ("1", "Stage 2 self-CRC mismatch bailout", None),
    ("3", "Stage 2 ~11 s hang timeout", None),
    ("4", "Recovery ~30 s startup guard -> maskrom (may repair mirrors)", None),
    ("5", "Write recovery_8gb.uf2 to boot0 copies A and B -> maskrom", None),
    ("8", "Stage 2 Menu -> recovery -> Play -> maskrom", None),
    ("9", "RAM-run boot area backup (4 MiB)", None),
    ("12", "RAM-run DWC2 EP1 IN stall/clear_halt", None),
]


class SelectStepsTest(unittest.TestCase):
    def ids(self, only):
        """Step numbers that --only would keep."""
        return [step[0] for step in run_maskrom_tests.select_steps(SUITE, only)]

    def test_numbers_match_step_numbers_only(self):
        self.assertEqual(["1"], self.ids(["1"]))
        self.assertEqual(["4"], self.ids(["4"]))
        self.assertEqual([], self.ids(["0"]))
        self.assertEqual(["1", "12"], self.ids(["1", "12"]))

    def test_words_search_step_names(self):
        self.assertEqual(["9"], self.ids(["backup"]))
        self.assertEqual(["5"], self.ids(["BOOT0"]))
        self.assertEqual(["4", "5", "8"], self.ids(["Recovery"]))
        self.assertEqual(["4"], self.ids(["guard"]))
        self.assertEqual(["4", "5", "8"], self.ids(["maskrom"]))


class ArgumentsTest(unittest.TestCase):
    def test_dir_defaults_to_the_script_directory(self):
        # A test bundle has the script and its binaries side by side.
        args = run_maskrom_tests.build_parser().parse_args([])
        self.assertEqual(Path(run_maskrom_tests.__file__).resolve().parent, args.dir)

    def test_dir_can_be_given(self):
        args = run_maskrom_tests.build_parser().parse_args(["--dir", "build/device"])
        self.assertEqual(Path("build/device"), args.dir)


if __name__ == "__main__":
    unittest.main()
