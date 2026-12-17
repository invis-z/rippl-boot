/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_RAMRUN_USB_H
#define RB_RAMRUN_USB_H

#include "tusb.h"

#include <stdbool.h>
#include <stdint.h>

#define RAMRUN_EP_VENDOR_OUT 0x01u
#define RAMRUN_EP_VENDOR_IN 0x81u

/* Serve the Microsoft OS 2.0 WinUSB descriptor set for single-interface auto-binding. */
bool ramrun_handle_ms_os_20(uint8_t rhport, uint8_t stage, const tusb_control_request_t *request);

#endif
