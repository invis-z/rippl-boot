/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "tusb.h"

#include <string.h>

/* pid.codes / placeholder test VID:PID until registered */
#define USB_VID 0x1209u
#define USB_PID 0x5250u

enum {
    ITF_NUM_MSC = 0,
    ITF_NUM_TOTAL
};

#define EPNUM_MSC_OUT 0x01u
#define EPNUM_MSC_IN 0x81u
#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN)

static const tusb_desc_device_t DESC_DEVICE = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200u,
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
    TUD_MSC_DESCRIPTOR(ITF_NUM_MSC, 0, EPNUM_MSC_OUT, EPNUM_MSC_IN, 64),
};

static const uint8_t DESC_HS_CONFIG[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0x00, 100),
    TUD_MSC_DESCRIPTOR(ITF_NUM_MSC, 0, EPNUM_MSC_OUT, EPNUM_MSC_IN, 512),
};

static const tusb_desc_device_qualifier_t DESC_QUALIFIER = {
    .bLength = sizeof(tusb_desc_device_qualifier_t),
    .bDescriptorType = TUSB_DESC_DEVICE_QUALIFIER,
    .bcdUSB = 0x0200u,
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
    "RIPPLBOOT UF2 Recovery",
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
