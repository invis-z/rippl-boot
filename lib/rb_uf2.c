/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_uf2.h"

#include "rb_le.h"

#include <string.h>

bool rb_uf2_parse(const uint8_t raw[RB_UF2_BLOCK_BYTES], RbUf2Block *out)
{
    if (raw == NULL || out == NULL) {
        return false;
    }
    uint32_t m0 = rb_read_le32(raw + 0u);
    uint32_t m1 = rb_read_le32(raw + 4u);
    uint32_t mend = rb_read_le32(raw + 508u);
    if (m0 != RB_UF2_MAGIC_START0 || m1 != RB_UF2_MAGIC_START1 || mend != RB_UF2_MAGIC_END) {
        return false;
    }
    out->flags = rb_read_le32(raw + 8u);
    out->target_addr = rb_read_le32(raw + 12u);
    out->payload_size = rb_read_le32(raw + 16u);
    out->block_no = rb_read_le32(raw + 20u);
    out->num_blocks = rb_read_le32(raw + 24u);
    out->family_id = rb_read_le32(raw + 28u);
    out->data = raw + 32u;
    return true;
}

void rb_uf2_session_init(RbUf2Session *session, uint32_t expected_family, uint32_t max_bytes)
{
    session->family_id = expected_family;
    session->max_bytes = max_bytes;
    session->num_blocks = 0u;
    session->received = 0u;
    session->started = false;
    memset(session->bitmap, 0, sizeof(session->bitmap));
}

RbUf2Status rb_uf2_session_feed(RbUf2Session *session, const uint8_t raw[RB_UF2_BLOCK_BYTES],
                                RbUf2Block *parsed)
{
    if (session == NULL) {
        return RB_UF2_ERROR;
    }
    if (session->started && session->received == session->num_blocks) {
        return RB_UF2_IGNORED;
    }
    RbUf2Block block;
    if (!rb_uf2_parse(raw, &block)) {
        return RB_UF2_IGNORED;
    }
    if ((block.flags & (RB_UF2_FLAG_NOT_MAIN_FLASH | RB_UF2_FLAG_FILE_CONTAINER)) != 0u) {
        return RB_UF2_IGNORED;
    }
    if ((block.flags & RB_UF2_FLAG_FAMILY_ID) == 0u || block.family_id != session->family_id) {
        return RB_UF2_IGNORED;
    }
    if (block.num_blocks == 0u || block.num_blocks > RB_UF2_MAX_BLOCKS ||
        block.block_no >= block.num_blocks) {
        return RB_UF2_ERROR;
    }
    /*
     * Block n holds bytes [n * 256, n * 256 + 256), the last block possibly fewer, so a
     * session that has every block number has every byte up to the image size.
     */
    bool last = block.block_no == block.num_blocks - 1u;
    if (block.payload_size == 0u || block.payload_size > RB_UF2_PAYLOAD_BYTES ||
        (!last && block.payload_size != RB_UF2_PAYLOAD_BYTES)) {
        return RB_UF2_ERROR;
    }
    if (block.target_addr != block.block_no * RB_UF2_PAYLOAD_BYTES) {
        return RB_UF2_ERROR;
    }
    if (block.target_addr >= session->max_bytes ||
        block.payload_size > session->max_bytes - block.target_addr) {
        return RB_UF2_ERROR;
    }

    if (!session->started) {
        session->started = true;
        session->num_blocks = block.num_blocks;
    } else if (block.num_blocks != session->num_blocks) {
        return RB_UF2_ERROR;
    }

    uint32_t byte_idx = block.block_no >> 3;
    uint8_t bit_mask = (uint8_t)(1u << (block.block_no & 7u));
    if ((session->bitmap[byte_idx] & bit_mask) == 0u) {
        session->bitmap[byte_idx] |= bit_mask;
        session->received++;
    }

    if (parsed != NULL) {
        *parsed = block;
    }
    return session->received == session->num_blocks ? RB_UF2_COMPLETE : RB_UF2_ACCEPTED;
}
