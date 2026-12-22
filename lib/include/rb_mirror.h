/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_MIRROR_H
#define RB_MIRROR_H

#include "rippl_boot/boot_abi.h"

#include <stdbool.h>
#include <stdint.h>

/*
 * A mirror is a pair of areas holding the same image: firmware Slot A and Slot B in the user
 * area, or recovery Copy A and Copy B in boot0. Stage 2 boots A, falling back to B.
 *
 * Rules kept by this library:
 * - An update writes an invalid side first, otherwise B, then copies the written side over the
 *   other one. A valid A therefore stays bootable until B holds a verified copy of the new image.
 * - A side is written header last, behind a wiped header: Stage 2 boots a firmware slot on its
 *   header and boot range alone, so a side must not look bootable before all of it is there.
 * - Repair copies the only valid side over the invalid one. When both are valid but differ, B is
 *   the newer one (it is written first), so B is copied over A.
 * - Nothing is written while either side reads with an error: a side that cannot be read may still
 *   be the only good copy.
 */

#define RB_MIRROR_TAG_INVALID "invalid"
#define RB_MIRROR_TAG_UNNAMED "unnamed"

enum {
    RB_MIRROR_CHECK_ATTEMPTS = 2u
};

typedef enum RbMirrorKind {
    RB_MIRROR_FIRMWARE = 0,
    RB_MIRROR_RECOVERY = 1
} RbMirrorKind;

typedef enum RbMirrorSideId {
    RB_MIRROR_SIDE_A = 0,
    RB_MIRROR_SIDE_B = 1,
    RB_MIRROR_SIDES = 2
} RbMirrorSideId;

/* Why a side is not valid. MISSING is only produced by Stage 2 (no region for the slot). */
typedef enum RbMirrorFail {
    RB_MIRROR_FAIL_NONE = BOOT_HANDOFF_REASON_NONE,
    RB_MIRROR_FAIL_MISSING = BOOT_HANDOFF_REASON_MISSING,
    RB_MIRROR_FAIL_READ = BOOT_HANDOFF_REASON_READ,
    RB_MIRROR_FAIL_HEADER = BOOT_HANDOFF_REASON_HEADER,
    RB_MIRROR_FAIL_CRC = BOOT_HANDOFF_REASON_CRC,
    RB_MIRROR_FAIL_WRITE = 0xFu /* a copy's write failed; never a Stage 2 handoff reason */
} RbMirrorFail;

typedef struct RbMirrorIo {
    void *ctx;
    uint16_t model_id;
    bool (*read)(void *ctx, uint32_t lba, void *buf);
    bool (*write)(void *ctx, uint32_t lba, const void *buf);
    void (*poll)(void *ctx); /* optional; called between sectors of long reads and copies */
    /*
     * Optional: read count consecutive sectors in one go into run_buf (run_sectors long). A check
     * reads the image body in such runs; a check that fails that way is done again sector by
     * sector, so a fault in the run path costs time, never a good copy.
     */
    bool (*read_run)(void *ctx, uint32_t lba, uint32_t count, void *buf);
    uint8_t *run_buf;
    uint32_t run_sectors;
} RbMirrorIo;

typedef struct RbMirrorSide {
    uint32_t lba;
    uint32_t max_bytes;
} RbMirrorSide;

typedef struct RbMirrorState {
    bool valid;
    RbMirrorFail fail;
    uint32_t sectors;
    uint32_t header_crc32;
    uint32_t body_crc32;
    char tag[BOOT_BUILD_TAG_BYTES]; /* build tag, or RB_MIRROR_TAG_INVALID */
    bool run_fallback; /* valid, but only sector by sector: the check in runs had failed */
} RbMirrorState;

typedef enum RbMirrorPlan {
    RB_MIRROR_IN_SYNC = 0,
    RB_MIRROR_SYNC_B_TO_A,
    RB_MIRROR_SYNC_A_TO_B,
    RB_MIRROR_NO_VALID,
    RB_MIRROR_READ_ERROR
} RbMirrorPlan;

typedef struct RbMirrorReport {
    RbMirrorState before[RB_MIRROR_SIDES];
    RbMirrorPlan plan;
    RbMirrorState after; /* state of the side written by the repair */
} RbMirrorReport;

/* Check one side: header, then the body CRC, in runs when the io offers them. A check that fails
 * in runs (bad CRC or read error) is done again sector by sector, and a read error there is
 * retried once more before it counts. run_fallback says the runs failed and single sectors
 * passed. */
void rb_mirror_check(const RbMirrorIo *io, RbMirrorKind kind, RbMirrorSide side, uint8_t *buf,
                     RbMirrorState *out);

/* Decide what a repair should do with sides in states a and b. */
RbMirrorPlan rb_mirror_plan(const RbMirrorState *a, const RbMirrorState *b);

/* Pick the side an update writes first. Returns false, writing nothing, on a read error. */
bool rb_mirror_first_write(const RbMirrorState *a, const RbMirrorState *b, RbMirrorSideId *first);

/* What rb_mirror_repair() is doing with a side when it calls on_side, for the caller to report. */
typedef enum RbMirrorStep {
    RB_MIRROR_STEP_CHECK = 0, /* the side's check starts; state is NULL */
    RB_MIRROR_STEP_CHECKED,   /* the check is done; state is its result */
    RB_MIRROR_STEP_COPY       /* it is about to be copied over; state is what it held */
} RbMirrorStep;

typedef void (*RbMirrorSideFn)(RbMirrorSideId side, RbMirrorStep step,
                               const RbMirrorState *state);

/* Check both sides, A then B, and carry out rb_mirror_plan. on_side may be NULL. Returns true
 * when both sides hold the same valid image afterwards. */
bool rb_mirror_repair(const RbMirrorIo *io, RbMirrorKind kind,
                      const RbMirrorSide sides[RB_MIRROR_SIDES], uint8_t *buf,
                      RbMirrorReport *report, RbMirrorSideFn on_side);

/* Called by rb_mirror_complete_update() between its two steps. Return false to stop there. */
typedef bool (*RbMirrorVerifiedFn)(const RbMirrorState *written_state);

/* After an update streamed into side `written`: verify it, then copy it over the other side and
 * verify that. `verified` (may be NULL) is called once the written side has verified, before the
 * copy starts; it is not called when that side is not valid. Returns true when both sides hold
 * the new image. */
bool rb_mirror_complete_update(const RbMirrorIo *io, RbMirrorKind kind,
                               const RbMirrorSide sides[RB_MIRROR_SIDES], RbMirrorSideId written,
                               uint8_t *buf, RbMirrorState *written_state,
                               RbMirrorState *other_state, RbMirrorVerifiedFn verified);

/* Copy the image described by src_state from src to dst, its header sector last, then verify
 * dst against it. */
bool rb_mirror_copy(const RbMirrorIo *io, RbMirrorKind kind, RbMirrorSide src,
                    const RbMirrorState *src_state, RbMirrorSide dst, uint8_t *buf,
                    RbMirrorState *dst_out);

#endif
