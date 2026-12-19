/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "ramrun_usb.h"
#include "rb_boot_info.h"
#include "rb_crc.h"
#include "rb_idb.h"
#include "rb_image.h"
#include "rb_layout.h"
#include "rb_mirror.h"
#include "rb_uf2.h"
#include "rippl_boot/boot_abi.h"
#include "rknanod_emmc.h"
#include "rknanod_regs.h"
#include "tusb.h"

#if !defined(RB_RAMRUN_DRYRUN) || !RB_RAMRUN_DRYRUN
#include "rknanod_emmc_write.h"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    VENDOR_REQ_READ_BOOTAREA = 0xF1u,
    VENDOR_REQ_END_STREAM = 0xFCu,
    VENDOR_REQ_MASKROM = 0xFDu,
    VENDOR_REQ_REBOOT = 0xFEu,
    READ_BOOTAREA_MAX_SECTORS = RB_BOOTAREA_SECTORS,
    LOG_WAIT_POLLS = 2000000u, /* tud_task() calls to wait for room before dropping a line */
    PROGRESS_SECTORS = 4096u   /* a progress line this often into a side while reading it */
};

#if !defined(RB_RAMRUN_DRYRUN) || !RB_RAMRUN_DRYRUN
static const char FIRMWARE_PROVISIONED_LINE[] =
    "OK: firmware written to slots A and B and verified, boot1 provisioned";
#endif

void ramrun_main(void);
void ramrun_usb_irq(void);
void ramrun_jump_maskrom(void) __attribute__((noreturn));

static uint32_t device_sec_count = 0u;
static bool emmc_ready = false;
static bool reboot_pending = false;
static bool maskrom_pending = false;

static uint32_t read_req_lba = 0u;
static uint32_t read_req_remaining = 0u;
static bool read_req_part_ready = false;
static bool read_error = false; /* a vendor read stopped at read_error_lba */
static uint32_t read_error_lba = 0u;
static bool end_pending = false;   /* END_STREAM received, not yet answered */
static bool uf2_busy = false;      /* inside handle_uf2_block(), which may call tud_task() */
static bool reset_pending = false; /* a mount or unmount arrived while uf2_busy */

static uint8_t rx_block[RB_UF2_BLOCK_BYTES];
static uint32_t rx_filled = 0u;

/* Staged ID block copy, verified before touching the eMMC and written zero-padded to 53 sectors. */
static uint8_t idb_stage[RB_IDB_STOCK_COPY_BYTES] __attribute__((aligned(4)));
static uint32_t idb_received = 0u; /* end of the furthest block staged: the copy's real length */
static RbUf2Session uf2_session;
static uint32_t active_family = 0u;
static bool need_block0 = false;

static BootInfoRecord info_copy_a __attribute__((aligned(4)));
static BootInfoRecord info_copy_b __attribute__((aligned(4)));
static RbInfoPick info_pick = RB_INFO_NONE;
static BootInfoRecord boot_info;
static bool info_read_error = false; /* no valid info copy, and a boot1 read failed */

static uint32_t stream_max_bytes = 0u;
static bool stream_fresh_provision = false;
static uint8_t sector_buf[BOOT_SECTOR_SIZE] __attribute__((aligned(4)));

#if defined(RB_RAMRUN_DRYRUN) && RB_RAMRUN_DRYRUN
static uint8_t dry_hdr_sec[BOOT_SECTOR_SIZE] __attribute__((aligned(4)));
static uint8_t dry_hdr_dirty[BOOT_SECTOR_SIZE / 8u];
static uint16_t dry_hdr_count = 0u;
static bool dry_hdr_ok = false;
static uint32_t dry_body_end = 0u;
static uint32_t dry_expected_addr = BOOT_SECTOR_SIZE;
static uint32_t dry_expected_crc = 0u;
static uint32_t dry_crc = 0xFFFFFFFFu;
static uint32_t dry_boot_end = 0u; /* firmware only: end of the range Stage 2 loads and checks */
static uint32_t dry_expected_boot_crc = 0u;
static uint32_t dry_boot_crc = 0xFFFFFFFFu;
static bool dry_out_of_order = false;
#else
static RbSectorStream sector_stream;
static RbMirrorSideId target_side = RB_MIRROR_SIDE_B;
static RbMirrorSide stream_sides[RB_MIRROR_SIDES];
static const RbEmmcPart user_part_ctx = RB_EMMC_PART_USER;
static const RbEmmcPart boot0_part_ctx = RB_EMMC_PART_BOOT0;
static bool progress_on = false;    /* an update is written: log progress from mirror_io_read() */
static bool read_failed = false;    /* a mirror read failed since the flag was last cleared */
static uint32_t read_failed_lba = 0u;
#endif

static bool read_info_copy(uint32_t lba, BootInfoRecord *rec)
{
    for (uint32_t attempt = 0u; attempt < RB_MIRROR_CHECK_ATTEMPTS; attempt++) {
        if (rb_emmc_select_part(RB_EMMC_PART_BOOT1) && rb_emmc_read_sectors(lba, 1u, rec)) {
            return true;
        }
    }
    return false;
}

/*
 * Pick the valid boot1 info copy. A failed read only counts when no copy is valid:
 * then the layout is unknown, so firmware writes are refused, not provisioned afresh.
 */
static void load_boot_info(void)
{
    bool have_a = read_info_copy(BOOT1_INFO_A_SECTOR, &info_copy_a);
    bool have_b = read_info_copy(BOOT1_INFO_B_SECTOR, &info_copy_b);
    info_pick = rb_boot_info_choose(have_a ? &info_copy_a : NULL, have_b ? &info_copy_b : NULL,
                                    device_sec_count, BOOT_MODEL_ECHO_8GB);
    if (info_pick == RB_INFO_COPY_A) {
        boot_info = info_copy_a;
    } else if (info_pick == RB_INFO_COPY_B) {
        boot_info = info_copy_b;
    }
    info_read_error = info_pick == RB_INFO_NONE && (!have_a || !have_b);
}

void ramrun_usb_irq(void)
{
    tud_int_handler(0u);
}

/*
 * Send one log line whole, waiting for room in the TX buffer; never call it from a TinyUSB
 * callback. A line that still does not fit (the host stopped reading) is dropped, not cut.
 */
static void log_line(const char *msg)
{
    uint32_t len = (uint32_t)strlen(msg);
    for (uint32_t polls = 0u; tud_vendor_write_available() < len + 1u; polls++) {
        if (!tud_vendor_mounted() || polls >= LOG_WAIT_POLLS) {
            return;
        }
        tud_task();
    }
    if (!tud_vendor_mounted()) {
        return;
    }
    (void)tud_vendor_write(msg, len);
    (void)tud_vendor_write("\n", 1u);
    (void)tud_vendor_write_flush();
}

static uint32_t append_str(char *buf, uint32_t pos, uint32_t cap, const char *s)
{
    while (*s != '\0' && pos + 1u < cap) {
        buf[pos++] = *s++;
    }
    buf[pos] = '\0';
    return pos;
}

static uint32_t append_u32(char *buf, uint32_t pos, uint32_t cap, uint32_t value, bool hex)
{
    char digits[11];
    uint32_t n = 0u;
    uint32_t base = hex ? 16u : 10u;
    do {
        uint32_t d = value % base;
        digits[n++] = (char)(d < 10u ? '0' + d : 'A' + d - 10u);
        value /= base;
    } while (value != 0u);
    if (hex) {
        pos = append_str(buf, pos, cap, "0x");
    }
    while (n > 0u && pos + 1u < cap) {
        buf[pos++] = digits[--n];
    }
    buf[pos] = '\0';
    return pos;
}

#if defined(RB_RAMRUN_DRYRUN) && RB_RAMRUN_DRYRUN
static void dry_stream_reset(void)
{
    memset(dry_hdr_sec, 0, sizeof(dry_hdr_sec));
    memset(dry_hdr_dirty, 0, sizeof(dry_hdr_dirty));
    dry_hdr_count = 0u;
    dry_hdr_ok = false;
    dry_body_end = 0u;
    dry_expected_addr = BOOT_SECTOR_SIZE;
    dry_expected_crc = 0u;
    dry_crc = 0xFFFFFFFFu;
    dry_boot_end = 0u;
    dry_expected_boot_crc = 0u;
    dry_boot_crc = 0xFFFFFFFFu;
    dry_out_of_order = false;
}

static void dry_stream_feed(uint32_t family_id, const RbUf2Block *blk)
{
    uint32_t addr = blk->target_addr;
    const uint8_t *data = blk->data;
    uint32_t len = blk->payload_size;

    if (addr < BOOT_SECTOR_SIZE) {
        uint32_t avail = BOOT_SECTOR_SIZE - addr;
        uint32_t take = len < avail ? len : avail;
        for (uint32_t i = 0u; i < take; i++) {
            uint32_t pos = addr + i;
            dry_hdr_sec[pos] = data[i];
            uint8_t mask = (uint8_t)(1u << (pos & 7u));
            if ((dry_hdr_dirty[pos >> 3] & mask) == 0u) {
                dry_hdr_dirty[pos >> 3] |= mask;
                dry_hdr_count++;
            }
        }
        if (!dry_hdr_ok && dry_hdr_count == BOOT_SECTOR_SIZE) {
            if (family_id == BOOT_UF2_FAMILY_8GB_RECOVERY) {
                BootRecoveryHeader hdr;
                memcpy(&hdr, dry_hdr_sec, sizeof(hdr));
                if (rb_recovery_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, BOOT0_COPY_BYTES)) {
                    dry_hdr_ok = true;
                    dry_body_end = BOOT_SECTOR_SIZE + hdr.body_size;
                    dry_expected_crc = hdr.body_crc32;
                }
            } else if (family_id == BOOT_UF2_FAMILY_8GB_FIRMWARE) {
                BootImageHeader hdr;
                memcpy(&hdr, dry_hdr_sec, sizeof(hdr));
                if (rb_image_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, stream_max_bytes)) {
                    dry_hdr_ok = true;
                    dry_body_end = hdr.image_size;
                    dry_expected_crc = hdr.body_crc32;
                    dry_boot_end = hdr.boot_size;
                    dry_expected_boot_crc = hdr.boot_crc32;
                }
            }
        }
        addr += take;
        data += take;
        len -= take;
        if (len == 0u) {
            return;
        }
    }
    if (dry_hdr_count < BOOT_SECTOR_SIZE ||
        (dry_hdr_ok && addr != dry_expected_addr && addr < dry_body_end)) {
        dry_out_of_order = true;
    }
    if (!dry_hdr_ok || addr != dry_expected_addr || addr >= dry_body_end) {
        return;
    }
    uint32_t remain = dry_body_end - addr;
    uint32_t chunk = len < remain ? len : remain;
    /* The boot range starts where the body does, so its CRC is the running CRC at its end. */
    if (addr < dry_boot_end && dry_boot_end - addr <= chunk) {
        uint32_t head = dry_boot_end - addr;
        dry_crc = rb_crc32_ieee_update(dry_crc, data, head);
        dry_boot_crc = dry_crc;
        dry_crc = rb_crc32_ieee_update(dry_crc, data + head, chunk - head);
    } else {
        dry_crc = rb_crc32_ieee_update(dry_crc, data, chunk);
    }
    dry_expected_addr += chunk;
}
#else
/* Send a progress line only if it fits now: it must never hold up the eMMC work. */
static void log_progress(const char *msg)
{
    uint32_t len = (uint32_t)strlen(msg);
    if (!tud_vendor_mounted() || tud_vendor_write_available() < len + 1u) {
        return;
    }
    (void)tud_vendor_write(msg, len);
    (void)tud_vendor_write("\n", 1u);
    (void)tud_vendor_write_flush();
}

/*
 * Once an update is written and the host waits for the result (it has sent END_STREAM), say how
 * far into a side the verify or copy has read, so the host sees it running. While the host still
 * sends, nothing is logged: it is not reading, and the result line needs the room.
 */
static void log_read_progress(uint32_t lba)
{
    if (!progress_on || !end_pending) {
        return;
    }
    for (uint32_t i = 0u; i < RB_MIRROR_SIDES; i++) {
        uint32_t sector = lba - stream_sides[i].lba;
        if (lba > stream_sides[i].lba && sector < stream_sides[i].max_bytes / BOOT_SECTOR_SIZE &&
            sector % PROGRESS_SECTORS == 0u) {
            char line[48];
            uint32_t pos = append_str(line, 0u, sizeof(line), i == RB_MIRROR_SIDE_A
                                                                  ? "  reading side A, sector "
                                                                  : "  reading side B, sector ");
            (void)append_u32(line, pos, sizeof(line), sector, false);
            log_progress(line);
            return;
        }
    }
}

static bool mirror_io_read(void *ctx, uint32_t lba, void *buf)
{
    RbEmmcPart part = *(const RbEmmcPart *)ctx;
    log_read_progress(lba);
    if (rb_emmc_select_part(part) && rb_emmc_read_sectors(lba, 1u, buf)) {
        return true;
    }
    read_failed = true;
    read_failed_lba = lba;
    return false;
}

static bool mirror_io_write(void *ctx, uint32_t lba, const void *buf)
{
    RbEmmcPart part = *(const RbEmmcPart *)ctx;
    return rb_emmc_select_part(part) && rb_emmc_write_sectors(part, lba, 1u, buf);
}

/* Keep USB serviced during long mirror reads and copies (runs from the main loop only). */
static void mirror_io_poll(void *ctx)
{
    (void)ctx;
    tud_task();
}

/* A check passed although a read in it failed first: the retry was good, but say so. */
static void warn_retried_read(void)
{
    if (read_failed) {
        char line[64];
        uint32_t pos = append_str(line, 0u, sizeof(line), "W: read error at LBA ");
        pos = append_u32(line, pos, sizeof(line), read_failed_lba, true);
        (void)append_str(line, pos, sizeof(line), ", retried OK");
        log_line(line);
        read_failed = false;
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
    };
    return io;
}

static bool choose_first_write(RbMirrorKind kind)
{
    RbMirrorIo io = mirror_io(kind);
    RbMirrorState state_a;
    RbMirrorState state_b;
    read_failed = false;
    rb_mirror_check(&io, kind, stream_sides[RB_MIRROR_SIDE_A], sector_buf, &state_a);
    rb_mirror_check(&io, kind, stream_sides[RB_MIRROR_SIDE_B], sector_buf, &state_b);
    if (!rb_mirror_first_write(&state_a, &state_b, &target_side)) {
        return false;
    }
    warn_retried_read();
    return true;
}

/* The written side verified: the copy to the other side starts. */
static void on_side_verified(const RbMirrorState *written_state)
{
    (void)written_state;
    warn_retried_read();
    log_line(target_side == RB_MIRROR_SIDE_A ? "Copying to side B and verifying..."
                                             : "Copying to side A and verifying...");
}

static bool verify_and_mirror(RbMirrorKind kind)
{
    if (!rb_sector_stream_commit(&sector_stream)) { /* the header sector goes on last */
        return false;
    }
    RbMirrorIo io = mirror_io(kind);
    RbMirrorState written_state;
    RbMirrorState other_state;
    log_line(target_side == RB_MIRROR_SIDE_A ? "Verifying side A..." : "Verifying side B...");
    read_failed = false;
    progress_on = true;
    bool ok = rb_mirror_complete_update(&io, kind, stream_sides, target_side, sector_buf,
                                        &written_state, &other_state, on_side_verified);
    progress_on = false;
    if (ok) {
        warn_retried_read();
    }
    return ok;
}

static bool verify_mirror_and_provision_firmware(void)
{
    if (!verify_and_mirror(RB_MIRROR_FIRMWARE)) {
        return false;
    }
    if (!stream_fresh_provision) {
        return true;
    }
    if (!rb_emmc_select_part(RB_EMMC_PART_BOOT1) ||
        !rb_emmc_write_sectors(RB_EMMC_PART_BOOT1, BOOT1_INFO_A_SECTOR, 1u, &boot_info) ||
        !rb_emmc_write_sectors(RB_EMMC_PART_BOOT1, BOOT1_INFO_B_SECTOR, 1u, &boot_info)) {
        return false;
    }
    info_pick = RB_INFO_COPY_A;
    return true;
}
#endif

static void reset_session_state(void)
{
    read_error = false;
    rx_filled = 0u;
    active_family = 0u;
    need_block0 = false;
    read_req_remaining = 0u;
    read_req_part_ready = false;
    end_pending = false; /* an END_STREAM not yet answered belongs to the session that is over */
#if defined(RB_RAMRUN_DRYRUN) && RB_RAMRUN_DRYRUN
    dry_stream_reset();
#else
    rb_sector_stream_reset(&sector_stream);
#endif
}

/* A mount or unmount during a long check only resets the session once the block is done. */
static void reset_session_soon(void)
{
    if (uf2_busy) {
        reset_pending = true;
    } else {
        reset_session_state();
    }
}

void tud_mount_cb(void)
{
    reset_session_soon();
}

void tud_umount_cb(void)
{
    reset_session_soon();
}

/*
 * Answer END_STREAM once everything sent before it has been handled: report a cut-off UF2
 * or a failed vendor read, reset the session and end with an "END" line.
 */
static void finish_stream(void)
{
    char line[80];
    if (rx_filled != 0u) {
        log_line("E: UF2 ends mid-block");
    } else if (active_family != 0u) {
        uint32_t pos = append_str(line, 0u, sizeof(line), "E: UF2 ended early (");
        pos = append_u32(line, pos, sizeof(line), uf2_session.received, false);
        pos = append_str(line, pos, sizeof(line), " of ");
        pos = append_u32(line, pos, sizeof(line), uf2_session.num_blocks, false);
        (void)append_str(line, pos, sizeof(line), " blocks)");
        log_line(line);
    }
    if (read_error) {
        uint32_t pos = append_str(line, 0u, sizeof(line), "E: eMMC read error at LBA ");
        (void)append_u32(line, pos, sizeof(line), read_error_lba, true);
        log_line(line);
    }
    reset_session_state();
    log_line("END");
}

static bool is_volume_boot_sector(const uint8_t sec[BOOT_SECTOR_SIZE])
{
    if (sec[510] != 0x55u || sec[511] != 0xAAu) {
        return false;
    }
    if (sec[0] == 0xEBu || sec[0] == 0xE9u) {
        if (memcmp(sec + 3u, "EXFAT   ", 8u) == 0) {
            return true;
        }
        uint8_t spc = sec[13];
        if (sec[11] == 0x00u && sec[12] == 0x02u && spc != 0u && (spc & (spc - 1u)) == 0u &&
            (sec[16] == 1u || sec[16] == 2u)) {
            return true;
        }
    }
    bool have_part = false;
    for (uint32_t i = 0u; i < 4u; i++) {
        const uint8_t *e = sec + 446u + i * 16u;
        if (e[0] != 0x00u && e[0] != 0x80u) {
            return false;
        }
        uint32_t sectors = (uint32_t)e[12] | ((uint32_t)e[13] << 8) | ((uint32_t)e[14] << 16) |
                           ((uint32_t)e[15] << 24);
        if (e[4] != 0u && sectors != 0u) {
            have_part = true;
        }
    }
    return have_part;
}

static uint32_t detect_volume_start_lba(void)
{
    enum {
        VOL_SCAN_MAX_LBA = 0x00102000u, /* Scan 72 MiB .. 516 MiB in 512 KiB erase-group steps */
        VOL_SCAN_STEP = BOOT_ERASE_GROUP_SECTORS
    };
    if (!rb_emmc_select_part(RB_EMMC_PART_USER)) {
        return RB_ECHO_8GB_DEFAULT_VOL_LBA;
    }
    uint32_t limit = device_sec_count;
    if (limit > VOL_SCAN_MAX_LBA) {
        limit = VOL_SCAN_MAX_LBA;
    }
    for (uint32_t lba = RB_ECHO_8GB_DEFAULT_VOL_LBA;
         lba + BOOT_ERASE_GROUP_SECTORS <= device_sec_count && lba < limit; lba += VOL_SCAN_STEP) {
        if (rb_emmc_read_sectors(lba, 1u, sector_buf) && is_volume_boot_sector(sector_buf)) {
            return lba;
        }
    }
    return RB_ECHO_8GB_DEFAULT_VOL_LBA;
}

static void handle_uf2_block(const uint8_t raw[RB_UF2_BLOCK_BYTES])
{
    RbUf2Block probe;
    if (!rb_uf2_parse(raw, &probe) ||
        (probe.flags & (RB_UF2_FLAG_NOT_MAIN_FLASH | RB_UF2_FLAG_FILE_CONTAINER)) != 0u ||
        (probe.flags & RB_UF2_FLAG_FAMILY_ID) == 0u) {
        return;
    }
    if (!emmc_ready) {
        log_line("E: eMMC init failed");
        return;
    }

    if (active_family == 0u) {
        if (need_block0) {
            if (probe.block_no != 0u) {
                return;
            }
            need_block0 = false;
        }
        if (probe.family_id == BOOT_UF2_FAMILY_8GB_BOOTLOADER ||
            probe.family_id == BOOT_UF2_FAMILY_8GB_REVERTER) {
            memset(idb_stage, 0, sizeof(idb_stage));
            idb_received = 0u;
            rb_uf2_session_init(&uf2_session, probe.family_id,
                                probe.family_id == BOOT_UF2_FAMILY_8GB_BOOTLOADER
                                    ? RB_IDB_RIPPL_COPY_BYTES
                                    : RB_IDB_STOCK_COPY_BYTES);
            active_family = probe.family_id;
            log_line(probe.family_id == BOOT_UF2_FAMILY_8GB_BOOTLOADER
                         ? "Receiving bootloader ID block UF2..."
                         : "Receiving stock ID block revert UF2...");
        } else if (probe.family_id == BOOT_UF2_FAMILY_8GB_RECOVERY) {
            if (rb_emmc_boot_sectors() < BOOT0_COPY_B_SECTOR + BOOT0_COPY_SECTORS) {
                log_line("E: eMMC boot0 partition too small");
                need_block0 = true;
                return;
            }
            stream_max_bytes = BOOT0_COPY_BYTES;
#if defined(RB_RAMRUN_DRYRUN) && RB_RAMRUN_DRYRUN
            dry_stream_reset();
#else
            stream_sides[RB_MIRROR_SIDE_A] =
                (RbMirrorSide){.lba = BOOT0_COPY_A_SECTOR, .max_bytes = stream_max_bytes};
            stream_sides[RB_MIRROR_SIDE_B] =
                (RbMirrorSide){.lba = BOOT0_COPY_B_SECTOR, .max_bytes = stream_max_bytes};
            log_line("Checking copies A and B...");
            if (!choose_first_write(RB_MIRROR_RECOVERY)) {
                log_line("E: eMMC read error, not writing");
                need_block0 = true;
                return;
            }
            rb_sector_stream_init(&sector_stream, RB_EMMC_PART_BOOT0,
                                  stream_sides[target_side].lba);
#endif
            rb_uf2_session_init(&uf2_session, probe.family_id, stream_max_bytes);
            active_family = probe.family_id;
            log_line("Receiving recovery UF2...");
        } else if (probe.family_id == BOOT_UF2_FAMILY_8GB_FIRMWARE) {
            if (rb_emmc_boot_sectors() < BOOT1_LOG_SECTOR + BOOT1_LOG_SECTORS) {
                log_line("E: eMMC boot1 partition too small");
                need_block0 = true;
                return;
            }
            if (info_read_error) {
                load_boot_info();
                read_req_part_ready = false;
            }
            if (info_read_error) {
                log_line("E: eMMC read error, not writing");
                need_block0 = true;
                return;
            }
            stream_fresh_provision = (info_pick == RB_INFO_NONE);
            BootInfoRecord candidate_info = boot_info;
            if (stream_fresh_provision) {
                uint32_t vol_lba = detect_volume_start_lba();
                if (!rb_layout_build_8gb(device_sec_count, vol_lba, &candidate_info)) {
                    log_line("E: unsupported eMMC capacity for 8GB layout");
                    need_block0 = true;
                    return;
                }
            }
            const BootRegion *slot_a =
                rb_boot_info_find_region(&candidate_info, BOOT_REGION_SLOT_A);
            const BootRegion *slot_b =
                rb_boot_info_find_region(&candidate_info, BOOT_REGION_SLOT_B);
            if (slot_a == NULL || slot_b == NULL) {
                log_line("E: firmware slot missing");
                need_block0 = true;
                return;
            }
            if (stream_fresh_provision) {
                boot_info = candidate_info;
            }
            uint64_t a_bytes = (uint64_t)slot_a->sector_count * BOOT_SECTOR_SIZE;
            uint64_t b_bytes = (uint64_t)slot_b->sector_count * BOOT_SECTOR_SIZE;
            uint64_t slot_bytes = a_bytes < b_bytes ? a_bytes : b_bytes;
            stream_max_bytes = slot_bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)slot_bytes;
#if defined(RB_RAMRUN_DRYRUN) && RB_RAMRUN_DRYRUN
            dry_stream_reset();
#else
            stream_sides[RB_MIRROR_SIDE_A] =
                (RbMirrorSide){.lba = slot_a->start_lba, .max_bytes = stream_max_bytes};
            stream_sides[RB_MIRROR_SIDE_B] =
                (RbMirrorSide){.lba = slot_b->start_lba, .max_bytes = stream_max_bytes};
            log_line("Checking slots A and B...");
            if (!choose_first_write(RB_MIRROR_FIRMWARE)) {
                log_line("E: eMMC read error, not writing");
                need_block0 = true;
                return;
            }
            rb_sector_stream_init(&sector_stream, RB_EMMC_PART_USER, stream_sides[target_side].lba);
#endif
            rb_uf2_session_init(&uf2_session, probe.family_id, stream_max_bytes);
            active_family = probe.family_id;
            log_line(stream_fresh_provision ? "Receiving initial firmware UF2..."
                                            : "Receiving firmware UF2...");
        } else {
            log_line("E: unsupported UF2 family ID");
            need_block0 = true;
            return;
        }
    } else if (probe.family_id != active_family) {
        log_line("E: unexpected UF2 family mid-transfer");
        active_family = 0u;
        need_block0 = true;
#if defined(RB_RAMRUN_DRYRUN) && RB_RAMRUN_DRYRUN
        dry_stream_reset();
#else
        rb_sector_stream_reset(&sector_stream);
#endif
        return;
    }

    RbUf2Block blk;
    RbUf2Status st = rb_uf2_session_feed(&uf2_session, raw, &blk);
    if (st == RB_UF2_IGNORED) {
        return;
    }
    if (st == RB_UF2_ERROR) {
        log_line("E: bad UF2 block");
        active_family = 0u;
        need_block0 = true;
#if defined(RB_RAMRUN_DRYRUN) && RB_RAMRUN_DRYRUN
        dry_stream_reset();
#else
        rb_sector_stream_reset(&sector_stream);
#endif
        return;
    }

    if (active_family == BOOT_UF2_FAMILY_8GB_BOOTLOADER ||
        active_family == BOOT_UF2_FAMILY_8GB_REVERTER) {
        bool rippl_idb = (active_family == BOOT_UF2_FAMILY_8GB_BOOTLOADER);
        memcpy(idb_stage + blk.target_addr, blk.data, blk.payload_size);
        if (blk.target_addr + blk.payload_size > idb_received) {
            idb_received = blk.target_addr + blk.payload_size;
        }
        if (st == RB_UF2_COMPLETE) {
            log_line("Verifying ID block copy...");
            /* By the length that arrived, not the one expected: the verifiers refuse any other,
             * so a file cut short is not made up to size with the zeroes staged here. */
            bool idb_ok = rippl_idb ? rb_idb_verify_rippl(idb_stage, idb_received)
                                    : rb_idb_verify_stock(idb_stage, idb_received);
            if (!idb_ok) {
                log_line("E: ID block verification failed");
#if defined(RB_RAMRUN_DRYRUN) && RB_RAMRUN_DRYRUN
            } else {
                log_line(rippl_idb ? "DRY-RUN OK: ID block verified (0 sectors written)"
                                   : "DRY-RUN OK: stock ID block verified (0 sectors written)");
#else
            } else if (!rb_emmc_write_idb_copies(idb_stage, sizeof(idb_stage))) {
                log_line("E: ID block write or verify failed");
            } else {
                log_line(rippl_idb ? "OK: 5 ID block copies written and verified"
                                   : "OK: 5 stock ID block copies restored and verified");
#endif
            }
            active_family = 0u;
            need_block0 = true;
        }
    } else if (active_family == BOOT_UF2_FAMILY_8GB_RECOVERY ||
               active_family == BOOT_UF2_FAMILY_8GB_FIRMWARE) {
#if defined(RB_RAMRUN_DRYRUN) && RB_RAMRUN_DRYRUN
        dry_stream_feed(active_family, &blk);
        if (st == RB_UF2_COMPLETE) {
            bool ok = dry_hdr_ok && (dry_expected_addr == dry_body_end) &&
                      ((~dry_crc) == dry_expected_crc) &&
                      (dry_boot_end == 0u || (~dry_boot_crc) == dry_expected_boot_crc);
            if (dry_out_of_order) {
                log_line("E: dry-run needs UF2 blocks in address order");
            } else if (!ok) {
                log_line(active_family == BOOT_UF2_FAMILY_8GB_RECOVERY
                             ? "E: recovery verify failed"
                             : "E: firmware verify failed");
            } else {
                log_line(active_family == BOOT_UF2_FAMILY_8GB_RECOVERY
                             ? "DRY-RUN OK: recovery verified (0 sectors written)"
                             : "DRY-RUN OK: firmware verified (0 sectors written)");
            }
            active_family = 0u;
            need_block0 = true;
        }
#else
        if (!rb_sector_stream_write(&sector_stream, blk.target_addr, blk.data, blk.payload_size)) {
            log_line("E: eMMC write failed");
            active_family = 0u;
            need_block0 = true;
            rb_sector_stream_reset(&sector_stream);
            return;
        }
        if (st == RB_UF2_COMPLETE) {
            if (active_family == BOOT_UF2_FAMILY_8GB_RECOVERY) {
                if (verify_and_mirror(RB_MIRROR_RECOVERY)) {
                    log_line("OK: recovery written to copies A and B and verified");
                } else {
                    log_line("E: recovery verify or copy failed");
                }
            } else {
                if (verify_mirror_and_provision_firmware()) {
                    log_line(stream_fresh_provision
                                 ? FIRMWARE_PROVISIONED_LINE
                                 : "OK: firmware written to slots A and B and verified");
                } else {
                    log_line("E: firmware verify, copy or boot1 update failed");
                }
            }
            active_family = 0u;
            need_block0 = true;
        }
#endif
    }
}

bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage,
                                const tusb_control_request_t *request)
{
    if (request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD &&
        request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_ENDPOINT &&
        request->bRequest == TUSB_REQ_CLEAR_FEATURE &&
        request->wValue == TUSB_REQ_FEATURE_EDPT_HALT &&
        tu_u16_low(request->wIndex) == RAMRUN_EP_VENDOR_IN) {
        if (stage == CONTROL_STAGE_SETUP) {
            (void)tud_vendor_write_clear();
            read_req_remaining = 0u;
            read_req_part_ready = false;
        }
        return false;
    }
    if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_VENDOR) {
        return false;
    }
    if (ramrun_handle_ms_os_20(rhport, stage, request)) {
        return true;
    }
    if (request->bRequest == VENDOR_REQ_READ_BOOTAREA) {
        if (request->bmRequestType_bit.direction != TUSB_DIR_OUT || request->wLength != 0u) {
            return false;
        }
        uint32_t start = request->wValue;
        uint32_t count = request->wIndex;
        if (stage == CONTROL_STAGE_SETUP) {
            /* Not inside a UF2 block either: its checks poll USB before a family is active,
             * and the sectors would then come out between that image's log lines. */
            if (!emmc_ready || read_req_remaining != 0u || active_family != 0u || uf2_busy ||
                count == 0u ||
                count > READ_BOOTAREA_MAX_SECTORS || start + count > RB_BOOTAREA_SECTORS ||
                tud_vendor_write_available() < CFG_TUD_VENDOR_TX_BUFSIZE) {
                return false;
            }
            return tud_control_status(rhport, request);
        }
        if (stage == CONTROL_STAGE_ACK) {
            read_req_lba = start;
            read_req_remaining = count;
            read_req_part_ready = false;
        }
        return true;
    }
    if (request->bRequest == VENDOR_REQ_END_STREAM) {
        if (request->bmRequestType_bit.direction != TUSB_DIR_OUT || request->wLength != 0u) {
            return false;
        }
        if (stage == CONTROL_STAGE_SETUP) {
            return tud_control_status(rhport, request);
        }
        if (stage == CONTROL_STAGE_ACK) {
            end_pending = true;
        }
        return true;
    }
    if (request->bRequest == VENDOR_REQ_MASKROM || request->bRequest == VENDOR_REQ_REBOOT) {
        if (request->bmRequestType_bit.direction != TUSB_DIR_OUT || request->wLength != 0u) {
            return false;
        }
        if (stage == CONTROL_STAGE_SETUP) {
            return tud_control_status(rhport, request);
        }
        if (stage == CONTROL_STAGE_ACK) {
            if (request->bRequest == VENDOR_REQ_MASKROM) {
                maskrom_pending = true;
            } else {
                reboot_pending = true;
            }
        }
        return true;
    }
    return false;
}

void ramrun_main(void)
{
    /* Keep power latched while running in RAM and clear any stale PMU handoff flag. */
    rb_reg_write(RB_GRF_GPIO2A_IOMUX, RB_GRF_GPIO2A_IOMUX_POWER_HOLD_GPIO);
    rb_reg_write(RB_GPIO2_DATA, rb_reg_read(RB_GPIO2_DATA) | RB_GPIO2_POWER_HOLD_BIT);
    rb_reg_write(RB_GPIO2_DIR, rb_reg_read(RB_GPIO2_DIR) | RB_GPIO2_POWER_HOLD_BIT);
    rb_reg_write(RB_PMU_HANDOFF, RB_PMU_HANDOFF_CLEAR);

    emmc_ready = rb_emmc_init(&device_sec_count);
    if (emmc_ready) {
        load_boot_info();
    }

    tusb_rhport_init_t dev_init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO};
    tusb_init(0u, &dev_init);
    __asm__ volatile("cpsie i" ::: "memory");

    while (!reboot_pending && !maskrom_pending) {
        tud_task();
        if (read_req_remaining > 0u) {
            if (tud_vendor_write_available() >= BOOT_SECTOR_SIZE) {
                if (!read_req_part_ready) {
                    read_req_part_ready = rb_emmc_select_part(RB_EMMC_PART_USER);
                }
                if (read_req_part_ready && rb_emmc_read_sectors(read_req_lba, 1u, sector_buf)) {
                    (void)tud_vendor_write(sector_buf, BOOT_SECTOR_SIZE);
                    (void)tud_vendor_write_flush();
                    read_req_lba++;
                    read_req_remaining--;
                } else {
                    read_error = true;
                    read_error_lba = read_req_lba;
                    read_req_remaining = 0u;
                    read_req_part_ready = false;
                }
            }
            continue;
        }
        while (tud_vendor_available() > 0u) {
            uint32_t need = RB_UF2_BLOCK_BYTES - rx_filled;
            uint32_t got = tud_vendor_read(rx_block + rx_filled, need);
            rx_filled += got;
            if (rx_filled == RB_UF2_BLOCK_BYTES) {
                rx_filled = 0u;
                uf2_busy = true;
                handle_uf2_block(rx_block);
                uf2_busy = false;
                if (reset_pending) {
                    reset_pending = false;
                    reset_session_state();
                }
            }
        }
        if (end_pending && tud_vendor_available() == 0u) {
            end_pending = false;
            finish_stream();
        }
    }
    tud_disconnect();
    __asm__ volatile("cpsid i" ::: "memory");
    for (volatile uint32_t i = 0u; i < 120000u; i++) {
        __asm__ volatile("nop");
    }
    if (maskrom_pending) {
        ramrun_jump_maskrom();
    }
    rb_wdt_reboot();
}
