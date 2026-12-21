/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_TERM_H
#define RB_TERM_H

#include "rippl_boot/boot_abi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    RB_TERM_WIDTH = 320u,
    RB_TERM_HEIGHT = 170u,
    RB_TERM_CELL_W = 7u,
    RB_TERM_CELL_H = 13u,
    RB_TERM_COLS = BOOT_LOG_LINE_MAX, /* 45 columns * 7 px = 315 px */
    RB_TERM_ROWS = 13u,               /* 13 rows * 13 px = 169 px */
    RB_TERM_LOG_CAPACITY = 4096u
};

typedef enum RbTermLevel {
    RB_TERM_NORMAL = 0,
    RB_TERM_OK = 1,
    RB_TERM_WARN = 2,
    RB_TERM_ERR = 3
} RbTermLevel;

typedef struct RbTerm {
    char screen[RB_TERM_ROWS][RB_TERM_COLS + 1u];
    uint8_t levels[RB_TERM_ROWS]; /* RbTermLevel of each screen row */
    uint8_t row_count;
    char log[RB_TERM_LOG_CAPACITY];
    uint32_t log_len;
    char last_error[BOOT_LOG_LAST_ERROR_BYTES];
    bool has_error;
    bool status_shown; /* the last screen row is a status line: the next line replaces it */
} RbTerm;

/* Reset terminal text buffer and plain-text session log. */
void rb_term_init(RbTerm *term);

/* Append one line (clamped to 45 printable ASCII chars) to the scrolling terminal and log. */
void rb_term_line(RbTerm *term, RbTermLevel level, const char *text);

/* Show a status line: what is going on right now. It is on the screen only, not in the log, and
 * the next line or status takes its row. */
void rb_term_status(RbTerm *term, RbTermLevel level, const char *text);

/* Render one horizontal scanline (y in 0..169) into RGB565 pixels[320]. */
void rb_term_render_row(const RbTerm *term, uint32_t y, uint16_t pixels[RB_TERM_WIDTH]);

#endif
