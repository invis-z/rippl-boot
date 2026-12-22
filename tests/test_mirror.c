/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_crc.h"
#include "rb_image.h"
#include "rb_mirror.h"

#include <string.h>

enum {
    SIDE_SECTORS = 16u,
    IMAGE_SECTORS = 6u,
    BODY_BYTES = (IMAGE_SECTORS - 1u) * BOOT_SECTOR_SIZE - 100u,
    BOOT_BYTES = BOOT_SECTOR_SIZE + 88u, /* the firmware's boot range: the start of its body */
    SIDE_WRITES = IMAGE_SECTORS + 1u,    /* to write a side: its header wiped, then every sector */
    DISK_SECTORS = 2u * SIDE_SECTORS
};

typedef enum Content {
    C_EMPTY = 0,
    C_OLD,
    C_NEW,
    C_BAD,
    C_COUNT
} Content;

typedef struct Disk {
    uint8_t sec[DISK_SECTORS][BOOT_SECTOR_SIZE];
    bool dead;
    int writes_left;
    uint32_t writes;
    uint32_t first_write_lba;
    uint32_t bad_read_lba;
    int bad_reads_left;
} Disk;

typedef enum RunMode {
    RUNS_OFF = 0, /* the io offers no run reads */
    RUNS_GOOD,    /* run reads behave like single reads */
    RUNS_FAIL,    /* every run read reports an error */
    RUNS_CORRUPT  /* run reads succeed but return a flipped byte */
} RunMode;

enum {
    RUN_SECTORS = 2u /* smaller than a body, so a check takes several runs and a short tail */
};

static Disk disk;
static uint8_t scratch[BOOT_SECTOR_SIZE] __attribute__((aligned(4)));
static uint8_t run_buf[RUN_SECTORS * BOOT_SECTOR_SIZE] __attribute__((aligned(4)));
static RunMode run_mode = RUNS_OFF;
static uint32_t run_reads;
static uint32_t run_reads_of_one; /* a run asked for a single sector: a plain read should do it */

static bool disk_read(void *ctx, uint32_t lba, void *buf)
{
    (void)ctx;
    if (disk.dead || lba >= DISK_SECTORS) {
        return false;
    }
    if (lba == disk.bad_read_lba && disk.bad_reads_left != 0) {
        if (disk.bad_reads_left > 0) {
            disk.bad_reads_left--;
        }
        return false;
    }
    memcpy(buf, disk.sec[lba], BOOT_SECTOR_SIZE);
    return true;
}

static bool disk_read_run(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    run_reads++;
    if (count < 2u) {
        run_reads_of_one++;
    }
    if (run_mode == RUNS_FAIL || count > RUN_SECTORS) {
        return false;
    }
    for (uint32_t i = 0u; i < count; i++) {
        if (!disk_read(ctx, lba + i, (uint8_t *)buf + i * BOOT_SECTOR_SIZE)) {
            return false;
        }
    }
    if (run_mode == RUNS_CORRUPT) {
        ((uint8_t *)buf)[count * BOOT_SECTOR_SIZE - 1u] ^= 0x40u;
    }
    return true;
}

static bool disk_write(void *ctx, uint32_t lba, const void *buf)
{
    (void)ctx;
    if (disk.dead || lba >= DISK_SECTORS) {
        return false;
    }
    if (disk.writes_left == 0) {
        disk.dead = true;
        return false;
    }
    if (disk.writes_left > 0) {
        disk.writes_left--;
    }
    if (disk.writes == 0u) {
        disk.first_write_lba = lba;
    }
    disk.writes++;
    memcpy(disk.sec[lba], buf, BOOT_SECTOR_SIZE);
    return true;
}

static const RbMirrorSide sides[RB_MIRROR_SIDES] = {
    {.lba = 0u, .max_bytes = SIDE_SECTORS * BOOT_SECTOR_SIZE},
    {.lba = SIDE_SECTORS, .max_bytes = SIDE_SECTORS * BOOT_SECTOR_SIZE},
};

static RbMirrorIo make_io(void)
{
    RbMirrorIo io = {NULL, BOOT_MODEL_ECHO_8GB, disk_read, disk_write, NULL, NULL, NULL, 0u};
    if (run_mode != RUNS_OFF) {
        io.read_run = disk_read_run;
        io.run_buf = run_buf;
        io.run_sectors = RUN_SECTORS;
    }
    return io;
}

static void build_image(RbMirrorKind kind, const char *tag, uint8_t fill, uint32_t entry_sp,
                        uint8_t out[IMAGE_SECTORS][BOOT_SECTOR_SIZE])
{
    memset(out, 0, IMAGE_SECTORS * BOOT_SECTOR_SIZE);
    for (uint32_t i = 0u; i < BODY_BYTES; i++) {
        out[1u + i / BOOT_SECTOR_SIZE][i % BOOT_SECTOR_SIZE] = (uint8_t)(fill + i * 7u);
    }
    uint32_t crc = rb_crc32_ieee(&out[1][0], BODY_BYTES);
    if (kind == RB_MIRROR_FIRMWARE) {
        BootImageHeader hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.magic = BOOT_IMAGE_MAGIC;
        hdr.version = BOOT_ABI_VERSION;
        hdr.model_id = BOOT_MODEL_ECHO_8GB;
        memcpy(hdr.build_tag, tag, strlen(tag));
        hdr.entry_sp = entry_sp;
        hdr.entry_pc = 0x03050001u;
        hdr.segment_count = 1u;
        /* Stage 2 loads and checks the boot range only; the rest is payload it never reads. */
        hdr.segments[0] = (BootImageSegment){BOOT_SECTOR_SIZE, 0x03050000u, BOOT_BYTES, BOOT_BYTES};
        hdr.image_size = BOOT_SECTOR_SIZE + BODY_BYTES;
        hdr.body_crc32 = crc;
        hdr.boot_size = BOOT_SECTOR_SIZE + BOOT_BYTES;
        hdr.boot_crc32 = rb_crc32_ieee(&out[1][0], BOOT_BYTES);
        rb_image_header_seal(&hdr);
        memcpy(out[0], &hdr, sizeof(hdr));
    } else {
        BootRecoveryHeader hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.magic = BOOT_RECOVERY_MAGIC;
        hdr.version = BOOT_ABI_VERSION;
        hdr.model_id = BOOT_MODEL_ECHO_8GB;
        memcpy(hdr.build_tag, tag, strlen(tag));
        hdr.load_addr = 0x03050000u;
        hdr.entry_sp = entry_sp;
        hdr.entry_pc = 0x03050001u;
        hdr.body_size = BODY_BYTES;
        hdr.mem_size = BODY_BYTES;
        hdr.body_crc32 = crc;
        rb_recovery_header_seal(&hdr);
        memcpy(out[0], &hdr, sizeof(hdr));
    }
}

static uint8_t img_old[IMAGE_SECTORS][BOOT_SECTOR_SIZE];
static uint8_t img_new[IMAGE_SECTORS][BOOT_SECTOR_SIZE];

static void put_side(RbMirrorSideId side, Content c)
{
    uint32_t base = sides[side].lba;
    memset(disk.sec[base], 0, SIDE_SECTORS * BOOT_SECTOR_SIZE);
    if (c == C_OLD || c == C_BAD) {
        memcpy(disk.sec[base], img_old, sizeof(img_old));
    } else if (c == C_NEW) {
        memcpy(disk.sec[base], img_new, sizeof(img_new));
    }
    if (c == C_BAD) {
        disk.sec[base + 2u][17] ^= 0x40u;
    }
}

static void reset_disk(Content a, Content b)
{
    memset(&disk, 0, sizeof(disk));
    disk.writes_left = -1;
    disk.bad_read_lba = 0xFFFFFFFFu;
    put_side(RB_MIRROR_SIDE_A, a);
    put_side(RB_MIRROR_SIDE_B, b);
}

static bool side_is(RbMirrorSideId side, Content c)
{
    const void *img = c == C_NEW ? (const void *)img_new : (const void *)img_old;
    return memcmp(disk.sec[sides[side].lba], img, IMAGE_SECTORS * BOOT_SECTOR_SIZE) == 0;
}

static bool content_valid(Content c)
{
    return c == C_OLD || c == C_NEW;
}

static Content side_content(RbMirrorKind kind, RbMirrorSideId side)
{
    RbMirrorIo io = make_io();
    RbMirrorState st;
    rb_mirror_check(&io, kind, sides[side], scratch, &st);
    if (!st.valid) {
        return C_EMPTY;
    }
    return side_is(side, C_NEW) ? C_NEW : C_OLD;
}

/*
 * What Stage 2 goes by. It boots a firmware slot on its header and boot range alone, and never
 * reads the payload after them; a recovery copy it checks whole.
 */
static bool stage2_would_boot(RbMirrorKind kind, RbMirrorSideId side)
{
    const uint8_t *base = disk.sec[sides[side].lba];
    if (kind == RB_MIRROR_FIRMWARE) {
        BootImageHeader hdr;
        memcpy(&hdr, base, sizeof(hdr));
        return rb_image_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, sides[side].max_bytes) &&
               rb_crc32_ieee(base + BOOT_SECTOR_SIZE, hdr.boot_size - BOOT_SECTOR_SIZE) ==
                   hdr.boot_crc32;
    }
    BootRecoveryHeader hdr;
    memcpy(&hdr, base, sizeof(hdr));
    return rb_recovery_header_valid(&hdr, BOOT_MODEL_ECHO_8GB, sides[side].max_bytes) &&
           rb_crc32_ieee(base + BOOT_SECTOR_SIZE, hdr.body_size) == hdr.body_crc32;
}

/* The side Stage 2 starts, A before B, must be a whole image: never a good header and boot
 * range in front of a payload that was not all written. */
static void check_stage2_boots_only_whole_images(RbMirrorKind kind)
{
    for (uint32_t i = 0u; i < RB_MIRROR_SIDES; i++) {
        if (stage2_would_boot(kind, (RbMirrorSideId)i)) {
            CHECK(side_content(kind, (RbMirrorSideId)i) != C_EMPTY);
            return;
        }
    }
}

static Content booted(RbMirrorKind kind)
{
    Content a = side_content(kind, RB_MIRROR_SIDE_A);
    return a != C_EMPTY ? a : side_content(kind, RB_MIRROR_SIDE_B);
}

static uint32_t verified_calls;
static bool verified_side_valid;

static bool note_verified(const RbMirrorState *written_state)
{
    verified_calls++;
    verified_side_valid = written_state->valid;
    return true;
}

static bool stop_when_verified(const RbMirrorState *written_state)
{
    (void)note_verified(written_state);
    return false;
}

/* Stream the new image into a side the way an update does: the old header wiped, then the
 * body, then the header. That is SIDE_WRITES writes, as for a copy. */
static void stream_new(RbMirrorSideId side)
{
    static const uint8_t wiped[BOOT_SECTOR_SIZE];
    if (!disk_write(NULL, sides[side].lba, wiped)) {
        return;
    }
    for (uint32_t i = 0u; i < IMAGE_SECTORS; i++) {
        uint32_t s = (i + 1u) % IMAGE_SECTORS;
        if (!disk_write(NULL, sides[side].lba + s, img_new[s])) {
            return;
        }
    }
}

static void check_both(RbMirrorKind kind, RbMirrorState *a, RbMirrorState *b)
{
    RbMirrorIo io = make_io();
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, a);
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_B], scratch, b);
}

static void test_plan_and_first_write(void)
{
    RbMirrorState v = {
        .valid = true, .sectors = 3u, .header_crc32 = 5u, .body_crc32 = 1u, .tag = "a"};
    RbMirrorState w = v;
    w.body_crc32 = 2u;
    RbMirrorState t = v;
    memcpy(t.tag, "b", 2u);
    RbMirrorState h = v;
    h.header_crc32 = 6u;
    RbMirrorState bad = {.valid = false, .fail = RB_MIRROR_FAIL_CRC};
    RbMirrorState unread = {.valid = false, .fail = RB_MIRROR_FAIL_READ};
    CHECK_EQ(RB_MIRROR_IN_SYNC, rb_mirror_plan(&v, &v));
    CHECK_EQ(RB_MIRROR_SYNC_B_TO_A, rb_mirror_plan(&v, &w));
    CHECK_EQ(RB_MIRROR_SYNC_B_TO_A, rb_mirror_plan(&v, &t));
    CHECK_EQ(RB_MIRROR_SYNC_B_TO_A, rb_mirror_plan(&v, &h));
    CHECK_EQ(RB_MIRROR_SYNC_B_TO_A, rb_mirror_plan(&bad, &v));
    CHECK_EQ(RB_MIRROR_SYNC_A_TO_B, rb_mirror_plan(&v, &bad));
    CHECK_EQ(RB_MIRROR_NO_VALID, rb_mirror_plan(&bad, &bad));
    CHECK_EQ(RB_MIRROR_READ_ERROR, rb_mirror_plan(&unread, &v));
    CHECK_EQ(RB_MIRROR_READ_ERROR, rb_mirror_plan(&v, &unread));
    CHECK_EQ(RB_MIRROR_READ_ERROR, rb_mirror_plan(&unread, &bad));

    RbMirrorSideId first = RB_MIRROR_SIDES;
    CHECK(rb_mirror_first_write(&bad, &v, &first));
    CHECK_EQ(RB_MIRROR_SIDE_A, first);
    CHECK(rb_mirror_first_write(&v, &bad, &first));
    CHECK_EQ(RB_MIRROR_SIDE_B, first);
    CHECK(rb_mirror_first_write(&v, &v, &first));
    CHECK_EQ(RB_MIRROR_SIDE_B, first);
    CHECK(rb_mirror_first_write(&bad, &bad, &first));
    CHECK_EQ(RB_MIRROR_SIDE_B, first);
    first = RB_MIRROR_SIDES;
    CHECK(!rb_mirror_first_write(&unread, &v, &first));
    CHECK(!rb_mirror_first_write(&v, &unread, &first));
    CHECK(!rb_mirror_first_write(&unread, &bad, &first));
    CHECK_EQ(RB_MIRROR_SIDES, first);
}

/*
 * A firmware image's boot range has a CRC of its own, the one Stage 2 boots by. The check
 * must refuse a header whose boot_crc32 is wrong, wherever in the body the range ends.
 */
static void check_boot_range_crc(void)
{
    RbMirrorIo io = make_io();
    static const uint32_t ends[] = {
        1u, 188u, BOOT_SECTOR_SIZE, BOOT_SECTOR_SIZE + 1u, 1000u, BODY_BYTES - 1u, BODY_BYTES};
    for (size_t e = 0u; e < sizeof(ends) / sizeof(ends[0]); e++) {
        for (uint32_t wrong = 0u; wrong < 2u; wrong++) {
            reset_disk(C_OLD, C_EMPTY);
            uint8_t *sec = disk.sec[sides[RB_MIRROR_SIDE_A].lba];
            BootImageHeader hdr;
            memcpy(&hdr, sec, sizeof(hdr));
            hdr.segments[0] = (BootImageSegment){BOOT_SECTOR_SIZE, 0x03050000u, ends[e], ends[e]};
            hdr.boot_size = BOOT_SECTOR_SIZE + ends[e];
            hdr.boot_crc32 = rb_crc32_ieee(&img_old[1][0], ends[e]) ^ wrong;
            rb_image_header_seal(&hdr);
            memcpy(sec, &hdr, sizeof(hdr));
            RbMirrorState st;
            rb_mirror_check(&io, RB_MIRROR_FIRMWARE, sides[RB_MIRROR_SIDE_A], scratch, &st);
            CHECK_EQ(wrong == 0u, st.valid);
            CHECK_EQ(wrong == 0u ? RB_MIRROR_FAIL_NONE : RB_MIRROR_FAIL_CRC, st.fail);
        }
    }
}

static void check_reports_failure_reason(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    RbMirrorState st;
    reset_disk(C_BAD, C_EMPTY);
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, &st);
    CHECK(!st.valid);
    CHECK_EQ(RB_MIRROR_FAIL_CRC, st.fail);
    CHECK(strcmp(st.tag, RB_MIRROR_TAG_INVALID) == 0);
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_B], scratch, &st);
    CHECK_EQ(RB_MIRROR_FAIL_HEADER, st.fail);
    disk.dead = true;
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, &st);
    CHECK_EQ(RB_MIRROR_FAIL_READ, st.fail);
    reset_disk(C_OLD, C_EMPTY);
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, &st);
    CHECK(st.valid);
    CHECK_EQ(IMAGE_SECTORS, st.sectors);
    CHECK(strcmp(st.tag, "old") == 0);
}

static void check_read_errors(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    RbMirrorState st;

    reset_disk(C_OLD, C_OLD);
    disk.bad_read_lba = sides[RB_MIRROR_SIDE_A].lba + 3u;
    disk.bad_reads_left = 1;
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, &st);
    CHECK(st.valid);

    for (RbMirrorSideId side = RB_MIRROR_SIDE_A; side < RB_MIRROR_SIDES; side++) {
        for (Content other = C_EMPTY; other < C_COUNT; other++) {
            Content a = side == RB_MIRROR_SIDE_A ? C_NEW : other;
            Content b = side == RB_MIRROR_SIDE_A ? other : C_NEW;
            reset_disk(a, b);
            disk.bad_read_lba = sides[side].lba + 2u;
            disk.bad_reads_left = -1;
            RbMirrorReport rep;
            CHECK(!rb_mirror_repair(&io, kind, sides, scratch, &rep, NULL));
            CHECK_EQ(RB_MIRROR_READ_ERROR, rep.plan);
            CHECK_EQ(0u, disk.writes);
            RbMirrorState sa;
            RbMirrorState sb;
            check_both(kind, &sa, &sb);
            RbMirrorSideId first;
            CHECK(!rb_mirror_first_write(&sa, &sb, &first));
        }
    }
}

static void check_repair_every_combination(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    for (Content a = C_EMPTY; a < C_COUNT; a++) {
        for (Content b = C_EMPTY; b < C_COUNT; b++) {
            reset_disk(a, b);
            RbMirrorReport rep;
            bool ok = rb_mirror_repair(&io, kind, sides, scratch, &rep, NULL);
            bool valid_a = content_valid(a);
            bool valid_b = content_valid(b);
            if (!valid_a && !valid_b) {
                CHECK(!ok);
                CHECK_EQ(RB_MIRROR_NO_VALID, rep.plan);
                CHECK_EQ(0u, disk.writes);
                continue;
            }
            CHECK(ok);
            Content want = valid_b ? b : a;
            CHECK(side_is(RB_MIRROR_SIDE_A, want));
            CHECK(side_is(RB_MIRROR_SIDE_B, want));
            if (a == b) {
                CHECK_EQ(0u, disk.writes);
            } else {
                CHECK_EQ(valid_b ? sides[RB_MIRROR_SIDE_A].lba : sides[RB_MIRROR_SIDE_B].lba,
                         disk.first_write_lba);
            }
        }
    }
}

static void check_update_every_combination(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    for (Content a = C_EMPTY; a < C_COUNT; a++) {
        for (Content b = C_EMPTY; b < C_COUNT; b++) {
            reset_disk(a, b);
            RbMirrorState sa;
            RbMirrorState sb;
            check_both(kind, &sa, &sb);
            RbMirrorSideId first = RB_MIRROR_SIDES;
            CHECK(rb_mirror_first_write(&sa, &sb, &first));
            if (sa.valid != sb.valid) {
                CHECK_EQ(sa.valid ? RB_MIRROR_SIDE_B : RB_MIRROR_SIDE_A, first);
            } else {
                CHECK_EQ(RB_MIRROR_SIDE_B, first);
            }
            stream_new(first);
            RbMirrorState ws;
            RbMirrorState os;
            verified_calls = 0u;
            CHECK(rb_mirror_complete_update(&io, kind, sides, first, scratch, &ws, &os,
                                            note_verified));
            CHECK_EQ(1u, verified_calls);
            CHECK(verified_side_valid);
            CHECK(side_is(RB_MIRROR_SIDE_A, C_NEW));
            CHECK(side_is(RB_MIRROR_SIDE_B, C_NEW));
        }
    }
}

static void check_update_stops_before_the_copy(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    reset_disk(C_OLD, C_OLD);
    stream_new(RB_MIRROR_SIDE_B);
    RbMirrorState ws;
    RbMirrorState os;
    verified_calls = 0u;
    CHECK(!rb_mirror_complete_update(&io, kind, sides, RB_MIRROR_SIDE_B, scratch, &ws, &os,
                                     stop_when_verified));
    CHECK_EQ(1u, verified_calls);
    CHECK(side_is(RB_MIRROR_SIDE_A, C_OLD));
    CHECK(side_is(RB_MIRROR_SIDE_B, C_NEW));
}

static void check_update_power_cuts(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    for (Content a = C_EMPTY; a < C_COUNT; a++) {
        for (Content b = C_EMPTY; b < C_COUNT; b++) {
            reset_disk(a, b);
            Content before = booted(kind);
            for (int cut = 0; cut <= (int)(2u * SIDE_WRITES); cut++) {
                reset_disk(a, b);
                RbMirrorState sa;
                RbMirrorState sb;
                check_both(kind, &sa, &sb);
                RbMirrorSideId first = RB_MIRROR_SIDES;
                CHECK(rb_mirror_first_write(&sa, &sb, &first));
                disk.writes_left = cut;
                stream_new(first);
                RbMirrorState ws;
                RbMirrorState os;
                /* The hook runs once, and only when the written side verified; without one
                 * (odd cuts) the update goes the same way. */
                verified_calls = 0u;
                bool done = rb_mirror_complete_update(&io, kind, sides, first, scratch, &ws, &os,
                                                      (cut & 1) != 0 ? NULL : note_verified);
                CHECK_EQ((cut & 1) == 0 && ws.valid ? 1u : 0u, verified_calls);
                disk.dead = false;
                disk.writes_left = -1;
                check_stage2_boots_only_whole_images(kind);
                Content now = booted(kind);
                if (before != C_EMPTY) {
                    CHECK(now != C_EMPTY);
                }
                if (done) {
                    CHECK_EQ(C_NEW, now);
                }
                if (cut >= (int)SIDE_WRITES && first == RB_MIRROR_SIDE_B && before != C_EMPTY) {
                    CHECK_EQ(cut > (int)SIDE_WRITES ? C_NEW : before, now);
                }
                if (cut < (int)SIDE_WRITES && content_valid(a)) {
                    CHECK_EQ(before, now);
                }
                Content held_b = side_content(kind, RB_MIRROR_SIDE_B);
                Content held_a = side_content(kind, RB_MIRROR_SIDE_A);
                RbMirrorReport rep;
                bool synced = rb_mirror_repair(&io, kind, sides, scratch, &rep, NULL);
                if (now != C_EMPTY) {
                    CHECK(synced);
                    Content want = held_b != C_EMPTY ? held_b : held_a;
                    CHECK_EQ(want, booted(kind));
                    CHECK(side_is(RB_MIRROR_SIDE_A, want));
                    CHECK(side_is(RB_MIRROR_SIDE_B, want));
                }
            }
        }
    }
}

static void check_repair_power_cuts(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    static const Content pairs[][2] = {{C_BAD, C_NEW}, {C_NEW, C_BAD}, {C_EMPTY, C_OLD},
                                       {C_OLD, C_NEW}, {C_NEW, C_OLD}, {C_OLD, C_EMPTY}};
    for (size_t p = 0u; p < sizeof(pairs) / sizeof(pairs[0]); p++) {
        for (int cut = 0; cut <= (int)SIDE_WRITES; cut++) {
            reset_disk(pairs[p][0], pairs[p][1]);
            Content want = content_valid(pairs[p][1]) ? pairs[p][1] : pairs[p][0];
            disk.writes_left = cut;
            RbMirrorReport rep;
            (void)rb_mirror_repair(&io, kind, sides, scratch, &rep, NULL);
            disk.dead = false;
            disk.writes_left = -1;
            check_stage2_boots_only_whole_images(kind);
            CHECK(booted(kind) != C_EMPTY);
            CHECK(rb_mirror_repair(&io, kind, sides, scratch, &rep, NULL));
            CHECK(side_is(RB_MIRROR_SIDE_A, want));
            CHECK(side_is(RB_MIRROR_SIDE_B, want));
        }
    }
}

static void check_header_only_difference_is_repaired(RbMirrorKind kind)
{
    static uint8_t img_other_sp[IMAGE_SECTORS][BOOT_SECTOR_SIZE];
    build_image(kind, "old", 0x11u, 0x03008000u, img_other_sp);
    reset_disk(C_OLD, C_EMPTY);
    memcpy(disk.sec[sides[RB_MIRROR_SIDE_B].lba], img_other_sp, sizeof(img_other_sp));
    RbMirrorIo io = make_io();
    RbMirrorReport rep;
    CHECK(rb_mirror_repair(&io, kind, sides, scratch, &rep, NULL));
    CHECK_EQ(RB_MIRROR_SYNC_B_TO_A, rep.plan);
    CHECK(memcmp(disk.sec[sides[RB_MIRROR_SIDE_A].lba], img_other_sp, sizeof(img_other_sp)) == 0);
}

static void check_copy_rejects_oversized_source(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    reset_disk(C_NEW, C_EMPTY);
    RbMirrorState src;
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, &src);
    RbMirrorSide small = {sides[RB_MIRROR_SIDE_B].lba, (IMAGE_SECTORS - 1u) * BOOT_SECTOR_SIZE};
    RbMirrorState dst;
    CHECK(!rb_mirror_copy(&io, kind, sides[RB_MIRROR_SIDE_A], &src, small, scratch, &dst));
    CHECK_EQ(0u, disk.writes);
}

static void check_copy_reports_write_and_read_failures(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    RbMirrorState src;
    RbMirrorState dst;

    /* A write that fails is reported as a write error, not a read error. */
    reset_disk(C_NEW, C_EMPTY);
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, &src);
    disk.writes_left = 2;
    CHECK(!rb_mirror_copy(&io, kind, sides[RB_MIRROR_SIDE_A], &src, sides[RB_MIRROR_SIDE_B],
                          scratch, &dst));
    CHECK_EQ(RB_MIRROR_FAIL_WRITE, dst.fail);
    CHECK(!dst.valid);

    /* A source read that fails stays a read error. */
    reset_disk(C_NEW, C_EMPTY);
    rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, &src);
    disk.bad_read_lba = sides[RB_MIRROR_SIDE_A].lba + 2u;
    disk.bad_reads_left = 1;
    CHECK(!rb_mirror_copy(&io, kind, sides[RB_MIRROR_SIDE_A], &src, sides[RB_MIRROR_SIDE_B],
                          scratch, &dst));
    CHECK_EQ(RB_MIRROR_FAIL_READ, dst.fail);
}

static uint32_t side_calls;
static uint32_t side_trace; /* a hex digit per call: the side times four, plus the step */
static bool side_valid[RB_MIRROR_SIDES];

static void note_side(RbMirrorSideId side, RbMirrorStep step, const RbMirrorState *state)
{
    side_calls++;
    side_trace = (side_trace << 4) | ((uint32_t)side << 2) | (uint32_t)step;
    CHECK_EQ(step == RB_MIRROR_STEP_CHECK, state == NULL);
    if (step == RB_MIRROR_STEP_CHECKED) {
        side_valid[side] = state->valid;
    }
    if (step == RB_MIRROR_STEP_COPY) {
        /* Told before anything is written: the side still holds what the check found. */
        CHECK_EQ(side_valid[side], state->valid);
        CHECK_EQ(0u, disk.writes);
    }
}

/* A repair tells its caller when each side's check starts and how it ended, A then B, and then
 * which side it is about to copy over, if any. */
static void check_repair_reports_each_side(RbMirrorKind kind)
{
    RbMirrorIo io = make_io();
    RbMirrorReport rep;
    reset_disk(C_NEW, C_BAD);
    side_calls = 0u;
    side_trace = 0u;
    CHECK(rb_mirror_repair(&io, kind, sides, scratch, &rep, note_side));
    CHECK_EQ(5u, side_calls); /* nothing more for the copy's own verify */
    CHECK_EQ(0x01456u, side_trace);
    CHECK(side_valid[RB_MIRROR_SIDE_A]);
    CHECK(!side_valid[RB_MIRROR_SIDE_B]);

    /* Nothing to copy, nothing said about a copy. */
    reset_disk(C_NEW, C_NEW);
    side_calls = 0u;
    side_trace = 0u;
    CHECK(rb_mirror_repair(&io, kind, sides, scratch, &rep, note_side));
    CHECK_EQ(4u, side_calls);
    CHECK_EQ(0x0145u, side_trace);
}

static void run_kind(RbMirrorKind kind)
{
    build_image(kind, "old", 0x11u, 0x03004000u, img_old);
    build_image(kind, "new", 0x5Au, 0x03004000u, img_new);
    check_reports_failure_reason(kind);
    if (kind == RB_MIRROR_FIRMWARE) {
        check_boot_range_crc();
    }
    check_read_errors(kind);
    check_repair_every_combination(kind);
    check_update_every_combination(kind);
    check_update_stops_before_the_copy(kind);
    check_update_power_cuts(kind);
    check_repair_power_cuts(kind);
    check_header_only_difference_is_repaired(kind);
    check_copy_rejects_oversized_source(kind);
    check_copy_reports_write_and_read_failures(kind);
    check_repair_reports_each_side(kind);
}

static void test_firmware_slots(void)
{
    run_mode = RUNS_OFF;
    run_kind(RB_MIRROR_FIRMWARE);
    run_mode = RUNS_GOOD;
    run_kind(RB_MIRROR_FIRMWARE);
    run_mode = RUNS_OFF;
}

static void test_recovery_copies(void)
{
    run_mode = RUNS_OFF;
    run_kind(RB_MIRROR_RECOVERY);
    run_mode = RUNS_GOOD;
    run_kind(RB_MIRROR_RECOVERY);
    run_mode = RUNS_OFF;
}

/* A check in runs gives the same answer as one sector by sector, and a run that fails or returns
 * wrong data costs a second, sector-by-sector check, never a good copy. */
static void test_checks_in_runs_fall_back_to_single_sectors(void)
{
    static const RunMode modes[] = {RUNS_GOOD, RUNS_FAIL, RUNS_CORRUPT};
    for (size_t m = 0u; m < sizeof(modes) / sizeof(modes[0]); m++) {
        for (int k = 0; k < 2; k++) {
            RbMirrorKind kind = k == 0 ? RB_MIRROR_FIRMWARE : RB_MIRROR_RECOVERY;
            build_image(kind, "old", 0x11u, 0x03004000u, img_old);
            build_image(kind, "new", 0x5Au, 0x03004000u, img_new);
            run_mode = modes[m];
            reset_disk(C_NEW, C_BAD);
            RbMirrorIo io = make_io();
            run_reads = 0u;
            run_reads_of_one = 0u;
            RbMirrorState good;
            rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, &good);
            CHECK(good.valid);
            CHECK(run_reads > (modes[m] == RUNS_FAIL ? 0u : 1u));
            /* Only a side that the runs failed on and single sectors passed says so. */
            CHECK_EQ(modes[m] != RUNS_GOOD, good.run_fallback);
            RbMirrorState bad;
            rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_B], scratch, &bad);
            CHECK(!bad.valid);
            CHECK_EQ(RB_MIRROR_FAIL_CRC, bad.fail);
            CHECK(!bad.run_fallback);
            /* The body ends in a sector by itself, which is read singly, not as a run of one. */
            CHECK_EQ(0u, run_reads_of_one);

            /* A header read that fails once is no fault of the runs: none had been read yet. */
            run_mode = RUNS_GOOD;
            reset_disk(C_NEW, C_BAD);
            disk.bad_read_lba = sides[RB_MIRROR_SIDE_A].lba;
            disk.bad_reads_left = 1;
            RbMirrorState retried;
            rb_mirror_check(&io, kind, sides[RB_MIRROR_SIDE_A], scratch, &retried);
            CHECK(retried.valid);
            CHECK(!retried.run_fallback);
            run_mode = RUNS_OFF;
            RbMirrorIo plain = make_io();
            RbMirrorState single;
            rb_mirror_check(&plain, kind, sides[RB_MIRROR_SIDE_A], scratch, &single);
            CHECK(single.valid);
            CHECK(!single.run_fallback);
            CHECK_EQ(single.body_crc32, good.body_crc32);
            CHECK_EQ(single.sectors, good.sectors);
        }
    }
}

int main(void)
{
    RUN_TEST(test_plan_and_first_write);
    RUN_TEST(test_firmware_slots);
    RUN_TEST(test_recovery_copies);
    RUN_TEST(test_checks_in_runs_fall_back_to_single_sectors);
    return rb_test_failures == 0 ? 0 : 1;
}
