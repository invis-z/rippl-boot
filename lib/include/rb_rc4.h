/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_RC4_H
#define RB_RC4_H

#include <stddef.h>
#include <stdint.h>

/* Apply Rockchip's standard 16-byte-key ID block RC4 stream cipher in place. */
void rb_rk_rc4(uint8_t *data, size_t length);

#endif
