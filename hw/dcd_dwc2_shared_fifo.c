/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * Synopsys DWC2 shared non-periodic TX FIFO (GHWCFG4.ded_fifo_en == 0) DCD
 * wrapper around TinyUSB's dcd_dwc2.c without modifying third_party/tinyusb.
 *
 * Upstream TinyUSB's dcd_dwc2.c assumes dedicated per-endpoint TX FIFOs
 * (DIEPTXFn + DIEPn.DTXFSTS). Shared-TX-FIFO DWC2 cores (such as RKNanoD,
 * GHWCFG3.dfifo_depth=0x0134=308 words, GHWCFG4.ded_fifo_en=0) require:
 * 1. Writing IN packets via GNPTXSTS (DIEPn.DTXFSTS reads 0 in shared mode).
 * 2. Sizing RX + single shared TX FIFO within total SPRAM (160 w RX + 148 w TX).
 * 3. Arming DOEPCTL0.EPENA|SNAK for SETUP reception on older DWC2 cores (without
 *    CNAK so early OUT data/status packets stay NAKed until TinyUSB arms EP0 OUT).
 * 4. Single-owner shared TX FIFO arbitration with Synopsys Databook preemption
 *    (SGNPINNAK -> SNAK/INEPNE -> EPDIS/EPDISD -> TXFFLSH + INTKNQFLSH ->
 *    CGNPINNAK -> re-arm) on EP0 priority and DIEPINT.INEPNM (EP mismatch).
 * 5. Reporting an IN transfer cancelled by a halt as complete (0 bytes, FAILED) on clear-halt,
 *    so TinyUSB releases the endpoint; a transfer the hardware already finished is left to the
 *    ISR, so nothing is reported twice.
 */

#ifndef DWC2_PORT_HEADER
#error "Define DWC2_PORT_HEADER to the SoC DWC2 port header"
#endif

/* clang-format off */
#include "common/tusb_common.h"
#include "device/dcd.h"
#include "portable/synopsys/dwc2/dwc2_type.h"
#include DWC2_PORT_HEADER
#include "portable/synopsys/dwc2/dwc2_common.c"

void tusb_dwc2_dcd_set_address(uint8_t rhport, uint8_t dev_addr);
bool tusb_dwc2_dcd_edpt_open(uint8_t rhport, tusb_desc_endpoint_t const *desc_edpt);
void tusb_dwc2_dcd_edpt_close_all(uint8_t rhport);
bool tusb_dwc2_dcd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer,
                             uint16_t total_bytes, bool is_isr);
bool tusb_dwc2_dcd_edpt_xfer_fifo(uint8_t rhport, uint8_t ep_addr, tu_fifo_t *ff,
                                  uint16_t total_bytes, bool is_isr);
void tusb_dwc2_dcd_edpt_stall(uint8_t rhport, uint8_t ep_addr);
void tusb_dwc2_dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr);
void tusb_dwc2_dcd_int_handler(uint8_t rhport);

#define dcd_set_address tusb_dwc2_dcd_set_address
#define dcd_edpt_open tusb_dwc2_dcd_edpt_open
#define dcd_edpt_close_all tusb_dwc2_dcd_edpt_close_all
#define dcd_edpt_xfer tusb_dwc2_dcd_edpt_xfer
#define dcd_edpt_xfer_fifo tusb_dwc2_dcd_edpt_xfer_fifo
#define dcd_edpt_stall tusb_dwc2_dcd_edpt_stall
#define dcd_edpt_clear_stall tusb_dwc2_dcd_edpt_clear_stall
#define dcd_int_handler tusb_dwc2_dcd_int_handler
#include "portable/synopsys/dwc2/dcd_dwc2.c"
#undef dcd_set_address
#undef dcd_edpt_open
#undef dcd_edpt_close_all
#undef dcd_edpt_xfer
#undef dcd_edpt_xfer_fifo
#undef dcd_edpt_stall
#undef dcd_edpt_clear_stall
#undef dcd_int_handler
/* clang-format on */

typedef struct Dwc2InEpState {
    bool active;
    uint8_t rhport;
    uint8_t ep_addr;
    uint8_t *buffer;
    tu_fifo_t *ff;
    uint16_t ff_rd_idx;
    uint16_t remaining;
    uint16_t unpushed;
    uint16_t total_len;
    uint16_t max_size;
    uint16_t armed_pkts;
} Dwc2InEpState;

enum {
    DWC2_GRSTCTL_INTKNQFLSH = 1u << 3, /* IN token sequence learning queue flush */
    DWC2_PREEMPT_POLL_LIMIT = 100000u
};

static Dwc2InEpState ep_in_state[DWC2_EP_MAX];
static int8_t shared_tx_owner = -1;
static uint16_t cancelled_in_eps = 0u;
static uint8_t shared_rr_next = 1u;

static bool dwc2_has_dedicated_fifos(dwc2_regs_t *dwc2)
{
    return (dwc2->ghwcfg4 & (1u << 25)) != 0u;
}

static bool dwc2_has_nptx_space(dwc2_regs_t *dwc2, uint16_t words)
{
    for (uint32_t i = 0u; i < 64u; i++) {
        uint32_t st = dwc2->gnptxsts;
        if (((st & 0x00FF0000u) != 0u) && ((st & 0xFFFFu) >= words)) {
            return true;
        }
        __asm__ volatile("nop");
    }
    return false;
}

static void dwc2_push_tx_fifo(dwc2_regs_t *dwc2, uint8_t epnum)
{
    if (epnum >= DWC2_EP_MAX || ep_in_state[epnum].unpushed == 0u) {
        return;
    }
    dwc2_dep_t *epin = &dwc2->epin[epnum];
    Dwc2InEpState *ep_st = &ep_in_state[epnum];
    if ((epin->diepctl & DIEPCTL_EPENA) == 0u) {
        ep_st->unpushed = 0u;
        return;
    }
    xfer_ctl_t *xfer = XFER_CTL_BASE(epnum, TUSB_DIR_IN);
    if (xfer->buffer == NULL && ep_st->ff == NULL) {
        ep_st->unpushed = 0u;
        return;
    }
    if (dwc2_has_dedicated_fifos(dwc2)) {
        ep_st->unpushed = 0u;
        return;
    }

    while (ep_st->unpushed > 0u) {
        uint16_t xact_bytes = tu_min16(ep_st->unpushed, xfer->max_size);
        uint16_t words = (uint16_t)((xact_bytes + 3u) / 4u);
        if (!dwc2_has_nptx_space(dwc2, words)) {
            break;
        }
        volatile uint32_t *tx_fifo = dwc2->fifo[epnum];
        if (ep_st->ff != NULL) {
            /* Peek without advancing rd_idx so preemption can cleanly replay un-ACKed packets. */
            const tu_hwfifo_access_t access = {.data_stride = CFG_TUSB_FIFO_HWFIFO_DATA_STRIDE,
                                               .param = 0u};
            uint16_t pushed =
                tu_fifo_peek_n_access_mode(ep_st->ff, (void *)(uintptr_t)tx_fifo, xact_bytes,
                                           ep_st->ff->wr_idx, ep_st->ff_rd_idx, &access);
            if (pushed == 0u) {
                ep_st->unpushed = 0u;
                break;
            }
            uint32_t span = 2u * (uint32_t)ep_st->ff->depth;
            uint32_t next_idx = (uint32_t)ep_st->ff_rd_idx + pushed;
            if (next_idx >= span) {
                next_idx -= span;
            }
            ep_st->ff_rd_idx = (uint16_t)next_idx;
            ep_st->unpushed = (uint16_t)(ep_st->unpushed - pushed);
        } else {
            tu_hwfifo_write(tx_fifo, xfer->buffer, xact_bytes, NULL);
            xfer->buffer += xact_bytes;
            ep_st->unpushed = (uint16_t)(ep_st->unpushed - xact_bytes);
        }
    }
    dwc2->diepempmsk &= ~(1u << epnum);
    if (ep_st->unpushed == 0u) {
        dwc2->gintmsk &= ~GINTMSK_NPTXFEM;
    } else {
        dwc2->gintmsk |= GINTMSK_NPTXFEM;
    }
}

static void dwc2_arm_ep0_setup(dwc2_regs_t *dwc2)
{
    dwc2_dep_t *epout0 = &dwc2->epout[0];
    if ((epout0->doepctl & DOEPCTL_EPENA) == 0u) {
        epout0->doeptsiz =
            (3u << DOEPTSIZ_STUPCNT_Pos) | (1u << DOEPTSIZ_PKTCNT_Pos) | CFG_TUD_ENDPOINT0_SIZE;
        /* Keep NAK set so early OUT data/status packets wait for TinyUSB's dcd_edpt_xfer();
         * DWC2 always ACKs SETUP tokens regardless of NAKSTS. */
        epout0->doepctl |= DOEPCTL_EPENA | DOEPCTL_SNAK;
    }
}

static void dwc2_shared_configure_fifo(dwc2_regs_t *dwc2, bool flush_rx)
{
    uint32_t depth = dwc2->ghwcfg3 >> 16;
    if (depth < 0x100u) {
        depth = 0x134u;
    }
    /* Fit 1 full 512 B HS packet + status overhead in RX (160 w) and 1 full 512 B packet in TX. */
    uint32_t rx_words = depth >= 0x134u ? 0xA0u : (depth / 2u);
    uint32_t tx_words = depth - rx_words;
    uint32_t gdfifocfg = (depth << 16) | depth;
    uint32_t dieptxf0 = (tx_words << 16) | rx_words;
    bool rx_changed = (dwc2->grxfsiz != rx_words);
    if (dwc2->gdfifocfg != gdfifocfg) {
        dwc2->gdfifocfg = gdfifocfg;
    }
    if (rx_changed) {
        dwc2->grxfsiz = rx_words;
    }
    if (dwc2->dieptxf0 != dieptxf0) {
        dwc2->dieptxf0 = dieptxf0;
    }
    /* Fire NPTXFE only when the 148-word shared TX FIFO is completely empty (guaranteed >= 128 w
     * for a 512 B HS packet; default half-empty 74 w would cause an IRQ storm). */
    dwc2->gahbcfg |= GAHBCFG_TX_FIFO_EPMTY_LVL;
    dfifo_flush_tx(dwc2, 0x10u);
    if (flush_rx || rx_changed) {
        dfifo_flush_rx(dwc2);
    }
    dwc2->grstctl = DWC2_GRSTCTL_INTKNQFLSH; /* clear the shared IN token learning queue */
    dwc2->gintmsk &= ~GINTMSK_NPTXFEM;
    dwc2->dctl |= DCTL_CGINAK | DCTL_CGONAK;
    dwc2->diepmsk |= DIEPMSK_INEPNMM;
}

static void dwc2_shared_reset_state(void)
{
    shared_tx_owner = -1;
    shared_rr_next = 1u;
    cancelled_in_eps = 0u;
    for (uint8_t i = 0u; i < DWC2_EP_MAX; i++) {
        ep_in_state[i].active = false;
        ep_in_state[i].ff = NULL;
        ep_in_state[i].remaining = 0u;
        ep_in_state[i].unpushed = 0u;
    }
}

/*
 * Preempt the current shared TX FIFO owner per Synopsys DWC2 Databook:
 * assert Global Non-Periodic IN NAK, wait GINAKEFF, set per-EP SNAK and wait
 * INEPNE, disable the endpoint and wait EPDISD, record already-ACKed packets
 * from DIEPTSIZ.PKTCNT, flush shared TX FIFO + IN token queue, and release
 * Global IN NAK.
 */
static void dwc2_shared_preempt_owner(dwc2_regs_t *dwc2, bool keep_active)
{
    if (shared_tx_owner < 0 || shared_tx_owner >= (int8_t)DWC2_EP_MAX) {
        shared_tx_owner = -1;
        dwc2->gintmsk &= ~GINTMSK_NPTXFEM;
        return;
    }
    uint8_t owner = (uint8_t)shared_tx_owner;
    dwc2_dep_t *epin = &dwc2->epin[owner];
    Dwc2InEpState *ep_st = &ep_in_state[owner];

    dwc2->dctl |= DCTL_SGINAK;
    for (uint32_t i = 0u; i < DWC2_PREEMPT_POLL_LIMIT; i++) {
        if ((dwc2->gintsts & GINTSTS_GINAKEFF) != 0u) {
            break;
        }
        __asm__ volatile("nop");
    }

    /*
     * INEPNE and EPDISD are not in DIEPMSK, so nothing clears them but this function: one left
     * over from an earlier SNAK or EPDIS would end the waits below at once, with the endpoint
     * still sending. Clear each before the write that should raise it, and both when done.
     */
    if ((epin->diepctl & DIEPCTL_EPENA) != 0u) {
        epin->diepint = DIEPINT_INEPNE;
        epin->diepctl |= DIEPCTL_SNAK;
        for (uint32_t i = 0u; i < DWC2_PREEMPT_POLL_LIMIT; i++) {
            if ((epin->diepint & DIEPINT_INEPNE) != 0u || (epin->diepctl & DIEPCTL_EPENA) == 0u) {
                break;
            }
            __asm__ volatile("nop");
        }
    }

    if ((epin->diepctl & DIEPCTL_EPENA) != 0u) {
        epin->diepint = DIEPINT_EPDISD;
        epin->diepctl |= DIEPCTL_SNAK | DIEPCTL_EPDIS;
        for (uint32_t i = 0u; i < DWC2_PREEMPT_POLL_LIMIT; i++) {
            if ((epin->diepint & DIEPINT_EPDISD) != 0u || (epin->diepctl & DIEPCTL_EPENA) == 0u) {
                break;
            }
            __asm__ volatile("nop");
        }

        dwc2_ep_tsize_t tsiz = {.value = epin->tsiz};
        uint16_t rem_pkts = (uint16_t)tsiz.packet_count;
        if (keep_active && ep_st->active && rem_pkts > 0u) {
            uint16_t acked_pkts =
                (rem_pkts < ep_st->armed_pkts) ? (uint16_t)(ep_st->armed_pkts - rem_pkts) : 0u;
            uint32_t acked_bytes = (uint32_t)acked_pkts * (uint32_t)ep_st->max_size;
            if (acked_bytes > ep_st->remaining) {
                acked_bytes = ep_st->remaining;
            }
            if (ep_st->ff != NULL && acked_bytes > 0u) {
                (void)tu_fifo_discard_n(ep_st->ff, (uint16_t)acked_bytes);
            } else if (ep_st->buffer != NULL) {
                ep_st->buffer += acked_bytes;
            }
            ep_st->remaining = (uint16_t)(ep_st->remaining - acked_bytes);
        } else {
            if (rem_pkts == 0u && ep_st->ff != NULL && ep_st->remaining > 0u) {
                (void)tu_fifo_discard_n(ep_st->ff, ep_st->remaining);
            }
            ep_st->active = false;
            ep_st->ff = NULL;
            ep_st->remaining = 0u;
        }
    } else {
        /* Transfer already finished in hardware; advance FIFO for the completed bytes and
         * leave any pending XFRC intact for TinyUSB without re-arming this endpoint. */
        if (ep_st->ff != NULL && ep_st->remaining > 0u) {
            (void)tu_fifo_discard_n(ep_st->ff, ep_st->remaining);
        }
        ep_st->active = false;
        ep_st->ff = NULL;
        ep_st->remaining = 0u;
    }
    epin->diepint = DIEPINT_EPDISD | DIEPINT_INEPNE;

    dfifo_flush_tx(dwc2, 0x10u);
    dwc2->grstctl = DWC2_GRSTCTL_INTKNQFLSH;
    dwc2->dctl |= DCTL_CGINAK;
    dwc2->diepempmsk &= ~(1u << owner);
    dwc2->gintmsk &= ~GINTMSK_NPTXFEM;
    ep_st->unpushed = 0u;
    shared_tx_owner = -1;
}

static bool dwc2_shared_arm_ep(dwc2_regs_t *dwc2, uint8_t epnum)
{
    if (epnum >= DWC2_EP_MAX || !ep_in_state[epnum].active) {
        return false;
    }
    Dwc2InEpState *ep_st = &ep_in_state[epnum];
    uint16_t pkts = 1u;
    if (epnum > 0u && ep_st->remaining > 0u && ep_st->max_size > 0u) {
        pkts = (uint16_t)((ep_st->remaining + ep_st->max_size - 1u) / ep_st->max_size);
    }
    ep_st->armed_pkts = pkts;
    ep_st->unpushed =
        (epnum == 0u) ? tu_min16(ep_st->remaining, CFG_TUD_ENDPOINT0_SIZE) : ep_st->remaining;
    ep_st->ff_rd_idx = (ep_st->ff != NULL) ? ep_st->ff->rd_idx : 0u;

    /* Caller already holds the USB IRQ lock (or is in ISR); pass is_isr=true so
     * tusb_dwc2_dcd_edpt_xfer* does not re-enable USB IRQ before we finish pushing. */
    bool armed;
    if (ep_st->ff != NULL) {
        armed = tusb_dwc2_dcd_edpt_xfer_fifo(ep_st->rhport, ep_st->ep_addr, ep_st->ff,
                                             ep_st->remaining, true);
    } else {
        armed = tusb_dwc2_dcd_edpt_xfer(ep_st->rhport, ep_st->ep_addr, ep_st->buffer,
                                        ep_st->remaining, true);
    }
    if (!armed) {
        ep_st->active = false;
        ep_st->ff = NULL;
        ep_st->remaining = 0u;
        ep_st->unpushed = 0u;
        return false;
    }
    /* Preserve full original transfer length so TinyUSB reports exact byte count on XFRC. */
    XFER_CTL_BASE(epnum, TUSB_DIR_IN)->total_len = ep_st->total_len;
    dwc2->diepempmsk &= ~(1u << epnum);
    shared_tx_owner = (int8_t)epnum;
    if (ep_st->unpushed > 0u) {
        dwc2_push_tx_fifo(dwc2, epnum);
    }
    return true;
}

static void dwc2_shared_schedule_next(dwc2_regs_t *dwc2)
{
    if (shared_tx_owner >= 0) {
        return;
    }
    if (ep_in_state[0].active) {
        (void)dwc2_shared_arm_ep(dwc2, 0u);
        return;
    }
    for (uint8_t n = 0u; n < (DWC2_EP_MAX - 1u); n++) {
        uint8_t ep = (uint8_t)(1u + ((shared_rr_next - 1u + n) % (DWC2_EP_MAX - 1u)));
        if (ep_in_state[ep].active) {
            shared_rr_next = (uint8_t)(1u + (ep % (DWC2_EP_MAX - 1u)));
            (void)dwc2_shared_arm_ep(dwc2, ep);
            return;
        }
    }
}

static bool dwc2_shared_queue_in(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, tu_fifo_t *ff,
                                 uint16_t total_bytes, bool is_isr)
{
    dwc2_regs_t *dwc2 = DWC2_REG(rhport);
    uint8_t epnum = tu_edpt_number(ep_addr);
    usbd_spin_lock(is_isr);
    xfer_ctl_t *xfer = XFER_CTL_BASE(epnum, TUSB_DIR_IN);
    if (xfer->max_size == 0u) {
        usbd_spin_unlock(is_isr);
        return false;
    }
    if (shared_tx_owner == (int8_t)epnum) {
        dwc2_shared_preempt_owner(dwc2, false);
    }
    ep_in_state[epnum] = (Dwc2InEpState){.active = true,
                                         .rhport = rhport,
                                         .ep_addr = ep_addr,
                                         .buffer = buffer,
                                         .ff = ff,
                                         .ff_rd_idx = (ff != NULL) ? ff->rd_idx : 0u,
                                         .remaining = total_bytes,
                                         .unpushed = 0u,
                                         .total_len = total_bytes,
                                         .max_size = xfer->max_size,
                                         .armed_pkts = 0u};
    bool ret = true;
    if (shared_tx_owner < 0) {
        ret = dwc2_shared_arm_ep(dwc2, epnum);
    } else if (epnum == 0u) {
        /* EP0 control reply has immediate host priority; preempt non-EP0 owner and resume
         * it cleanly once EP0 finishes. */
        dwc2_shared_preempt_owner(dwc2, true);
        ret = dwc2_shared_arm_ep(dwc2, 0u);
    }
    usbd_spin_unlock(is_isr);
    return ret;
}

void dcd_set_address(uint8_t rhport, uint8_t dev_addr)
{
    dwc2_regs_t *dwc2 = DWC2_REG(rhport);
    dwc2->dcfg = (dwc2->dcfg & ~DCFG_DAD_Msk) | ((uint32_t)dev_addr << DCFG_DAD_Pos);
    (void)dcd_edpt_xfer(rhport, tu_edpt_addr(0u, TUSB_DIR_IN), NULL, 0u, false);
}

bool dcd_edpt_open(uint8_t rhport, tusb_desc_endpoint_t const *desc_edpt)
{
    dwc2_regs_t *dwc2 = DWC2_REG(rhport);
    uint8_t epnum = tu_edpt_number(desc_edpt->bEndpointAddress);
    uint8_t dir = tu_edpt_dir(desc_edpt->bEndpointAddress);

    if (!dwc2_has_dedicated_fifos(dwc2)) {
        usbd_spin_lock(false);
        if (shared_tx_owner >= 0) {
            bool keep = !(dir == TUSB_DIR_IN && shared_tx_owner == (int8_t)epnum);
            dwc2_shared_preempt_owner(dwc2, keep);
        }
        if (epnum != 0u && epnum < DWC2_EP_MAX) {
            /* Nothing from before the endpoint was closed is to be reported once it is open,
             * such as the EPDISD that the close itself raised later. */
            dwc2->ep[dir == TUSB_DIR_IN ? 0 : 1][epnum].intr = 0xFFFFFFFFu;
        }
        bool ret = tusb_dwc2_dcd_edpt_open(rhport, desc_edpt);
        if (ret) {
            if (dir == TUSB_DIR_IN && epnum < DWC2_EP_MAX) {
                dwc2->epin[epnum].diepctl &= ~DIEPCTL_TXFNUM_Msk;
                ep_in_state[epnum].active = false;
                ep_in_state[epnum].ff = NULL;
                ep_in_state[epnum].remaining = 0u;
                ep_in_state[epnum].unpushed = 0u;
                cancelled_in_eps &= (uint16_t) ~(1u << epnum);
            }
            dwc2_shared_configure_fifo(dwc2, dir == TUSB_DIR_OUT);
        }
        dwc2_shared_schedule_next(dwc2);
        usbd_spin_unlock(false);
        return ret;
    }

    if (!tusb_dwc2_dcd_edpt_open(rhport, desc_edpt)) {
        return false;
    }
    if (dir == TUSB_DIR_IN) {
        dfifo_flush_tx(dwc2, epnum);
    } else {
        dfifo_flush_rx(dwc2);
    }
    dwc2->dctl |= DCTL_CGINAK | DCTL_CGONAK;
    return true;
}

/*
 * Disable an OUT endpoint that is still receiving, as the DWC2 databook has it: set Global OUT
 * NAK and wait for it to take effect, disable the endpoint and wait for EPDISD. The Global OUT
 * NAK is confirmed by an entry in the RX FIFO, and the flag only rises once that entry is taken
 * out. The USB interrupt is off here, so TinyUSB's own handler is called to take entries out
 * while we wait: a SETUP or data that arrives meanwhile is handled as it always is. Both waits
 * are bounded; past the limit the endpoint is disabled anyway, as it was before.
 */
static void dwc2_shared_disable_out_ep(uint8_t rhport, dwc2_regs_t *dwc2, dwc2_dep_t *dep)
{
    dwc2->dctl |= DCTL_SGONAK;
    for (uint32_t i = 0u; i < DWC2_PREEMPT_POLL_LIMIT; i++) {
        if ((dwc2->gintsts & GINTSTS_BOUTNAKEFF_Msk) != 0u) {
            break;
        }
        if ((dwc2->gintsts & GINTSTS_RXFLVL) != 0u) {
            handle_rxflvl_irq(rhport);
        }
        __asm__ volatile("nop");
    }
    dep->intr = DOEPINT_EPDISD;
    dep->ctl |= EPCTL_SNAK | EPCTL_EPDIS;
    for (uint32_t i = 0u; i < DWC2_PREEMPT_POLL_LIMIT; i++) {
        if ((dep->intr & DOEPINT_EPDISD) != 0u || !edpt_is_enabled(dep)) {
            break;
        }
        __asm__ volatile("nop");
    }
    dwc2->dctl |= DCTL_CGONAK;
}

void dcd_edpt_close_all(uint8_t rhport)
{
    dwc2_regs_t *dwc2 = DWC2_REG(rhport);
    if (dwc2_has_dedicated_fifos(dwc2)) {
        tusb_dwc2_dcd_edpt_close_all(rhport);
        return;
    }

    const uint8_t ep_count = _dwc2_controller[rhport].ep_count;
    usbd_spin_lock(false);
    if (shared_tx_owner >= 0) {
        dwc2_shared_preempt_owner(dwc2, shared_tx_owner == 0);
    }
    for (uint8_t ep = 1u; ep < DWC2_EP_MAX; ep++) {
        ep_in_state[ep].active = false;
        ep_in_state[ep].ff = NULL;
        ep_in_state[ep].remaining = 0u;
        ep_in_state[ep].unpushed = 0u;
    }
    cancelled_in_eps = 0u;
    _dcd_data.allocated_epin_count = 0u;
    _dcd_data.dfifo_top = (uint16_t)(_dwc2_controller[rhport].otg_dfifo_depth -
                                     tu_div_ceil(CFG_TUD_ENDPOINT0_SIZE, 4u));
    dwc2->daintmsk = (1u << DAINTMSK_OEPM_Pos) | (1u << DAINTMSK_IEPM_Pos);
    for (uint8_t n = 1u; n < ep_count; n++) {
        for (uint8_t d = 0u; d < 2u; d++) {
            dwc2_dep_t *dep = &dwc2->ep[d][n];
            if (edpt_is_enabled(dep)) {
                if (d == 1u) {
                    dwc2_shared_disable_out_ep(rhport, dwc2, dep);
                } else {
                    dep->ctl |= EPCTL_SNAK | EPCTL_EPDIS; /* the owner was preempted above */
                }
            }
            if (!edpt_is_enabled(dep)) {
                dep->ctl &= ~EPCTL_USBAEP; /* closed: not an active endpoint until opened again */
            }
            /* Its interrupts are masked from here: drop what is latched, or a finished
             * transfer's XFRC would be reported when the endpoint is opened again. */
            dep->intr = 0xFFFFFFFFu;
            xfer_status[n][1u - d].max_size = 0u;
        }
    }
    dwc2_shared_configure_fifo(dwc2, true);
    dwc2_shared_schedule_next(dwc2);
    usbd_spin_unlock(false);
}

static void dwc2_shared_cancel_in_ep(dwc2_regs_t *dwc2, uint8_t epnum)
{
    bool was_active = epnum != 0u && ep_in_state[epnum].active;
    if (shared_tx_owner == (int8_t)epnum) {
        dwc2_shared_preempt_owner(dwc2, false);
    } else {
        ep_in_state[epnum].active = false;
        ep_in_state[epnum].ff = NULL;
        ep_in_state[epnum].remaining = 0u;
        ep_in_state[epnum].unpushed = 0u;
    }
    /* A transfer the hardware finished (XFRC pending) is reported by the ISR, not by us. */
    if (was_active && (dwc2->epin[epnum].diepint & DIEPINT_XFRC) == 0u) {
        cancelled_in_eps |= (uint16_t)(1u << epnum);
    }
}

void dcd_edpt_stall(uint8_t rhport, uint8_t ep_addr)
{
    dwc2_regs_t *dwc2 = DWC2_REG(rhport);
    if (!dwc2_has_dedicated_fifos(dwc2) && tu_edpt_dir(ep_addr) == TUSB_DIR_IN) {
        uint8_t epnum = tu_edpt_number(ep_addr);
        if (epnum >= DWC2_EP_MAX) {
            return;
        }
        dwc2_dep_t *dep = &dwc2->epin[epnum];
        usbd_spin_lock(false);
        dwc2_shared_cancel_in_ep(dwc2, epnum);
        dep->diepctl |= DIEPCTL_SNAK | DIEPCTL_STALL;
        dwc2_shared_schedule_next(dwc2);
        usbd_spin_unlock(false);
        return;
    }
    tusb_dwc2_dcd_edpt_stall(rhport, ep_addr);
}

void dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr)
{
    dwc2_regs_t *dwc2 = DWC2_REG(rhport);
    if (!dwc2_has_dedicated_fifos(dwc2) && tu_edpt_dir(ep_addr) == TUSB_DIR_IN) {
        uint8_t epnum = tu_edpt_number(ep_addr);
        if (epnum >= DWC2_EP_MAX) {
            return;
        }
        usbd_spin_lock(false);
        dwc2_shared_cancel_in_ep(dwc2, epnum);
        tusb_dwc2_dcd_edpt_clear_stall(rhport, ep_addr);
        dwc2_shared_schedule_next(dwc2);
        uint16_t bit = (uint16_t)(1u << epnum);
        bool report = (cancelled_in_eps & bit) != 0u;
        cancelled_in_eps &= (uint16_t)~bit;
        usbd_spin_unlock(false);
        if (report) {
            dcd_event_xfer_complete(rhport, ep_addr, 0u, XFER_RESULT_FAILED, false);
        }
        return;
    }
    tusb_dwc2_dcd_edpt_clear_stall(rhport, ep_addr);
}

bool dcd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes,
                   bool is_isr)
{
    dwc2_regs_t *dwc2 = DWC2_REG(rhport);
    uint8_t epnum = tu_edpt_number(ep_addr);
    bool is_in = tu_edpt_dir(ep_addr) == TUSB_DIR_IN;

    if (is_in && epnum < DWC2_EP_MAX && !dwc2_has_dedicated_fifos(dwc2)) {
        return dwc2_shared_queue_in(rhport, ep_addr, buffer, NULL, total_bytes, is_isr);
    }

    return tusb_dwc2_dcd_edpt_xfer(rhport, ep_addr, buffer, total_bytes, is_isr);
}

bool dcd_edpt_xfer_fifo(uint8_t rhport, uint8_t ep_addr, tu_fifo_t *ff, uint16_t total_bytes,
                        bool is_isr)
{
    dwc2_regs_t *dwc2 = DWC2_REG(rhport);
    uint8_t epnum = tu_edpt_number(ep_addr);
    bool is_in = tu_edpt_dir(ep_addr) == TUSB_DIR_IN;

    if (is_in && epnum < DWC2_EP_MAX && !dwc2_has_dedicated_fifos(dwc2)) {
        return dwc2_shared_queue_in(rhport, ep_addr, NULL, ff, total_bytes, is_isr);
    }

    return tusb_dwc2_dcd_edpt_xfer_fifo(rhport, ep_addr, ff, total_bytes, is_isr);
}

void dcd_int_handler(uint8_t rhport)
{
    dwc2_regs_t *dwc2 = DWC2_REG(rhport);
    bool dedicated = dwc2_has_dedicated_fifos(dwc2);
    uint32_t gintsts = dwc2->gintsts & dwc2->gintmsk;
    bool was_reset = (gintsts & GINTSTS_USBRST) != 0u;
    uint16_t prev_ep0_pending = _dcd_data.ep0_pending[TUSB_DIR_IN];
    int8_t mismatch_ep = -1;

    if (was_reset) {
        dwc2_shared_reset_state();
    } else if (!dedicated && (gintsts & GINTSTS_IEPINT) != 0u) {
        uint32_t daint = dwc2->daint;
        for (uint8_t ep = 0u; ep < DWC2_EP_MAX; ep++) {
            if ((daint & (1u << ep)) == 0u) {
                continue;
            }
            uint32_t diepint = dwc2->epin[ep].diepint;
            if ((diepint & DIEPINT_XFRC) != 0u) {
                ep_in_state[ep].unpushed = 0u;
            }
            if ((diepint & DIEPINT_INEPNM) != 0u && ep_in_state[ep].active &&
                shared_tx_owner != (int8_t)ep && mismatch_ep < 0) {
                mismatch_ep = (int8_t)ep;
            }
        }
    }

    tusb_dwc2_dcd_int_handler(rhport);

    if (!dedicated) {
        /* TinyUSB's handle_bus_reset() overwrites DIEPMSK without DIEPMSK_INEPNMM, so checking
         * it catches USBRST even if the reset flag arrived after our pre-read above. */
        bool reset_seen = was_reset || (dwc2->diepmsk & DIEPMSK_INEPNMM) == 0u;
        if (reset_seen) {
            if (!was_reset) {
                dwc2_shared_reset_state();
            }
            dwc2_shared_configure_fifo(dwc2, true);
        } else {
            /* Detect multi-packet EP0 IN continuation armed inside tusb_dwc2_dcd_int_handler()
             * even if EP0 XFRC arrived between our pre-read and TinyUSB's handler. */
            if (_dcd_data.ep0_pending[TUSB_DIR_IN] < prev_ep0_pending &&
                (dwc2->epin[0].diepctl & DIEPCTL_EPENA) != 0u) {
                dwc2_ep_tsize_t tsiz = {.value = dwc2->epin[0].tsiz};
                ep_in_state[0].buffer = XFER_CTL_BASE(0u, TUSB_DIR_IN)->buffer;
                ep_in_state[0].remaining =
                    (uint16_t)(_dcd_data.ep0_pending[TUSB_DIR_IN] + (uint16_t)tsiz.xfer_size);
                ep_in_state[0].unpushed = (uint16_t)tsiz.xfer_size;
            }

            /* Release shared TX FIFO if the active owner completed (including XFRC handled in
             * the pre-read race window, or SETUP_DONE disabling an in-flight EP0 IN). */
            if (shared_tx_owner >= 0) {
                uint8_t owner = (uint8_t)shared_tx_owner;
                if ((dwc2->epin[owner].diepctl & DIEPCTL_EPENA) == 0u &&
                    (dwc2->epin[owner].diepint & DIEPINT_XFRC) == 0u) {
                    if (ep_in_state[owner].ff != NULL && ep_in_state[owner].remaining > 0u) {
                        (void)tu_fifo_discard_n(ep_in_state[owner].ff,
                                                ep_in_state[owner].remaining);
                    }
                    ep_in_state[owner].active = false;
                    ep_in_state[owner].ff = NULL;
                    ep_in_state[owner].remaining = 0u;
                    ep_in_state[owner].unpushed = 0u;
                    shared_tx_owner = -1;
                    dwc2->gintmsk &= ~GINTMSK_NPTXFEM;
                    if (owner == 0u) {
                        dwc2->grstctl = DWC2_GRSTCTL_INTKNQFLSH;
                    }
                }
            }

            /* Never preempt EP0 for a non-EP0 mismatch; EP0 keeps strict priority. */
            if (mismatch_ep >= 0 && shared_tx_owner != 0 && ep_in_state[mismatch_ep].active &&
                shared_tx_owner != mismatch_ep) {
                dwc2_shared_preempt_owner(dwc2, true);
                (void)dwc2_shared_arm_ep(dwc2, (uint8_t)mismatch_ep);
            } else if (shared_tx_owner < 0) {
                dwc2_shared_schedule_next(dwc2);
            }

            if (shared_tx_owner >= 0) {
                dwc2_push_tx_fifo(dwc2, (uint8_t)shared_tx_owner);
            }
        }
    }

    dwc2_arm_ep0_setup(dwc2);
}
