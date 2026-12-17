/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rknanod_maskrom_jump.inc"

    .syntax unified
    .cpu cortex-m3
    .thumb

    .extern _stage2_load_addr
    .extern _stage2_run_addr
    .extern _stage2_stack_top
    .extern _stage2_entry_rom
    .extern _stage2_image_size
    .extern __bss_start
    .extern __bss_end
    .extern stage2_main
    .extern stage2_timeout_ticks
    .extern stage2_handoff

    .section .stage2_vectors, "a", %progbits
    .align 2
    .global stage2_vectors
stage2_vectors:
    .word _stage2_stack_top
    /* Reset vector points to the pre-relocation address in 0x03000000 where the boot ROM loads us. */
    .word _stage2_entry_rom
    .word stage2_fault_handler /* NMI */
    .word stage2_fault_handler /* HardFault */
    .word stage2_fault_handler /* MemManage */
    .word stage2_fault_handler /* BusFault */
    .word stage2_fault_handler /* UsageFault */
    .word 0
    .word 0
    .word 0
    .word 0
    .word stage2_fault_handler   /* SVCall */
    .word stage2_fault_handler   /* DebugMon */
    .word 0
    .word stage2_fault_handler   /* PendSV */
    .word stage2_systick_handler /* SysTick */

    /* BootStage2Header at RB_IDB_STAGE2_HEADER_OFFSET (0x40). pack_idb.py stamps the magic,
     * body_size and body_crc32 again when it packs the ID block. */
    .section .stage2_header, "a", %progbits
    .align 2
    .global stage2_header
stage2_header:
    .word 0x32534252               /* BOOT_STAGE2_MAGIC ("RBS2") */
    .word _stage2_image_size       /* body_size */
    .word 0                        /* body_crc32 */

    .section .stage2_entry, "ax", %progbits
    .align 2
    .thumb_func
    .global stage2_reset_stub
stage2_reset_stub:
    cpsid i
    ldr r0, =_stage2_stack_top
    msr msp, r0
    /* Clear SysTick, latched SysTick/PendSV pending bits, and external NVIC enables/pending. */
    RB_CLEAR_SYSTICK_NVIC r0, r1

    /* Copy Stage 2 image from 0x03000000 to 0x03098000 (word-aligned). */
    ldr r0, =_stage2_load_addr
    ldr r1, =_stage2_run_addr
    ldr r2, =_stage2_image_size
    add r2, r0, r2
1:
    cmp r0, r2
    bhs 2f
    ldr r3, [r0], #4
    str r3, [r1], #4
    b 1b

2:
    /* Zero .bss in 0x03098000..0x0309E000. */
    ldr r0, =__bss_start
    ldr r1, =__bss_end
    movs r2, #0
3:
    cmp r0, r1
    bhs 4f
    str r2, [r0], #4
    b 3b

4:
    /* Point VTOR at relocated vectors and branch into stage2_main in high SRAM. */
    ldr r0, =RB_SCB_VTOR
    ldr r1, =_stage2_run_addr
    str r1, [r0]
    dsb
    isb
    ldr r0, =stage2_main
    bx r0

    .section .text.stage2_systick_handler, "ax", %progbits
    .align 2
    .thumb_func
    .global stage2_systick_handler
stage2_systick_handler:
    ldr r0, =stage2_timeout_ticks
    ldr r1, [r0]
    cbz r1, 1f
    subs r1, #1
    str r1, [r0]
    bne 1f
    /* Timeout expired: reuse RB_FAULT_TO_MASKROM (SP-bounds + EXC_RETURN safe). */
    b stage2_fault_handler
1:
    bx lr

    .section .text.stage2_fault_handler, "ax", %progbits
    .align 2
    .thumb_func
    .global stage2_fault_handler
stage2_fault_handler:
    RB_FAULT_TO_MASKROM stage2_jump_maskrom, _stage2_stack_top

    .section .text.stage2_jump_maskrom, "ax", %progbits
    .align 2
    .thumb_func
    .global stage2_jump_maskrom
stage2_jump_maskrom:
    RB_MASKROM_JUMP_BODY

    .section .text.stage2_jump_image, "ax", %progbits
    .align 2
    .thumb_func
    .global stage2_jump_image
    /* void stage2_jump_image(uint32_t sp, uint32_t pc, uint32_t vtor), r0/r1 = stage2_handoff */
stage2_jump_image:
    cpsid i
    /* Hold DesignWare APB watchdog in CRU soft reset so WDT_EN is truly disarmed. */
    ldr r3, =RB_CRU_WDT_RESET
    ldr r12, =RB_CRU_WDT_RESET_ASSERT
    str r12, [r3]
    ldr r3, =RB_WDT_CR
    movs r12, #RB_WDT_CR_STOP
    str r12, [r3]
    /* Disable SysTick, clear latched SysTick/PendSV pending bits, and clear NVIC before handoff. */
    RB_CLEAR_SYSTICK_NVIC r3, r12
    ldr r3, =RB_SCB_VTOR
    str r2, [r3]
    dsb
    isb
    msr msp, r0
    mov r12, r1
    ldr r3, =stage2_handoff
    ldr r0, [r3]
    ldr r1, [r3, #4]
    bx r12
