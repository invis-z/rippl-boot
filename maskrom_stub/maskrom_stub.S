/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rknanod_maskrom_jump.inc"

    .syntax unified
    .cpu cortex-m3
    .thumb

/*
 * Minimal read-only RKnanoFW-bootable stub (MASKROM.IMG):
 * Loaded at 0x03050000 by the stock loader; entry vector at 0x03004000 jumps
 * to maskrom_stub_entry at 0x03050100 (safely past the 0x03050000..0x0305003F
 * region reinitialised for the boot ROM). Touches zero eMMC sectors.
 */
    .section .maskrom_stub_pad, "a", %progbits
    .space 0x100, 0

    .section .text.maskrom_stub_entry, "ax", %progbits
    .align 2
    .thumb_func
    .global maskrom_stub_entry
maskrom_stub_entry:
    /* Keep power latched via GPIO2.6 so the player stays on while plugging USB. */
    ldr r0, =RB_GRF_GPIO2A_IOMUX
    ldr r1, =RB_GRF_GPIO2A_IOMUX_POWER_HOLD_GPIO
    str r1, [r0]
    ldr r0, =RB_GPIO2_DATA
    ldr r1, [r0]
    orr r1, r1, #RB_GPIO2_POWER_HOLD_BIT
    str r1, [r0]
    ldr r1, [r0, #(RB_GPIO2_DIR - RB_GPIO2_DATA)]
    orr r1, r1, #RB_GPIO2_POWER_HOLD_BIT
    str r1, [r0, #(RB_GPIO2_DIR - RB_GPIO2_DATA)]
    /* Clear the stock PMU handoff register: the stock loader launched MASKROM.IMG because of the
     * value there, and leaving it set would launch this stub again on the next boot. */
    ldr r0, =RB_PMU_HANDOFF
    ldr r1, =RB_PMU_HANDOFF_CLEAR
    str r1, [r0]
    RB_MASKROM_JUMP_BODY
