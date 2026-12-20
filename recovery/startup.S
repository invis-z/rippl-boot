/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rknanod_maskrom_jump.inc"

    .syntax unified
    .cpu cortex-m3
    .thumb

    .extern _rec_stack_top
    .extern __bss_start
    .extern __bss_end
    .extern recovery_main
    .extern recovery_usb_irq

    .section .rec_vectors, "a", %progbits
    .align 8
    .global recovery_vectors
recovery_vectors:
    .word _rec_stack_top
    .word recovery_reset
    .word recovery_fault
    .word recovery_fault
    .word recovery_fault
    .word recovery_fault
    .word recovery_fault
    .word 0
    .word 0
    .word 0
    .word 0
    .word recovery_fault
    .word recovery_fault
    .word 0
    .word recovery_fault
    .word recovery_systick
    /* External IRQs 0..31: IRQ 5 is RKNanoD USB OTG. */
    .word recovery_irq_ignore /* IRQ 0 */
    .word recovery_irq_ignore /* IRQ 1 */
    .word recovery_irq_ignore /* IRQ 2 */
    .word recovery_irq_ignore /* IRQ 3 */
    .word recovery_irq_ignore /* IRQ 4 */
    .word recovery_usb_irq    /* IRQ 5: USB OTG */
    .rept 26
    .word recovery_irq_ignore /* IRQs 6..31 */
    .endr

    .section .text.recovery_reset, "ax", %progbits
    .align 2
    .thumb_func
    .global recovery_reset
recovery_reset:
    cpsid i
    /* Keep Stage 2's handoff word (r0) for recovery_main; r4 survives the set-up below. */
    mov r4, r0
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
    ldr r1, =recovery_vectors
    str r1, [r0]
    dsb
    isb
    mov r0, r4
    bl recovery_main
    b recovery_jump_maskrom

    .section .text.recovery_systick, "ax", %progbits
    .align 2
    .thumb_func
    .global recovery_systick
    .extern recovery_ms_ticks
    .extern recovery_guard_ticks
recovery_systick:
    ldr r0, =recovery_ms_ticks
    ldr r1, [r0]
    adds r1, #1
    str r1, [r0]
    ldr r0, =recovery_guard_ticks
    ldr r1, [r0]
    cbz r1, 1f
    subs r1, #1
    str r1, [r0]
    bne 1f
    /* Startup guard expired: reuse RB_FAULT_TO_MASKROM (nested-IRQ + SP-bounds safe). */
    b recovery_fault
1:
    bx lr

    .section .text.recovery_irq_ignore, "ax", %progbits
    .align 2
    .thumb_func
    .global recovery_irq_ignore
recovery_irq_ignore:
    bx lr

    .section .text.recovery_fault, "ax", %progbits
    .align 2
    .thumb_func
    .global recovery_fault
recovery_fault:
    RB_FAULT_TO_MASKROM recovery_jump_maskrom, _rec_stack_top

    .section .text.recovery_jump_maskrom, "ax", %progbits
    .align 2
    .thumb_func
    .global recovery_jump_maskrom
recovery_jump_maskrom:
    RB_MASKROM_JUMP_BODY
