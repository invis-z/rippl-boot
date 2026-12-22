/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "rb_mirror.h"

#include "rb_crc.h"
#include "rb_image.h"

#include <stddef.h>
#include <string.h>

static void poll_io(const RbMirrorIo *io)
{
    if (io->poll != NULL) {
        io->poll(io->ctx);
    }
}

static void set_tag(RbMirrorState *out, const char *tag)
{
    memcpy(out->tag, tag, BOOT_BUILD_TAG_BYTES);
    out->tag[BOOT_BUILD_TAG_BYTES - 1u] = '\0';
    if (out->tag[0] == '\0') {
        memcpy(out->tag, RB_MIRROR_TAG_UNNAMED, sizeof(RB_MIRROR_TAG_UNNAMED));
    }
}

static void reset_state(RbMirrorState *out)
{
    memset(out, 0, sizeof(*out));
    memcpy(out->tag, RB_MIRROR_TAG_INVALID, sizeof(RB_MIRROR_TAG_INVALID));
    out->fail = RB_MIRROR_FAIL_READ;
}

static bool has_runs(const RbMirrorIo *io)
{
    return io->read_run != NULL && io->run_buf != NULL && io->run_sectors > 1u;
}

/*
 * CRC a chunk of the body that starts `done` bytes into it. A firmware image's boot range is the
 * body's first boot_bytes, so its CRC is this same running CRC as it stands at that point:
 * *boot_crc takes it when the chunk reaches there.
 */
static uint32_t crc_body_chunk(uint32_t crc, const uint8_t *data, uint32_t chunk, uint32_t done,
                               uint32_t boot_bytes, uint32_t *boot_crc)
{
    if (done < boot_bytes && boot_bytes - done <= chunk) {
        uint32_t head = boot_bytes - done;
        crc = rb_crc32_ieee_update_fast(crc, data, head);
        *boot_crc = crc;
        return rb_crc32_ieee_update_fast(crc, data + head, chunk - head);
    }
    return rb_crc32_ieee_update_fast(crc, data, chunk);
}

/* One pass over a side. *ran_runs is set once a read in runs has been tried. */
static void check_once(const RbMirrorIo *io, RbMirrorKind kind, RbMirrorSide side, uint8_t *buf,
                       bool runs, bool *ran_runs, RbMirrorState *out)
{
    reset_state(out);
    if (!io->read(io->ctx, side.lba, buf)) {
        return;
    }
    out->fail = RB_MIRROR_FAIL_HEADER;
    uint32_t body_bytes = 0u;
    uint32_t expected_crc = 0u;
    uint32_t boot_bytes = 0u; /* firmware only: the part of the body Stage 2 loads and checks */
    uint32_t expected_boot_crc = 0u;
    uint32_t header_crc = 0u;
    char tag[BOOT_BUILD_TAG_BYTES];
    if (kind == RB_MIRROR_FIRMWARE) {
        BootImageHeader hdr;
        memcpy(&hdr, buf, sizeof(hdr));
        if (!rb_image_header_valid(&hdr, io->model_id, side.max_bytes)) {
            return;
        }
        body_bytes = hdr.image_size - BOOT_SECTOR_SIZE;
        expected_crc = hdr.body_crc32;
        boot_bytes = hdr.boot_size - BOOT_SECTOR_SIZE;
        expected_boot_crc = hdr.boot_crc32;
        header_crc = hdr.header_crc32;
        memcpy(tag, hdr.build_tag, sizeof(tag));
    } else {
        BootRecoveryHeader hdr;
        memcpy(&hdr, buf, sizeof(hdr));
        if (!rb_recovery_header_valid(&hdr, io->model_id, side.max_bytes)) {
            return;
        }
        body_bytes = hdr.body_size;
        expected_crc = hdr.body_crc32;
        header_crc = hdr.header_crc32;
        memcpy(tag, hdr.build_tag, sizeof(tag));
    }

    uint32_t crc = 0xFFFFFFFFu;
    uint32_t boot_crc = 0xFFFFFFFFu;
    uint32_t remaining = body_bytes;
    uint32_t lba = side.lba + 1u;
    while (remaining > 0u) {
        poll_io(io);
        uint32_t sectors = (remaining + BOOT_SECTOR_SIZE - 1u) / BOOT_SECTOR_SIZE;
        uint32_t count = runs ? (sectors < io->run_sectors ? sectors : io->run_sectors) : 1u;
        uint8_t *data = runs ? io->run_buf : buf;
        bool read;
        if (count > 1u) {
            *ran_runs = true;
            read = io->read_run(io->ctx, lba, count, data);
        } else {
            read = io->read(io->ctx, lba, data); /* a last sector alone needs no run */
        }
        if (!read) {
            out->fail = RB_MIRROR_FAIL_READ;
            return;
        }
        uint32_t span = count * BOOT_SECTOR_SIZE;
        uint32_t chunk = remaining < span ? remaining : span;
        crc = crc_body_chunk(crc, data, chunk, body_bytes - remaining, boot_bytes, &boot_crc);
        remaining -= chunk;
        lba += count;
    }
    /* A wrong boot_crc32 would pass here and then fail in Stage 2 at every boot. */
    if ((~crc) != expected_crc || (boot_bytes != 0u && (~boot_crc) != expected_boot_crc)) {
        out->fail = RB_MIRROR_FAIL_CRC;
        return;
    }
    out->valid = true;
    out->fail = RB_MIRROR_FAIL_NONE;
    out->sectors = 1u + (body_bytes + BOOT_SECTOR_SIZE - 1u) / BOOT_SECTOR_SIZE;
    out->header_crc32 = header_crc;
    out->body_crc32 = expected_crc;
    set_tag(out, tag);
}

void rb_mirror_check(const RbMirrorIo *io, RbMirrorKind kind, RbMirrorSide side, uint8_t *buf,
                     RbMirrorState *out)
{
    bool ran_runs = false;
    if (has_runs(io)) {
        check_once(io, kind, side, buf, true, &ran_runs, out);
        if (out->valid || out->fail == RB_MIRROR_FAIL_HEADER) {
            return;
        }
    }
    for (uint32_t attempt = 0u; attempt < RB_MIRROR_CHECK_ATTEMPTS; attempt++) {
        check_once(io, kind, side, buf, false, NULL, out);
        if (out->fail != RB_MIRROR_FAIL_READ) {
            break;
        }
    }
    /* Not when the pass in runs stopped before any run was read, as at a failed header read. */
    out->run_fallback = out->valid && ran_runs;
}

static bool same_image(const RbMirrorState *a, const RbMirrorState *b)
{
    return a->sectors == b->sectors && a->header_crc32 == b->header_crc32 &&
           a->body_crc32 == b->body_crc32 && memcmp(a->tag, b->tag, BOOT_BUILD_TAG_BYTES) == 0;
}

RbMirrorPlan rb_mirror_plan(const RbMirrorState *a, const RbMirrorState *b)
{
    if (a->fail == RB_MIRROR_FAIL_READ || b->fail == RB_MIRROR_FAIL_READ) {
        return RB_MIRROR_READ_ERROR;
    }
    if (a->valid && b->valid) {
        return same_image(a, b) ? RB_MIRROR_IN_SYNC : RB_MIRROR_SYNC_B_TO_A;
    }
    if (b->valid) {
        return RB_MIRROR_SYNC_B_TO_A;
    }
    if (a->valid) {
        return RB_MIRROR_SYNC_A_TO_B;
    }
    return RB_MIRROR_NO_VALID;
}

bool rb_mirror_first_write(const RbMirrorState *a, const RbMirrorState *b, RbMirrorSideId *first)
{
    if (a->fail == RB_MIRROR_FAIL_READ || b->fail == RB_MIRROR_FAIL_READ) {
        return false;
    }
    *first = (!a->valid && b->valid) ? RB_MIRROR_SIDE_A : RB_MIRROR_SIDE_B;
    return true;
}

bool rb_mirror_copy(const RbMirrorIo *io, RbMirrorKind kind, RbMirrorSide src,
                    const RbMirrorState *src_state, RbMirrorSide dst, uint8_t *buf,
                    RbMirrorState *dst_out)
{
    reset_state(dst_out);
    if (!src_state->valid || src_state->sectors == 0u ||
        (uint64_t)src_state->sectors * BOOT_SECTOR_SIZE > dst.max_bytes) {
        return false;
    }
    /*
     * The header sector goes last. Stage 2 boots a firmware slot on its header and boot range
     * alone, so a copy that stopped after those would leave a slot that boots with part of its
     * payload missing. Wiping the header first keeps the side invalid until it is whole.
     */
    memset(buf, 0, BOOT_SECTOR_SIZE);
    if (!io->write(io->ctx, dst.lba, buf)) {
        dst_out->fail = RB_MIRROR_FAIL_WRITE;
        return false;
    }
    for (uint32_t i = 0u; i < src_state->sectors; i++) {
        uint32_t s = (i + 1u) % src_state->sectors; /* 1, 2, ... and then the header, 0 */
        poll_io(io);
        if (!io->read(io->ctx, src.lba + s, buf)) {
            return false; /* dst_out stays "read error" */
        }
        if (!io->write(io->ctx, dst.lba + s, buf)) {
            dst_out->fail = RB_MIRROR_FAIL_WRITE;
            return false;
        }
    }
    rb_mirror_check(io, kind, dst, buf, dst_out);
    return dst_out->valid && same_image(src_state, dst_out);
}

bool rb_mirror_repair(const RbMirrorIo *io, RbMirrorKind kind,
                      const RbMirrorSide sides[RB_MIRROR_SIDES], uint8_t *buf,
                      RbMirrorReport *report, RbMirrorSideFn on_side)
{
    memset(report, 0, sizeof(*report));
    for (uint32_t i = 0u; i < RB_MIRROR_SIDES; i++) {
        if (on_side != NULL) {
            on_side((RbMirrorSideId)i, RB_MIRROR_STEP_CHECK, NULL);
        }
        rb_mirror_check(io, kind, sides[i], buf, &report->before[i]);
        if (on_side != NULL) {
            on_side((RbMirrorSideId)i, RB_MIRROR_STEP_CHECKED, &report->before[i]);
        }
    }
    report->plan =
        rb_mirror_plan(&report->before[RB_MIRROR_SIDE_A], &report->before[RB_MIRROR_SIDE_B]);
    if (report->plan == RB_MIRROR_IN_SYNC) {
        report->after = report->before[RB_MIRROR_SIDE_A];
        return true;
    }
    if (report->plan != RB_MIRROR_SYNC_B_TO_A && report->plan != RB_MIRROR_SYNC_A_TO_B) {
        return false;
    }
    RbMirrorSideId src =
        report->plan == RB_MIRROR_SYNC_B_TO_A ? RB_MIRROR_SIDE_B : RB_MIRROR_SIDE_A;
    RbMirrorSideId dst = src == RB_MIRROR_SIDE_A ? RB_MIRROR_SIDE_B : RB_MIRROR_SIDE_A;
    if (on_side != NULL) {
        on_side(dst, RB_MIRROR_STEP_COPY, &report->before[dst]);
    }
    return rb_mirror_copy(io, kind, sides[src], &report->before[src], sides[dst], buf,
                          &report->after);
}

bool rb_mirror_complete_update(const RbMirrorIo *io, RbMirrorKind kind,
                               const RbMirrorSide sides[RB_MIRROR_SIDES], RbMirrorSideId written,
                               uint8_t *buf, RbMirrorState *written_state,
                               RbMirrorState *other_state, RbMirrorVerifiedFn verified)
{
    RbMirrorSideId other = written == RB_MIRROR_SIDE_A ? RB_MIRROR_SIDE_B : RB_MIRROR_SIDE_A;
    reset_state(other_state);
    rb_mirror_check(io, kind, sides[written], buf, written_state);
    if (!written_state->valid) {
        return false;
    }
    if (verified != NULL && !verified(written_state)) {
        return false;
    }
    return rb_mirror_copy(io, kind, sides[written], written_state, sides[other], buf, other_state);
}
