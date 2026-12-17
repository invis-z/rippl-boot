# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for the control-flow analysis in tools/check_binaries.py (no toolchain needed)."""

import unittest

import check_binaries

MAIN = 0x1000


def insn(offset: int, text: str) -> tuple[int, str, str]:
    """One (address, mnemonic, operands) entry as parse_disassembly returns it."""
    mnem, _, ops = text.partition(" ")
    return MAIN + offset, mnem, ops.strip()


class NoreturnFunctionTest(unittest.TestCase):
    def check(self, insns):
        return check_binaries.check_noreturn_function("stage2_main", insns)

    def test_ending_in_noreturn_call_passes(self):
        insns = [
            insn(0, "bl 2000 <pll_init_96mhz>"),
            insn(4, "cmp r0, #0"),
            insn(6, "bne.n 1000 <stage2_main>"),
            insn(8, "bl 3000 <stage2_jump_maskrom>"),
            insn(12, "nop"),
        ]
        self.assertEqual([], self.check(insns))

    def test_noreturn_tail_call_and_internal_loop_pass(self):
        self.assertEqual([], self.check([insn(0, "b.w 4000 <boot_recovery_or_maskrom>")]))
        self.assertEqual([], self.check([insn(0, "nop"), insn(2, "b.n 1000 <stage2_main>")]))

    def test_call_to_returning_function_at_end_is_flagged(self):
        insns = [
            insn(0, "bl 3000 <stage2_jump_maskrom>"),
            insn(4, "bl 2000 <try_firmware_slot>"),
            insn(8, "nop"),
        ]
        errors = self.check(insns)
        self.assertEqual(1, len(errors))
        self.assertIn("fall off its end", errors[0])
        self.assertIn("try_firmware_slot", errors[0])

    def test_conditional_branch_at_end_is_flagged(self):
        errors = self.check([insn(0, "cmp r0, #0"), insn(2, "beq.n 1000 <stage2_main>")])
        self.assertEqual(1, len(errors))
        self.assertIn("fall off its end", errors[0])

    def test_conditional_branch_to_noreturn_function_at_end_is_flagged(self):
        errors = self.check([insn(0, "bls.w 3000 <stage2_jump_maskrom>")])
        self.assertEqual(1, len(errors))

    def test_return_and_returning_tail_call_are_flagged(self):
        errors = self.check([insn(0, "bl 3000 <stage2_jump_maskrom>"), insn(4, "bx lr")])
        self.assertEqual(1, len(errors))
        self.assertIn("unexpected return", errors[0])
        errors = self.check([insn(0, "b.w 2000 <try_firmware_slot>")])
        self.assertEqual(1, len(errors))
        self.assertIn("tail-calls", errors[0])

    def test_gcc_clone_suffix_is_stripped(self):
        insns = [insn(0, "bl 3000 <boot_recovery_or_maskrom.isra.0>")]
        self.assertEqual([], self.check(insns))


if __name__ == "__main__":
    unittest.main()
