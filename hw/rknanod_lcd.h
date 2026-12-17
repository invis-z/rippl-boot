/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_RKNANOD_LCD_H
#define RB_RKNANOD_LCD_H

#include "rb_term.h"

/* Initialise the Echo Mini 320x170 ST7789 8080-bus LCD and enable backlight. */
void rb_lcd_init(void);

/* Render the full 45x13 scrolling recovery terminal to the 320x170 display. */
void rb_lcd_render_term(const RbTerm *term);

#endif
