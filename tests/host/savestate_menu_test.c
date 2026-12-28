#include "snes_savestate_menu.h"
#include "common_rtl.h"
#include "desktop/sdl_compat.h"
#include "snes_overlay_draw.h"
#include <assert.h>
#include "netplay/snes_netplay.h"

static int value = 7;
static char toast[96];
static int online;

int snes_netplay_active(void) { return online; }
int snes_netplay_is_host(void) { return 1; }
int snes_netplay_menu_ready(void) { return 1; }
int snes_netplay_menu_paused(void) { return 0; }
int snes_netplay_menu_open(void) { return 1; }
int snes_netplay_menu_save(int slot) { assert(slot < SNES_SAVESTATE_SLOTS); return 1; }
int snes_netplay_menu_load(int slot) { assert(slot < SNES_SAVESTATE_SLOTS); return 1; }
int snes_netplay_menu_close(void) { return 1; }
void snes_netplay_menu_cursor(int slot) { if (online) assert(slot < SNES_SAVESTATE_SLOTS); }

void RtlEnsureSaveDir(void) {}
void RtlSaveSlotPath(int slot, char *out, size_t cap) {
    snprintf(out, cap, "menu-test-%d.sav", slot);
}
bool RtlSaveSnapshot(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(&value, sizeof(value), 1, f) == 1;
    fclose(f);
    return ok;
}
bool RtlLoadSnapshot(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    int loaded;                  /* a refused load changes nothing */
    bool ok = fread(&loaded, sizeof(loaded), 1, f) == 1;
    fclose(f);
    if (ok) value = loaded;
    return ok;
}
void snes_osd_push(const char *text, int ms) {
    (void)ms; snprintf(toast, sizeof(toast), "%s", text);
}
void snes_osd_push_slot_saved(int slot) { (void)slot; }
void snes_osd_push_slot_loaded(int slot) { (void)slot; }
void snes_osd_push_slot_empty(int slot) { (void)slot; }
static int toast_other = -1, toast_damaged = -1, toast_older = -1, toast_newer = -1, toast_unavailable = -1;
void snes_osd_push_slot_other_game(int slot) { toast_other = slot; }
void snes_osd_push_slot_damaged(int slot) { toast_damaged = slot; }
void snes_osd_push_slot_older_build(int slot) { toast_older = slot; }
void snes_osd_push_slot_newer_build(int slot) { toast_newer = slot; }
void snes_osd_push_slot_unavailable(int slot) { toast_unavailable = slot; }
/* The first byte stands for the class: 'B' another game selection, 'P' a
 * state without an identity, 'O' and 'N' an older and newer format, 'U' the
 * game takes no states now. */
RtlLoadRefusal RtlClassifyLoadRefusal(const char *path, char *saved_as) {
    FILE *f = fopen(path, "rb");
    int c = f ? fgetc(f) : EOF;
    if (f) fclose(f);
    if (saved_as) saved_as[0] = 0;
    return !f ? kRtlLoadRefusal_NoState
        : c == 'B' ? kRtlLoadRefusal_OtherSelection
        : c == 'P' ? kRtlLoadRefusal_Unguarded
        : c == 'O' ? kRtlLoadRefusal_OlderFormat
        : c == 'N' ? kRtlLoadRefusal_NewerFormat
        : c == 'U' ? kRtlLoadRefusal_Unavailable : kRtlLoadRefusal_Unreadable;
}

static void open_menu(void) {
    snes_savestate_menu_poll_open(0);
    assert(snes_savestate_menu_poll_open((1u << 2) | (1u << 11)));
    snes_savestate_menu_poll_nav(0, 1);
}

/* The panel's status line shows exactly `text`: the same pixels, nothing after it. */
static int footer_says(const char *text) {
    static uint32_t want[512 * 448];
    const uint32_t *panel; int w, h;
    assert(snes_savestate_menu_overlay_image(&panel, &w, &h) && w == 512 && h == 448);
    memset(want, 0, sizeof(want));
    snes_ovl_draw_text(want, w, h, 20, 436, text, 0xFFFFD24Du, 1);
    for (int i = 436 * w; i < 444 * w; ++i)
        if ((panel[i] == 0xFFFFD24Du) != (want[i] == 0xFFFFD24Du)) return 0;
    return 1;
}

/* The status line counts slots as the rows above it do: "SLOT 01" is index 0. */
static void test_status_names_the_row(void) {
    char path[96], thumb[128], text[48];
    for (int slot = 0; slot < SNES_SAVESTATE_SLOTS; ++slot) {
        RtlSaveSlotPath(slot, path, sizeof(path));
        snprintf(thumb, sizeof(thumb), "%s.thumb", path);
        open_menu();
        while (snes_savestate_menu_selected() != slot)
            snes_savestate_menu_handle_nav_key(SDLK_DOWN, 0);
        snes_savestate_menu_poll_nav(1u << 9, 30);
        snprintf(text, sizeof(text), "SAVED SLOT %02d", slot + 1);
        if (!footer_says(text)) {
            char other[48];
            snprintf(other, sizeof(other), "SAVED SLOT %02d", slot + 2);
            printf("row SLOT %02d: expected \"%s\", the panel says %s\n", slot + 1, text,
                   footer_says(other) ? other : "something else");
            exit(1);
        }
        remove(path);
        snes_savestate_menu_poll_nav(0, 31);
        snes_savestate_menu_poll_nav(1u << 8, 32);
        snprintf(text, sizeof(text), "SLOT %02d IS EMPTY", slot + 1);
        assert(footer_says(text));
        snes_savestate_menu_netplay_status("SLOT %02d: HOST COPY RECEIVED", slot);
        snprintf(text, sizeof(text), "SLOT %02d: HOST COPY RECEIVED", slot + 1);
        assert(footer_says(text));
        snes_savestate_menu_handle_key(SDLK_1, 0);
        snes_savestate_menu_close();
        remove(thumb);
    }
}

/* States a player already has in any numbered slot show up, load and can be
 * saved over, with a pad alone and with the footer's keys alone. */
static void test_every_slot(void) {
    char path[96], thumb[128];
    for (int keys = 0; keys < 2; ++keys) {
        for (int slot = 0; slot < SNES_SAVESTATE_SLOTS; ++slot) {
            value = 100 + slot;
            RtlSaveSlotPath(slot, path, sizeof(path));
            assert(RtlSaveSnapshot(path));
        }
        for (int slot = 0; slot < SNES_SAVESTATE_SLOTS; ++slot) {
            for (int save = 0; save < 2; ++save) {
                open_menu();
                const int from = snes_savestate_menu_selected();
                for (int i = 0; i < (slot - from + SNES_SAVESTATE_SLOTS + 1) %
                                    (SNES_SAVESTATE_SLOTS + 1); ++i) {
                    if (keys) snes_savestate_menu_handle_nav_key(SDLK_DOWN, 0);
                    else {
                        snes_savestate_menu_poll_nav(1u << 5, 20);
                        snes_savestate_menu_poll_nav(0, 21);
                    }
                }
                assert(snes_savestate_menu_selected() == slot);
                value = 200 + slot;
                if (keys) snes_savestate_menu_handle_nav_key(save ? SDLK_s : SDLK_x, 0);
                else snes_savestate_menu_poll_nav(save ? 1u << 9 : 1u << 8, 22);
                if (!save) assert(!snes_savestate_menu_is_open() && value == 100 + slot);
                else {
                    int stored = 0;
                    RtlSaveSlotPath(slot, path, sizeof(path));
                    FILE *f = fopen(path, "rb");
                    assert(f && fread(&stored, sizeof(stored), 1, f) == 1);
                    fclose(f);
                    assert(stored == 200 + slot);
                    snes_savestate_menu_close();
                }
            }
        }
    }
    /* The number row jumps to each slot: 1-9, 0, - and =. */
    const int row[SNES_SAVESTATE_SLOTS] = { SDLK_1, SDLK_2, SDLK_3, SDLK_4, SDLK_5, SDLK_6,
        SDLK_7, SDLK_8, SDLK_9, SDLK_0, SDLK_MINUS, SDLK_EQUALS };
    open_menu();
    for (int slot = 0; slot < SNES_SAVESTATE_SLOTS; ++slot) {
        snes_savestate_menu_handle_key(row[slot], 0);
        assert(snes_savestate_menu_selected() == slot);
    }
    snes_savestate_menu_handle_key(SDLK_1, 0);
    snes_savestate_menu_close();
    for (int slot = 0; slot < SNES_SAVESTATE_SLOTS; ++slot) {
        RtlSaveSlotPath(slot, path, sizeof(path));
        snprintf(thumb, sizeof(thumb), "%s.thumb", path);
        remove(path); remove(thumb);
    }
    value = 7;
}

/* A state in a slot above the quick one, saved with a key the player once
 * typed into config.ini, is listed after it. Empty ones are not, and netplay
 * keeps its twelve. */
static void test_slot_above_the_quick_one(void) {
    char path[96];
    value = 55;
    RtlSaveSlotPath(16, path, sizeof(path));
    assert(RtlSaveSnapshot(path));
    open_menu();
    snes_savestate_menu_handle_key(SDLK_q, 0);
    snes_savestate_menu_handle_nav_key(SDLK_DOWN, 0);
    assert(snes_savestate_menu_selected() == 16);
    snes_savestate_menu_handle_nav_key(SDLK_DOWN, 0);
    assert(snes_savestate_menu_selected() == 0);
    snes_savestate_menu_handle_nav_key(SDLK_UP, 0);
    assert(snes_savestate_menu_selected() == 16);
    const uint32_t *pixels; int w, h;
    assert(snes_savestate_menu_overlay_image(&pixels, &w, &h));
    value = 7;
    snes_savestate_menu_poll_nav(1u << 8, 2);
    assert(value == 55 && !snes_savestate_menu_is_open());
    online = 1;
    open_menu();
    assert(snes_savestate_menu_selected() == 0);
    snes_savestate_menu_poll_nav(1u << 4, 3);
    assert(snes_savestate_menu_selected() == SNES_SAVESTATE_SLOTS - 1);
    snes_savestate_menu_handle_key(SDLK_1, 0);
    snes_savestate_menu_close();
    online = 0;
    remove(path);
    value = 7;
}

/* A load the loader refuses leaves the menu open with the reason and shows a
 * toast naming the slot; the running game is unchanged. */
static void test_refused_load(void) {
    char path[96];
    RtlSaveSlotPath(4, path, sizeof(path));
    FILE *f = fopen(path, "wb");
    assert(f && fputc('B', f) == 'B');      /* 1 byte: the stub loader refuses it */
    fclose(f);
    value = 7;
    open_menu();
    snes_savestate_menu_handle_key(SDLK_5, 0);
    assert(snes_savestate_menu_selected() == 4);
    snes_savestate_menu_poll_nav(1u << 8, 2);
    assert(value == 7 && snes_savestate_menu_is_open() && toast_other == 4 && toast_damaged == -1);
    snes_savestate_menu_close();
    f = fopen(path, "wb");
    assert(f && fputc('X', f) == 'X');
    fclose(f);
    open_menu();
    snes_savestate_menu_handle_key(SDLK_5, 0);
    snes_savestate_menu_poll_nav(1u << 8, 3);
    assert(value == 7 && snes_savestate_menu_is_open() && toast_damaged == 4);
    snes_savestate_menu_close();
    /* States another build wrote, or that the game takes none of now, are
     * not called damaged. */
    const struct { char kind; int *toast; } others[] = {
        {'P', &toast_older}, {'O', &toast_older}, {'N', &toast_newer}, {'U', &toast_unavailable},
    };
    for (int i = 0; i < 4; ++i) {
        toast_older = toast_newer = toast_unavailable = toast_damaged = -1;
        f = fopen(path, "wb");
        assert(f && fputc(others[i].kind, f) == others[i].kind);
        fclose(f);
        open_menu();
        snes_savestate_menu_handle_key(SDLK_5, 0);
        snes_savestate_menu_poll_nav(0, 4);
        snes_savestate_menu_poll_nav(1u << 8, 5);
        assert(value == 7 && snes_savestate_menu_is_open() && *others[i].toast == 4 && toast_damaged == -1);
        snes_savestate_menu_close();
    }
    remove(path);
}

#define CHECK(c) do { if (!(c)) { \
    printf("line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
enum { kPadB = 1 << 0, kPadUp = 1 << 4, kPadDown = 1 << 5, kPadA = 1 << 8, kPadX = 1 << 9 };

static void press(uint32_t pad, uint32_t ms) {
    snes_savestate_menu_poll_nav(pad, ms);
    snes_savestate_menu_poll_nav(0, ms + 1);
}
static int stored_in(const char *path) {
    int stored = -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fread(&stored, sizeof(stored), 1, f) != 1) stored = -1;
    fclose(f);
    return stored;
}

/* With set_confirm on, a used slot asks before it is loaded or overwritten. */
static void test_confirm(void) {
    char path[96], thumb[128];
    const int slots[2] = { 2, SNES_SAVESTATE_QUICK_SLOT };
    snes_savestate_menu_set_confirm(1);
    for (int q = 0; q < 2; ++q) {
        const int jump = q ? SDLK_q : SDLK_3;
        RtlSaveSlotPath(slots[q], path, sizeof(path));
        snprintf(thumb, sizeof(thumb), "%s.thumb", path);
        remove(path);
        open_menu();
        snes_savestate_menu_handle_key(jump, 0);

        /* An empty slot never asks. */
        press(kPadA, 100);
        CHECK(!snes_savestate_menu_confirming());
        CHECK(footer_says(q ? "QUICK SLOT IS EMPTY" : "SLOT 03 IS EMPTY"));
        value = 10;
        press(kPadX, 200);
        CHECK(!snes_savestate_menu_confirming() && stored_in(path) == 10);

        /* Overwriting: asks, ignores a double tap and a held button, then does it. */
        value = 11;
        snes_savestate_menu_poll_nav(kPadX, 1000);
        CHECK(snes_savestate_menu_confirming() == SNES_SAVESTATE_CONFIRM_SAVE);
        CHECK(footer_says(q ? "OVERWRITE QUICK SLOT? PRESS SAVE AGAIN"
                            : "OVERWRITE SLOT 03? PRESS SAVE AGAIN"));
        for (uint32_t t = 1016; t < 2000; t += 16) snes_savestate_menu_poll_nav(kPadX, t);
        snes_savestate_menu_poll_nav(0, 2000);
        CHECK(stored_in(path) == 10);
        press(kPadB, 2010);
        CHECK(!snes_savestate_menu_confirming() && snes_savestate_menu_is_open());
        press(kPadX, 3000);
        press(kPadX, 3200);
        CHECK(stored_in(path) == 10 && snes_savestate_menu_confirming());
        press(kPadX, 3400);
        CHECK(stored_in(path) == 11 && !snes_savestate_menu_confirming());

        /* The other action asks its own question and does nothing. */
        value = 12;
        press(kPadA, 4000);
        CHECK(snes_savestate_menu_confirming() == SNES_SAVESTATE_CONFIRM_LOAD);
        press(kPadX, 5000);
        CHECK(snes_savestate_menu_confirming() == SNES_SAVESTATE_CONFIRM_SAVE);
        CHECK(value == 12 && stored_in(path) == 11);

        /* A direction, a slot key and Escape take it back; B closes only then. */
        press(kPadDown, 6000);
        CHECK(!snes_savestate_menu_confirming());
        CHECK(snes_savestate_menu_selected() != slots[q]);
        snes_savestate_menu_handle_key(jump, 0);
        press(kPadA, 6100);
        snes_savestate_menu_handle_key(jump, 0);
        CHECK(!snes_savestate_menu_confirming());
        press(kPadA, 6200);
        snes_savestate_menu_handle_key(SDLK_ESCAPE, 0);
        snes_savestate_menu_poll_nav(kPadB, 6300);   /* Escape bound to B */
        snes_savestate_menu_poll_nav(0, 6301);
        CHECK(!snes_savestate_menu_confirming() && snes_savestate_menu_is_open());
        press(kPadA, 6400);
        press(kPadA, 7000);
        CHECK(value == 11 && !snes_savestate_menu_is_open());

        /* The footer's keys, with key repeat, and a clock that wraps. */
        open_menu();
        snes_savestate_menu_handle_key(jump, 0);
        value = 13;
        snes_savestate_menu_handle_nav_key(SDLK_s, 0);
        snes_savestate_menu_handle_nav_key(SDLK_s, 0);
        CHECK(stored_in(path) == 11);
        snes_savestate_menu_poll_nav(0, 0xFFFFFFF0u);
        snes_savestate_menu_handle_nav_key(SDLK_s, 0);
        CHECK(stored_in(path) == 11);
        snes_savestate_menu_poll_nav(0, 400);
        snes_savestate_menu_handle_nav_key(SDLK_s, 1);
        CHECK(stored_in(path) == 11);
        snes_savestate_menu_handle_nav_key(SDLK_s, 0);
        CHECK(stored_in(path) == 13);

        /* A question does not outlive the panel. */
        press(kPadA, 1000);
        CHECK(snes_savestate_menu_confirming());
        snes_savestate_menu_close();
        CHECK(!snes_savestate_menu_confirming());
        remove(path); remove(thumb);
    }
    /* Netplay's shared menu keeps its single press. */
    RtlSaveSlotPath(2, path, sizeof(path));
    CHECK(RtlSaveSnapshot(path));
    online = 1;
    open_menu();
    snes_savestate_menu_handle_key(SDLK_3, 0);
    press(kPadA, 100);
    CHECK(!snes_savestate_menu_confirming() && footer_says("LOADING SLOT 03 ON EVERY PEER"));
    snes_savestate_menu_handle_key(SDLK_1, 0);
    snes_savestate_menu_close();
    online = 0;
    remove(path);
    snes_savestate_menu_set_confirm(0);
    value = 7;
}

/* savestate_menu_test --picture out.ppm: the panel while it asks. */
static int write_picture(const char *out, int save) {
    char path[96];
    const uint32_t *px; int w, h;
    RtlSaveSlotPath(2, path, sizeof(path));
    RtlSaveSnapshot(path);
    snes_savestate_menu_set_confirm(1);
    open_menu();
    snes_savestate_menu_handle_key(SDLK_3, 0);
    press(save ? kPadX : kPadA, 100);
    CHECK(snes_savestate_menu_overlay_image(&px, &w, &h));
    FILE *f = fopen(out, "wb");
    CHECK(f);
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; ++i) {
        fputc((px[i] >> 16) & 255, f); fputc((px[i] >> 8) & 255, f); fputc(px[i] & 255, f);
    }
    fclose(f);
    remove(path);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--picture")) return write_picture(argv[2], 1);
    test_confirm();
    test_status_names_the_row();
    test_every_slot();
    test_refused_load();
    test_slot_above_the_quick_one();
    int x, y, w, h;
    snes_savestate_menu_viewport(1920, 1080, &x, &y, &w, &h);
    assert(x == 240 && y == 0 && w == 1440 && h == 1080);
    snes_savestate_menu_viewport(2520, 1080, &x, &y, &w, &h);
    assert(x == 540 && y == 0 && w == 1440 && h == 1080);
    snes_savestate_menu_viewport(800, 600, &x, &y, &w, &h);
    assert(x == 0 && y == 0 && w == 800 && h == 600);
    snes_savestate_menu_viewport(900, 1200, &x, &y, &w, &h);
    assert(x == 0 && y == 262 && w == 900 && h == 675);

    open_menu();
    snes_savestate_menu_handle_key(SDLK_q, 0);
    assert(snes_savestate_menu_selected() == SNES_SAVESTATE_QUICK_SLOT);
    snes_savestate_menu_poll_nav(1u << 8, 2);
    assert(snes_savestate_menu_is_open());
    assert(strcmp(toast, "Quick slot is empty") == 0);
    snes_savestate_menu_poll_nav(0, 3);
    snes_savestate_menu_handle_key(SDLK_1, 0);
    snes_savestate_menu_poll_nav(1u << 9, 4);
    snes_savestate_menu_close();

    uint32_t picture[16];
    for (int i = 0; i < 16; ++i) picture[i] = 0xff112233;
    snes_savestate_menu_note_frame(picture, 4, 4);
    char path[96];
    value = 42;
    RtlSaveSlotPath(SNES_SAVESTATE_QUICK_SLOT, path, sizeof(path));
    assert(RtlSaveSnapshot(path));
    snes_savestate_menu_note_slot_saved(SNES_SAVESTATE_QUICK_SLOT);
    char thumb[128]; snprintf(thumb, sizeof(thumb), "%s.thumb", path);
    FILE *f = fopen(thumb, "rb"); assert(f); fclose(f);
    open_menu();
    snes_savestate_menu_handle_key(SDLK_q, 0);
    value = 99;
    snes_savestate_menu_poll_nav(1u << 8, 5);
    assert(!snes_savestate_menu_is_open() && value == 42);
    assert(strcmp(toast, "Quick state loaded") == 0);
    open_menu();
    snes_savestate_menu_handle_key(SDLK_1, 0);
    snes_savestate_menu_poll_nav(1u << 8, 6);
    assert(value == 7); /* quick save did not overwrite numbered slot 01 */
    assert(!snes_savestate_menu_is_open());
    online = 1;
    open_menu();
    snes_savestate_menu_handle_key(SDLK_EQUALS, 0);
    assert(snes_savestate_menu_selected() == 11);
    snes_savestate_menu_poll_nav(1u << 5, 10);
    assert(snes_savestate_menu_selected() == 0); /* original network slot range */
    snes_savestate_menu_handle_key(SDLK_q, 0);
    assert(snes_savestate_menu_selected() == 0);
    assert(!snes_savestate_menu_netplay_write_slot(SNES_SAVESTATE_QUICK_SLOT));
    snes_savestate_menu_close();
    remove(path); remove(thumb); remove("menu-test-0.sav");
    puts("Save browser: centered aspect, quick slot, thumbnail and numbered isolation passed");
    return 0;
}
