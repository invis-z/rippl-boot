/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rknanod_lcd.h"

#include "rknanod_regs.h"

#include <stdint.h>

/*
 * Echo Mini 320x170 8-bit 8080-bus LCD console driver.
 *
 * Bus mapping:
 *   GPIO0.12 = RD, GPIO0.15 = CS, GPIO0.16..23 = D0..D7,
 *   GPIO0.24 = WR, GPIO0.25 = D/C
 *   GPIO2.4  = Backlight, GPIO2.15 = Reset
 *   Visible 320x170 window sits at panel rows 35..204 (landscape MADCTL 0x60).
 */

#define LCD_PIN_RD (1u << 12)
#define LCD_PIN_CS (1u << 15)
#define LCD_PIN_WR (1u << 24)
#define LCD_PIN_DC (1u << 25)
#define LCD_DATA_SHIFT 16u
#define LCD_DATA_MASK (0xFFu << 16)
#define LCD_GPIO0_MASK (LCD_PIN_RD | LCD_PIN_CS | LCD_DATA_MASK | LCD_PIN_WR | LCD_PIN_DC)

enum {
    LCD_ROW_OFFSET = 35u,

    LCD_CMD_READ_ID = 0x04u,
    LCD_CMD_SLPOUT = 0x11u,
    LCD_CMD_CASET = 0x2Au,
    LCD_CMD_RASET = 0x2Bu,
    LCD_CMD_RAMWR = 0x2Cu,
    LCD_CMD_END = 0xFFu,

    LCD_ID_MASK = 0x00FF0000u,
    LCD_ID_VARIANT_A = 0x00E80000u
};

static uint16_t scanline_buf[RB_TERM_WIDTH];

/* Hardware panel register tables (cmd, arg_count, args..., terminated by 0xFF). */
static const uint8_t INIT_VARIANT_A[] = {
    0x11u, 0u,    0xDFu, 4u,    0x5Au, 0x69u, 0x02u, 0x01u, 0x36u, 1u,    0x60u, 0x3Au, 1u,
    0x05u, 0xB2u, 5u,    0x0Bu, 0x0Bu, 0x00u, 0x33u, 0x33u, 0xB7u, 1u,    0x75u, 0xBBu, 1u,
    0x28u, 0xC0u, 1u,    0x2Cu, 0xC2u, 1u,    0x01u, 0xC3u, 1u,    0x1Fu, 0xC5u, 1u,    0x2Au,
    0xC6u, 1u,    0x13u, 0xD0u, 1u,    0xA7u, 0xD0u, 2u,    0xA4u, 0xA1u, 0xD6u, 1u,    0xA1u,
    0xE0u, 14u,   0xF0u, 0x05u, 0x0Au, 0x06u, 0x06u, 0x03u, 0x2Bu, 0x32u, 0x43u, 0x36u, 0x11u,
    0x10u, 0x2Bu, 0x32u, 0xE1u, 14u,   0xF0u, 0x08u, 0x0Cu, 0x0Bu, 0x09u, 0x24u, 0x2Bu, 0x22u,
    0x43u, 0x38u, 0x15u, 0x16u, 0x2Fu, 0x37u, 0x21u, 0u,    0x29u, 0u,    0x2Cu, 0u,    LCD_CMD_END,
};

static const uint8_t INIT_VARIANT_B[] = {
    0x11u, 0u,    0x36u, 1u,    0x60u, 0x3Au, 1u,          0x05u, 0xA4u, 2u,    0x44u, 0x44u, 0xB2u,
    5u,    0x0Cu, 0x0Cu, 0x00u, 0x33u, 0x33u, 0xB7u,       1u,    0x35u, 0xBBu, 1u,    0x1Au, 0xC0u,
    1u,    0x2Cu, 0xC2u, 1u,    0x01u, 0xC3u, 1u,          0x0Bu, 0xC4u, 1u,    0x20u, 0xC6u, 1u,
    0x0Fu, 0xD0u, 2u,    0xA4u, 0xA1u, 0xD6u, 1u,          0xA1u, 0xE0u, 14u,   0xF0u, 0x06u, 0x0Bu,
    0x07u, 0x07u, 0x24u, 0x2Eu, 0x32u, 0x46u, 0x37u,       0x13u, 0x13u, 0x2Du, 0x33u, 0xE1u, 14u,
    0xF0u, 0x02u, 0x06u, 0x09u, 0x08u, 0x05u, 0x29u,       0x44u, 0x42u, 0x38u, 0x14u, 0x14u, 0x2Au,
    0x30u, 0x2Au, 4u,    0x00u, 0x00u, 0x00u, 0xEFu,       0x2Bu, 4u,    0x00u, 0x23u, 0x00u, 0xCCu,
    0x21u, 0u,    0x29u, 0u,    0x2Cu, 0u,    LCD_CMD_END,
};

static void lcd_delay_ms(uint32_t ms)
{
    /* Volatile loop is ~15 cycles/iter; scale by active Core 0 kHz (~1 ms at 24..300 MHz). */
    uint32_t iters = rb_core_khz() / 10u;
    if (iters < 1000u) {
        iters = 1000u;
    }
    for (uint32_t m = 0u; m < ms; m++) {
        rb_wdt_kick();
        for (volatile uint32_t i = 0u; i < iters; i++) {
            __asm__ volatile("nop");
        }
    }
}

static void lcd_pulse_write(uint32_t word)
{
    volatile uint32_t *port = (volatile uint32_t *)(uintptr_t)RB_GPIO0_DATA;
    /* Double-write holds WR low for >= 2 bus cycles even at 200 MHz. */
    *port = word;
    *port = word;
    *port = word | LCD_PIN_WR;
}

static void lcd_write_byte(uint8_t val, bool is_data)
{
    uint32_t cur = rb_reg_read(RB_GPIO0_DATA) & ~(LCD_DATA_MASK | LCD_PIN_WR | LCD_PIN_DC);
    cur |= ((uint32_t)val << LCD_DATA_SHIFT) | LCD_PIN_RD;
    if (is_data) {
        cur |= LCD_PIN_DC;
    }
    lcd_pulse_write(cur);
}

static void lcd_cmd(uint8_t cmd)
{
    lcd_write_byte(cmd, false);
}

static void lcd_data(uint8_t val)
{
    lcd_write_byte(val, true);
}

static uint32_t lcd_read_panel_id(void)
{
    lcd_cmd(LCD_CMD_READ_ID);

    /* Switch D0..D7 (GPIO0.16..23) to input and strobe RD low to read 4 ID bytes. */
    uint32_t saved_dir = rb_reg_read(RB_GPIO0_DIR);
    rb_reg_write(RB_GPIO0_DIR, saved_dir & ~LCD_DATA_MASK);

    uint32_t id = 0u;
    uint32_t idle =
        (rb_reg_read(RB_GPIO0_DATA) & ~LCD_DATA_MASK) | LCD_PIN_WR | LCD_PIN_DC | LCD_PIN_RD;
    for (uint32_t i = 0u; i < 4u; i++) {
        rb_reg_write(RB_GPIO0_DATA, idle & ~LCD_PIN_RD);
        for (volatile uint32_t d = 0u; d < 64u; d++) {
            __asm__ volatile("nop");
        }
        uint32_t byte_val = (rb_reg_read(RB_GPIO0_EXT_PORT) >> LCD_DATA_SHIFT) & 0xFFu;
        rb_reg_write(RB_GPIO0_DATA, idle);
        for (volatile uint32_t d = 0u; d < 64u; d++) {
            __asm__ volatile("nop");
        }
        id = (id << 8) | byte_val;
    }

    rb_reg_write(RB_GPIO0_DIR, saved_dir);
    return id;
}

static void lcd_run_table(const uint8_t *seq)
{
    while (*seq != LCD_CMD_END) {
        uint8_t cmd = *seq++;
        uint8_t argc = *seq++;
        lcd_cmd(cmd);
        for (uint8_t i = 0u; i < argc; i++) {
            lcd_data(*seq++);
        }
        if (cmd == LCD_CMD_SLPOUT) {
            lcd_delay_ms(120u);
        }
    }
}

static void lcd_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    uint16_t py0 = (uint16_t)(y0 + LCD_ROW_OFFSET);
    uint16_t py1 = (uint16_t)(y1 + LCD_ROW_OFFSET);

    lcd_cmd(LCD_CMD_CASET);
    lcd_data((uint8_t)(x0 >> 8));
    lcd_data((uint8_t)(x0 & 0xFFu));
    lcd_data((uint8_t)(x1 >> 8));
    lcd_data((uint8_t)(x1 & 0xFFu));

    lcd_cmd(LCD_CMD_RASET);
    lcd_data((uint8_t)(py0 >> 8));
    lcd_data((uint8_t)(py0 & 0xFFu));
    lcd_data((uint8_t)(py1 >> 8));
    lcd_data((uint8_t)(py1 & 0xFFu));

    lcd_cmd(LCD_CMD_RAMWR);
}

static void lcd_clear_black(void)
{
    rb_wdt_kick();
    lcd_set_window(0u, 0u, (uint16_t)(RB_TERM_WIDTH - 1u), (uint16_t)(RB_TERM_HEIGHT - 1u));
    uint32_t base = (rb_reg_read(RB_GPIO0_DATA) & ~(LCD_DATA_MASK | LCD_PIN_WR | LCD_PIN_CS)) |
                    LCD_PIN_RD | LCD_PIN_DC;
    for (uint32_t i = 0u; i < RB_TERM_WIDTH * RB_TERM_HEIGHT; i++) {
        lcd_pulse_write(base);
        lcd_pulse_write(base);
    }
}

void rb_lcd_init(void)
{
    /* Switch LCD bus pins on GPIO0 (B4=RD, B7=CS, C0..C7=D0..D7, D0=WR, D1=DC) to GPIO mode. */
    rb_reg_write(RB_GRF_GPIO0B_IOMUX, 0xC3000000u);
    rb_reg_write(RB_GRF_GPIO0C_IOMUX, 0xFFFF0000u);
    rb_reg_write(RB_GRF_GPIO0D_IOMUX, 0x000F0000u);
    /* Switch GPIO2.4 (backlight) and GPIO2.15 (LCD reset) to GPIO mode. */
    rb_reg_write(RB_GRF_GPIO2A_IOMUX, RB_GRF_GPIO2A_IOMUX_BACKLIGHT_GPIO);
    rb_reg_write(RB_GRF_GPIO2B_IOMUX, 0xC0000000u);

    rb_reg_write(RB_GPIO0_DIR, rb_reg_read(RB_GPIO0_DIR) | LCD_GPIO0_MASK);
    rb_reg_write(RB_GPIO0_DATA, (rb_reg_read(RB_GPIO0_DATA) & ~LCD_GPIO0_MASK) | LCD_PIN_RD |
                                    LCD_PIN_CS | LCD_PIN_WR | LCD_PIN_DC);

    rb_reg_write(RB_GPIO2_DIR,
                 rb_reg_read(RB_GPIO2_DIR) | RB_GPIO2_LCD_RST_BIT | RB_GPIO2_BACKLIGHT_BIT);

    /* Backlight off during reset + init sequence. */
    rb_reg_write(RB_GPIO2_DATA,
                 (rb_reg_read(RB_GPIO2_DATA) & ~RB_GPIO2_BACKLIGHT_BIT) | RB_GPIO2_LCD_RST_BIT);
    lcd_delay_ms(50u);
    rb_reg_write(RB_GPIO2_DATA, rb_reg_read(RB_GPIO2_DATA) & ~RB_GPIO2_LCD_RST_BIT);
    lcd_delay_ms(150u);
    rb_reg_write(RB_GPIO2_DATA, rb_reg_read(RB_GPIO2_DATA) | RB_GPIO2_LCD_RST_BIT);
    lcd_delay_ms(120u);

    rb_reg_write(RB_GPIO0_DATA, rb_reg_read(RB_GPIO0_DATA) & ~LCD_PIN_CS);

    uint32_t id = lcd_read_panel_id();
    lcd_run_table((id & LCD_ID_MASK) == LCD_ID_VARIANT_A ? INIT_VARIANT_A : INIT_VARIANT_B);
    lcd_clear_black();

    rb_reg_write(RB_GPIO0_DATA, rb_reg_read(RB_GPIO0_DATA) | LCD_PIN_CS);
    rb_reg_write(RB_GPIO2_DATA, rb_reg_read(RB_GPIO2_DATA) | RB_GPIO2_BACKLIGHT_BIT);
}

void rb_lcd_render_term(const RbTerm *term)
{
    if (term == NULL) {
        return;
    }
    rb_wdt_kick();

    rb_reg_write(RB_GPIO0_DATA, rb_reg_read(RB_GPIO0_DATA) & ~LCD_PIN_CS);
    lcd_set_window(0u, 0u, (uint16_t)(RB_TERM_WIDTH - 1u), (uint16_t)(RB_TERM_HEIGHT - 1u));

    uint32_t base = (rb_reg_read(RB_GPIO0_DATA) & ~(LCD_DATA_MASK | LCD_PIN_WR | LCD_PIN_CS)) |
                    LCD_PIN_RD | LCD_PIN_DC;

    for (uint32_t y = 0u; y < RB_TERM_HEIGHT; y++) {
        rb_term_render_row(term, y, scanline_buf);
        for (uint32_t x = 0u; x < RB_TERM_WIDTH; x++) {
            uint16_t px = scanline_buf[x];
            lcd_pulse_write(base | ((uint32_t)(px >> 8) << LCD_DATA_SHIFT));
            lcd_pulse_write(base | ((uint32_t)(px & 0xFFu) << LCD_DATA_SHIFT));
        }
    }

    rb_reg_write(RB_GPIO0_DATA, rb_reg_read(RB_GPIO0_DATA) | LCD_PIN_CS);
}
