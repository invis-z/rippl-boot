/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_UF2_H
#define RB_UF2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RB_UF2_MAGIC_START0 0x0A324655u
#define RB_UF2_MAGIC_START1 0x9E5D5157u
#define RB_UF2_MAGIC_END 0x0AB16F30u

enum {
    RB_UF2_BLOCK_BYTES = 512u,
    RB_UF2_MAX_PAYLOAD_BYTES = 476u,
    RB_UF2_PAYLOAD_BYTES = 256u, /* every block but the last carries exactly this */
    RB_UF2_FLAG_NOT_MAIN_FLASH = 0x00000001u,
    RB_UF2_FLAG_FILE_CONTAINER = 0x00001000u,
    RB_UF2_FLAG_FAMILY_ID = 0x00002000u,
    RB_UF2_MAX_BLOCKS = 139264u, /* 34 MiB at 256 bytes/block, more than a 30 MiB slot */
    RB_UF2_BITMAP_BYTES = RB_UF2_MAX_BLOCKS / 8u
};

typedef struct RbUf2Block {
    uint32_t flags;
    uint32_t target_addr;
    uint32_t payload_size;
    uint32_t block_no;
    uint32_t num_blocks;
    uint32_t family_id;
    const uint8_t *data;
} RbUf2Block;

typedef enum RbUf2Status {
    /* Non-UF2 sector, NOT_MAIN_FLASH or FILE_CONTAINER block, missing or wrong family ID, or
     * any block after the transfer completed */
    RB_UF2_IGNORED = 0,
    RB_UF2_ACCEPTED = 1, /* Valid block stored/tracked, more blocks remaining */
    RB_UF2_COMPLETE = 2, /* All blocks received (0..num_blocks-1) */
    RB_UF2_ERROR = 3     /* Malformed block: block n not at n * 256, wrong payload size,
                          * out of bounds, or a num_blocks mismatch */
} RbUf2Status;

typedef struct RbUf2Session {
    uint32_t family_id;
    uint32_t max_bytes;
    uint32_t num_blocks;
    uint32_t received;
    bool started;
    uint8_t bitmap[RB_UF2_BITMAP_BYTES];
} RbUf2Session;

/* Parse a raw 512-byte sector into a UF2 block. Returns false if UF2 magics fail. */
bool rb_uf2_parse(const uint8_t raw[RB_UF2_BLOCK_BYTES], RbUf2Block *out);

/* Initialise a UF2 receive session accepting only expected_family up to max_bytes. */
void rb_uf2_session_init(RbUf2Session *session, uint32_t expected_family, uint32_t max_bytes);

/* Feed one 512-byte sector. On RB_UF2_ACCEPTED or RB_UF2_COMPLETE, parsed holds the payload. */
RbUf2Status rb_uf2_session_feed(RbUf2Session *session, const uint8_t raw[RB_UF2_BLOCK_BYTES],
                                RbUf2Block *parsed);

#endif
