/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rknanod_maskrom_jump.inc"

    .syntax unified
    .cpu cortex-m3
    .thumb

    .extern _ramrun_stack_top
    .extern __bss_start
    .extern __bss_end
    .extern ramrun_main
    .extern ramrun_usb_irq

    .section .ramrun_vectors, "a", %progbits
    .align 8
    .global ramrun_vectors
ramrun_vectors:
    .word _ramrun_stack_top
    .word ramrun_reset
    .word ramrun_fault
    .word ramrun_fault
    .word ramrun_fault
    .word ramrun_fault
    .word ramrun_fault
    .word 0
    .word 0
    .word 0
    .word 0
    .word ramrun_fault
    .word ramrun_fault
    .word 0
    .word ramrun_fault
    .word ramrun_fault
    /* External IRQs 0..31: IRQ 5 is RKNanoD USB OTG. */
    .word ramrun_irq_ignore /* IRQ 0 */
    .word ramrun_irq_ignore /* IRQ 1 */
    .word ramrun_irq_ignore /* IRQ 2 */
    .word ramrun_irq_ignore /* IRQ 3 */
    .word ramrun_irq_ignore /* IRQ 4 */
    .word ramrun_usb_irq    /* IRQ 5: USB OTG */
    .rept 26
    .word ramrun_irq_ignore /* IRQs 6..31 */
    .endr

    .section .text.ramrun_reset, "ax", %progbits
    .align 2
    .thumb_func
    .global ramrun_reset
ramrun_reset:
    cpsid i
    /* Hold DesignWare APB watchdog in CRU soft reset until explicitly needed. */
    ldr r0, =RB_CRU_WDT_RESET
    ldr r1, =RB_CRU_WDT_RESET_ASSERT
    str r1, [r0]
    /* Disable SysTick, clear latched SysTick/PendSV pending bits, and clear NVIC. */
    RB_CLEAR_SYSTICK_NVIC r0, r1
    ldr r0, =__bss_start
    ldr r1, =__bss_end
    movs r2, #0
1:
    cmp r0, r1
    bhs 2f
    str r2, [r0], #4
    b 1b
2:
    ldr r0, =RB_SCB_VTOR
    ldr r1, =ramrun_vectors
    str r1, [r0]
    dsb
    isb
    bl ramrun_main
    b ramrun_jump_maskrom

    .section .text.ramrun_irq_ignore, "ax", %progbits
    .align 2
    .thumb_func
    .global ramrun_irq_ignore
ramrun_irq_ignore:
    bx lr

    .section .text.ramrun_fault, "ax", %progbits
    .align 2
    .thumb_func
    .global ramrun_fault
ramrun_fault:
    RB_FAULT_TO_MASKROM ramrun_jump_maskrom, _ramrun_stack_top

    .section .text.ramrun_jump_maskrom, "ax", %progbits
    .align 2
    .thumb_func
    .global ramrun_jump_maskrom
ramrun_jump_maskrom:
    RB_MASKROM_JUMP_BODY
