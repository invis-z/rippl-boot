/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_term.h"

#include <string.h>

static void test_scrolling_clamping_and_rendering(void)
{
    static RbTerm term;
    rb_term_init(&term);

    for (int i = 0; i < 15; i++) {
        char line[64];
        snprintf(line, sizeof(line), "Line %02d: 0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJ",
                 i);
        rb_term_line(&term, i == 14 ? RB_TERM_ERR : RB_TERM_OK, line);
    }

    CHECK_EQ(RB_TERM_ROWS, term.row_count);
    /* First two lines scrolled off; row 0 is Line 02 and every line is clamped to 45 chars. */
    CHECK(memcmp(term.screen[0], "Line 02:", 8u) == 0);
    CHECK_EQ(RB_TERM_COLS, strlen(term.screen[0]));
    CHECK(term.has_error);
    CHECK(memcmp(term.last_error, "Line 14:", 8u) == 0);
    CHECK_EQ(RB_TERM_COLS, strlen(term.last_error));

    /* Render scanline inside row 0 glyph body (y = 5) and confirm lit green pixels exist. */
    uint16_t row_px[RB_TERM_WIDTH];
    rb_term_render_row(&term, 5u, row_px);
    uint32_t lit = 0u;
    for (uint32_t x = 0u; x < RB_TERM_WIDTH; x++) {
        if (row_px[x] != 0u) {
            lit++;
        }
    }
    CHECK(lit > 0u);
}

static void test_each_level_renders_in_its_colour(void)
{
    static RbTerm term;
    rb_term_init(&term);
    static const struct {
        RbTermLevel level;
        uint16_t colour;
    } levels[] = {{RB_TERM_NORMAL, 0xDEDBu},
                  {RB_TERM_OK, 0x47E8u},
                  {RB_TERM_WARN, 0xFEA0u},
                  {RB_TERM_ERR, 0xF9E7u}};
    for (size_t i = 0u; i < 4u; i++) {
        rb_term_line(&term, levels[i].level, "HHHHHHHH");
    }
    for (size_t i = 0u; i < 4u; i++) {
        uint32_t lit = 0u;
        for (uint32_t dy = 0u; dy < RB_TERM_CELL_H; dy++) {
            uint16_t row_px[RB_TERM_WIDTH];
            rb_term_render_row(&term, (uint32_t)i * RB_TERM_CELL_H + dy, row_px);
            for (uint32_t x = 0u; x < RB_TERM_WIDTH; x++) {
                if (row_px[x] != 0u) {
                    CHECK_EQ(levels[i].colour, row_px[x]);
                    lit++;
                }
            }
        }
        CHECK(lit > 0u);
    }
}

static void test_utf8_triangles_and_truncated_sequence(void)
{
    static RbTerm term;
    rb_term_init(&term);
    rb_term_line(&term, RB_TERM_NORMAL, " \xE2\x97\x80 and \xE2\x96\xB6 tail\xE2");
    CHECK_EQ(1u, term.row_count);
    CHECK(memcmp(term.log, " < and > tail?\n", 15u) == 0);
    /* Row 0 should render non-empty pixels for the decoded triangle glyph at col 1 (x = 9..15). */
    uint16_t row_px[RB_TERM_WIDTH];
    rb_term_render_row(&term, 6u, row_px);
    uint32_t tri_lit = 0u;
    for (uint32_t x = 9u; x < 16u; x++) {
        if (row_px[x] != 0u) {
            tri_lit++;
        }
    }
    CHECK_EQ(7u, tri_lit);
}

static void test_status_line_is_replaced_and_not_logged(void)
{
    static RbTerm term;
    rb_term_init(&term);
    rb_term_line(&term, RB_TERM_NORMAL, "first");
    rb_term_status(&term, RB_TERM_ERR, "working...");
    CHECK_EQ(2u, term.row_count);
    CHECK(strcmp(term.screen[1], "working...") == 0);
    /* On the screen only: not in the log, and never the last error. */
    CHECK_EQ(6u, term.log_len);
    CHECK(!term.has_error);

    /* Another status takes the same row, and so does the next line. */
    rb_term_status(&term, RB_TERM_NORMAL, "still working...");
    CHECK_EQ(2u, term.row_count);
    CHECK(strcmp(term.screen[1], "still working...") == 0);
    rb_term_line(&term, RB_TERM_OK, "done");
    CHECK_EQ(2u, term.row_count);
    CHECK(strcmp(term.screen[1], "done") == 0);
    CHECK_EQ(RB_TERM_OK, term.levels[1]);
    CHECK(memcmp(term.log, "first\ndone\n", 11u) == 0);
    CHECK_EQ(11u, term.log_len);
    rb_term_line(&term, RB_TERM_NORMAL, "next");
    CHECK_EQ(3u, term.row_count);

    /* On a full screen a status scrolls one line off; replacing it scrolls no further. */
    rb_term_init(&term);
    for (int i = 0; i < (int)RB_TERM_ROWS; i++) {
        char line[16];
        snprintf(line, sizeof(line), "row %02d", i);
        rb_term_line(&term, RB_TERM_NORMAL, line);
    }
    rb_term_status(&term, RB_TERM_NORMAL, "status");
    CHECK_EQ(RB_TERM_ROWS, term.row_count);
    CHECK(strcmp(term.screen[0], "row 01") == 0);
    CHECK(strcmp(term.screen[RB_TERM_ROWS - 1u], "status") == 0);
    rb_term_line(&term, RB_TERM_NORMAL, "result");
    CHECK_EQ(RB_TERM_ROWS, term.row_count);
    CHECK(strcmp(term.screen[0], "row 01") == 0);
    CHECK(strcmp(term.screen[RB_TERM_ROWS - 2u], "row 12") == 0);
    CHECK(strcmp(term.screen[RB_TERM_ROWS - 1u], "result") == 0);
}

int main(void)
{
    RUN_TEST(test_scrolling_clamping_and_rendering);
    RUN_TEST(test_utf8_triangles_and_truncated_sequence);
    RUN_TEST(test_each_level_renders_in_its_colour);
    RUN_TEST(test_status_line_is_replaced_and_not_logged);
    return rb_test_failures == 0 ? 0 : 1;
}
