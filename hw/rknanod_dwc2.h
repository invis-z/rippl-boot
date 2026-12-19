/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * Guard intentionally matches TinyUSB's dwc2_bcm.h (TUSB_DWC2_BCM_H_):
 * tusb_config.h selects OPT_MCU_BCM2835 so TinyUSB uses its generic DWC2
 * driver without modifying third_party/tinyusb, and pre-including this header
 * overrides TinyUSB's BCM controller table with the RKNanoD SoC port.
 */
#ifndef TUSB_DWC2_BCM_H_
#define TUSB_DWC2_BCM_H_

#include "rknanod_regs.h"

#define RB_USB_IRQ_NUM 5u

#define DWC2_EP_MAX 4u

/*
 * otg_dfifo_depth is intentionally larger than RKNanoD's physical 308-word SPRAM so
 * TinyUSB's dedicated-FIFO allocator accepts EP0+EP1+EP2 open calls before
 * dcd_dwc2_shared_fifo.c programs the real 308-word shared RX/TX partition.
 */
static const dwc2_controller_t _dwc2_controller[] = {
    {.reg_base = RB_USB_OTG_BASE,
     .irqnum = RB_USB_IRQ_NUM,
     .ep_count = DWC2_EP_MAX,
     .otg_dfifo_depth = 576u},
};

/* Busy-wait loops sized for 96 MHz; longer when Core 0 runs faster (recovery's 200 MHz), never
 * shorter, so the 24 MHz RAM-run keeps its waits. */
static inline void rb_dwc2_delay_loops(uint32_t count)
{
    uint32_t khz = rb_core_khz();
    if (khz > 96000u) {
        count *= (khz + 95999u) / 96000u;
    }
    for (volatile uint32_t i = 0u; i < count; i++) {
        __asm__ volatile("nop");
    }
}

TU_ATTR_ALWAYS_INLINE static inline void dwc2_clock_init(uint8_t rhport, tusb_role_t role)
{
    (void)rhport;
    (void)role;
    /* Open USB OTG clock gates (0x07, 0x6A) and release USB resets (0, 1, 2). */
    rb_cru_clock_gate(0x07u, true);
    rb_cru_clock_gate(0x6Au, true);
    rb_cru_soft_reset(0x01u, false);
    rb_cru_soft_reset(0x02u, false);
    rb_cru_soft_reset(0x00u, false);
    rb_dwc2_delay_loops(1000u);
    /* Bring up the RKNanoD USB PHY before touching any DWC2 core registers. */
    rb_reg_write(RB_GRF_BASE + 0xB8u, 0x00010000u);
    rb_reg_write(RB_GRF_BASE + 0xB4u, 0x000E0002u);
    rb_reg_write(RB_GRF_BASE + 0x98u, 0x00040004u);
    rb_reg_write(RB_GRF_BASE + 0xB4u, 0x00010000u);
    rb_dwc2_delay_loops(300000u);
    rb_reg_write(RB_GRF_BASE + 0x88u, 0x0C000C00u);
    rb_reg_write(RB_GRF_BASE + 0x84u, 0x1FE00003u);
    rb_reg_write(RB_GRF_BASE + 0x8Cu, 0x001C0014u);
    rb_reg_write(RB_GRF_BASE + 0x80u, 0x00070004u);
    rb_dwc2_delay_loops(50000u);
}

TU_ATTR_ALWAYS_INLINE static inline void dwc2_dcd_int_enable(uint8_t rhport)
{
    (void)rhport;
    rb_reg_write(RB_NVIC_ISER0, 1u << RB_USB_IRQ_NUM);
}

TU_ATTR_ALWAYS_INLINE static inline void dwc2_dcd_int_disable(uint8_t rhport)
{
    (void)rhport;
    rb_reg_write(RB_NVIC_ICER0, 1u << RB_USB_IRQ_NUM);
    __asm__ volatile("dsb\n\tisb" ::: "memory");
}

static inline void dwc2_remote_wakeup_delay(void)
{
    rb_dwc2_delay_loops(24000u);
}

static inline void dwc2_phy_init(dwc2_regs_t *dwc2, uint8_t hs_phy_type)
{
    (void)hs_phy_type;
    /* Ensure PHY clock is ungated after core init/reset. */
    dwc2->pcgcctl = 0u;
}

static inline void dwc2_phy_deinit(dwc2_regs_t *dwc2, uint8_t hs_phy_type)
{
    (void)dwc2;
    (void)hs_phy_type;
    rb_reg_write(RB_GRF_BASE + 0xB4u, 0x00010001u);
    rb_reg_write(RB_GRF_BASE + 0xB4u, 0x000E0004u);
    rb_reg_write(RB_GRF_BASE + 0xB8u, 0x00010001u);
    rb_reg_write(RB_GRF_BASE + 0x98u, 0x00040000u);
}

static inline void dwc2_phy_update(dwc2_regs_t *dwc2, uint8_t hs_phy_type)
{
    (void)hs_phy_type;
    /* Hold D+ disconnected after core soft reset so a host migrating from ROM maskrom sees a
     * clean SE0 disconnect before dcd_init() calls dcd_connect(). */
    dwc2->dctl |= DCTL_SDIS;
    rb_dwc2_delay_loops(300000u);
}

#endif
