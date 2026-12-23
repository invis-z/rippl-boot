/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_boot_info.h"
#include "rb_boot_log.h"
#include "rb_mirror.h"
#include "rb_term.h"
#include "rb_uf2_drive.h"
#include "rippl_boot/boot_abi.h"
#include "rknanod_emmc.h"
#include "rknanod_emmc_write.h"
#include "rknanod_lcd.h"
#include "rknanod_regs.h"
#include "tusb.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef RB_VERSION_NUM
#define RB_VERSION_NUM "0.1.0"
#endif
#ifndef RB_GIT_HASH
#define RB_GIT_HASH "unknown"
#endif
#define RB_VERSION_STR "v" RB_VERSION_NUM "+" RB_GIT_HASH

typedef enum RbKey {
    RB_KEY_NONE = 0,
    RB_KEY_POWER,
    RB_KEY_LEFT,
    RB_KEY_RIGHT,
    RB_KEY_PLAY,
    RB_KEY_MENU,
    RB_KEY_RETURN
} RbKey;

enum {
    SCSI_CMD_VERIFY_10 = 0x2Fu,
    SCSI_CMD_SYNCHRONIZE_CACHE_10 = 0x35u
};

/* Timing, in 1 ms SysTick ticks unless noted */
enum {
    ADC_CONVERSION_TIMEOUT_MS = 5u,
    KEY_DEBOUNCE_MS = 20u,
    KEYS_RELEASED_STABLE_READS = 5u,
    USB_KEY_POLL_MS = 30u,
    POWER_ABORT_POLLS = 33u, /* ~1 s of Power held at USB_KEY_POLL_MS */
    USB_GUARD_MS = 30000u,   /* VBUS at boot: ROM maskrom unless a key is pressed in time */
    MESSAGE_DELAY_MS = 150u, /* let the last screen line show before a reboot or jump */
    EMMC_FAIL_DELAY_MS = 500u,
    REBOOT_AFTER_UPDATE_MS = 250u,
    MSC_READS_BEFORE_OPEN = 2u /* host reads (not ms) before "drive open" is shown */
};

volatile uint32_t recovery_ms_ticks = 0u;
volatile uint32_t recovery_guard_ticks = 0u;

void recovery_main(uint32_t handoff);
void recovery_usb_irq(void);
void recovery_jump_maskrom(void) __attribute__((noreturn));

static RbTerm term;
static RbUf2Drive uf2_drive;
static RbSectorStream sector_stream;
static BootInfoRecord info_copy_a __attribute__((aligned(4)));
static BootInfoRecord info_copy_b __attribute__((aligned(4)));
static BootLogHeader log_hdr __attribute__((aligned(4)));
static uint8_t sector_buf[BOOT_SECTOR_SIZE] __attribute__((aligned(4)));

static uint32_t device_sec_count = 0u;
static RbInfoPick info_pick = RB_INFO_NONE;
static BootInfoRecord boot_info;
static uint32_t current_session_id = 1u;
static RbEmmcPart target_part = RB_EMMC_PART_USER;
static uint32_t target_base_lba = 0u;
static uint32_t target_max_bytes = 0u;
static RbMirrorKind target_kind = RB_MIRROR_FIRMWARE;
static RbMirrorSideId target_side = RB_MIRROR_SIDE_B;
static bool update_pending = false;
static bool session_log_started = false;
static bool session_error_logged = false;

static bool usb_inited = false;
static volatile bool usb_ever_mounted = false;
static volatile uint32_t msc_read_count = 0u;
static bool reboot_requested = false;
static uint32_t reboot_at_ms = 0u;

static char info_txt_buf[RB_DRIVE_INFO_MAX_BYTES];
static uint32_t info_txt_len = 0u;
static char prev_failed[RB_DRIVE_FAILED_MAX_BYTES];
static uint32_t prev_failed_len = 0u;
static const char *last_session_str = "NONE";
static char prev_last_error[BOOT_LOG_LAST_ERROR_BYTES];
static RbMirrorState fw_state[RB_MIRROR_SIDES];
static RbMirrorState rec_state[RB_MIRROR_SIDES];
static RbMirrorSide fw_sides[RB_MIRROR_SIDES];
static bool fw_layout_ok = false;
static const char *fw_mirror_str = "NONE";
static const char *rec_mirror_str = "NONE";

static const RbEmmcPart user_part_ctx = RB_EMMC_PART_USER;
static const RbEmmcPart boot0_part_ctx = RB_EMMC_PART_BOOT0;
static const RbMirrorSide rec_sides[RB_MIRROR_SIDES] = {
    {.lba = BOOT0_COPY_A_SECTOR, .max_bytes = BOOT0_COPY_BYTES},
    {.lba = BOOT0_COPY_B_SECTOR, .max_bytes = BOOT0_COPY_BYTES},
};

static void ui_log(RbTermLevel level, const char *msg)
{
    rb_term_line(&term, level, msg);
    rb_lcd_render_term(&term);
}

/* Show what is going on right now: on screen only, and the next line takes its row. */
static void ui_status(RbTermLevel level, const char *msg)
{
    rb_term_status(&term, level, msg);
    rb_lcd_render_term(&term);
}

static uint32_t str_append(char *dst, uint32_t pos, uint32_t cap, const char *src)
{
    while (*src != '\0' && pos + 1u < cap) {
        dst[pos++] = *src++;
    }
    dst[pos] = '\0';
    return pos;
}

static uint32_t region_max_bytes(const BootRegion *reg)
{
    if (reg == NULL) {
        return 0u;
    }
    uint64_t bytes = (uint64_t)reg->sector_count * BOOT_SECTOR_SIZE;
    return bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)bytes;
}

static bool mirror_io_read(void *ctx, uint32_t lba, void *buf)
{
    RbEmmcPart part = *(const RbEmmcPart *)ctx;
    return rb_emmc_select_part(part) && rb_emmc_read_sectors(lba, 1u, buf);
}

/* Sectors per multi-block read when checking a mirror: 16 KiB of RAM, a CMD18 per 32 sectors. */
enum {
    MIRROR_RUN_SECTORS = 32u
};

_Static_assert((uint32_t)MIRROR_RUN_SECTORS <= (uint32_t)RB_EMMC_RUN_MAX_SECTORS,
               "a mirror run is one CMD18");

static uint8_t mirror_run_buf[MIRROR_RUN_SECTORS * BOOT_SECTOR_SIZE] __attribute__((aligned(4)));

static bool mirror_io_read_run(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    RbEmmcPart part = *(const RbEmmcPart *)ctx;
    return rb_emmc_select_part(part) && rb_emmc_read_run(lba, count, buf);
}

static bool mirror_io_write(void *ctx, uint32_t lba, const void *buf)
{
    RbEmmcPart part = *(const RbEmmcPart *)ctx;
    return rb_emmc_select_part(part) && rb_emmc_write_sectors(part, lba, 1u, buf);
}

static void mirror_io_poll(void *ctx)
{
    (void)ctx;
    if (usb_inited) {
        tud_task();
    }
}

static RbMirrorIo mirror_io(RbMirrorKind kind)
{
    RbMirrorIo io = {
        .ctx = (void *)(kind == RB_MIRROR_FIRMWARE ? &user_part_ctx : &boot0_part_ctx),
        .model_id = BOOT_MODEL_ECHO_8GB,
        .read = mirror_io_read,
        .write = mirror_io_write,
        .poll = mirror_io_poll,
        .read_run = mirror_io_read_run,
        .run_buf = mirror_run_buf,
        .run_sectors = MIRROR_RUN_SECTORS,
    };
    return io;
}

static RbMirrorState *mirror_states(RbMirrorKind kind)
{
    return kind == RB_MIRROR_FIRMWARE ? fw_state : rec_state;
}

static const RbMirrorSide *mirror_sides(RbMirrorKind kind)
{
    return kind == RB_MIRROR_FIRMWARE ? fw_sides : rec_sides;
}

static RbMirrorSideId other_side(RbMirrorSideId side)
{
    return side == RB_MIRROR_SIDE_A ? RB_MIRROR_SIDE_B : RB_MIRROR_SIDE_A;
}

static const char *side_name(RbMirrorKind kind, RbMirrorSideId side)
{
    if (kind == RB_MIRROR_FIRMWARE) {
        return side == RB_MIRROR_SIDE_A ? "Slot A" : "Slot B";
    }
    return side == RB_MIRROR_SIDE_A ? "Copy A" : "Copy B";
}

static const char *fail_name(RbMirrorFail fail)
{
    switch (fail) {
    case RB_MIRROR_FAIL_NONE:
        return "OK";
    case RB_MIRROR_FAIL_MISSING:
        return "missing";
    case RB_MIRROR_FAIL_READ:
        return "read error";
    case RB_MIRROR_FAIL_HEADER:
        return "bad header";
    case RB_MIRROR_FAIL_CRC:
        return "CRC";
    case RB_MIRROR_FAIL_WRITE:
        return "write error";
    default:
        return "unknown";
    }
}

static void delay_ms(uint32_t ms)
{
    uint32_t start = recovery_ms_ticks;
    while ((recovery_ms_ticks - start) < ms) {
    }
}

static bool power_held(void)
{
    return (rb_reg_read(RB_GPIO2_EXT_PORT) & RB_GPIO2_POWER_KEY_BIT) != 0u;
}

static uint32_t read_adc(void)
{
    uint32_t ctrl = rb_reg_read(RB_SARADC_CTRL) & ~(RB_SARADC_START | RB_SARADC_IRQ_ENABLE |
                                                    RB_SARADC_IRQ_STATUS | RB_SARADC_CH_MASK);
    rb_reg_write(RB_SARADC_CTRL, ctrl | RB_SARADC_CH_KEYS | RB_SARADC_POWER_UP);
    delay_ms(1u);
    rb_reg_write(RB_SARADC_CTRL, ctrl | RB_SARADC_CH_KEYS | RB_SARADC_POWER_UP |
                                     RB_SARADC_IRQ_ENABLE | RB_SARADC_START);
    bool ready = false;
    for (uint32_t m = 0u; m < ADC_CONVERSION_TIMEOUT_MS; m++) {
        delay_ms(1u);
        if ((rb_reg_read(RB_SARADC_CTRL) & RB_SARADC_IRQ_STATUS) != 0u) {
            ready = true;
            break;
        }
    }
    uint32_t v = ready ? (rb_reg_read(RB_SARADC_DATA) & RB_SARADC_DATA_MASK) : RB_SARADC_DATA_MASK;
    rb_reg_write(RB_SARADC_CTRL, RB_SARADC_CH_KEYS | RB_SARADC_POWER_UP);
    return v;
}

static RbKey read_key_raw(void)
{
    if (power_held()) {
        return RB_KEY_POWER;
    }
    uint32_t v = read_adc();
    if (v <= RB_SARADC_KEY_LEFT_MAX) {
        return RB_KEY_LEFT;
    }
    if (v >= RB_SARADC_KEY_RIGHT_MIN && v <= RB_SARADC_KEY_RIGHT_MAX) {
        return RB_KEY_RIGHT;
    }
    if (v >= RB_SARADC_KEY_PLAY_MIN && v <= RB_SARADC_KEY_PLAY_MAX) {
        return RB_KEY_PLAY;
    }
    if (v >= RB_SARADC_KEY_MENU_MIN && v <= RB_SARADC_KEY_MENU_MAX) {
        return RB_KEY_MENU;
    }
    if (v >= RB_SARADC_KEY_RETURN_MIN && v <= RB_SARADC_KEY_RETURN_MAX) {
        return RB_KEY_RETURN;
    }
    return RB_KEY_NONE;
}

static bool all_keys_released(void)
{
    return !power_held() && read_adc() >= RB_SARADC_KEY_RELEASED_MIN;
}

static void wait_keys_released(void)
{
    uint32_t stable = 0u;
    while (stable < KEYS_RELEASED_STABLE_READS) {
        if (all_keys_released()) {
            stable++;
        } else {
            stable = 0u;
        }
        delay_ms(KEY_DEBOUNCE_MS);
    }
}

static RbKey wait_key_press(void)
{
    RbKey prev = RB_KEY_NONE;
    for (;;) {
        RbKey cur = read_key_raw();
        if (cur != RB_KEY_NONE && cur == prev) {
            return cur;
        }
        prev = cur;
        delay_ms(KEY_DEBOUNCE_MS);
    }
}

void recovery_usb_irq(void)
{
    tud_int_handler(0u);
}

static void __attribute__((noreturn)) recovery_reboot(void)
{
    if (usb_inited) {
        tud_disconnect();
    }
    rb_wdt_reboot();
}

static void flush_session_log(uint16_t status)
{
    if (!rb_emmc_select_part(RB_EMMC_PART_BOOT0)) {
        return;
    }
    if (!session_log_started) {
        rb_boot_log_start(&log_hdr, current_session_id);
        session_log_started = true;
    }
    /* Write body sectors first, then commit the CRC-sealed header last for power-loss safety. */
    uint32_t body_secs = (term.log_len + BOOT_SECTOR_SIZE - 1u) / BOOT_SECTOR_SIZE;
    for (uint32_t s = 0u; s < body_secs; s++) {
        memset(sector_buf, 0, sizeof(sector_buf));
        uint32_t off = s * BOOT_SECTOR_SIZE;
        uint32_t chunk = term.log_len - off;
        if (chunk > BOOT_SECTOR_SIZE) {
            chunk = BOOT_SECTOR_SIZE;
        }
        memcpy(sector_buf, term.log + off, chunk);
        (void)rb_emmc_write_sectors(RB_EMMC_PART_BOOT0, BOOT0_LOG_SECTOR + 1u + s, 1u, sector_buf);
    }
    rb_boot_log_finish(&log_hdr, status, (const uint8_t *)term.log, term.log_len,
                       term.has_error ? term.last_error : NULL);
    (void)rb_emmc_write_sectors(RB_EMMC_PART_BOOT0, BOOT0_LOG_SECTOR, 1u, &log_hdr);
}

static void record_session_error(const char *msg)
{
    session_error_logged = true;
    ui_log(RB_TERM_ERR, msg);
    ui_log(RB_TERM_WARN, "Power: reboot, Play: ROM maskrom");
    flush_session_log(BOOT_LOG_STATUS_FAILED);
}

static void on_session_start(void *ctx, RbDriveTarget target, uint32_t total_blocks)
{
    (void)ctx;
    (void)total_blocks;
    session_error_logged = false;

    /* Mark session RUNNING in boot0 as soon as the first valid UF2 block arrives. */
    rb_boot_log_start(&log_hdr, current_session_id);
    session_log_started = true;
    if (rb_emmc_select_part(RB_EMMC_PART_BOOT0)) {
        (void)rb_emmc_write_sectors(RB_EMMC_PART_BOOT0, BOOT0_LOG_SECTOR, 1u, &log_hdr);
    }

    target_kind = target == RB_DRIVE_TARGET_RECOVERY ? RB_MIRROR_RECOVERY : RB_MIRROR_FIRMWARE;
    target_part = target == RB_DRIVE_TARGET_RECOVERY ? RB_EMMC_PART_BOOT0 : RB_EMMC_PART_USER;
    update_pending = false;
    target_base_lba = 0u;
    target_max_bytes = 0u;
    ui_log(RB_TERM_NORMAL, target_kind == RB_MIRROR_RECOVERY ? "Receiving recovery UF2..."
                                                             : "Receiving firmware UF2...");
    RbMirrorState *states = mirror_states(target_kind);
    if (target_kind == RB_MIRROR_FIRMWARE && !fw_layout_ok) {
        record_session_error("E: boot0 metadata missing, not writing");
    } else if (!rb_mirror_first_write(&states[RB_MIRROR_SIDE_A], &states[RB_MIRROR_SIDE_B],
                                      &target_side)) {
        record_session_error("E: eMMC read error, not writing");
    } else {
        states[target_side].valid = false;
        target_base_lba = mirror_sides(target_kind)[target_side].lba;
        target_max_bytes = mirror_sides(target_kind)[target_side].max_bytes;
    }
    rb_sector_stream_init(&sector_stream, target_part, target_base_lba);
}

static bool on_write_chunk(void *ctx, RbDriveTarget target, uint32_t offset, const uint8_t *data,
                           uint32_t length)
{
    (void)ctx;
    (void)target;
    if (target_max_bytes == 0u) {
        return false;
    }
    if (offset >= target_max_bytes || length > target_max_bytes - offset) {
        return false;
    }
    return rb_sector_stream_write(&sector_stream, offset, data, length);
}

static void side_line(char *line, uint32_t cap, const char *prefix, RbMirrorKind kind,
                      RbMirrorSideId side, const char *suffix)
{
    uint32_t pos = str_append(line, 0u, cap, prefix);
    pos = str_append(line, pos, cap, side_name(kind, side));
    (void)str_append(line, pos, cap, suffix);
}

/* A side passed its check only sector by sector, after the check in runs had failed. */
static void warn_run_fallback(RbMirrorKind kind, RbMirrorSideId side, const RbMirrorState *st)
{
    if (st->run_fallback) {
        char line[BOOT_LOG_LINE_MAX + 1u];
        side_line(line, sizeof(line), "W: ", kind, side, " fast read failed, used single reads");
        ui_log(RB_TERM_WARN, line);
    }
}

static bool on_complete(void *ctx, RbDriveTarget target, uint32_t total_bytes)
{
    (void)ctx;
    (void)target;
    (void)total_bytes;
    if (!rb_sector_stream_commit(&sector_stream)) { /* the header sector goes on last */
        record_session_error("E: eMMC flush failed");
        return false;
    }
    update_pending = true;
    return true;
}

static void fail_update(const char *line)
{
    uf2_drive.failed = true;
    record_session_error(line);
}

/* The written side verified: say so, and that the copy to the other side starts. */
static bool on_side_verified(const RbMirrorState *written_state)
{
    char line[BOOT_LOG_LINE_MAX + 1u];
    warn_run_fallback(target_kind, target_side, written_state);
    side_line(line, sizeof(line), "OK: ", target_kind, target_side, " written and verified");
    ui_log(RB_TERM_OK, line);
    side_line(line, sizeof(line), "Copying to ", target_kind, other_side(target_side), "...");
    ui_log(RB_TERM_NORMAL, line);
    return true;
}

static void finish_update(void)
{
    char line[BOOT_LOG_LINE_MAX + 1u];
    RbMirrorIo io = mirror_io(target_kind);
    RbMirrorState *states = mirror_states(target_kind);
    RbMirrorSideId dst = other_side(target_side);
    /* The other side's state is only replaced once the copy to it has started. */
    RbMirrorState dst_state;
    bool done = rb_mirror_complete_update(&io, target_kind, mirror_sides(target_kind), target_side,
                                          sector_buf, &states[target_side], &dst_state,
                                          on_side_verified);
    if (!states[target_side].valid) {
        uint32_t pos = str_append(line, 0u, sizeof(line), "E: ");
        pos = str_append(line, pos, sizeof(line), side_name(target_kind, target_side));
        pos = str_append(line, pos, sizeof(line), " verify failed (");
        pos = str_append(line, pos, sizeof(line), fail_name(states[target_side].fail));
        (void)str_append(line, pos, sizeof(line), ")");
        fail_update(line);
        return;
    }
    states[dst] = dst_state;
    warn_run_fallback(target_kind, dst, &dst_state);
    if (!done) {
        side_line(line, sizeof(line), "E: ", target_kind, dst, " copy failed");
        fail_update(line);
        return;
    }
    ui_log(RB_TERM_OK, target_kind == RB_MIRROR_RECOVERY ? "Recovery updated, rebooting"
                                                         : "Firmware updated, rebooting");
    flush_session_log(BOOT_LOG_STATUS_OK);
    reboot_requested = true;
    reboot_at_ms = recovery_ms_ticks + REBOOT_AFTER_UPDATE_MS;
}

static void on_error(void *ctx, const char *msg)
{
    (void)ctx;
    rb_sector_stream_reset(&sector_stream);
    if (!session_error_logged) {
        record_session_error(msg);
    }
}

static void on_warning(void *ctx, const char *msg)
{
    (void)ctx;
    ui_log(RB_TERM_WARN, msg);
}

/* TinyUSB MSC callbacks */
static void abort_active_uf2(const char *msg)
{
    if (uf2_drive.active_target == RB_DRIVE_TARGET_NONE || uf2_drive.completed ||
        uf2_drive.failed) {
        return;
    }
    uf2_drive.failed = true;
    rb_sector_stream_reset(&sector_stream);
    if (!session_error_logged) {
        record_session_error(msg);
    }
}

void tud_mount_cb(void)
{
    if (usb_ever_mounted) {
        abort_active_uf2("E: USB reset mid-transfer");
    }
    usb_ever_mounted = true;
}

void tud_umount_cb(void)
{
    abort_active_uf2("E: USB disconnected mid-transfer");
}

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16],
                        uint8_t product_rev[4])
{
    (void)lun;
    memcpy(vendor_id, "Rippl   ", 8u);
    memcpy(product_id, "RIPPLBOOT UF2   ", 16u);
    memset(product_rev, ' ', 4u);
    for (uint32_t i = 0u; i < 4u && RB_VERSION_NUM[i] != '\0'; i++) {
        product_rev[i] = (uint8_t)RB_VERSION_NUM[i];
    }
}

bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
    (void)lun;
    return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size)
{
    (void)lun;
    *block_count = RB_DRIVE_TOTAL_SECTORS;
    *block_size = RB_DRIVE_SECTOR_SIZE;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject)
{
    (void)lun;
    (void)power_condition;
    (void)start;
    (void)load_eject;
    return true;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer,
                          uint32_t bufsize)
{
    (void)lun;
    if (offset != 0u || bufsize != RB_DRIVE_SECTOR_SIZE) {
        return -1;
    }
    msc_read_count++;
    rb_uf2_drive_read_sector(&uf2_drive, lba, buffer);
    return (int32_t)bufsize;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer,
                           uint32_t bufsize)
{
    (void)lun;
    if (offset != 0u || bufsize != RB_DRIVE_SECTOR_SIZE) {
        return -1;
    }
    rb_uf2_drive_write_sector(&uf2_drive, lba, buffer);
    return (int32_t)bufsize;
}

int32_t tud_msc_scsi_cb(uint8_t lun, const uint8_t scsi_cmd[16], void *buffer, uint16_t bufsize)
{
    (void)buffer;
    (void)bufsize;
    if (scsi_cmd[0] == SCSI_CMD_SYNCHRONIZE_CACHE_10 || scsi_cmd[0] == SCSI_CMD_VERIFY_10) {
        return 0;
    }
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20u, 0x00u);
    return -1;
}

static uint32_t append_side_info(uint32_t pos, const char *label, const RbMirrorState *st)
{
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), label);
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), st->valid ? st->tag : "BAD");
    if (!st->valid) {
        pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), " (");
        pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), fail_name(st->fail));
        return str_append(info_txt_buf, pos, sizeof(info_txt_buf), ")\r\n");
    }
    return str_append(info_txt_buf, pos, sizeof(info_txt_buf), " (OK)\r\n");
}

static void build_info_txt(void)
{
    uint32_t pos = 0u;
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf),
                     "UF2 Bootloader rippl-boot " RB_VERSION_STR "\r\n");
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), "Model: Snowsky Echo Mini 8GB\r\n");
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), "Board-ID: RKNanoD-EchoMini-8GB\r\n");
    pos = append_side_info(pos, "Slot-A: ", &fw_state[RB_MIRROR_SIDE_A]);
    pos = append_side_info(pos, "Slot-B: ", &fw_state[RB_MIRROR_SIDE_B]);
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), "Firmware-Mirror: ");
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), fw_mirror_str);
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), "\r\n");
    pos = append_side_info(pos, "Copy-A: ", &rec_state[RB_MIRROR_SIDE_A]);
    pos = append_side_info(pos, "Copy-B: ", &rec_state[RB_MIRROR_SIDE_B]);
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), "Recovery-Mirror: ");
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), rec_mirror_str);
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), "\r\n");
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), "Last-Session: ");
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), last_session_str);
    pos = str_append(info_txt_buf, pos, sizeof(info_txt_buf), "\r\n");
    info_txt_len = pos;
}

/* " Slot A: <build tag> (OK)", or " Slot A: BAD (<why>)". */
static void log_side_state(RbMirrorKind kind, RbMirrorSideId side, const RbMirrorState *st)
{
    char line[BOOT_LOG_LINE_MAX + 1u];
    side_line(line, sizeof(line), " ", kind, side, ": ");
    uint32_t pos =
        str_append(line, (uint32_t)strlen(line), sizeof(line), st->valid ? st->tag : "BAD (");
    if (st->valid) {
        (void)str_append(line, pos, sizeof(line), " (OK)");
    } else {
        pos = str_append(line, pos, sizeof(line), fail_name(st->fail));
        (void)str_append(line, pos, sizeof(line), ")");
    }
    ui_log(st->valid ? RB_TERM_OK : RB_TERM_WARN, line);
}

/* How the last session went, if it failed. */
static void append_boot_prompt(void)
{
    if (prev_last_error[0] != '\0') {
        rb_term_line(&term, RB_TERM_WARN, "Previous session failed:");
        rb_term_line(&term, RB_TERM_ERR, prev_last_error);
    }

    rb_lcd_render_term(&term);
}

static void show_menu(void)
{
    rb_term_line(&term, RB_TERM_WARN, "Choose:");
    rb_term_line(&term, RB_TERM_NORMAL, "  \xE2\x97\x80     : USB UF2 Recovery");
    rb_term_line(&term, RB_TERM_NORMAL, "  Play  : ROM maskrom");
    rb_term_line(&term, RB_TERM_NORMAL, "  Power : Reboot");
    rb_lcd_render_term(&term);
}

static RbMirrorKind checking_kind; /* the pair rb_mirror_repair() is checking */

/*
 * What the repair is doing with a side, as it does it.
 * - Its check starts: say which, in its own row.
 * - The check is done: a firmware slot's row becomes what it holds. A recovery copy's row goes
 *   to whatever comes next, since a good copy needs no line and a bad one gets one below.
 * - It is about to be copied over: say why, then that it is being repaired, in a row that the
 *   result takes. The copy runs sector by sector and can take a while.
 */
static void on_side_check(RbMirrorSideId side, RbMirrorStep step, const RbMirrorState *st)
{
    char line[BOOT_LOG_LINE_MAX + 1u];
    switch (step) {
    case RB_MIRROR_STEP_CHECK:
        side_line(line, sizeof(line), " ", checking_kind, side, ": verifying...");
        ui_status(RB_TERM_NORMAL, line);
        break;
    case RB_MIRROR_STEP_CHECKED:
        if (checking_kind == RB_MIRROR_FIRMWARE) {
            log_side_state(checking_kind, side, st);
        }
        warn_run_fallback(checking_kind, side, st);
        break;
    case RB_MIRROR_STEP_COPY:
    default: {
        uint32_t pos = str_append(line, 0u, sizeof(line), "W: ");
        pos = str_append(line, pos, sizeof(line), side_name(checking_kind, side));
        if (st->valid) {
            pos = str_append(line, pos, sizeof(line), " out of date, copying from ");
        } else {
            pos = str_append(line, pos, sizeof(line), " bad (");
            pos = str_append(line, pos, sizeof(line), fail_name(st->fail));
            pos = str_append(line, pos, sizeof(line), "), from ");
        }
        (void)str_append(line, pos, sizeof(line), side_name(checking_kind, other_side(side)));
        ui_log(RB_TERM_WARN, line);
        side_line(line, sizeof(line), " ", checking_kind, side, ": repairing...");
        ui_status(RB_TERM_NORMAL, line);
        break;
    }
    }
}

static bool repair_pair(RbMirrorKind kind, const char **status)
{
    char line[BOOT_LOG_LINE_MAX + 1u];
    RbMirrorIo io = mirror_io(kind);
    RbMirrorState *states = mirror_states(kind);
    RbMirrorReport rep;
    checking_kind = kind;
    bool ok = rb_mirror_repair(&io, kind, mirror_sides(kind), sector_buf, &rep, on_side_check);
    states[RB_MIRROR_SIDE_A] = rep.before[RB_MIRROR_SIDE_A];
    states[RB_MIRROR_SIDE_B] = rep.before[RB_MIRROR_SIDE_B];
    switch (rep.plan) {
    case RB_MIRROR_IN_SYNC:
        *status = "OK";
        return false;
    case RB_MIRROR_NO_VALID:
        *status = "NO VALID COPY";
        ui_log(RB_TERM_ERR, kind == RB_MIRROR_FIRMWARE ? "E: no valid firmware; use USB UF2 (Left)"
                                                       : "E: no valid recovery copy");
        return false;
    case RB_MIRROR_READ_ERROR: {
        *status = "READ ERROR";
        RbMirrorSideId bad = rep.before[RB_MIRROR_SIDE_A].fail == RB_MIRROR_FAIL_READ
                                 ? RB_MIRROR_SIDE_A
                                 : RB_MIRROR_SIDE_B;
        side_line(line, sizeof(line), "E: ", kind, bad, " read error, not repairing");
        ui_log(RB_TERM_ERR, line);
        return false;
    }
    case RB_MIRROR_SYNC_B_TO_A:
    case RB_MIRROR_SYNC_A_TO_B:
    default:
        break;
    }
    RbMirrorSideId src = rep.plan == RB_MIRROR_SYNC_B_TO_A ? RB_MIRROR_SIDE_B : RB_MIRROR_SIDE_A;
    RbMirrorSideId dst = other_side(src);
    states[dst] = rep.after;
    warn_run_fallback(kind, dst, &rep.after);
    if (ok) {
        *status = "REPAIRED";
        side_line(line, sizeof(line), "OK: ", kind, dst, " repaired");
        ui_log(RB_TERM_OK, line);
    } else {
        *status = "REPAIR FAILED";
        side_line(line, sizeof(line), "E: ", kind, dst, " copy failed");
        ui_log(RB_TERM_ERR, line);
    }
    return true;
}

static void mark_layout_missing(void)
{
    fw_mirror_str = "NO LAYOUT";
    for (uint32_t i = 0u; i < RB_MIRROR_SIDES; i++) {
        memset(&fw_state[i], 0, sizeof(fw_state[i]));
        fw_state[i].fail = RB_MIRROR_FAIL_MISSING;
        memcpy(fw_state[i].tag, RB_MIRROR_TAG_INVALID, sizeof(RB_MIRROR_TAG_INVALID));
    }
    ui_log(RB_TERM_WARN, "W: boot0 metadata missing or invalid");
    for (uint32_t i = 0u; i < RB_MIRROR_SIDES; i++) {
        log_side_state(RB_MIRROR_FIRMWARE, (RbMirrorSideId)i, &fw_state[i]);
    }
}

static void repair_mirrors(void)
{
    uint32_t guard = recovery_guard_ticks;
    recovery_guard_ticks = 0u;
    bool copied = repair_pair(RB_MIRROR_RECOVERY, &rec_mirror_str);
    if (fw_layout_ok) {
        copied = repair_pair(RB_MIRROR_FIRMWARE, &fw_mirror_str) || copied;
    } else {
        mark_layout_missing();
    }
    if (copied) {
        flush_session_log(term.has_error ? BOOT_LOG_STATUS_FAILED : BOOT_LOG_STATUS_OK);
        current_session_id++;
        session_log_started = false;
    }
    recovery_guard_ticks = guard;
}

/* Try again the sides that would not read at start-up. If one reads now, the pair's status
 * follows it, so INFO_UF2.TXT does not say READ ERROR next to sides it lists as good. */
static void recheck_read_errors(RbMirrorKind kind)
{
    RbMirrorIo io = mirror_io(kind);
    RbMirrorState *states = mirror_states(kind);
    bool rechecked = false;
    for (uint32_t i = 0u; i < RB_MIRROR_SIDES; i++) {
        if (states[i].fail == RB_MIRROR_FAIL_READ) {
            rb_mirror_check(&io, kind, mirror_sides(kind)[i], sector_buf, &states[i]);
            warn_run_fallback(kind, (RbMirrorSideId)i, &states[i]);
            rechecked = true;
        }
    }
    if (!rechecked) {
        return;
    }
    const char **status = kind == RB_MIRROR_FIRMWARE ? &fw_mirror_str : &rec_mirror_str;
    switch (rb_mirror_plan(&states[RB_MIRROR_SIDE_A], &states[RB_MIRROR_SIDE_B])) {
    case RB_MIRROR_IN_SYNC:
        *status = "OK";
        break;
    case RB_MIRROR_NO_VALID:
        *status = "NO VALID COPY";
        break;
    case RB_MIRROR_READ_ERROR:
        *status = "READ ERROR";
        break;
    case RB_MIRROR_SYNC_B_TO_A:
    case RB_MIRROR_SYNC_A_TO_B:
    default:
        *status = "NOT REPAIRED"; /* readable now, but the start-up repair did not run on it */
        break;
    }
}

static void __attribute__((noreturn)) run_usb_uf2_mode(void)
{
    recheck_read_errors(RB_MIRROR_RECOVERY);
    if (fw_layout_ok) {
        recheck_read_errors(RB_MIRROR_FIRMWARE);
    }
    build_info_txt();
    uint32_t slot_max_bytes = 0u;
    if (fw_layout_ok) {
        uint32_t a = fw_sides[RB_MIRROR_SIDE_A].max_bytes;
        uint32_t b = fw_sides[RB_MIRROR_SIDE_B].max_bytes;
        slot_max_bytes = a < b ? a : b;
    }

    RbDriveCallbacks cb = {
        .ctx = NULL,
        .on_session_start = on_session_start,
        .write_chunk = on_write_chunk,
        .on_complete = on_complete,
        .on_error = on_error,
        .on_warning = on_warning,
    };
    uint32_t rec_max_bytes =
        rb_emmc_boot_sectors() >= BOOT0_COPY_B_SECTOR + BOOT0_COPY_SECTORS ? BOOT0_COPY_BYTES : 0u;
    rb_uf2_drive_init(&uf2_drive, BOOT_MODEL_ECHO_8GB, slot_max_bytes, rec_max_bytes, info_txt_buf,
                      info_txt_len, prev_failed, prev_failed_len, cb);

    usb_ever_mounted = false;
    msc_read_count = 0u;
    reboot_requested = false;

    ui_log(RB_TERM_OK, (rb_reg_read(RB_GRF_VBUS_STATUS) & RB_GRF_VBUS_PRESENT) != 0u
                           ? "RIPPLBOOT drive ready. Drop a UF2."
                           : "Waiting for USB cable...");

    /* High Speed needs HCLK of 96 MHz or more: on the crystal, after a PLL that would not lock,
     * ask for Full Speed so the drive still enumerates. */
    tusb_rhport_init_t dev_init = {
        .role = TUSB_ROLE_DEVICE,
        .speed = rb_core_khz() < 96000u ? TUSB_SPEED_FULL : TUSB_SPEED_AUTO,
    };
    tusb_init(0u, &dev_init);
    usb_inited = true;

    bool mount_logged = false;
    bool read_logged = false;
    bool keys_released = false;
    RbKey prev_key = RB_KEY_NONE;
    uint32_t power_hold_polls = 0u;
    uint32_t last_poll_ms = recovery_ms_ticks;

    while (!reboot_requested || (int32_t)(recovery_ms_ticks - reboot_at_ms) < 0) {
        tud_task();
        if (update_pending) {
            update_pending = false;
            finish_update();
        }
        uint32_t now = recovery_ms_ticks;
        if (usb_ever_mounted && !mount_logged) {
            mount_logged = true;
            ui_log(RB_TERM_OK, "USB mounted by host.");
        }
        if (msc_read_count >= MSC_READS_BEFORE_OPEN && !read_logged) {
            read_logged = true;
            ui_log(RB_TERM_OK, "RIPPLBOOT drive open. Drop a UF2.");
        }
        if ((now - last_poll_ms) >= USB_KEY_POLL_MS) {
            last_poll_ms = now;
            if (!keys_released) {
                if (all_keys_released()) {
                    keys_released = true;
                }
            } else if (uf2_drive.active_target == RB_DRIVE_TARGET_NONE || uf2_drive.failed) {
                power_hold_polls = 0u;
                RbKey k = read_key_raw();
                if (k != RB_KEY_NONE && k == prev_key) {
                    if (k == RB_KEY_POWER) {
                        ui_log(RB_TERM_WARN, "Rebooting...");
                        delay_ms(MESSAGE_DELAY_MS);
                        recovery_reboot();
                    }
                    if (k == RB_KEY_PLAY) {
                        tud_disconnect();
                        ui_log(RB_TERM_WARN, "Jumping to ROM maskrom...");
                        ui_log(RB_TERM_NORMAL, "Check PC for USB 2207:262d");
                        delay_ms(MESSAGE_DELAY_MS);
                        recovery_jump_maskrom();
                    }
                }
                prev_key = k;
            } else if (!reboot_requested) {
                /* Active UF2 transfer: avoid SARADC polling, allow ~1 s Power hold to abort. */
                if (power_held()) {
                    if (++power_hold_polls >= POWER_ABORT_POLLS) {
                        abort_active_uf2("E: transfer aborted by Power key");
                        ui_log(RB_TERM_WARN, "Rebooting...");
                        delay_ms(MESSAGE_DELAY_MS);
                        recovery_reboot();
                    }
                } else {
                    power_hold_polls = 0u;
                }
            }
        }
    }
    recovery_reboot();
}

static void load_previous_log(void)
{
    prev_failed_len = 0u;
    last_session_str = "NONE";
    prev_last_error[0] = '\0';
    if (!rb_emmc_read_sectors(BOOT0_LOG_SECTOR, 1u, &log_hdr)) {
        last_session_str = "UNREADABLE";
        return;
    }
    if (!rb_boot_log_header_valid(&log_hdr)) {
        return;
    }
    current_session_id = log_hdr.session_id + 1u;
    if (!rb_boot_log_failed(&log_hdr)) {
        last_session_str = "OK";
        return;
    }

    last_session_str = "FAILED";
    memcpy(prev_last_error, log_hdr.last_error, sizeof(prev_last_error));
    prev_last_error[sizeof(prev_last_error) - 1u] = '\0';

    if (log_hdr.status == BOOT_LOG_STATUS_RUNNING) {
        const char *msg = "Previous update did not finish (power loss or reset).\r\n";
        prev_failed_len = str_append(prev_failed, 0u, sizeof(prev_failed), msg);
        if (prev_last_error[0] == '\0') {
            (void)str_append(prev_last_error, 0u, sizeof(prev_last_error),
                             "Previous update did not finish");
        }
        return;
    }

    uint32_t want = log_hdr.byte_length < RB_DRIVE_FAILED_MAX_BYTES ? log_hdr.byte_length
                                                                    : RB_DRIVE_FAILED_MAX_BYTES;
    uint32_t secs = (want + BOOT_SECTOR_SIZE - 1u) / BOOT_SECTOR_SIZE;
    bool read_failed = false;
    for (uint32_t s = 0u; s < secs; s++) {
        if (!rb_emmc_read_sectors(BOOT0_LOG_SECTOR + 1u + s, 1u, sector_buf)) {
            read_failed = true;
            break;
        }
        uint32_t chunk = want - prev_failed_len;
        if (chunk > BOOT_SECTOR_SIZE) {
            chunk = BOOT_SECTOR_SIZE;
        }
        memcpy(prev_failed + prev_failed_len, sector_buf, chunk);
        prev_failed_len += chunk;
    }
    const char *problem = NULL;
    if (read_failed) {
        problem = "Previous session failed (log unreadable: eMMC read error).\r\n";
    } else if (log_hdr.byte_length <= sizeof(prev_failed) &&
               !rb_boot_log_valid(&log_hdr, (const uint8_t *)prev_failed, prev_failed_len)) {
        problem = "Previous session failed (log body CRC mismatch).\r\n";
    }
    if (problem != NULL) {
        prev_failed_len = str_append(prev_failed, 0u, sizeof(prev_failed), problem);
        if (prev_last_error[0] != '\0') {
            prev_failed_len =
                str_append(prev_failed, prev_failed_len, sizeof(prev_failed), "Last error: ");
            prev_failed_len =
                str_append(prev_failed, prev_failed_len, sizeof(prev_failed), prev_last_error);
            prev_failed_len = str_append(prev_failed, prev_failed_len, sizeof(prev_failed), "\r\n");
        }
    }
    if (prev_failed_len == 0u) {
        const char *fallback =
            prev_last_error[0] != '\0' ? prev_last_error : "Previous session failed.";
        prev_failed_len = str_append(prev_failed, 0u, sizeof(prev_failed), fallback);
        prev_failed_len = str_append(prev_failed, prev_failed_len, sizeof(prev_failed), "\r\n");
    }
}

static void spin(uint32_t loops)
{
    for (volatile uint32_t i = 0u; i < loops; i++) {
        __asm__ volatile("nop");
    }
}

/*
 * Run Core 0 at 200 MHz (PLL VCO 1200 MHz: REFDIV 2, FBDIV 100, POSTDIV 3 and 2; PCLK = HCLK/4 =
 * 50 MHz; the GRF core speed bits for >= 180 MHz), the setting Rippl runs on this player. The
 * eMMC clock comes from the crystal and the display is bit-banged over APB, so neither changes;
 * the image check's CRC and FIFO reads take about half as long. If the PLL does not lock, Core 0
 * stays on the 24 MHz crystal, which everything here also handles.
 */
static void clock_200mhz(void)
{
    rb_reg_write(RB_CRU_MODE_CON, 0x3F000000u); /* crystal divider 1 */
    rb_reg_write(RB_CRU_MODE_CON, 0x00010000u); /* run from the 24 MHz crystal */
    rb_reg_write(RB_CRU_CLKSEL0, 0xFFFF0000u);  /* core divider 1 */
    rb_reg_write(RB_CRU_CLKSEL1, 0x03000000u);  /* PCLK = HCLK */
    rb_reg_write(RB_CRU_PLL_CON1, 0x80008000u);
    rb_reg_write(RB_CRU_PLL_CON1, 0x40004000u); /* power the PLL down */
    rb_reg_write(RB_CRU_PLL_CON2, 0x08000000u);
    rb_reg_write(RB_CRU_PLL_CON0, 0xFFFF3064u); /* POSTDIV1 = 3, FBDIV = 100 */
    rb_reg_write(RB_CRU_PLL_CON1, 0x11FF1082u); /* integer mode, POSTDIV2 = 2, REFDIV = 2 */
    rb_reg_write(RB_CRU_PLL_CON2, rb_reg_read(RB_CRU_PLL_CON2) & 0x0F000000u);
    rb_reg_write(RB_CRU_PLL_CON1, 0x40000000u);   /* power the PLL up */
    rb_reg_write(RB_GRF_INTER_CON0, 0x30403040u); /* core speed bits for >= 180 MHz */
    rb_reg_write(RB_GRF_INTER_CON0, 0xC0000000u); /* bus speed bits stay slow below 300 MHz */
    for (uint32_t i = 0u; i < 200000u; i++) {
        if ((rb_reg_read(RB_CRU_PLL_CON1) & (1u << 10)) != 0u) {
            rb_reg_write(RB_CRU_CLKSEL0, 0xFFFF0000u);
            spin(240u);
            rb_reg_write(RB_CRU_CLKSEL1, 0x03000200u); /* PCLK = HCLK/4 (50 MHz) */
            spin(240u);
            rb_reg_write(RB_CRU_MODE_CON, 0x00010001u); /* run from the PLL */
            return;
        }
    }
    rb_reg_write(RB_CRU_PLL_CON2, rb_reg_read(RB_CRU_PLL_CON2) | 0x0D000000u);
    rb_reg_write(RB_CRU_PLL_CON1, 0x40004000u);
    rb_reg_write(RB_GRF_INTER_CON0, 0x30400000u);
}

void recovery_main(uint32_t handoff)
{
    /* Keep power latched via GPIO2.6 and configure GPIO2.5 Power key as input. */
    rb_reg_write(RB_GRF_GPIO2A_IOMUX,
                 RB_GRF_GPIO2A_IOMUX_POWER_KEY_GPIO | RB_GRF_GPIO2A_IOMUX_POWER_HOLD_GPIO);
    rb_reg_write(RB_GRF_GPIO2A_PULL, RB_GRF_GPIO2A_PULL_POWER_KEY_OFF);
    rb_reg_write(RB_GPIO2_DATA, rb_reg_read(RB_GPIO2_DATA) | RB_GPIO2_POWER_HOLD_BIT);
    rb_reg_write(RB_GPIO2_DIR,
                 (rb_reg_read(RB_GPIO2_DIR) | RB_GPIO2_POWER_HOLD_BIT) & ~RB_GPIO2_POWER_KEY_BIT);

    clock_200mhz();

    /* Start calibrated 1 kHz SysTick; arm the 30 s USB guard (ROM maskrom) until a key press. */
    bool vbus_at_boot = (rb_reg_read(RB_GRF_VBUS_STATUS) & RB_GRF_VBUS_PRESENT) != 0u;
    recovery_guard_ticks = vbus_at_boot ? USB_GUARD_MS : 0u;
    rb_reg_write(RB_SYSTICK_LOAD, rb_core_khz() - 1u);
    rb_reg_write(RB_SYSTICK_VAL, 0u);
    rb_reg_write(RB_SYSTICK_CTRL, RB_SYSTICK_CTRL_START);
    __asm__ volatile("cpsie i" ::: "memory");

    rb_lcd_init();
    rb_term_init(&term);
    rb_term_line(&term, RB_TERM_NORMAL, "rippl-boot " RB_VERSION_STR " (Echo Mini)");
    rb_lcd_render_term(&term);

    if (!rb_emmc_init(&device_sec_count)) {
        ui_log(RB_TERM_ERR, "E: eMMC init failed -> ROM maskrom");
        delay_ms(EMMC_FAIL_DELAY_MS);
        recovery_jump_maskrom();
    }

    if (rb_emmc_select_part(RB_EMMC_PART_BOOT0)) {
        bool have_a = rb_emmc_read_sectors(BOOT0_INFO_A_SECTOR, 1u, &info_copy_a);
        bool have_b = rb_emmc_read_sectors(BOOT0_INFO_B_SECTOR, 1u, &info_copy_b);
        info_pick = rb_boot_info_choose(have_a ? &info_copy_a : NULL, have_b ? &info_copy_b : NULL,
                                        device_sec_count, BOOT_MODEL_ECHO_8GB);
        if (info_pick == RB_INFO_COPY_A) {
            boot_info = info_copy_a;
        } else if (info_pick == RB_INFO_COPY_B) {
            boot_info = info_copy_b;
        }
        load_previous_log();
    }
    const BootRegion *slot_a = rb_boot_info_find_region(&boot_info, BOOT_REGION_SLOT_A);
    const BootRegion *slot_b = rb_boot_info_find_region(&boot_info, BOOT_REGION_SLOT_B);
    if (info_pick != RB_INFO_NONE && slot_a != NULL && slot_b != NULL) {
        fw_sides[RB_MIRROR_SIDE_A] =
            (RbMirrorSide){.lba = slot_a->start_lba, .max_bytes = region_max_bytes(slot_a)};
        fw_sides[RB_MIRROR_SIDE_B] =
            (RbMirrorSide){.lba = slot_b->start_lba, .max_bytes = region_max_bytes(slot_b)};
        fw_layout_ok = true;
    }
    repair_mirrors();

    (void)read_adc(); /* Discard stale initial SARADC reading. */
    build_info_txt();
    append_boot_prompt();

    if (handoff == (BOOT_RECOVERY_HANDOFF_MAGIC | BOOT_RECOVERY_HANDOFF_FIRMWARE_ASKED)) {
        /* The firmware asked for an update: open the UF2 drive without a menu or a key. */
        recovery_guard_ticks = 0u;
        ui_log(RB_TERM_NORMAL, "Update requested by the firmware.");
        ui_log(RB_TERM_NORMAL, "Power: reboot, Play: ROM maskrom"); /* no menu has said so */
        run_usb_uf2_mode();
    }

    /* The menu comes up once no key is held: one still down from start-up chooses nothing. */
    if (!all_keys_released()) {
        ui_status(RB_TERM_WARN, "Release the keys...");
    }
    wait_keys_released();
    show_menu();
    for (;;) {
        RbKey key = wait_key_press();
        recovery_guard_ticks = 0u; /* Disarm USB guard once user interacts with the menu. */
        switch (key) {
        case RB_KEY_LEFT:
            run_usb_uf2_mode();
            break;
        case RB_KEY_PLAY:
            ui_log(RB_TERM_WARN, "Jumping to ROM maskrom...");
            ui_log(RB_TERM_NORMAL, "Check PC for USB 2207:262d");
            delay_ms(MESSAGE_DELAY_MS);
            recovery_jump_maskrom();
            break;
        case RB_KEY_POWER:
            ui_log(RB_TERM_WARN, "Rebooting...");
            delay_ms(MESSAGE_DELAY_MS);
            recovery_reboot();
            break;
        default:
            break;
        }
        wait_keys_released();
    }
}
