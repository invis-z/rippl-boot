/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_RKNANOD_REGS_H
#define RB_RKNANOD_REGS_H

#include "rknanod_regmap.h"

#include <stdbool.h>
#include <stdint.h>

static inline uint32_t rb_reg_read(uint32_t addr)
{
    return *(volatile uint32_t *)(uintptr_t)addr;
}

static inline void rb_reg_write(uint32_t addr, uint32_t val)
{
    *(volatile uint32_t *)(uintptr_t)addr = val;
}

static inline void rb_cru_clock_gate(uint32_t gate_id, bool open)
{
    uint32_t reg = RB_CRU_CLKGATE_BASE + (gate_id / 16u) * 4u;
    uint32_t bit = gate_id % 16u;
    uint32_t val = open ? 0u : (1u << bit);
    rb_reg_write(reg, (1u << (bit + 16u)) | val);
}

static inline void rb_cru_soft_reset(uint32_t reset_id, bool assert_rst)
{
    uint32_t reg = RB_CRU_SOFTRST_BASE + (reset_id / 16u) * 4u;
    uint32_t bit = reset_id % 16u;
    uint32_t val = assert_rst ? (1u << bit) : 0u;
    rb_reg_write(reg, (1u << (bit + 16u)) | val);
}

/* Current Core 0 clock in kHz (24 MHz crystal from the boot ROM, or active PLL speed). */
static inline uint32_t rb_core_khz(void)
{
    uint32_t mode = rb_reg_read(RB_CRU_MODE_CON);
    if ((mode & 1u) == 0u) {
        uint32_t div = ((mode >> 8) & 0x3Fu) + 1u;
        return 24000u / div;
    }
    uint32_t con0 = rb_reg_read(RB_CRU_PLL_CON0);
    uint32_t con1 = rb_reg_read(RB_CRU_PLL_CON1);
    uint32_t fbdiv = con0 & 0xFFFu;
    uint32_t postdiv1 = (con0 >> 12) & 0x7u;
    uint32_t refdiv = con1 & 0x3Fu;
    uint32_t postdiv2 = (con1 >> 6) & 0x7u;
    uint32_t core_div = (rb_reg_read(RB_CRU_CLKSEL0) & 0x7u) + 1u;
    uint32_t denom = refdiv * postdiv1 * postdiv2 * core_div;
    if (fbdiv == 0u || denom == 0u) {
        return 24000u;
    }
    uint32_t khz = (24000u * fbdiv) / denom;
    return khz >= 1000u ? khz : 24000u;
}

/* Restart the DesignWare APB watchdog countdown. */
static inline void rb_wdt_kick(void)
{
    rb_reg_write(RB_WDT_CRR, RB_WDT_KICK_KEY);
}

/* Trigger an immediate DesignWare APB watchdog SoC reset (caller should disconnect USB first). */
static inline __attribute__((noreturn)) void rb_wdt_reboot(void)
{
    __asm__ volatile("cpsid i" ::: "memory");
    rb_reg_write(RB_CRU_WDT_GATE, RB_CRU_WDT_GATE_OPEN);
    rb_reg_write(RB_CRU_WDT_RESET, RB_CRU_WDT_RESET_ASSERT);
    __asm__ volatile("dsb" ::: "memory");
    for (volatile uint32_t i = 0u; i < 50000u; i++) {
        __asm__ volatile("nop");
    }
    rb_reg_write(RB_CRU_WDT_RESET, RB_CRU_WDT_RESET_RELEASE);
    __asm__ volatile("dsb" ::: "memory");
    for (volatile uint32_t i = 0u; i < 50000u; i++) {
        __asm__ volatile("nop");
    }
    for (;;) {
        rb_reg_write(RB_WDT_CR, RB_WDT_CR_STOP);
        rb_reg_write(RB_WDT_TORR, 0u);
        rb_reg_write(RB_WDT_CR, RB_WDT_CR_RUN);
        rb_reg_write(RB_WDT_TORR, 0u);
        rb_reg_write(RB_WDT_CRR, RB_WDT_KICK_KEY);
        if ((rb_reg_read(RB_WDT_CR) & 1u) != 0u) {
            break;
        }
        for (volatile uint32_t i = 0u; i < 5000u; i++) {
            __asm__ volatile("nop");
        }
    }
    for (;;) {
    }
}

#endif
