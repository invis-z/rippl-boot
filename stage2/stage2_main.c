/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_boot_info.h"
#include "rb_crc.h"
#include "rb_idb.h"
#include "rb_image.h"
#include "rippl_boot/boot_abi.h"
#include "rknanod_emmc.h"
#include "rknanod_regs.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ADC_POLL_LIMIT 50000u
#define PLL_LOCK_POLL_LIMIT 200000u
#define STAGE2_FAILSAFE_TICKS_24MHZ 16u /* 16 x 0xFFFFFF cycles (~11.2 s @ 24 MHz) */
#define STAGE2_FAILSAFE_TICKS_96MHZ 64u /* 64 x 0xFFFFFF cycles (~11.2 s @ 96 MHz) */
#define STAGE2_LOAD_ATTEMPTS 2u
#define KEY_SAMPLES 8u        /* key readings at power-on */
#define KEY_SAMPLES_NEEDED 5u /* readings that must agree, so up to 3 glitches are ignored */
#define KEY_GAP_NOPS 15000u   /* about 5 ms between readings at the ROM's 24 MHz */

typedef enum BootKeys {
    BOOT_KEYS_NONE,
    BOOT_KEYS_MASKROM,
    BOOT_KEYS_MENU
} BootKeys;

extern const uint8_t _stage2_load_addr[];
extern const uint8_t _stage2_image_size[];

volatile uint32_t stage2_timeout_ticks = 0u;
uint32_t stage2_handoff[2] = {0u, 0u}; /* r0, r1 for stage2_jump_image: see BOOT_HANDOFF_* */

void stage2_main(void);
void stage2_jump_maskrom(void) __attribute__((noreturn));
void stage2_jump_image(uint32_t sp, uint32_t pc, uint32_t vtor) __attribute__((noreturn));

static uint8_t sector_buf[BOOT_SECTOR_SIZE] __attribute__((aligned(4)));
static BootInfoRecord info_copy_a __attribute__((aligned(4)));
static BootInfoRecord info_copy_b __attribute__((aligned(4)));

static void systick_failsafe_arm(uint32_t ticks)
{
    stage2_timeout_ticks = ticks;
    rb_reg_write(RB_SYSTICK_LOAD, RB_SYSTICK_RELOAD_MAX);
    rb_reg_write(RB_SYSTICK_VAL, 0u);
    rb_reg_write(RB_SYSTICK_CTRL, RB_SYSTICK_CTRL_START);
    __asm__ volatile("cpsie i" ::: "memory");
}

static void spin_nops(uint32_t count)
{
    for (volatile uint32_t i = 0u; i < count; i++) {
        __asm__ volatile("nop");
    }
}

/*
 * Switch Core 0 to 96 MHz (24 MHz / 6 * 120 / 1 / 5, PCLK = HCLK/2 = 48 MHz).
 * Stays below the 180 MHz SRAM/core high-speed threshold while speeding up CRC-32
 * and guaranteeing HCLK >= 96 MHz for High-Speed USB in boot0 on cold boot.
 * Falls back safely to 24 MHz crystal if PLL lock times out.
 */
static bool pll_init_96mhz(void)
{
    /* Drop cleanly to 24 MHz crystal first (handles both cold boot and chainload). */
    rb_reg_write(RB_CRU_MODE_CON, 0x3F000000u); /* crystal div = 1 */
    rb_reg_write(RB_CRU_MODE_CON, 0x00010000u); /* select 24 MHz crystal */
    rb_reg_write(RB_CRU_CLKSEL0, 0xFFFF0000u);  /* core div = 1 */
    rb_reg_write(RB_CRU_CLKSEL1, 0x03000000u);  /* PCLK = HCLK/1 */
    rb_reg_write(RB_GRF_INTER_CON0, 0x30400000u);
    rb_reg_write(RB_GRF_INTER_CON0, 0xC0000000u);

    /* Power down, program integer-mode 96 MHz (VCO = 480 MHz), and power up PLL. */
    rb_reg_write(RB_CRU_PLL_CON1, 0x80008000u);
    rb_reg_write(RB_CRU_PLL_CON1, 0x40004000u);
    rb_reg_write(RB_CRU_PLL_CON2, 0x08000000u);
    rb_reg_write(RB_CRU_PLL_CON0, 0xFFFF1078u); /* POSTDIV1=1, FBDIV=120 */
    rb_reg_write(RB_CRU_PLL_CON1, 0x11FF1146u); /* DSMPD=1, POSTDIV2=5, REFDIV=6 */
    rb_reg_write(RB_CRU_PLL_CON2, rb_reg_read(RB_CRU_PLL_CON2) & 0x0F000000u);
    rb_reg_write(RB_CRU_PLL_CON1, 0x40000000u); /* power up PLL */

    bool locked = false;
    for (uint32_t i = 0u; i < PLL_LOCK_POLL_LIMIT; i++) {
        if ((rb_reg_read(RB_CRU_PLL_CON1) & (1u << 10)) != 0u) {
            locked = true;
            break;
        }
    }
    if (!locked) {
        rb_reg_write(RB_CRU_PLL_CON2, rb_reg_read(RB_CRU_PLL_CON2) | 0x0D000000u);
        rb_reg_write(RB_CRU_PLL_CON1, 0x40004000u);
        return false;
    }

    rb_reg_write(RB_CRU_CLKSEL0, 0xFFFF0000u); /* core div = 1 (96 MHz) */
    spin_nops(240u);
    rb_reg_write(RB_CRU_CLKSEL1, 0x03000100u); /* PCLK = HCLK/2 (48 MHz) */
    spin_nops(240u);
    rb_reg_write(RB_CRU_MODE_CON, 0x00010001u); /* switch to PLL */
    return true;
}

/*
 * Set up the SARADC before reading a key: a 1 MHz clock, and the reference on with trim 3 and
 * bandgap 5. After a reset the reference is off, so every key reads full scale except ◀, which
 * pulls the line to 0. Trim and bandgap only move readings by a few per cent, which the key bands
 * absorb, but the battery reading on channel 0 is scaled for them. Stage 2 runs first on every
 * start, so recovery and the firmware inherit this.
 */
static void saradc_init(void)
{
    rb_reg_write(RB_CRU_SARADC_DIV, RB_CRU_SARADC_DIV_1MHZ);
    rb_reg_write(RB_GRF_VREF_CON, RB_GRF_VREF_WRITE_MASK | RB_GRF_VREF_VBG_SEL(5) |
                                      RB_GRF_VREF_TRIM(3) | RB_GRF_VREF_ON);
    rb_reg_write(RB_SARADC_CTRL, rb_reg_read(RB_SARADC_CTRL) | RB_SARADC_POWER_UP);
}

static void setup_power_pins(bool vbus)
{
    /* Configure GPIO2.5 Power key as input with pull off. */
    rb_reg_write(RB_GRF_GPIO2A_IOMUX, RB_GRF_GPIO2A_IOMUX_POWER_KEY_GPIO);
    rb_reg_write(RB_GRF_GPIO2A_PULL, RB_GRF_GPIO2A_PULL_POWER_KEY_OFF);
    rb_reg_write(RB_GPIO2_DIR, rb_reg_read(RB_GPIO2_DIR) & ~RB_GPIO2_POWER_KEY_BIT);

    bool pwr = (rb_reg_read(RB_GPIO2_EXT_PORT) & RB_GPIO2_POWER_KEY_BIT) != 0u;
    if (!vbus || pwr) {
        /* Latch GPIO2.6 high on battery or Power press; keep LOW on USB-only plug-in. */
        rb_reg_write(RB_GRF_GPIO2A_IOMUX, RB_GRF_GPIO2A_IOMUX_POWER_HOLD_GPIO);
        rb_reg_write(RB_GPIO2_DATA, rb_reg_read(RB_GPIO2_DATA) | RB_GPIO2_POWER_HOLD_BIT);
        rb_reg_write(RB_GPIO2_DIR, rb_reg_read(RB_GPIO2_DIR) | RB_GPIO2_POWER_HOLD_BIT);
    }
}

static void wdt_start(bool pclk_48mhz)
{
    rb_reg_write(RB_CRU_WDT_GATE, RB_CRU_WDT_GATE_OPEN);
    rb_reg_write(RB_CRU_WDT_RESET, RB_CRU_WDT_RESET_ASSERT);
    spin_nops(8000u);
    rb_reg_write(RB_CRU_WDT_RESET, RB_CRU_WDT_RESET_RELEASE);
    spin_nops(2000u);
    rb_reg_write(RB_WDT_CR, RB_WDT_CR_STOP);
    /* ~22.4 s: 2^30 cycles @ 48 MHz PCLK, or 2^29 cycles @ 24 MHz PCLK (2x SysTick timeout). */
    rb_reg_write(RB_WDT_TORR, pclk_48mhz ? 0x0Eu : 0x0Du);
    rb_wdt_kick();
    rb_reg_write(RB_WDT_CR, RB_WDT_CR_RUN);
    rb_wdt_kick();
}

static bool usb_vbus_present(void)
{
    return (rb_reg_read(RB_GRF_VBUS_STATUS) & RB_GRF_VBUS_PRESENT) != 0u;
}

static uint32_t read_key_adc(void)
{
    /* Clear START first so the rising edge triggers a fresh conversion, and clear stale IRQ. */
    uint32_t ctrl =
        rb_reg_read(RB_SARADC_CTRL) & ~(RB_SARADC_START | RB_SARADC_IRQ_STATUS | RB_SARADC_CH_MASK);
    rb_reg_write(RB_SARADC_CTRL, ctrl | RB_SARADC_CH_KEYS | RB_SARADC_POWER_UP);
    for (volatile uint32_t i = 0u; i < 2000u; i++) {
        __asm__ volatile("nop");
    }
    rb_reg_write(RB_SARADC_CTRL, ctrl | RB_SARADC_CH_KEYS | RB_SARADC_POWER_UP |
                                     RB_SARADC_IRQ_ENABLE | RB_SARADC_START);
    bool ready = false;
    for (uint32_t i = 0u; i < ADC_POLL_LIMIT; i++) {
        if ((rb_reg_read(RB_SARADC_CTRL) & RB_SARADC_IRQ_STATUS) != 0u) {
            ready = true;
            break;
        }
        __asm__ volatile("nop");
    }
    uint32_t val =
        ready ? (rb_reg_read(RB_SARADC_DATA) & RB_SARADC_DATA_MASK) : RB_SARADC_DATA_MASK;
    rb_reg_write(RB_SARADC_CTRL, RB_SARADC_CH_KEYS | RB_SARADC_POWER_UP);
    return val;
}

/*
 * Read the keys KEY_SAMPLES times. Maskrom needs USB and a reading of at most maskrom_max in
 * KEY_SAMPLES_NEEDED of them; recovery needs Menu as often.
 */
static BootKeys read_boot_keys(bool vbus, uint32_t maskrom_max)
{
    (void)read_key_adc(); /* Discard the first conversion after the SARADC wakes. */
    uint32_t maskrom = 0u;
    uint32_t menu = 0u;
    for (uint32_t i = 0u; i < KEY_SAMPLES; i++) {
        if (i != 0u) {
            spin_nops(KEY_GAP_NOPS);
        }
        uint32_t adc = read_key_adc();
        if (vbus && adc <= maskrom_max) {
            maskrom++;
        } else if (adc >= RB_SARADC_KEY_MENU_MIN && adc <= RB_SARADC_KEY_MENU_MAX) {
            menu++;
        }
    }
    if (maskrom >= KEY_SAMPLES_NEEDED) {
        return BOOT_KEYS_MASKROM;
    }
    return menu >= KEY_SAMPLES_NEEDED ? BOOT_KEYS_MENU : BOOT_KEYS_NONE;
}

_Static_assert(RB_PMU_HANDOFF == BOOT_PMU_HANDOFF_REG, "PMU handoff register mismatch");

static uint16_t consume_pmu_handoff(void)
{
    uint16_t val = (uint16_t)(rb_reg_read(RB_PMU_HANDOFF) & 0xFFFFu);
    if (val == BOOT_PMU_MAGIC_UPDATE) {
        rb_reg_write(RB_PMU_HANDOFF, RB_PMU_HANDOFF_CLEAR);
    }
    return val;
}

static bool overlaps_stage2(uint32_t addr, uint32_t size)
{
    uint64_t end = (uint64_t)addr + size;
    return addr < BOOT_CORE0_RAM_END && end > BOOT_STAGE2_RAM_START;
}

static uint32_t load_recovery_copy(uint32_t copy_lba, uint32_t reason)
{
    BootRecoveryHeader hdr;
    if (!rb_emmc_read_sectors(copy_lba, 1u, sector_buf)) {
        return BOOT_HANDOFF_REASON_READ;
    }
    memcpy(&hdr, sector_buf, sizeof(hdr));
    if (!rb_recovery_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, BOOT0_COPY_BYTES)) {
        return BOOT_HANDOFF_REASON_HEADER;
    }
    if (overlaps_stage2(hdr.load_addr, hdr.mem_size)) {
        return BOOT_HANDOFF_REASON_HEADER;
    }

    uint32_t remaining = hdr.body_size;
    uint32_t sector = copy_lba + 1u;
    uint32_t write_addr = hdr.load_addr;
    uint32_t crc_state = 0xFFFFFFFFu;
    while (remaining > 0u) {
        rb_wdt_kick();
        if (!rb_emmc_read_sectors(sector++, 1u, sector_buf)) {
            return BOOT_HANDOFF_REASON_READ;
        }
        uint32_t chunk = remaining < BOOT_SECTOR_SIZE ? remaining : BOOT_SECTOR_SIZE;
        crc_state = rb_crc32_ieee_update(crc_state, sector_buf, chunk);
        memcpy((void *)(uintptr_t)write_addr, sector_buf, chunk);
        write_addr += chunk;
        remaining -= chunk;
    }
    if ((~crc_state) != hdr.body_crc32) {
        return BOOT_HANDOFF_REASON_CRC;
    }
    if (hdr.mem_size > hdr.body_size) {
        memset((void *)(uintptr_t)(hdr.load_addr + hdr.body_size), 0, hdr.mem_size - hdr.body_size);
    }

    /* Switch back to the user area before handing off to the recovery module. */
    (void)rb_emmc_select_part(RB_EMMC_PART_USER);
    uint32_t vtor = (hdr.load_addr & RB_VTOR_ALIGN_MASK) == 0u ? hdr.load_addr : 0u;
    stage2_handoff[0] = BOOT_RECOVERY_HANDOFF_MAGIC | reason;
    stage2_handoff[1] = 0u;
    stage2_jump_image(hdr.entry_sp, hdr.entry_pc, vtor);
}

static void __attribute__((noreturn)) boot_recovery_or_maskrom(uint32_t reason)
{
    if (!rb_emmc_select_part(RB_EMMC_PART_BOOT0)) {
        stage2_jump_maskrom();
    }
    const uint32_t copy_lbas[2] = {BOOT0_COPY_A_SECTOR, BOOT0_COPY_B_SECTOR};
    for (uint32_t copy = 0u; copy < 2u; copy++) {
        for (uint32_t attempt = 0u; attempt < STAGE2_LOAD_ATTEMPTS; attempt++) {
            (void)load_recovery_copy(copy_lbas[copy], reason);
        }
    }
    stage2_jump_maskrom();
}

static uint32_t load_firmware_slot(const BootRegion *slot, uint32_t handoff_r0)
{
    if (slot == NULL || slot->sector_count == 0u) {
        return BOOT_HANDOFF_REASON_MISSING;
    }
    BootImageHeader hdr;
    if (!rb_emmc_read_sectors(slot->start_lba, 1u, sector_buf)) {
        return BOOT_HANDOFF_REASON_READ;
    }
    memcpy(&hdr, sector_buf, sizeof(hdr));
    uint64_t slot_bytes64 = (uint64_t)slot->sector_count * BOOT_SECTOR_SIZE;
    uint32_t slot_bytes = slot_bytes64 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)slot_bytes64;
    if (!rb_image_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, slot_bytes)) {
        return BOOT_HANDOFF_REASON_HEADER;
    }
    for (uint32_t i = 0u; i < hdr.segment_count; i++) {
        if (overlaps_stage2(hdr.segments[i].load_addr, hdr.segments[i].mem_size)) {
            return BOOT_HANDOFF_REASON_HEADER;
        }
    }

    /*
     * Stream the boot range [512 .. boot_size) once: CRC-32 it and scatter the segments into RAM.
     * The rest of the image is the firmware's own to check; recovery verifies all of it.
     */
    uint32_t file_pos = BOOT_SECTOR_SIZE;
    uint32_t sector = slot->start_lba + 1u;
    uint32_t crc_state = 0xFFFFFFFFu;
    while (file_pos < hdr.boot_size) {
        rb_wdt_kick();
        if (!rb_emmc_read_sectors(sector++, 1u, sector_buf)) {
            return BOOT_HANDOFF_REASON_READ;
        }
        uint32_t avail = hdr.boot_size - file_pos;
        uint32_t chunk = avail < BOOT_SECTOR_SIZE ? avail : BOOT_SECTOR_SIZE;
        crc_state = rb_crc32_ieee_update(crc_state, sector_buf, chunk);

        for (uint32_t i = 0u; i < hdr.segment_count; i++) {
            const BootImageSegment *seg = &hdr.segments[i];
            if (seg->file_size == 0u) {
                continue;
            }
            uint32_t seg_end = seg->file_offset + seg->file_size;
            uint32_t blk_end = file_pos + chunk;
            uint32_t ov_start = file_pos > seg->file_offset ? file_pos : seg->file_offset;
            uint32_t ov_end = blk_end < seg_end ? blk_end : seg_end;
            if (ov_start < ov_end) {
                uint32_t len = ov_end - ov_start;
                memcpy((void *)(uintptr_t)(seg->load_addr + (ov_start - seg->file_offset)),
                       sector_buf + (ov_start - file_pos), len);
            }
        }
        file_pos += chunk;
    }
    if ((~crc_state) != hdr.boot_crc32) {
        return BOOT_HANDOFF_REASON_CRC;
    }

    /* Zero .bss tails for all segments. */
    for (uint32_t i = 0u; i < hdr.segment_count; i++) {
        const BootImageSegment *seg = &hdr.segments[i];
        if (seg->mem_size > seg->file_size) {
            memset((void *)(uintptr_t)(seg->load_addr + seg->file_size), 0,
                   seg->mem_size - seg->file_size);
        }
    }

    uint32_t vtor = 0u;
    uint32_t pc_even = hdr.entry_pc & ~1u;
    for (uint32_t i = 0u; i < hdr.segment_count; i++) {
        const BootImageSegment *seg = &hdr.segments[i];
        if (seg->file_size > 0u && pc_even >= seg->load_addr &&
            pc_even - seg->load_addr < seg->file_size) {
            if ((seg->load_addr & RB_VTOR_ALIGN_MASK) == 0u) {
                vtor = seg->load_addr;
            }
            break;
        }
    }
    stage2_handoff[0] = handoff_r0;
    stage2_handoff[1] = hdr.body_crc32;
    stage2_jump_image(hdr.entry_sp, hdr.entry_pc, vtor);
}

static uint32_t try_firmware_slot(const BootRegion *slot, uint32_t handoff_r0)
{
    uint32_t fail = BOOT_HANDOFF_REASON_MISSING;
    for (uint32_t attempt = 0u; attempt < STAGE2_LOAD_ATTEMPTS; attempt++) {
        fail = load_firmware_slot(slot, handoff_r0);
        if (fail == BOOT_HANDOFF_REASON_MISSING) {
            break;
        }
    }
    return fail;
}

void stage2_main(void)
{
    /*
     * The maskrom shortcut comes first: it needs only the power pins and the keys, so nothing
     * later (clocks, watchdog, self-check, eMMC) can stand in its way. With USB, the keys are
     * read once before the ADC is set up, so the shortcut still works if the set-up does not:
     * any reading below Menu counts, which with the reference off only ◀ gives. Then they are
     * read again with the reference on. Readings are exact now and Play ends where Menu begins,
     * so this time only ◀ means maskrom and a Menu press that reads low cannot.
     */
    bool vbus = usb_vbus_present();
    setup_power_pins(vbus);
    if (vbus) {
        systick_failsafe_arm(STAGE2_FAILSAFE_TICKS_24MHZ);
        if (read_boot_keys(vbus, RB_SARADC_KEY_MENU_MIN - 1u) == BOOT_KEYS_MASKROM) {
            stage2_jump_maskrom();
        }
    }
    saradc_init();
    BootKeys keys = read_boot_keys(vbus, RB_SARADC_KEY_LEFT_MAX);
    if (keys == BOOT_KEYS_MASKROM) {
        stage2_jump_maskrom();
    }

    bool pll_96 = pll_init_96mhz();
    if (vbus && pll_96) {
        stage2_timeout_ticks = STAGE2_FAILSAFE_TICKS_96MHZ;
    }
    wdt_start(pll_96);

    /* Self-check against the untouched ROM-loaded image at 0x03000000. */
    size_t img_size = (size_t)(uintptr_t)_stage2_image_size;
    if (!rb_stage2_self_check(_stage2_load_addr, img_size, RB_IDB_STAGE2_HEADER_OFFSET)) {
        stage2_jump_maskrom();
    }

    uint16_t pmu_request = consume_pmu_handoff();
    bool want_recovery = keys == BOOT_KEYS_MENU || (pmu_request == BOOT_PMU_MAGIC_UPDATE);

    uint32_t sec_count = 0u;
    if (!rb_emmc_init(&sec_count)) {
        stage2_jump_maskrom();
    }

    if (want_recovery) {
        boot_recovery_or_maskrom(keys == BOOT_KEYS_MENU ? BOOT_RECOVERY_HANDOFF_MENU_KEY
                                                        : BOOT_RECOVERY_HANDOFF_FIRMWARE_ASKED);
    }

    /* Read dual-copy boot1 info records to locate the slots. */
    if (!rb_emmc_select_part(RB_EMMC_PART_BOOT1)) {
        boot_recovery_or_maskrom(BOOT_RECOVERY_HANDOFF_NO_FIRMWARE);
    }
    bool have_a = rb_emmc_read_sectors(BOOT1_INFO_A_SECTOR, 1u, &info_copy_a);
    bool have_b = rb_emmc_read_sectors(BOOT1_INFO_B_SECTOR, 1u, &info_copy_b);
    RbInfoPick pick = rb_boot_info_choose(
        have_a ? &info_copy_a : NULL, have_b ? &info_copy_b : NULL, sec_count, BOOT_MODEL_ECHO_8GB);
    if (pick == RB_INFO_NONE) {
        boot_recovery_or_maskrom(BOOT_RECOVERY_HANDOFF_NO_FIRMWARE);
    }
    const BootInfoRecord *info = pick == RB_INFO_COPY_A ? &info_copy_a : &info_copy_b;

    if (!rb_emmc_select_part(RB_EMMC_PART_USER)) {
        boot_recovery_or_maskrom(BOOT_RECOVERY_HANDOFF_NO_FIRMWARE);
    }

    uint32_t fail_a =
        try_firmware_slot(rb_boot_info_find_region(info, BOOT_REGION_SLOT_A), BOOT_HANDOFF_MAGIC);
    (void)try_firmware_slot(rb_boot_info_find_region(info, BOOT_REGION_SLOT_B),
                            BOOT_HANDOFF_MAGIC | BOOT_HANDOFF_SLOT_B | BOOT_HANDOFF_FALLBACK |
                                (fail_a << BOOT_HANDOFF_REASON_SHIFT));

    /* Both slots invalid -> automatic fallback to boot0 recovery (then maskrom). */
    boot_recovery_or_maskrom(BOOT_RECOVERY_HANDOFF_NO_FIRMWARE);
}
