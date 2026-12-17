/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * Shared Cortex-M3 fault-exit and boot ROM maskrom (0x0816) teardown macros
 * used by Stage 2, boot0 recovery, RAM-run and maskrom_stub so all maskrom entry
 * paths stay identical and enter maskrom_main in Thread Mode (IPSR = 0). The one
 * exception is a fault taken in nested Handler Mode, which resets the chip instead.
 */

#include "rknanod_regmap.h"

/* Stop SysTick, clear latched SysTick/PendSV pending bits, and disable and clear external
 * IRQs 0..63 in the NVIC. Clobbers addr_reg and val_reg (val_reg ends as 0xFFFFFFFF). */
.macro RB_CLEAR_SYSTICK_NVIC addr_reg, val_reg
    ldr \addr_reg, =RB_SYSTICK_CTRL
    movs \val_reg, #0
    str \val_reg, [\addr_reg]
    ldr \addr_reg, =RB_SCB_ICSR
    ldr \val_reg, =RB_ICSR_PENDSV_SYSTICK_CLEAR
    str \val_reg, [\addr_reg]
    mvn \val_reg, #0
    ldr \addr_reg, =RB_NVIC_ICER0
    str \val_reg, [\addr_reg]
    str \val_reg, [\addr_reg, #4]
    ldr \addr_reg, =RB_NVIC_ICPR0
    str \val_reg, [\addr_reg]
    str \val_reg, [\addr_reg, #4]
.endm

.macro RB_FAULT_TO_MASKROM target_sym, safe_sp_sym
    /* No interrupt from here on: a pending one, such as USB, would otherwise run between the
     * exception return below and the cpsid in the target. The return itself is not held up. */
    cpsid i
    /* Stop SysTick immediately so it cannot preempt exception exit. */
    ldr r0, =RB_SYSTICK_CTRL
    movs r1, #0
    str r1, [r0]
    /* If called directly (not via Cortex-M3 EXC_RETURN 0xFxxxxxxx), jump straight there. */
    mov r1, lr
    lsrs r1, r1, #28
    cmp r1, #0xF
    bne \target_sym
    /* If faulted from nested Handler Mode (EXC_RETURN bit 3 == 0, e.g. 0xFFFFFFF1), returning
     * with IPSR=0 causes an INVPC lockup, so request SYSRESETREQ via SCB->AIRCR instead. On the
     * RKNanoD this resets the chip back into ROM maskrom (confirmed on hardware: a RAM payload
     * doing only this write was followed by a fresh maskrom download, with no manual reset).
     * The branch below only runs if the reset is slow to take effect. */
    mov r1, lr
    tst r1, #8
    bne 89f
    ldr r0, =RB_SCB_AIRCR
    ldr r1, =RB_AIRCR_SYSRESETREQ
    str r1, [r0]
    dsb
    b \target_sym
89:
    /* Build a clean exception-return frame at safe_sp_sym - 32 (immune to SP corruption and
     * code overlap). */
    ldr r0, =\safe_sp_sym
    subs r0, #32
    mov sp, r0
    ldr r1, =\target_sym
    bic r1, r1, #1
    str r1, [r0, #24]
    mov.w r1, #0x01000000
    str r1, [r0, #28]
    bx lr
.endm

.macro RB_MASKROM_JUMP_BODY
    cpsid i
    /* Hold DesignWare APB watchdog in CRU soft reset (WDT_EN ignores WDT_CR writes once set). */
    ldr r0, =RB_CRU_WDT_RESET
    ldr r1, =RB_CRU_WDT_RESET_ASSERT
    str r1, [r0]
    ldr r0, =RB_WDT_CR
    movs r1, #RB_WDT_CR_STOP
    str r1, [r0]
    /* Disable SysTick, clear latched SysTick/PendSV pending bits, and clear NVIC. This is
     * RB_CLEAR_SYSTICK_NVIC with the ICER0 address loaded before the all-ones value. */
    ldr r0, =RB_SYSTICK_CTRL
    movs r1, #0
    str r1, [r0]
    ldr r0, =RB_SCB_ICSR
    ldr r1, =RB_ICSR_PENDSV_SYSTICK_CLEAR
    str r1, [r0]
    ldr r0, =RB_NVIC_ICER0
    mvn r1, #0
    str r1, [r0]
    str r1, [r0, #4]
    ldr r0, =RB_NVIC_ICPR0
    str r1, [r0]
    str r1, [r0, #4]
    /*
     * The boot ROM's maskrom_main (0x0816) calls pll_init_48mhz(), which powers down the PLL
     * without switching CRU_MODE_CON off PLL first. Drop back to 24 MHz crystal here so
     * powering down the PLL never halts the CPU clock.
     */
    ldr r0, =RB_CRU_MODE_CON
    ldr r1, =0x3F000000
    str r1, [r0]        /* CRU_MODE_CON: crystal div = 1 */
    ldr r1, =0x00010000
    str r1, [r0]        /* CRU_MODE_CON: select 24 MHz crystal */
    ldr r1, =0xFFFF0000
    str r1, [r0, #(RB_CRU_CLKSEL0 - RB_CRU_MODE_CON)]     /* core div = 1 */
    ldr r1, =0x03000000
    str r1, [r0, #(RB_CRU_CLKSEL1 - RB_CRU_MODE_CON)]     /* PCLK = HCLK/1 */
    /* Open USB OTG clock gates (0x07, 0x6A) and release USB reset bits 0, 1, 2. */
    ldr r1, =0x00800000
    str r1, [r0, #(RB_CRU_CLKGATE_BASE - RB_CRU_MODE_CON)] /* CRU_CLKGATE0 */
    ldr r1, =0x04000000
    str r1, [r0, #(RB_CRU_CLKGATE6 - RB_CRU_MODE_CON)]    /* CRU_CLKGATE6 */
    ldr r1, =0x00070000
    str r1, [r0, #(RB_CRU_SOFTRST_BASE - RB_CRU_MODE_CON)] /* CRU_SOFTRST0 */
    /* Restore slow core/bus speed bits and wake USB PHY in GRF. */
    ldr r0, =RB_GRF_BASE
    ldr r1, =0xF0400000
    str r1, [r0, #(RB_GRF_INTER_CON0 - RB_GRF_BASE)]
    ldr r1, =0x00010000
    str r1, [r0, #0xB8]
    ldr r1, =0x000E0002
    str r1, [r0, #0xB4]
    ldr r1, =0x00040004
    str r1, [r0, #0x98]
    ldr r1, =0x00010000
    str r1, [r0, #0xB4]
    ldr r1, =0x0C000C00
    str r1, [r0, #0x88]
    ldr r1, =0x1FE00003
    str r1, [r0, #0x84]
    ldr r1, =0x001C0014
    str r1, [r0, #0x8C]
    ldr r1, =0x00070004
    str r1, [r0, #0x80]
    /* Restore the boot ROM's VTOR = 0 and initial stack from ROM vector 0. */
    ldr r0, =RB_SCB_VTOR
    movs r1, #0
    str r1, [r0]
    ldr r2, [r1]
    msr msp, r2
    /* Reinitialise boot ROM private RAM: cpu_mhz = 24 at 0x03050000, zero 0x03050004..0x0305003F. */
    ldr r0, =RB_BOOTROM_PRIV_RAM
    movs r2, #24
    str r2, [r0], #4
    ldr r2, =RB_BOOTROM_PRIV_RAM_END
92:
    str r1, [r0], #4
    cmp r0, r2
    blo 92b
    dsb
    isb
    /* Jump directly to the RKNanoD boot ROM's maskrom_main (0x0816 | Thumb). */
    ldr r0, =(RB_BOOTROM_MASKROM_MAIN | 1)
    bx r0
.endm
