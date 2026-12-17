/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <stdint.h>

#define STAGE1_STACK_TOP 0x03002000u

void stage1_reset(void);

typedef void (*VectorEntry)(void);

__attribute__((section(".vectors"), used)) static const VectorEntry STAGE1_VECTORS[2] = {
    (VectorEntry)STAGE1_STACK_TOP,
    stage1_reset,
};

/*
 * Stage 1 runs from 0x03000000 when called by the RKNanoD boot ROM.
 * The boot ROM restores VTOR and SP when Stage 1 returns and immediately loads Stage 2,
 * so keep Stage 1 as a minimal no-op and let Stage 2 arm the failsafe timer and power latch.
 */
void stage1_reset(void)
{
}
