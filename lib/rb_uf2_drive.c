/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_uf2_drive.h"

#include "rb_index_htm.h"

#include <string.h>

/*
 * Virtual FAT16 layout: 128 MiB = 262,144 sectors, 8 sectors (4 KiB) per cluster = 32,747 clusters.
 * - Sector 0:         BPB / Boot sector (512 B/sector, 8 sectors/cluster)
 * - Sectors 1..128:   FAT1 (128 sectors = 32,768 16-bit entries)
 * - Sectors 129..160: Root directory (32 sectors = 512 entries)
 * - Sector 161+:      Cluster 2+ data area:
 *     Cluster 2:           INFO_UF2.TXT (up to 1 KiB)
 *     Cluster 3..:         INDEX.HTM    (standalone offline HTML, multi-cluster chained)
 *     Next cluster(s):     FAILED.TXT   (up to 4 KiB, only if failed_len > 0)
 */
enum {
    FAT_SECTORS_PER_CLUSTER = 8u,
    FAT_CLUSTER_BYTES = FAT_SECTORS_PER_CLUSTER * RB_DRIVE_SECTOR_SIZE,
    FAT_RESERVED_SECTORS = 1u,
    FAT_COUNT = 1u,
    FAT_SECTORS = 128u,
    ROOT_DIR_ENTRIES = 512u,
    ROOT_DIR_SECTORS = (ROOT_DIR_ENTRIES * 32u) / RB_DRIVE_SECTOR_SIZE,
    ROOT_DIR_START = FAT_RESERVED_SECTORS + FAT_COUNT * FAT_SECTORS,
    DATA_START = ROOT_DIR_START + ROOT_DIR_SECTORS,

    CLUSTER_INFO = 2u,
    CLUSTER_INDEX = 3u,

    FAT_FIXED_DATE = 0x5C21u /* 2026-01-01: ((2026-1980) << 9) | (1 << 5) | 1 */
};

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t family_for_target(uint16_t model_id, RbDriveTarget target)
{
    bool is_512 = model_id == BOOT_MODEL_ECHO_512MB;
    switch (target) {
    case RB_DRIVE_TARGET_FIRMWARE:
        return is_512 ? BOOT_UF2_FAMILY_512MB_FIRMWARE : BOOT_UF2_FAMILY_8GB_FIRMWARE;
    case RB_DRIVE_TARGET_RECOVERY:
        return is_512 ? BOOT_UF2_FAMILY_512MB_RECOVERY : BOOT_UF2_FAMILY_8GB_RECOVERY;
    case RB_DRIVE_TARGET_NONE:
    default:
        return 0u;
    }
}

static RbDriveTarget target_for_family(uint16_t model_id, uint32_t family_id)
{
    if (family_id == family_for_target(model_id, RB_DRIVE_TARGET_FIRMWARE)) {
        return RB_DRIVE_TARGET_FIRMWARE;
    }
    if (family_id == family_for_target(model_id, RB_DRIVE_TARGET_RECOVERY)) {
        return RB_DRIVE_TARGET_RECOVERY;
    }
    /* Recovery mode never accepts BOOTLOADER or REVERTER (ID block write) UF2 families. */
    return RB_DRIVE_TARGET_NONE;
}

static uint32_t clusters_for_bytes(uint32_t bytes)
{
    return bytes == 0u ? 0u : (bytes + FAT_CLUSTER_BYTES - 1u) / FAT_CLUSTER_BYTES;
}

static uint32_t index_htm_len(void)
{
    return (uint32_t)sizeof(RB_INDEX_HTM);
}

static uint16_t cluster_failed_start(void)
{
    return (uint16_t)(CLUSTER_INDEX + clusters_for_bytes(index_htm_len()));
}

static void write_dir_entry(uint8_t *entry, const char name11[11], uint8_t attr, uint16_t cluster,
                            uint32_t size)
{
    memcpy(entry, name11, 11u);
    entry[11] = attr;
    put_le16(entry + 16u, FAT_FIXED_DATE);
    put_le16(entry + 18u, FAT_FIXED_DATE);
    put_le16(entry + 24u, FAT_FIXED_DATE);
    put_le16(entry + 26u, cluster);
    put_le32(entry + 28u, size);
}

void rb_uf2_drive_init(RbUf2Drive *drive, uint16_t model_id, uint32_t fw_max_bytes,
                       uint32_t rec_max_bytes, const char *info_txt, uint32_t info_len,
                       const char *failed_txt, uint32_t failed_len, RbDriveCallbacks cb)
{
    memset(drive, 0, sizeof(*drive));
    drive->model_id = model_id;
    drive->fw_max_bytes = fw_max_bytes;
    drive->rec_max_bytes = rec_max_bytes;
    drive->cb = cb;

    if (info_txt != NULL && info_len > 0u) {
        drive->info_len = info_len > RB_DRIVE_INFO_MAX_BYTES ? RB_DRIVE_INFO_MAX_BYTES : info_len;
        memcpy(drive->info_txt, info_txt, drive->info_len);
    }
    if (failed_txt != NULL && failed_len > 0u) {
        drive->failed_len =
            failed_len > RB_DRIVE_FAILED_MAX_BYTES ? RB_DRIVE_FAILED_MAX_BYTES : failed_len;
        memcpy(drive->failed_txt, failed_txt, drive->failed_len);
    }
}

static void read_boot_sector(uint8_t out[RB_DRIVE_SECTOR_SIZE])
{
    out[0] = 0xEBu;
    out[1] = 0x3Cu;
    out[2] = 0x90u;
    memcpy(out + 3u, "RIPPLBT ", 8u);
    put_le16(out + 11u, RB_DRIVE_SECTOR_SIZE);
    out[13] = FAT_SECTORS_PER_CLUSTER;
    put_le16(out + 14u, FAT_RESERVED_SECTORS);
    out[16] = FAT_COUNT;
    put_le16(out + 17u, ROOT_DIR_ENTRIES);
    put_le16(out + 19u, 0u);
    out[21] = 0xF8u;
    put_le16(out + 22u, FAT_SECTORS);
    put_le16(out + 24u, 32u);
    put_le16(out + 26u, 64u);
    put_le32(out + 32u, RB_DRIVE_TOTAL_SECTORS);
    out[36] = 0x80u;
    out[38] = 0x29u;
    put_le32(out + 39u, 0x52504254u); /* volume serial number ("RPBT") */
    memcpy(out + 43u, "RIPPLBOOT  ", 11u);
    memcpy(out + 54u, "FAT16   ", 8u);
    out[510] = 0x55u;
    out[511] = 0xAAu;
}

static void fat_set_chain(uint8_t out[RB_DRIVE_SECTOR_SIZE], uint16_t start_cluster, uint32_t count)
{
    for (uint32_t i = 0u; i < count; i++) {
        uint16_t cluster = (uint16_t)(start_cluster + i);
        uint16_t next = (i + 1u < count) ? (uint16_t)(cluster + 1u) : 0xFFFFu;
        put_le16(out + (size_t)cluster * 2u, next);
    }
}

static void read_fat_sector(const RbUf2Drive *drive, uint32_t fat_sec,
                            uint8_t out[RB_DRIVE_SECTOR_SIZE])
{
    if (fat_sec != 0u) {
        return;
    }
    put_le16(out + 0u, 0xFFF8u);
    put_le16(out + 2u, 0xFFFFu);
    fat_set_chain(out, CLUSTER_INFO, clusters_for_bytes(drive->info_len));
    fat_set_chain(out, CLUSTER_INDEX, clusters_for_bytes(index_htm_len()));
    if (drive->failed_len > 0u) {
        fat_set_chain(out, cluster_failed_start(), clusters_for_bytes(drive->failed_len));
    }
}

static void read_root_dir_sector(const RbUf2Drive *drive, uint32_t dir_sec,
                                 uint8_t out[RB_DRIVE_SECTOR_SIZE])
{
    if (dir_sec != 0u) {
        return;
    }
    uint32_t idx = 0u;
    write_dir_entry(out + (idx++) * 32u, "RIPPLBOOT  ", 0x08u, 0u, 0u);
    write_dir_entry(out + (idx++) * 32u, "INFO_UF2TXT", 0x01u,
                    drive->info_len > 0u ? CLUSTER_INFO : 0u, drive->info_len);
    write_dir_entry(out + (idx++) * 32u, "INDEX   HTM", 0x01u, CLUSTER_INDEX, index_htm_len());
    if (drive->failed_len > 0u) {
        write_dir_entry(out + (idx++) * 32u, "FAILED  TXT", 0x01u, cluster_failed_start(),
                        drive->failed_len);
    }
}

static void read_file_slice(const void *data, uint32_t len, uint32_t sector_offset,
                            uint8_t out[RB_DRIVE_SECTOR_SIZE])
{
    uint32_t byte_off = sector_offset * RB_DRIVE_SECTOR_SIZE;
    if (byte_off >= len) {
        return;
    }
    uint32_t chunk = len - byte_off;
    if (chunk > RB_DRIVE_SECTOR_SIZE) {
        chunk = RB_DRIVE_SECTOR_SIZE;
    }
    memcpy(out, (const uint8_t *)data + byte_off, chunk);
}

void rb_uf2_drive_read_sector(const RbUf2Drive *drive, uint32_t lba,
                              uint8_t out[RB_DRIVE_SECTOR_SIZE])
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, RB_DRIVE_SECTOR_SIZE);
    if (drive == NULL || lba >= RB_DRIVE_TOTAL_SECTORS) {
        return;
    }
    if (lba == 0u) {
        read_boot_sector(out);
    } else if (lba >= FAT_RESERVED_SECTORS && lba < ROOT_DIR_START) {
        read_fat_sector(drive, lba - FAT_RESERVED_SECTORS, out);
    } else if (lba >= ROOT_DIR_START && lba < DATA_START) {
        read_root_dir_sector(drive, lba - ROOT_DIR_START, out);
    } else {
        uint32_t data_sec = lba - DATA_START;
        uint32_t cluster = 2u + (data_sec / FAT_SECTORS_PER_CLUSTER);
        uint32_t in_cluster_sec = data_sec % FAT_SECTORS_PER_CLUSTER;
        uint32_t idx_clusters = clusters_for_bytes(index_htm_len());
        uint32_t failed_start = cluster_failed_start();
        if (cluster == CLUSTER_INFO) {
            read_file_slice(drive->info_txt, drive->info_len, in_cluster_sec, out);
        } else if (cluster >= CLUSTER_INDEX && cluster < CLUSTER_INDEX + idx_clusters) {
            uint32_t file_sec =
                (cluster - CLUSTER_INDEX) * FAT_SECTORS_PER_CLUSTER + in_cluster_sec;
            read_file_slice(RB_INDEX_HTM, index_htm_len(), file_sec, out);
        } else if (drive->failed_len > 0u && cluster >= failed_start &&
                   cluster < failed_start + clusters_for_bytes(drive->failed_len)) {
            uint32_t file_sec = (cluster - failed_start) * FAT_SECTORS_PER_CLUSTER + in_cluster_sec;
            read_file_slice(drive->failed_txt, drive->failed_len, file_sec, out);
        }
    }
}

static void report_error(RbUf2Drive *drive, const char *msg)
{
    drive->failed = true;
    if (drive->cb.on_error != NULL) {
        drive->cb.on_error(drive->cb.ctx, msg);
    }
}

static void warn_other_image(RbUf2Drive *drive)
{
    if (!drive->other_warned) {
        drive->other_warned = true;
        if (drive->cb.on_warning != NULL) {
            drive->cb.on_warning(drive->cb.ctx, "W: other image type ignored; drop it alone");
        }
    }
}

void rb_uf2_drive_write_sector(RbUf2Drive *drive, uint32_t lba,
                               const uint8_t in[RB_DRIVE_SECTOR_SIZE])
{
    (void)lba;
    if (drive == NULL || in == NULL || drive->failed) {
        return;
    }

    RbUf2Block probe;
    if (!rb_uf2_parse(in, &probe)) {
        return;
    }
    if ((probe.flags & (RB_UF2_FLAG_NOT_MAIN_FLASH | RB_UF2_FLAG_FILE_CONTAINER)) != 0u ||
        (probe.flags & RB_UF2_FLAG_FAMILY_ID) == 0u) {
        return;
    }

    RbDriveTarget target = target_for_family(drive->model_id, probe.family_id);
    if (target == RB_DRIVE_TARGET_NONE) {
        return;
    }
    /* One image per drop: blocks of another image type, during or after it, are not written. */
    if (drive->active_target != RB_DRIVE_TARGET_NONE && drive->active_target != target) {
        warn_other_image(drive);
        return;
    }
    if (drive->completed) {
        return;
    }

    if (drive->active_target == RB_DRIVE_TARGET_NONE) {
        uint32_t limit =
            target == RB_DRIVE_TARGET_RECOVERY ? drive->rec_max_bytes : drive->fw_max_bytes;
        if (limit == 0u) {
            report_error(drive, target == RB_DRIVE_TARGET_RECOVERY
                                    ? "E: boot0 partition unavailable"
                                    : "E: boot1 metadata missing");
            return;
        }
        rb_uf2_session_init(&drive->uf2, probe.family_id, limit);
        drive->active_target = target;
        drive->total_bytes = 0u;
    }

    bool was_started = drive->uf2.started;
    RbUf2Block block;
    RbUf2Status status = rb_uf2_session_feed(&drive->uf2, in, &block);
    if (status == RB_UF2_IGNORED) {
        return;
    }
    if (status == RB_UF2_ERROR) {
        report_error(drive, "E: malformed or out-of-range UF2 block");
        return;
    }
    if (!was_started && drive->cb.on_session_start != NULL) {
        drive->cb.on_session_start(drive->cb.ctx, target, block.num_blocks);
    }

    if (drive->cb.write_chunk != NULL &&
        !drive->cb.write_chunk(drive->cb.ctx, target, block.target_addr, block.data,
                               block.payload_size)) {
        report_error(drive, "E: eMMC write failed");
        return;
    }
    uint32_t end = block.target_addr + block.payload_size;
    if (end > drive->total_bytes) {
        drive->total_bytes = end;
    }

    if (status == RB_UF2_COMPLETE) {
        if (drive->cb.on_complete != NULL &&
            !drive->cb.on_complete(drive->cb.ctx, target, drive->total_bytes)) {
            report_error(drive, "E: image verify failed");
            return;
        }
        drive->completed = true;
    }
}
