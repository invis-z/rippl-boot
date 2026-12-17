/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "ramrun_usb.h"
#include "tusb.h"

#include <string.h>

/* Vendor USB device for RAM-run maskrom repair (WinUSB via MS OS 2.0 descriptors). */
#define USB_VID 0x1209u
#define USB_PID 0x5251u

#define EPNUM_VENDOR_OUT RAMRUN_EP_VENDOR_OUT
#define EPNUM_VENDOR_IN RAMRUN_EP_VENDOR_IN
#define VENDOR_REQUEST_MICROSOFT 0x20u

enum {
    ITF_NUM_VENDOR = 0,
    ITF_NUM_TOTAL
};

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_VENDOR_DESC_LEN)

static const tusb_desc_device_t DESC_DEVICE = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0210u, /* 2.10 required for BOS / MS OS 2.0 auto-WinUSB binding */
    .bDeviceClass = 0x00u,
    .bDeviceSubClass = 0x00u,
    .bDeviceProtocol = 0x00u,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID,
    .bcdDevice = 0x0100u,
    .iManufacturer = 0x01u,
    .iProduct = 0x02u,
    .iSerialNumber = 0x03u,
    .bNumConfigurations = 0x01u,
};

static const uint8_t DESC_FS_CONFIG[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0x00, 100),
    TUD_VENDOR_DESCRIPTOR(ITF_NUM_VENDOR, 0, EPNUM_VENDOR_OUT, EPNUM_VENDOR_IN, 64),
};

static const uint8_t DESC_HS_CONFIG[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0x00, 100),
    TUD_VENDOR_DESCRIPTOR(ITF_NUM_VENDOR, 0, EPNUM_VENDOR_OUT, EPNUM_VENDOR_IN, 512),
};

/* Microsoft OS 2.0 descriptor set for a single-interface (non-composite) WinUSB device. */
#define MS_OS_20_DESC_LEN 0x1Eu
static const uint8_t DESC_MS_OS_20[] = {
    /* Set header: length (10), type (0x00), Windows 8.1+ (0x06030000), total length (30) */
    U16_TO_U8S_LE(0x000A), U16_TO_U8S_LE(0x0000), U32_TO_U8S_LE(0x06030000),
    U16_TO_U8S_LE(MS_OS_20_DESC_LEN),
    /* Compatible ID descriptor: length (20), type (0x03), "WINUSB\0\0" + 8 zero sub-ID bytes */
    U16_TO_U8S_LE(0x0014), U16_TO_U8S_LE(0x0003), 'W', 'I', 'N', 'U', 'S', 'B', 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

_Static_assert(sizeof(DESC_MS_OS_20) == MS_OS_20_DESC_LEN, "DESC_MS_OS_20 size mismatch");

#define BOS_TOTAL_LEN (TUD_BOS_DESC_LEN + TUD_BOS_MICROSOFT_OS_DESC_LEN)
static const uint8_t DESC_BOS[] = {
    TUD_BOS_DESCRIPTOR(BOS_TOTAL_LEN, 1),
    TUD_BOS_MS_OS_20_DESCRIPTOR(MS_OS_20_DESC_LEN, VENDOR_REQUEST_MICROSOFT),
};

static const tusb_desc_device_qualifier_t DESC_QUALIFIER = {
    .bLength = sizeof(tusb_desc_device_qualifier_t),
    .bDescriptorType = TUSB_DESC_DEVICE_QUALIFIER,
    .bcdUSB = 0x0210u,
    .bDeviceClass = 0x00u,
    .bDeviceSubClass = 0x00u,
    .bDeviceProtocol = 0x00u,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .bNumConfigurations = 0x01u,
    .bReserved = 0x00u,
};

static const char *const STRING_DESC[] = {
    (const char[]){0x09, 0x04},
    "Rippl",
    "rippl-boot RAM-run Repair",
    "0001",
};

static uint8_t desc_other_speed_cfg[CONFIG_TOTAL_LEN];
static uint16_t desc_str_buf[32];

const uint8_t *tud_descriptor_device_cb(void)
{
    return (const uint8_t *)&DESC_DEVICE;
}

const uint8_t *tud_descriptor_configuration_cb(uint8_t index)
{
    (void)index;
    return tud_speed_get() == TUSB_SPEED_HIGH ? DESC_HS_CONFIG : DESC_FS_CONFIG;
}

const uint8_t *tud_descriptor_bos_cb(void)
{
    return DESC_BOS;
}

const uint8_t *tud_descriptor_device_qualifier_cb(void)
{
    return (const uint8_t *)&DESC_QUALIFIER;
}

const uint8_t *tud_descriptor_other_speed_configuration_cb(uint8_t index)
{
    (void)index;
    const uint8_t *src = tud_speed_get() == TUSB_SPEED_HIGH ? DESC_FS_CONFIG : DESC_HS_CONFIG;
    memcpy(desc_other_speed_cfg, src, sizeof(desc_other_speed_cfg));
    desc_other_speed_cfg[1] = TUSB_DESC_OTHER_SPEED_CONFIG;
    return desc_other_speed_cfg;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    (void)langid;
    size_t count = 0u;
    if (index == 0u) {
        memcpy(&desc_str_buf[1], STRING_DESC[0], 2u);
        count = 1u;
    } else {
        if (index >= sizeof(STRING_DESC) / sizeof(STRING_DESC[0])) {
            return NULL;
        }
        const char *str = STRING_DESC[index];
        count = strlen(str);
        if (count > 31u) {
            count = 31u;
        }
        for (size_t i = 0u; i < count; i++) {
            desc_str_buf[1u + i] = (uint8_t)str[i];
        }
    }
    desc_str_buf[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2u * count + 2u));
    return desc_str_buf;
}

bool ramrun_handle_ms_os_20(uint8_t rhport, uint8_t stage, const tusb_control_request_t *request)
{
    if (request->bRequest == VENDOR_REQUEST_MICROSOFT && request->wIndex == 7u &&
        request->bmRequestType_bit.direction == TUSB_DIR_IN) {
        if (stage != CONTROL_STAGE_SETUP) {
            return true;
        }
        return tud_control_xfer(rhport, request, (void *)(uintptr_t)DESC_MS_OS_20,
                                MS_OS_20_DESC_LEN);
    }
    return false;
}
