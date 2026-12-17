# SPDX-License-Identifier: GPL-2.0-or-later
"""RKNanoD ID block layout and magics shared by the rippl-boot host tools and tests.

The C copies live in include/rippl_boot/boot_abi.h and lib/include/rb_idb.h;
tests/py/test_c_constants.py checks that both agree.
"""

SECTOR_SIZE = 512

# Where the boot ROM looks for ID block copies in the eMMC user area.
IDB_FIRST_SECTOR = 0x40
IDB_STRIDE_SECTORS = 0x400
IDB_COPIES = 5
IDB_RESERVED_END_SECTOR = 0x2000  # LBA 0..0x1FFF: the 4 MiB boot area
BOOTAREA_SECTORS = IDB_RESERVED_END_SECTOR
BOOTAREA_BYTES = BOOTAREA_SECTORS * SECTOR_SIZE

# Sector +0 (the header): raw magic on disk, plain magic once RC4-unscrambled.
IDB_RAW_MAGIC = 0xFCDC8C3B
IDB_PLAIN_MAGIC = 0x0FF0AA55
IDB_STAGE_TAG = b"RK26"  # last 4 bytes of every stage

# Header field offsets (in the unscrambled header sector).
HDR_FLAGS_OFFSET = 0x08         # bit 0 clear: stage sectors are RC4-scrambled
HDR_STAGE2_OFFSET = 0x38        # (first sector, sector count) of Stage 2
HDR_STAGE1_OFFSET = 0x40        # (first sector, sector count) of Stage 1
HDR_STAGE1_DUP_OFFSET = 0x48    # (first sector, sector count) of the optional Stage 1 copy
HDR_SECTOR_CRC16_OFFSET = 0x50  # stock: eight CRC-16s over on-disk sectors +4..+11
HEADER_CRC_OFFSET = 0x50        # rippl: "RBC1" marker, then CRC-32 (overlays the CRC-16s)
HEADER_CRC_SPAN = 0x50          # rippl header CRC covers header bytes [0, 0x50)
HEADER_CRC_MAGIC = 0x31434252   # "RBC1"

# Stock FiiO ID block copy: 53 sectors.
STOCK_COPY_SECTORS = 53
STOCK_COPY_BYTES = STOCK_COPY_SECTORS * SECTOR_SIZE

# Compact rippl-boot ID block copy: header +0, Stage 1 +1, Stage 2 +2..+33 (34 sectors).
RIPPL_STAGE1_SECTOR = 1
RIPPL_STAGE1_SECTORS = 1
RIPPL_STAGE2_SECTOR = 2
RIPPL_STAGE2_SECTORS = 32
RIPPL_COPY_SECTORS = RIPPL_STAGE2_SECTOR + RIPPL_STAGE2_SECTORS
RIPPL_COPY_BYTES = RIPPL_COPY_SECTORS * SECTOR_SIZE
RIPPL_STAGE1_MAX_BYTES = RIPPL_STAGE1_SECTORS * SECTOR_SIZE - len(IDB_STAGE_TAG)
RIPPL_STAGE2_MAX_BYTES = RIPPL_STAGE2_SECTORS * SECTOR_SIZE - len(IDB_STAGE_TAG)

# BootStage2Header (magic, body_size, body_crc32) right after the Stage 2 vector table.
STAGE2_HEADER_OFFSET = 0x40
STAGE2_MAGIC = 0x32534252  # "RBS2"
