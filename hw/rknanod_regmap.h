/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_RKNANOD_REGMAP_H
#define RB_RKNANOD_REGMAP_H

/*
 * RKNanoD and Cortex-M3 register addresses and values. Defines only, so this header can be
 * included from C and from preprocessed assembly (.S and the .inc files they include).
 */

#ifdef __ASSEMBLER__
#define RB_U(x) x
#else
#define RB_U(x) x##u
#endif

/* Cortex-M3 System Control Space */
#define RB_SYSTICK_CTRL RB_U(0xE000E010)
#define RB_SYSTICK_LOAD RB_U(0xE000E014)
#define RB_SYSTICK_VAL RB_U(0xE000E018)
#define RB_NVIC_ISER0 RB_U(0xE000E100)
#define RB_NVIC_ICER0 RB_U(0xE000E180)
#define RB_NVIC_ICPR0 RB_U(0xE000E280)
#define RB_SCB_ICSR RB_U(0xE000ED04)
#define RB_SCB_VTOR RB_U(0xE000ED08)
#define RB_SCB_AIRCR RB_U(0xE000ED0C)
#define RB_SYSTICK_CTRL_START RB_U(0x7) /* CLKSOURCE = core | TICKINT | ENABLE */
#define RB_SYSTICK_RELOAD_MAX RB_U(0x00FFFFFF)
#define RB_ICSR_PENDSV_SYSTICK_CLEAR RB_U(0x0A000000) /* PENDSVCLR (27) | PENDSTCLR (25) */
#define RB_AIRCR_SYSRESETREQ RB_U(0x05FA0004)         /* VECTKEY | SYSRESETREQ */
#define RB_VTOR_ALIGN_MASK RB_U(0xFF) /* 16 + 32 vectors: table must be 256-byte aligned */

/* RKNanoD peripheral bases */
#define RB_SARADC_BASE RB_U(0x400D0000)
#define RB_WDT_BASE RB_U(0x40120000)
#define RB_GPIO0_BASE RB_U(0x40160000)
#define RB_CRU_BASE RB_U(0x40180000)
#define RB_GRF_BASE RB_U(0x50010000)
#define RB_PMU_BASE RB_U(0x50020000)
#define RB_GPIO2_BASE RB_U(0x50030000)
#define RB_EMMC_BASE RB_U(0x60030000)
#define RB_USB_OTG_BASE RB_U(0x60080000)

/* GPIO0 registers (Port 0: LCD 8080 bus D0..D7 on 16..23, WR 24, DC 25, CS 15, RD 12) */
#define RB_GPIO0_DATA (RB_GPIO0_BASE + RB_U(0x00))
#define RB_GPIO0_DIR (RB_GPIO0_BASE + RB_U(0x04))
#define RB_GPIO0_EXT_PORT (RB_GPIO0_BASE + RB_U(0x50))

/* GPIO2 registers (Port 2: pin 4 = backlight, pin 5 = Power key, pin 6 = power hold,
 * pin 15 = LCD reset) */
#define RB_GPIO2_DATA (RB_GPIO2_BASE + RB_U(0x00))
#define RB_GPIO2_DIR (RB_GPIO2_BASE + RB_U(0x04))
#define RB_GPIO2_EXT_PORT (RB_GPIO2_BASE + RB_U(0x50))
#define RB_GPIO2_BACKLIGHT_BIT (RB_U(1) << 4)
#define RB_GPIO2_POWER_KEY_BIT (RB_U(1) << 5)
#define RB_GPIO2_POWER_HOLD_BIT (RB_U(1) << 6)
#define RB_GPIO2_LCD_RST_BIT (RB_U(1) << 15)

/* GRF registers (RKNanoD TRM: GPIO0=0x00..0x0C, GPIO1=0x20..0x2C, GPIO2=0x40..0x4C) */
#define RB_GRF_EMMC_IOMUX0 (RB_GRF_BASE + RB_U(0x00))
#define RB_GRF_EMMC_IOMUX1 (RB_GRF_BASE + RB_U(0x04))
#define RB_GRF_GPIO0B_IOMUX (RB_GRF_BASE + RB_U(0x04))
#define RB_GRF_GPIO0C_IOMUX (RB_GRF_BASE + RB_U(0x08))
#define RB_GRF_GPIO0D_IOMUX (RB_GRF_BASE + RB_U(0x0C))
#define RB_GRF_EMMC_IOMUX2 (RB_GRF_BASE + RB_U(0x24))
#define RB_GRF_GPIO2A_IOMUX (RB_GRF_BASE + RB_U(0x40))
#define RB_GRF_GPIO2B_IOMUX (RB_GRF_BASE + RB_U(0x44))
#define RB_GRF_GPIO2A_PULL (RB_GRF_BASE + RB_U(0x50))
#define RB_GRF_GPIO2A_IOMUX_BACKLIGHT_GPIO RB_U(0x03000000)  /* GPIO2.4 to GPIO mode */
#define RB_GRF_GPIO2A_IOMUX_POWER_KEY_GPIO RB_U(0x0C000000)  /* GPIO2.5 to GPIO mode */
#define RB_GRF_GPIO2A_IOMUX_POWER_HOLD_GPIO RB_U(0x30000000) /* GPIO2.6 to GPIO mode */
#define RB_GRF_GPIO2A_PULL_POWER_KEY_OFF RB_U(0x00200000)    /* GPIO2.5 pull disabled */
#define RB_GRF_VBUS_STATUS (RB_GRF_BASE + RB_U(0xE8))
#define RB_GRF_VBUS_PRESENT (RB_U(1) << 1)

/* PMU handoff register (write-masked: upper 16 bits = 0xFFFF enables lower 16 bits); the same
 * address as BOOT_PMU_HANDOFF_REG in rippl_boot/boot_abi.h */
#define RB_PMU_HANDOFF (RB_PMU_BASE + RB_U(0x4C))
#define RB_PMU_HANDOFF_CLEAR RB_U(0xFFFF0000) /* write 0 to all 16 value bits */

/* SARADC registers (Channel 1 = resistor-ladder keys) */
#define RB_SARADC_DATA (RB_SARADC_BASE + RB_U(0x00))
#define RB_SARADC_CTRL (RB_SARADC_BASE + RB_U(0x08))
#define RB_SARADC_DATA_MASK RB_U(0x3FF)
#define RB_SARADC_CH_MASK RB_U(0x7)
#define RB_SARADC_CH_KEYS RB_U(1)
#define RB_SARADC_POWER_UP (RB_U(1) << 3)
#define RB_SARADC_START (RB_U(1) << 4)
#define RB_SARADC_IRQ_ENABLE (RB_U(1) << 5)
#define RB_SARADC_IRQ_STATUS (RB_U(1) << 6)
#define RB_SARADC_KEY_LEFT_MAX RB_U(69)
/* SARADC clock: 24 MHz crystal / (div + 1); 23 gives 1 MHz, the ADC's rated maximum */
#define RB_CRU_SARADC_DIV (RB_CRU_BASE + RB_U(0x2C))
#define RB_CRU_SARADC_DIV_1MHZ RB_U(0x00FF0017)
/*
 * ADC reference. Bit 0 turns it on: the TRM calls it grf_vref_pd, but 1 is on, and reset leaves
 * it off. Bits 3:1 trim the 2.5 V output (2.4 V to 2.6 V); bits 6:4 select the bandgap it is made
 * from. Trim 3 and bandgap 5 put it where the battery scale (5000 mV at full scale) expects.
 */
#define RB_GRF_VREF_CON (RB_GRF_BASE + RB_U(0xCC))
#define RB_GRF_VREF_ON RB_U(1)
#define RB_GRF_VREF_TRIM(n) (((n) & RB_U(7)) << 1)
#define RB_GRF_VREF_VBG_SEL(n) (((n) & RB_U(7)) << 4)
#define RB_GRF_VREF_WRITE_MASK RB_U(0x007F0000)
#define RB_SARADC_KEY_RIGHT_MIN RB_U(70)
#define RB_SARADC_KEY_RIGHT_MAX RB_U(183)
#define RB_SARADC_KEY_PLAY_MIN RB_U(200)
#define RB_SARADC_KEY_PLAY_MAX RB_U(319)
#define RB_SARADC_KEY_MENU_MIN RB_U(320)
#define RB_SARADC_KEY_MENU_MAX RB_U(409)
#define RB_SARADC_KEY_RETURN_MIN RB_U(450)
#define RB_SARADC_KEY_RETURN_MAX RB_U(549)
#define RB_SARADC_KEY_RELEASED_MIN RB_U(600)

/* DesignWare APB Watchdog */
#define RB_WDT_CR (RB_WDT_BASE + RB_U(0x00))
#define RB_WDT_TORR (RB_WDT_BASE + RB_U(0x04))
#define RB_WDT_CRR (RB_WDT_BASE + RB_U(0x0C))
#define RB_WDT_CR_STOP RB_U(0x14)
#define RB_WDT_CR_RUN RB_U(0x15)
#define RB_WDT_KICK_KEY RB_U(0x76)

/* CRU PLL, clock gates & soft resets */
#define RB_CRU_PLL_CON0 (RB_CRU_BASE + RB_U(0x00))
#define RB_CRU_PLL_CON1 (RB_CRU_BASE + RB_U(0x04))
#define RB_CRU_PLL_CON2 (RB_CRU_BASE + RB_U(0x08))
#define RB_CRU_MODE_CON (RB_CRU_BASE + RB_U(0x10))
#define RB_CRU_CLKSEL0 (RB_CRU_BASE + RB_U(0x14))
#define RB_CRU_CLKSEL1 (RB_CRU_BASE + RB_U(0x18))
#define RB_CRU_EMMC_DIV (RB_CRU_BASE + RB_U(0x30))
#define RB_CRU_CLKGATE_BASE (RB_CRU_BASE + RB_U(0x80))
#define RB_CRU_CLKGATE6 (RB_CRU_BASE + RB_U(0x98))
#define RB_CRU_SOFTRST_BASE (RB_CRU_BASE + RB_U(0xC0))
#define RB_CRU_WDT_GATE (RB_CRU_BASE + RB_U(0xA0))
#define RB_CRU_WDT_RESET (RB_CRU_BASE + RB_U(0xC4))
#define RB_CRU_WDT_GATE_OPEN RB_U(0x80000000)
#define RB_CRU_WDT_RESET_ASSERT RB_U(0x80008000)
#define RB_CRU_WDT_RESET_RELEASE RB_U(0x80000000)
#define RB_GRF_INTER_CON0 (RB_GRF_BASE + RB_U(0xC4))

/* RKNanoD boot ROM entry points and private RAM (see rippl_boot/boot_abi.h BOOT_ROM_*) */
#define RB_BOOTROM_MASKROM_MAIN RB_U(0x0816)
#define RB_BOOTROM_PRIV_RAM RB_U(0x03050000) /* cpu_mhz word, then state up to +0x40 */
#define RB_BOOTROM_PRIV_RAM_END RB_U(0x03050040)

/* Synopsys DW-MMC host controller registers (eMMC at 0x60030000) */
#define RB_DWMMC_CTRL (RB_EMMC_BASE + RB_U(0x00))
#define RB_DWMMC_PWREN (RB_EMMC_BASE + RB_U(0x04))
#define RB_DWMMC_CLKDIV (RB_EMMC_BASE + RB_U(0x08))
#define RB_DWMMC_CLKSRC (RB_EMMC_BASE + RB_U(0x0C))
#define RB_DWMMC_CLKENA (RB_EMMC_BASE + RB_U(0x10))
#define RB_DWMMC_TMOUT (RB_EMMC_BASE + RB_U(0x14))
#define RB_DWMMC_CTYPE (RB_EMMC_BASE + RB_U(0x18))
#define RB_DWMMC_BLKSIZ (RB_EMMC_BASE + RB_U(0x1C))
#define RB_DWMMC_BYTCNT (RB_EMMC_BASE + RB_U(0x20))
#define RB_DWMMC_INTMASK (RB_EMMC_BASE + RB_U(0x24))
#define RB_DWMMC_CMDARG (RB_EMMC_BASE + RB_U(0x28))
#define RB_DWMMC_CMD (RB_EMMC_BASE + RB_U(0x2C))
#define RB_DWMMC_RESP0 (RB_EMMC_BASE + RB_U(0x30))
#define RB_DWMMC_RINTSTS (RB_EMMC_BASE + RB_U(0x44))
#define RB_DWMMC_STATUS (RB_EMMC_BASE + RB_U(0x48))
#define RB_DWMMC_FIFOTH (RB_EMMC_BASE + RB_U(0x4C))
#define RB_DWMMC_FIFO (RB_EMMC_BASE + RB_U(0x200))

#endif
