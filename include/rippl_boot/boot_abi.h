/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RIPPL_BOOT_ABI_H
#define RIPPL_BOOT_ABI_H

#include <stdint.h>

enum {
    BOOT_SECTOR_SIZE = 512u,
    BOOT_ERASE_GROUP_SECTORS = 1024u, /* 512 KiB eMMC HC_ERASE_GRP_SIZE */

    /* RKNanoD boot ROM and hardware handoff constants */
    BOOT_ROM_LOAD_ADDR = 0x03000000u,
    BOOT_ROM_MASKROM_ADDR = 0x0816u,
    BOOT_MASKROM_MAX_CODE_BYTES = 65533u, /* ROM maskrom download limit (65,535 with CRC-16) */
    BOOT_PMU_HANDOFF_REG = 0x5002004Cu,
    BOOT_PMU_MAGIC_UPDATE = 0x5255u, /* "RU": firmware asks Stage 2 for recovery (stock uses
                                         0x18CF / 0x18DF) */

    /* User-area ID block constants (fixed by the RKNanoD boot ROM) */
    BOOT_IDB_FIRST_SECTOR = 0x40u,
    BOOT_IDB_STRIDE_SECTORS = 0x400u,
    BOOT_IDB_COPIES = 5u,
    BOOT_IDB_COPY_SECTORS = 53u, /* stock copy size; each rippl copy is zero-padded to this */
    BOOT_IDB_RESERVED_END_SECTOR = 0x2000u,

    /* eMMC boot0 layout (boot1 is the firmware's): recovery Copy A and Copy B, 512 KiB each, the
     * info record copies A and B (one sector used of each 512 KiB area), then the 1 MiB session
     * log. All erase-group aligned. */
    BOOT0_COPY_A_SECTOR = 0x0000u,
    BOOT0_COPY_B_SECTOR = 0x0400u,
    BOOT0_COPY_SECTORS = 0x0400u,
    BOOT0_COPY_BYTES = BOOT0_COPY_SECTORS * BOOT_SECTOR_SIZE,
    BOOT0_INFO_A_SECTOR = 0x0800u,
    BOOT0_INFO_B_SECTOR = 0x0C00u,
    BOOT0_LOG_SECTOR = 0x1000u,
    BOOT0_LOG_SECTORS = 0x0800u,

    /* Hardware SRAM boundaries for image load validation (RKNanoD Core 0) */
    BOOT_CORE0_RAM_START = 0x03000000u,
    BOOT_STAGE2_RAM_START = 0x03098000u, /* [0x03098000..0x030A0000) reserved for Stage 2 */
    BOOT_CORE0_RAM_END = 0x030A0000u,

    /* Record limits & versions */
    BOOT_ABI_VERSION = 1u,
    BOOT_MAX_REGIONS = 8u,
    BOOT_MAX_SEGMENTS = 4u,
    BOOT_BUILD_TAG_BYTES = 16u,
    BOOT_LOG_LINE_MAX = 45u,
    BOOT_LOG_LAST_ERROR_BYTES = 48u,

    /* Model identifiers */
    BOOT_MODEL_ECHO_8GB = 1u,
    BOOT_MODEL_ECHO_512MB = 2u,

    /* Region types in BootInfoRecord (NONE is never valid in a record) */
    BOOT_REGION_NONE = 0u,
    BOOT_REGION_SLOT_A = 1u,
    BOOT_REGION_SLOT_B = 2u,
    BOOT_REGION_VOLUME = 3u,

    /* Recovery session log status values */
    BOOT_LOG_STATUS_RUNNING = 0u,
    BOOT_LOG_STATUS_OK = 1u,
    BOOT_LOG_STATUS_FAILED = 2u,

    /* Stage 2 -> firmware handoff: why Slot A could not be booted (r0 bits 11:8) */
    BOOT_HANDOFF_REASON_NONE = 0u,
    BOOT_HANDOFF_REASON_MISSING = 1u,
    BOOT_HANDOFF_REASON_READ = 2u,
    BOOT_HANDOFF_REASON_HEADER = 3u,
    BOOT_HANDOFF_REASON_CRC = 4u
};

/*
 * Stage 2 enters the firmware with
 *   r0 = BOOT_HANDOFF_MAGIC | [SLOT_B] | [FALLBACK] | (Slot A reason << BOOT_HANDOFF_REASON_SHIFT)
 *   r1 = body_crc32 of the booted image (lets the firmware reject a stale or garbage r0).
 * FALLBACK is set exactly when Slot B was booted, because Slot A is always tried first.
 * The masks are for the firmware reading the word.
 */
#define BOOT_HANDOFF_MAGIC 0x52480000u /* "RH" in the top half */
#define BOOT_HANDOFF_MAGIC_MASK 0xFFFF0000u
#define BOOT_HANDOFF_SLOT_B 0x00000001u
#define BOOT_HANDOFF_FALLBACK 0x00000002u
#define BOOT_HANDOFF_REASON_SHIFT 8u
#define BOOT_HANDOFF_REASON_MASK 0x00000F00u

/*
 * Stage 2 enters recovery with r0 = BOOT_RECOVERY_HANDOFF_MAGIC | reason and r1 = 0.
 * Recovery opens its UF2 drive straight away for BOOT_RECOVERY_HANDOFF_FIRMWARE_ASKED and
 * shows its menu for any other r0, including 0 from an older Stage 2 or a RAM-run wrapper.
 */
#define BOOT_RECOVERY_HANDOFF_MAGIC 0x52520000u /* "RR" in the top half */
#define BOOT_RECOVERY_HANDOFF_MENU_KEY 0x00000001u
#define BOOT_RECOVERY_HANDOFF_FIRMWARE_ASKED 0x00000002u
#define BOOT_RECOVERY_HANDOFF_NO_FIRMWARE 0x00000003u

/* Random 32-bit UF2 family IDs (model- and kind-specific; collision-checked) */
#define BOOT_UF2_FAMILY_8GB_FIRMWARE 0xA7BA167Bu
#define BOOT_UF2_FAMILY_8GB_RECOVERY 0xA89FD6E9u
#define BOOT_UF2_FAMILY_8GB_BOOTLOADER 0xA29F2831u
#define BOOT_UF2_FAMILY_8GB_REVERTER 0x82406606u
#define BOOT_UF2_FAMILY_512MB_FIRMWARE 0x86E2C541u
#define BOOT_UF2_FAMILY_512MB_RECOVERY 0x2F920C60u
#define BOOT_UF2_FAMILY_512MB_BOOTLOADER 0xFD643CFFu
#define BOOT_UF2_FAMILY_512MB_REVERTER 0x44B47222u

/* Little-endian 4-byte ASCII magics */
#define BOOT_INFO_MAGIC 0x4E494252u     /* "RBIN" */
#define BOOT_LOG_MAGIC 0x474C4252u      /* "RBLG" */
#define BOOT_IMAGE_MAGIC 0x57464252u    /* "RBFW" */
#define BOOT_RECOVERY_MAGIC 0x43524252u /* "RBRC" */
#define BOOT_STAGE2_MAGIC 0x32534252u   /* "RBS2" */

typedef struct BootRegion {
    uint32_t type;
    uint32_t flags; /* reserved: write 0, ignored */
    uint32_t start_lba;
    uint32_t sector_count;
} BootRegion;

typedef struct BootInfoRecord {
    uint32_t magic;
    uint16_t version;
    uint16_t model_id;
    uint32_t sequence;
    uint32_t sec_count;
    uint8_t reserved0; /* formerly active_slot: write 0, ignored */
    uint8_t region_count;
    uint16_t flags; /* reserved: write 0, ignored */
    BootRegion regions[BOOT_MAX_REGIONS];
    uint8_t reserved[BOOT_SECTOR_SIZE - 24u - BOOT_MAX_REGIONS * sizeof(BootRegion)];
    uint32_t crc32;
} BootInfoRecord;

typedef struct BootLogHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t status;
    uint32_t session_id;
    uint32_t byte_length;
    uint32_t body_crc32;
    char last_error[BOOT_LOG_LAST_ERROR_BYTES];
    uint8_t reserved[BOOT_SECTOR_SIZE - 24u - BOOT_LOG_LAST_ERROR_BYTES];
    uint32_t header_crc32;
} BootLogHeader;

typedef struct BootImageSegment {
    uint32_t file_offset;
    uint32_t load_addr;
    uint32_t file_size;
    uint32_t mem_size;
} BootImageSegment;

typedef struct BootImageHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t model_id;
    uint32_t flags;
    char build_tag[BOOT_BUILD_TAG_BYTES];
    uint32_t entry_sp;
    uint32_t entry_pc;
    uint32_t segment_count;
    uint32_t image_size; /* whole image, header included: what recovery installs and mirrors */
    uint32_t body_crc32; /* CRC-32 of [512, image_size) */
    BootImageSegment segments[BOOT_MAX_SEGMENTS];
    uint32_t boot_size;  /* [512, boot_size) holds every loaded segment; Stage 2 reads only that */
    uint32_t boot_crc32; /* CRC-32 of [512, boot_size), checked by Stage 2 at every boot */
    uint8_t reserved[BOOT_SECTOR_SIZE - 60u - BOOT_MAX_SEGMENTS * sizeof(BootImageSegment)];
    uint32_t header_crc32;
} BootImageHeader;

typedef struct BootRecoveryHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t model_id;
    char build_tag[BOOT_BUILD_TAG_BYTES];
    uint32_t load_addr;
    uint32_t entry_sp;
    uint32_t entry_pc;
    uint32_t body_size;
    uint32_t mem_size;
    uint32_t body_crc32;
    uint8_t reserved[BOOT_SECTOR_SIZE - 52u];
    uint32_t header_crc32;
} BootRecoveryHeader;

/* Embedded at offset 0x40 of Stage 2 (RB_IDB_STAGE2_HEADER_OFFSET), right after its vector table,
 * for the self-CRC check. body_crc32 covers [0, body_size) with this field counted as zero. */
typedef struct BootStage2Header {
    uint32_t magic;
    uint32_t body_size;
    uint32_t body_crc32;
} BootStage2Header;

_Static_assert(sizeof(BootInfoRecord) == BOOT_SECTOR_SIZE, "BootInfoRecord must be 512 bytes");
_Static_assert(sizeof(BootLogHeader) == BOOT_SECTOR_SIZE, "BootLogHeader must be 512 bytes");
_Static_assert(sizeof(BootImageHeader) == BOOT_SECTOR_SIZE, "BootImageHeader must be 512 bytes");
_Static_assert(sizeof(BootRecoveryHeader) == BOOT_SECTOR_SIZE,
               "BootRecoveryHeader must be 512 bytes");
_Static_assert(sizeof(BootStage2Header) == 12u, "BootStage2Header must be 12 bytes");

#endif
