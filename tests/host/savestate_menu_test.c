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

int main(void) {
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
