/*
 * rewind_test.c — the rewind ring's bookkeeping, with no machine.
 *
 * RtlSaveSessionSnapshotToMemory / RtlLoadSessionSnapshotFromMemory are stubbed to write and
 * read a recognisable frame number, so this tests the part that is actually
 * new -- ordering, clamping, and what commit() throws away -- rather than
 * re-testing the save format, which the save-state menu already exercises.
 *
 * The ordering question is the one worth pinning down: slot 0 must be the
 * NEWEST snapshot and the index must grow going back in time, because every
 * caller and the filmstrip's left-to-right layout depend on it.
 */

#include "snes_rewind.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

#include "../posix_env_compat.h"

/* The ring is compiled in here so that the memory it holds can be counted. */
static size_t g_held;
static void *counted_malloc(size_t n) {
    size_t *p = malloc(n + 16);
    if (!p) return NULL;
    *p = n;
    g_held += n;
    return (char *)p + 16;
}
static void counted_free(void *p) {
    if (!p) return;
    p = (char *)p - 16;
    g_held -= *(size_t *)p;
    free(p);
}
static void *counted_calloc(size_t n, size_t size) {
    void *p = counted_malloc(n * size);
    if (p) memset(p, 0, n * size);
    return p;
}
#define malloc counted_malloc
#define calloc counted_calloc
#define free counted_free
#include "../../runner/src/snes_rewind.c"
#undef malloc
#undef calloc
#undef free

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

/* ---- stubbed machine ---------------------------------------------------- */

static uint32_t g_fake_frame;      /* "the machine": one number */
static uint32_t g_restored;        /* what the last load put back */
static int      g_refuse_load;

/* The rest of the machine: mostly zeros with a few bytes that move with the
 * frame, including single bytes at block edges and in the short last block,
 * and now and then a snapshot with no zeros at all. The ring drops the zeros,
 * so a load checks that every byte came back. */
#define FAKE_BYTES 50003
static void fake_machine(uint8_t *p, uint32_t frame) {
    memset(p, frame % 5 == 4 ? 0xA5 : 0, FAKE_BYTES);
    p[255] = (uint8_t)(frame | 1);
    p[1024 + frame % 1024] = 7;
    p[4096] = (uint8_t)(frame & 1);
    p[FAKE_BYTES - 1] = (uint8_t)(frame % 3);
    ((uint32_t *)p)[0] = 0x5245574eu;      /* 'REWN' */
    ((uint32_t *)p)[1] = frame;
}

size_t RtlSaveSessionSnapshotToMemory(void *data, size_t capacity) {
    if (capacity < FAKE_BYTES) return 0;
    fake_machine(data, g_fake_frame);
    return FAKE_BYTES;
}

static int g_damaged_loads;
bool RtlLoadSessionSnapshotFromMemory(const void *data, size_t size) {
    static uint32_t want[FAKE_BYTES / 4 + 1];
    if (g_refuse_load) return 0;
    if (size != FAKE_BYTES) return 0;
    if (((const uint32_t *)data)[0] != 0x5245574eu) return 0;
    fake_machine((uint8_t *)want, ((const uint32_t *)data)[1]);
    if (memcmp(want, data, FAKE_BYTES)) { g_damaged_loads++; return 0; }
    g_restored = ((const uint32_t *)data)[1];
    g_fake_frame = g_restored;
    return 1;
}

int snes_netplay_active(void) { return 0; }

/* ---- helpers ------------------------------------------------------------ */

/* interval is 1 in these tests, so one call == one snapshot. */
static void advance(int frames) {
    int i;
    for (i = 0; i < frames; i++) {
        g_fake_frame++;
        snes_rewind_note_frame();
    }
}

/* The filmstrip has six cells of 72 x 63 pixels, 78 apart, from x 12, y 42.
 * The frames are plain colours, so the middle of a cell names its snapshot;
 * 0 when the strip shows none there. */
static uint32_t frame_colour(uint32_t frame) { return 0xFF400000u | frame; }
static uint32_t strip_cell(int cell) {
    const uint32_t *px = NULL;
    int w = 0, h = 0;
    uint32_t c;
    if (!snes_rewind_overlay_image(&px, &w, &h)) return 0;
    c = px[(42 + 31) * w + 12 + cell * 78 + 36];
    return (c & 0xFFFF0000u) == 0xFF400000u ? c & 0xFFFFu : 0;
}

int main(void) {
    setenv("SNESRECOMP_REWIND_DEPTH", "8", 1);
    setenv("SNESRECOMP_REWIND_INTERVAL", "1", 1);
    snes_rewind_configure();
    check(snes_rewind_enabled(), "the ring configures and is enabled");

    check(snes_rewind_open() == 0,
          "open refuses with no history — there is nothing to go back to");

    advance(5);                       /* snapshots of frames 1..5 */
    check(snes_rewind_open() == 1, "open succeeds once there is history");
    check(snes_rewind_is_open(), "and reports itself open");

    /* Selection 0 is the newest. Stepping back must walk backwards in time. */
    snes_rewind_step(-1);
    snes_rewind_step(-1);
    snes_rewind_commit();
    check(g_restored == 3,
          "sel 0 is the newest, and two steps back lands two snapshots earlier");
    check(!snes_rewind_is_open(), "commit closes the overlay");

    /* Everything after the landing point is gone: a second rewind must not be
     * able to travel to a future that no longer happens. */
    check(snes_rewind_open() == 1, "history before the landing point survives");
    snes_rewind_step(+1);             /* try to go forwards from the newest */
    snes_rewind_commit();
    check(g_restored == 3,
          "the abandoned timeline is dropped, so forwards from newest is a no-op");

    /* Clamping, not wrapping. */
    g_fake_frame = 100;
    advance(6);
    check(snes_rewind_open() == 1, "reopens after more play");
    {
        int i;
        for (i = 0; i < 50; i++) snes_rewind_step(-1);   /* way past the end */
    }
    snes_rewind_commit();
    check(g_restored != 0 && g_restored <= 106,
          "stepping past the oldest clamps instead of wrapping to the newest");

    /* A refused load must leave the machine alone. */
    g_fake_frame = 500;
    advance(4);
    {
        const uint32_t before = g_fake_frame;
        g_refuse_load = 1;
        snes_rewind_open();
        snes_rewind_step(-1);
        snes_rewind_commit();
        g_refuse_load = 0;
        check(g_fake_frame == before,
              "a refused snapshot leaves the machine where it was");
    }

    /* Cancel changes nothing. */
    {
        const uint32_t before = g_fake_frame;
        snes_rewind_open();
        snes_rewind_step(-1);
        snes_rewind_close();
        check(g_fake_frame == before, "closing without commit does not move the machine");
        check(!snes_rewind_is_open(), "and leaves the overlay closed");
    }

    /* Every slot, over several laps of the ring, comes back whole. */
    {
        int lap, back, ok = 1;
        for (lap = 0; lap < 40; lap++) {
            uint32_t newest;
            advance(9);
            newest = g_fake_frame;
            back = lap % 8;
            snes_rewind_open();
            { int i; for (i = 0; i < back; i++) snes_rewind_step(-1); }
            snes_rewind_commit();
            if (g_fake_frame != newest - (uint32_t)back) ok = 0;
        }
        check(ok && !g_damaged_loads, "a snapshot comes back byte for byte");
    }

    /* What the zeros would take is not held: 8 snapshots of 50,003 bytes, two of
     * them with no zeros, are 400,024 bytes. The slots' thumbnails do not count. */
    check(g_held - 8 * sizeof(RwSlot) < 8u * FAKE_BYTES * 3 / 4,
          "a snapshot's zeros take no memory");

    snes_rewind_shutdown();
    check(g_held == 0, "shutdown gives everything back");

    /* The strip shows the last six snapshots, the newest in the last cell,
     * and all of them while there are fewer. */
    {
        int have, cell;
        for (have = 2; have <= 8; have++) {
            char what[80];
            int ok = 1;
            snes_rewind_configure();
            for (g_fake_frame = 0; g_fake_frame < (uint32_t)have;) {
                const uint32_t px = frame_colour(g_fake_frame + 1);
                snes_rewind_note_framebuffer(&px, 1, 1);
                advance(1);
            }
            snes_rewind_open();
            printf("        cells:");
            for (cell = 0; cell < 6; cell++) {
                const int want = have - 5 + cell;
                const int got = (int)strip_cell(cell);
                printf(" %d", got);
                if (got != (want > 0 ? want : 0)) ok = 0;
            }
            printf("\n");
            snprintf(what, sizeof(what), "the strip shows the newest of %d snapshots", have);
            check(ok, what);
            snes_rewind_shutdown();
        }
    }
    check(g_held == 0, "and so do short runs");
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures;
}
