/*
 * snes_savestate_menu.c — full-screen save-state slot browser.
 *
 * Ported from psxrecomp's runtime/src/psx_savestate_menu.c. See the header
 * for why the state machine lives here rather than in each host's main.c.
 *
 * Software-rasterized into a plain ARGB buffer, with no dependency on SDL or
 * on any renderer: the host asks for the image and blits it however it draws
 * anything else. The raster is 2x the SNES frame; hosts present it at a
 * centered 4:3 display aspect, independent of widescreen gameplay.
 *
 * Thumbnails are a sidecar file next to the slot ("<slot>.sav.thumb"), not a
 * chunk inside the savestate. The RTLS blob is versioned and shared with
 * netplay and rollback; growing it to carry a picture would put a cosmetic
 * feature in the path of state compatibility. A missing or stale sidecar
 * costs a grey "NEW" tile and nothing else.
 */

/* localtime_r is POSIX, not C11: a strict -std=c11 translation unit does not
 * see it without this, and the declaration must precede every include. The
 * game hosts happen to build with looser flags, which is exactly why this is
 * stated here rather than left to the consumer's compiler settings. */
#ifndef _WIN32
#  ifndef _DEFAULT_SOURCE
#    define _DEFAULT_SOURCE 1
#  endif
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include "snes_savestate_menu.h"
#include "snes_overlay_draw.h"
#include "snes_osd.h"
#include "netplay/snes_netplay.h"

#include "common_rtl.h"
#include "desktop/sdl_compat.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define SSM_W SNES_SSM_W
#define SSM_H SNES_SSM_H
#define SSM_SLOTS SNES_SAVESTATE_MAX_SLOTS

#define SSM_THUMB_W 128
#define SSM_THUMB_H 112

#define SSM_VISIBLE_ROWS 3
#define SSM_ROWS_X 20
#define SSM_ROWS_Y 52
#define SSM_ROWS_W 472
#define SSM_ROW_H 106
#define SSM_ROW_GAP 6
#define SSM_TILE_W 116
#define SSM_TILE_H 100

/* Nav auto-repeat, in milliseconds: how long a held direction waits before
 * it starts repeating, and how fast it repeats after that. */
#define SSM_REPEAT_DELAY 350u
#define SSM_REPEAT_RATE  90u

/* A second press this soon after the question is a double tap, not an answer. */
#define SSM_CONFIRM_DELAY 300u

/* Runner input word bits. Documented in the host scaffold's read_keyboard()
 * and in keybinds.h; restated here so this file is readable on its own. */
#define SSM_BTN_B      (1u << 0)
#define SSM_BTN_Y      (1u << 1)
#define SSM_BTN_SELECT (1u << 2)
#define SSM_BTN_START  (1u << 3)
#define SSM_BTN_UP     (1u << 4)
#define SSM_BTN_DOWN   (1u << 5)
#define SSM_BTN_A      (1u << 8)
#define SSM_BTN_X      (1u << 9)
#define SSM_BTN_R      (1u << 11)

#define SSM_OPEN_GESTURE (SSM_BTN_SELECT | SSM_BTN_R)


static int s_open;
/* Netplay guest: a read-only mirror of the host's menu. */
static int s_mirror;
static int s_selected;
static int s_dirty = 1;
static uint32_t s_panel[SSM_W * SSM_H];
static uint32_t s_thumbs[SSM_SLOTS][SSM_THUMB_W * SSM_THUMB_H];
static int s_have_thumb[SSM_SLOTS];
static int s_thumbs_scanned;

/* The most recent game frame, already downsampled, waiting to become the
 * thumbnail of whatever slot is saved next. */
static uint32_t s_live_thumb[SSM_THUMB_W * SSM_THUMB_H];
static int s_have_live_thumb;
static SnesSavestateComposeFn s_compose;
static void sample_thumb(const uint32_t *fb, int w, int h);

/* Footer feedback remains visible while the browser is open. */
static char s_status[48];

/* The question before a load or an overwrite (set_confirm). s_ask is 0, or
 * the SnesSavestateConfirm of the action that has to be pressed again. Its
 * clock starts at the first poll_nav after the question: a key press carries
 * no time of its own. */
static int s_confirm_on;
static int s_ask;
static int s_ask_timed;
static uint32_t s_ask_since;
static uint32_t s_now;
/* A key just answered "no". If it is also bound to B, the same press arrives
 * in the next input word and must not close the menu as well. */
static int s_key_cancelled;

/* Held-direction state for auto-repeat. */
static uint32_t s_prev_inputs;
static uint32_t s_repeat_next;
static int s_repeat_dir;

/* Buttons that were still held when the menu closed. They stay masked out of
 * the guest's input word until each one is physically released. Without this,
 * the B that dismissed the menu also lands in the game on the very next
 * frame, and Select+R held through a close re-opens the menu immediately.
 * psxrecomp calls the same idea savestate_input_guard_arm(). */
static uint32_t s_input_guard;

/* The slots the panel lists, in order: the numbered ones, then, outside
 * netplay, the quick slot and any slot above it that holds a state. Numbered
 * slots keep their network protocol indices. */
static int s_rows[SSM_SLOTS];
static int s_row_count;

static int row_of(int slot)
{
    int i;
    for (i = 0; i < s_row_count; i++)
        if (s_rows[i] == slot) return i;
    return -1;
}

/* ── Rasterizer primitives ─────────────────────────────────────────────── */

static void fill_rect(uint32_t *dst, int x0, int y0, int w, int h, uint32_t col)
{
    snes_ovl_fill_rect(dst, SSM_W, SSM_H, x0, y0, w, h, col);
}

static void stroke_rect(uint32_t *dst, int x, int y, int w, int h, uint32_t col)
{
    snes_ovl_stroke_rect(dst, SSM_W, SSM_H, x, y, w, h, col);
}

static void fill_disc(uint32_t *dst, int cx, int cy, int r, uint32_t col)
{
    snes_ovl_fill_disc(dst, SSM_W, SSM_H, cx, cy, r, col);
}

static void draw_char(uint32_t *dst, int x0, int y0, char c,
                      uint32_t col, int scale)
{
    snes_ovl_draw_char(dst, SSM_W, SSM_H, x0, y0, c, col, scale);
}

static void draw_text(uint32_t *dst, int x, int y, const char *s,
                      uint32_t col, int scale)
{
    snes_ovl_draw_text(dst, SSM_W, SSM_H, x, y, s, col, scale);
}

/* A SNES face button: filled disc with its letter punched out of the middle.
 * The colours are the Super Famicom's, which is the closest thing the SNES
 * has to psxrecomp's shape-coded PlayStation glyphs. */
static void draw_snes_button(uint32_t *dst, int x, int y, char label,
                             uint32_t col)
{
    snes_ovl_draw_button(dst, SSM_W, SSM_H, x, y, label, col);
}

static void blit_thumb(uint32_t *dst, int x0, int y0, int w, int h,
                       const uint32_t *src)
{
    int x, y;
    for (y = 0; y < h; y++) {
        int sy = y * SSM_THUMB_H / h;
        for (x = 0; x < w; x++) {
            int sx = x * SSM_THUMB_W / w;
            dst[(y0 + y) * SSM_W + (x0 + x)] =
                src[sy * SSM_THUMB_W + sx] | 0xFF000000u;
        }
    }
}

/* ── Slot files ────────────────────────────────────────────────────────── */

/* Both return 0, with an empty path, when the path does not fit. */
static int slot_path(int slot, char *buf, size_t cap)
{
    if (!cap) return 0;
    RtlSaveSlotPath(slot, buf, cap);
    return buf[0] != '\0';
}

static int thumb_path(int slot, char *buf, size_t cap)
{
    char sav[RTL_SAVE_PATH_MAX];
    int written;
    if (cap) buf[0] = '\0';
    RtlSaveSlotPath(slot, sav, sizeof(sav));
    if (!sav[0]) return 0;
    written = snprintf(buf, cap, "%s.thumb", sav);
    if (written < 0 || (size_t)written >= cap) {
        if (cap) buf[0] = '\0';
        fprintf(stderr, "[saves] slot %d thumbnail path too long\n", slot);
        return 0;
    }
    return 1;
}

static int slot_exists(int slot)
{
    char path[RTL_SAVE_PATH_MAX];
    struct stat st;
    if (!slot_path(slot, path, sizeof(path))) return 0;
    return stat(path, &st) == 0 && st.st_size > 0;
}

static int slot_mtime(int slot, time_t *out)
{
    char path[RTL_SAVE_PATH_MAX];
    struct stat st;
    if (!slot_path(slot, path, sizeof(path))) return 0;
    if (stat(path, &st) != 0 || st.st_size <= 0)
        return 0;
    if (out) *out = st.st_mtime;
    return 1;
}

static void list_rows(void)
{
    int i;
    s_row_count = 0;
    for (i = 0; i < SSM_SLOTS; i++)
        if (i < SNES_SAVESTATE_SLOTS ||
            (!snes_netplay_active() &&
             (i == SNES_SAVESTATE_QUICK_SLOT || slot_exists(i))))
            s_rows[s_row_count++] = i;
    if (row_of(s_selected) < 0) s_selected = 0;
}

#define SSM_THUMB_MAGIC 0x42485453u /* "STHB" little-endian */

static int read_thumb(int slot, uint32_t *out)
{
    char path[RTL_SAVE_PATH_MAX];
    FILE *f;
    uint32_t hdr[3];
    size_t px = (size_t)SSM_THUMB_W * SSM_THUMB_H;

    if (!thumb_path(slot, path, sizeof(path)))
        return 0;
    f = fopen(path, "rb");
    if (!f)
        return 0;
    if (fread(hdr, sizeof(uint32_t), 3, f) != 3 ||
        hdr[0] != SSM_THUMB_MAGIC ||
        hdr[1] != (uint32_t)SSM_THUMB_W ||
        hdr[2] != (uint32_t)SSM_THUMB_H ||
        fread(out, sizeof(uint32_t), px, f) != px) {
        fclose(f);
        return 0;
    }
    fclose(f);
    return 1;
}

static void write_thumb(int slot, const uint32_t *src)
{
    char path[RTL_SAVE_PATH_MAX];
    FILE *f;
    uint32_t hdr[3];

    if (!thumb_path(slot, path, sizeof(path)))
        return;
    f = fopen(path, "wb");
    if (!f)
        return;
    hdr[0] = SSM_THUMB_MAGIC;
    hdr[1] = (uint32_t)SSM_THUMB_W;
    hdr[2] = (uint32_t)SSM_THUMB_H;
    fwrite(hdr, sizeof(uint32_t), 3, f);
    fwrite(src, sizeof(uint32_t), (size_t)SSM_THUMB_W * SSM_THUMB_H, f);
    fclose(f);
}

/* Rescan every slot's sidecar. Only on open and after a save, not per frame:
 * this is a file open for each slot. */
static void refresh_thumbs(void)
{
    int i;
    for (i = 0; i < SSM_SLOTS; i++)
        s_have_thumb[i] = read_thumb(i, s_thumbs[i]);
    s_thumbs_scanned = 1;
}

static void format_slot_status(int slot, char *out, size_t cap)
{
    time_t mt;
    struct tm tmv;
    if (!out || cap == 0) return;
    if (!slot_mtime(slot, &mt)) {
        snprintf(out, cap, "NEW SLOT");
        return;
    }
#ifdef _WIN32
    localtime_s(&tmv, &mt);
#else
    localtime_r(&mt, &tmv);
#endif
    strftime(out, cap, "%Y-%m-%d %H:%M", &tmv);
}

/* ── Panel ─────────────────────────────────────────────────────────────── */

static void rasterize_panel(void)
{
    int i, first, row;
    char buf[96];

    for (i = 0; i < SSM_W * SSM_H; i++)
        s_panel[i] = 0xFF0F1118u;

    fill_rect(s_panel, 0, 0, SSM_W, 40, 0xFF171B25u);
    draw_text(s_panel, 20, 12, "SAVE STATES", 0xFFFFD24Du, 2);
    draw_text(s_panel, 384, 16, "SELECT+R MENU", 0xFFB8BDC8u, 1);

    if (!s_thumbs_scanned)
        refresh_thumbs();

    first = row_of(s_selected) - 1;
    if (first < 0) first = 0;
    if (first > s_row_count - SSM_VISIBLE_ROWS)
        first = s_row_count - SSM_VISIBLE_ROWS;
    snprintf(buf, sizeof(buf), "%02d-%02d / %02d",
             first + 1, first + SSM_VISIBLE_ROWS, s_row_count);
    draw_text(s_panel, 20, 42, buf, 0xFF7F8796u, 1);

    for (row = first; row < first + SSM_VISIBLE_ROWS; row++) {
        int visible = row - first;
        int y = SSM_ROWS_Y + visible * (SSM_ROW_H + SSM_ROW_GAP);
        int sel = (s_rows[row] == s_selected);
        uint32_t bg = sel ? 0xFF2B2830u : 0xFF191D27u;
        uint32_t fg = sel ? 0xFFFFD24Du : 0xFFE2E5EBu;
        uint32_t sub = sel ? 0xFFFFFFFFu : 0xFFB2B8C2u;

        i = s_rows[row];

        fill_rect(s_panel, SSM_ROWS_X, y, SSM_ROWS_W, SSM_ROW_H, bg);
        stroke_rect(s_panel, SSM_ROWS_X, y, SSM_ROWS_W, SSM_ROW_H,
                    sel ? 0xFFFFD24Du : 0xFF303746u);

        if (i == SNES_SAVESTATE_QUICK_SLOT) snprintf(buf, sizeof(buf), "QUICK");
        else snprintf(buf, sizeof(buf), "SLOT %02d", i + 1);
        draw_text(s_panel, SSM_ROWS_X + 12, y + 14, buf, fg, 1);

        if (s_have_thumb[i]) {
            blit_thumb(s_panel, SSM_ROWS_X + 88, y + 3,
                       SSM_TILE_W, SSM_TILE_H, s_thumbs[i]);
            stroke_rect(s_panel, SSM_ROWS_X + 88, y + 3,
                        SSM_TILE_W, SSM_TILE_H, 0xFF3A4352u);
        } else {
            fill_rect(s_panel, SSM_ROWS_X + 88, y + 3,
                      SSM_TILE_W, SSM_TILE_H, 0xFF242A35u);
            stroke_rect(s_panel, SSM_ROWS_X + 88, y + 3,
                        SSM_TILE_W, SSM_TILE_H, 0xFF3A4352u);
            /* An occupied slot with no sidecar is a state saved before
             * thumbnails existed, or one whose sidecar was deleted. Say
             * which, rather than showing "NEW" over a slot that would
             * overwrite something. */
            draw_text(s_panel, SSM_ROWS_X + 122, y + 46,
                      slot_exists(i) ? "SAVED" : "NEW",
                      slot_exists(i) ? 0xFF9AA3B2u : 0xFF707887u, 1);
        }

        format_slot_status(i, buf, sizeof(buf));
        if (sel && s_ask) {
            /* In the row itself and at double size: the status line is easy
             * to miss on a phone. */
            fill_rect(s_panel, SSM_ROWS_X + 208, y + 3, SSM_ROWS_W - 211,
                      SSM_ROW_H - 6, 0xFF6B1F24u);
            draw_text(s_panel, SSM_ROWS_X + 212, y + 12, buf, sub, 1);
            draw_text(s_panel, SSM_ROWS_X + 212, y + 34,
                      s_ask == SNES_SAVESTATE_CONFIRM_SAVE ? "OVERWRITE?" : "LOAD?",
                      0xFFFFD24Du, 2);
            draw_text(s_panel, SSM_ROWS_X + 212, y + 60,
                      s_ask == SNES_SAVESTATE_CONFIRM_SAVE ? "PRESS SAVE AGAIN"
                                                           : "PRESS LOAD AGAIN",
                      0xFFFFFFFFu, 2);
            continue;
        }
        draw_text(s_panel, SSM_ROWS_X + 222, y + 42, buf, sub, 1);
        if (sel)
            draw_text(s_panel, SSM_ROWS_X + SSM_ROWS_W - 72, y + 84,
                      "SELECT", 0xFFFFD24Du, 1);
    }

    fill_rect(s_panel, 0, 388, SSM_W, SSM_H - 388, 0xFF171B25u);
    draw_snes_button(s_panel, 20, 398, 'A', 0xFF6BE06Bu);
    draw_text(s_panel, 44, 402, "LOAD", 0xFFE2E5EBu, 1);
    draw_snes_button(s_panel, 116, 398, 'X', 0xFF5FA8FFu);
    draw_text(s_panel, 140, 402, "SAVE", 0xFFE2E5EBu, 1);
    draw_snes_button(s_panel, 212, 398, 'B', 0xFFFF6B6Bu);
    draw_text(s_panel, 236, 402, s_ask ? "CANCEL" : "BACK", 0xFFE2E5EBu, 1);
    draw_text(s_panel, 316, 402, "UP DOWN SLOT", 0xFF7F8796u, 1);
    if (s_mirror)
        draw_text(s_panel, 20, 422, "NETPLAY: THE HOST CONTROLS THIS MENU", 0xFFB8BDC8u, 1);
    else
        draw_text(s_panel, 20, 422, "KEYS: ARROWS SLOT  X LOAD  S SAVE  ESC BACK  Q QUICK",
                  0xFFB8BDC8u, 1);
    if (s_status[0])
        draw_text(s_panel, 20, 436, s_status, 0xFFFFD24Du, 1);

    s_dirty = 0;
}

/* ── State machine ─────────────────────────────────────────────────────── */

/* `number` as the row labels show it: SLOT 01 is index 0. */
static void set_status(const char *fmt, int number)
{
    snprintf(s_status, sizeof(s_status), fmt, number);
    s_dirty = 1;
}

static void set_local_status(const char *fmt, const char *quick)
{
    if (s_selected != SNES_SAVESTATE_QUICK_SLOT) {
        set_status(fmt, s_selected + 1);
        return;
    }
    snprintf(s_status, sizeof(s_status), "%s", quick);
    s_dirty = 1;
}

/* Take the question back. Returns whether there was one. */
static int cancel_ask(void)
{
    if (!s_ask) return 0;
    s_ask = 0;
    s_status[0] = '\0';
    s_dirty = 1;
    return 1;
}

static void menu_move(int delta)
{
    cancel_ask();
    int row = (row_of(s_selected) + delta) % s_row_count;
    s_selected = s_rows[row < 0 ? row + s_row_count : row];
    s_status[0] = '\0';
    s_dirty = 1;
    snes_netplay_menu_cursor(s_selected); /* every peer shows the host's cursor */
}

/* The state and thumbnail of `slot`, written on this peer. In netplay the
 * live audio ring is left out, so peers in one state write one file. */
int snes_savestate_menu_write_slot(int slot)
{
    if (slot < 0) return 0;
    char path[RTL_SAVE_PATH_MAX];
    RtlEnsureSaveDir();
    if (!slot_path(slot, path, sizeof(path))) {
        fprintf(stderr, "*** Saving slot %d FAILED: save path too long\n", slot);
        return 0;
    }
    printf("*** Saving slot %d: %s\n", slot, path);
#if defined(SNESRECOMP_NET)
    bool saved = snes_netplay_active() ? RtlSaveSnapshotRingBlanked(path) : RtlSaveSnapshot(path);
#else
    bool saved = RtlSaveSnapshot(path);
#endif
    if (!saved)
        return 0;
    /* The game is paused on the saved frame, so a title-composed picture of
     * it (what the player sees, partner included) beats the raw PPU frame. */
    if (s_compose) {
        static uint32_t composed[1024 * 256];
        int cw = 0, ch = 0;
        if (s_compose(composed, sizeof(composed) / sizeof(composed[0]), &cw, &ch) &&
            cw > 0 && ch > 0 && (size_t)cw * (size_t)ch <= sizeof(composed) / sizeof(composed[0]))
            sample_thumb(composed, cw, ch);
    }
    snes_savestate_menu_note_slot_saved(slot);
    return 1;
}

/* 1 when the action may go ahead, 0 while it only asks. A used slot asks on
 * the first press; the other action asks its own question instead. */
static int confirmed(int save)
{
    const int want = save ? SNES_SAVESTATE_CONFIRM_SAVE : SNES_SAVESTATE_CONFIRM_LOAD;
    if (s_ask == want) {
        if (!s_ask_timed || (uint32_t)(s_now - s_ask_since) < SSM_CONFIRM_DELAY)
            return 0;
        cancel_ask();
        return 1;
    }
    cancel_ask();
    if (!s_confirm_on || !slot_exists(s_selected)) return 1;
    s_ask = want;
    s_ask_timed = 0;
    if (save) set_local_status("OVERWRITE SLOT %02d? PRESS SAVE AGAIN",
                               "OVERWRITE QUICK SLOT? PRESS SAVE AGAIN");
    else set_local_status("LOAD SLOT %02d? PRESS LOAD AGAIN",
                          "LOAD QUICK SLOT? PRESS LOAD AGAIN");
    return 0;
}

static void menu_submit(int save)
{
    char path[RTL_SAVE_PATH_MAX];
    if (snes_netplay_active()) {
        /* Every peer saves or loads in step; netplay reports the result. */
        if (!snes_netplay_is_host() || !snes_netplay_menu_ready()) return;
        if (!save && !slot_exists(s_selected)) {
            set_status("SLOT %02d IS EMPTY", s_selected + 1);
            return;
        }
        if (save ? snes_netplay_menu_save(s_selected) : snes_netplay_menu_load(s_selected))
            set_status(save ? "SAVING SLOT %02d ON EVERY PEER" : "LOADING SLOT %02d ON EVERY PEER",
                       s_selected + 1);
        else
            set_status("BUSY - TRY AGAIN: SLOT %02d", s_selected + 1);
        return;
    }
    if (!confirmed(save)) return;
    RtlEnsureSaveDir();
    if (!slot_path(s_selected, path, sizeof(path))) {
        if (save) set_local_status("SAVE FAILED: SLOT %02d", "QUICK SAVE FAILED");
        else set_local_status("LOAD FAILED: SLOT %02d", "QUICK LOAD FAILED");
        return;
    }
    if (save) {
        if (!snes_savestate_menu_write_slot(s_selected)) {
            set_local_status("SAVE FAILED: SLOT %02d", "QUICK SAVE FAILED");
            return;
        }
        /* Deliberately stays open after a save, where psxrecomp closes.
         * The freshly written thumbnail appearing in the row is the only
         * direct evidence a player gets that the state was actually
         * written, and this port had no save-state UI at all before now. */
        set_local_status("SAVED SLOT %02d", "QUICK STATE SAVED");
        /* Also a host toast: the in-menu status above is only visible while
         * the menu is, and a player who saves and immediately closes would
         * otherwise get no confirmation that anything was written. */
        if (s_selected == SNES_SAVESTATE_QUICK_SLOT) snes_osd_push("Quick state saved", 0);
        else snes_osd_push_slot_saved(s_selected);
        return;
    }
    if (!slot_exists(s_selected)) {
        set_local_status("SLOT %02d IS EMPTY", "QUICK SLOT IS EMPTY");
        if (s_selected == SNES_SAVESTATE_QUICK_SLOT) snes_osd_push("Quick slot is empty", 0);
        else snes_osd_push_slot_empty(s_selected);
        return;
    }
    if (!RtlLoadSnapshot(path)) {
        /* The menu stays open with the reason; the toast says the same for
         * a player who closes it at once. */
        const RtlLoadRefusal why = RtlClassifyLoadRefusal(path, NULL);
        if (why == kRtlLoadRefusal_OtherSelection) {
            set_local_status("SLOT %02d: OTHER GAME", "QUICK SLOT: OTHER GAME");
            snes_osd_push_slot_other_game(s_selected);
        } else if (why == kRtlLoadRefusal_Unguarded || why == kRtlLoadRefusal_OlderFormat) {
            set_local_status("SLOT %02d: OLDER BUILD", "QUICK SLOT: OLDER BUILD");
            snes_osd_push_slot_older_build(s_selected);
        } else if (why == kRtlLoadRefusal_NewerFormat) {
            set_local_status("SLOT %02d: NEWER BUILD", "QUICK SLOT: NEWER BUILD");
            snes_osd_push_slot_newer_build(s_selected);
        } else if (why == kRtlLoadRefusal_Unavailable) {
            set_local_status("SLOT %02d: UNAVAILABLE", "QUICK SLOT: UNAVAILABLE");
            snes_osd_push_slot_unavailable(s_selected);
        } else {
            set_local_status("LOAD FAILED: SLOT %02d", "QUICK LOAD FAILED");
            snes_osd_push_slot_damaged(s_selected);
        }
        return;
    }
    /* A load CLOSES the menu, so set_status() here would draw one frame of a
     * panel that is already gone. The toast outlives the menu, which is why
     * the load path needs it more than the save path does. */
    if (s_selected == SNES_SAVESTATE_QUICK_SLOT) snes_osd_push("Quick state loaded", 0);
    else snes_osd_push_slot_loaded(s_selected);
    snes_savestate_menu_close();
}

int snes_savestate_menu_is_open(void)
{
    return s_open;
}

int snes_savestate_menu_selected(void)
{
    return s_selected;
}

void snes_savestate_menu_set_confirm(int on)
{
    s_confirm_on = on != 0;
    if (!on) cancel_ask();
}

int snes_savestate_menu_confirming(void)
{
    return s_ask;
}

static void close_local(void)
{
    cancel_ask();
    s_key_cancelled = 0;
    s_open = 0;
    s_mirror = 0;
    s_repeat_dir = 0;
    s_input_guard = s_prev_inputs;
    s_status[0] = '\0';
    s_dirty = 1;
}

void snes_savestate_menu_close(void)
{
    /* In netplay the menu closes on every peer together: the host asks, and
     * netplay hides it everywhere once every peer has resumed. A guest
     * cannot close the host's menu. */
    if (snes_netplay_active() && snes_netplay_menu_paused()) {
        if (snes_netplay_is_host())
            (void)snes_netplay_menu_close();
        return;
    }
    close_local();
}

void snes_savestate_menu_netplay_show(void)
{
    cancel_ask();
    list_rows();
    if (!s_open) {
        s_open = 1;
        s_repeat_dir = 0;
        s_status[0] = '\0';
    }
    s_mirror = !snes_netplay_is_host();
    s_thumbs_scanned = 0;
    s_dirty = 1;
    if (!s_mirror)
        snes_netplay_menu_cursor(s_selected);
}

void snes_savestate_menu_netplay_hide(void)
{
    if (s_open)
        close_local();
}

void snes_savestate_menu_netplay_cursor(int slot)
{
    if (slot < 0 || slot >= SNES_SAVESTATE_SLOTS)
        return;
    s_selected = slot;
    s_status[0] = '\0';
    s_dirty = 1;
}

void snes_savestate_menu_netplay_status(const char *fmt, int slot)
{
    s_thumbs_scanned = 0; /* a slot file or its thumbnail may have changed */
    set_status(fmt, slot + 1);
}

int snes_savestate_menu_netplay_write_slot(int slot)
{
    if (slot < 0 || slot >= SNES_SAVESTATE_SLOTS)
        return 0;
    return snes_savestate_menu_write_slot(slot);
}

uint32_t snes_savestate_menu_filter_guest_input(uint32_t inputs)
{
    /* A guarded button leaves the guard the moment it is let go, and never
     * re-enters it: the mask only ever shrinks. */
    s_input_guard &= inputs;
    return inputs & ~s_input_guard;
}

int snes_savestate_menu_poll_open(uint32_t inputs)
{
    uint32_t prev = s_prev_inputs;
    s_prev_inputs = inputs;
    if (s_open)
        return 0;
    /* Edge on the pair, not on either button: holding Select through a menu
     * and then tapping R is a real gesture, and so is the reverse. */
    if ((inputs & SSM_OPEN_GESTURE) != SSM_OPEN_GESTURE)
        return 0;
    if ((prev & SSM_OPEN_GESTURE) == SSM_OPEN_GESTURE)
        return 0;
    return snes_savestate_menu_open(inputs);
}

int snes_savestate_menu_open(uint32_t inputs)
{
    if (s_open) return 0;
    if (snes_netplay_active() && !snes_netplay_menu_open()) return 0;
    list_rows();
    /* A configurable chord may include navigation buttons. Holding the
     * opening chord must not immediately activate a menu action. */
    s_prev_inputs = inputs;
    s_open = 1;
    s_mirror = 0;
    s_status[0] = '\0';
    if (snes_netplay_active())
        snprintf(s_status, sizeof(s_status), "PAUSING EVERY PEER ON ONE FRAME...");
    s_thumbs_scanned = 0;
    s_repeat_dir = 0;
    s_dirty = 1;
    return 1;
}

void snes_savestate_menu_poll_nav(uint32_t inputs, uint32_t ticks_ms)
{
    uint32_t prev = s_prev_inputs;
    uint32_t pressed;
    int dir;

    if (snes_netplay_active() &&
        (!snes_netplay_is_host() || !snes_netplay_menu_ready())) {
        s_prev_inputs = inputs;
        return;
    }
    if (!s_open) {
        s_prev_inputs = inputs;
        return;
    }
    pressed = inputs & ~prev;
    s_prev_inputs = inputs;
    s_now = ticks_ms;
    if (s_ask && !s_ask_timed) {
        s_ask_timed = 1;
        s_ask_since = ticks_ms;
    }
    if (s_key_cancelled) {
        s_key_cancelled = 0;
        pressed &= ~SSM_BTN_B;
    }

    /* Select+R closes as well as opens, so the gesture is its own toggle and
     * a player who opened it by accident undoes it the same way. */
    if ((pressed & SSM_OPEN_GESTURE) &&
        (inputs & SSM_OPEN_GESTURE) == SSM_OPEN_GESTURE) {
        snes_savestate_menu_close();
        return;
    }
    /* Anything but Load and Save takes a question back; B does only that. */
    if ((pressed & ~(SSM_BTN_A | SSM_BTN_X)) && cancel_ask() &&
        (pressed & SSM_BTN_B))
        return;
    if (pressed & SSM_BTN_B) {
        snes_savestate_menu_close();
        return;
    }
    if (pressed & SSM_BTN_A) {
        menu_submit(0);
        return;
    }
    if (pressed & SSM_BTN_X) {
        menu_submit(1);
        return;
    }

    dir = (inputs & SSM_BTN_DOWN) ? 1 : (inputs & SSM_BTN_UP) ? -1 : 0;
    if (dir == 0) {
        s_repeat_dir = 0;
        return;
    }
    if (dir != s_repeat_dir) {
        s_repeat_dir = dir;
        s_repeat_next = ticks_ms + SSM_REPEAT_DELAY;
        menu_move(dir);
        return;
    }
    /* Unsigned difference, not `ticks_ms >= s_repeat_next`: SDL_GetTicks
     * wraps at 2^32 ms, and a plain comparison across the wrap would stall
     * the repeat for the rest of the session. */
    if ((uint32_t)(ticks_ms - s_repeat_next) < 0x80000000u) {
        s_repeat_next = ticks_ms + SSM_REPEAT_RATE;
        menu_move(dir);
    }
}

/* Only keys that are NOT part of the runner input word belong here.
 * Navigation, load and save all arrive through snes_savestate_menu_poll_nav,
 * because the hosts map the keyboard onto the same twelve SNES bits the pad
 * uses — arrows are already Up/Down, X is already SNES A, S is already
 * SNES X. Handling those here as well would move two slots per keypress and
 * save twice per keypress. What is left is the two things the SNES pad has
 * no button for: a dedicated cancel, and jumping straight to a slot. */
void snes_savestate_menu_handle_key(int key, int repeat)
{
    int slot = -1;

    if (snes_netplay_active() &&
        (!snes_netplay_is_host() || !snes_netplay_menu_ready())) return;
    if (!s_open || repeat)
        return;
    /* SDLK_* is unsigned under SDL3 and signed under SDL2. Cast at every
     * comparison so neither backend warns and neither one compares wrong. */
    if (key == (int)SDLK_ESCAPE || key == (int)SDLK_BACKSPACE) {
        if (cancel_ask()) s_key_cancelled = 1;
        else snes_savestate_menu_close();
        return;
    }
    if (key >= (int)SDLK_1 && key <= (int)SDLK_9)
        slot = key - (int)SDLK_1;
    else if (key == (int)SDLK_0)
        slot = 9;
    else if (key == (int)SDLK_MINUS)
        slot = 10;
    else if (key == (int)SDLK_EQUALS)
        slot = 11;
    if (key == (int)SDLK_q && !snes_netplay_active())
        slot = SNES_SAVESTATE_QUICK_SLOT;
    if (slot < 0 || row_of(slot) < 0)
        return;
    cancel_ask();
    s_selected = slot;
    s_status[0] = '\0';
    s_dirty = 1;
    snes_netplay_menu_cursor(s_selected);
}

void snes_savestate_menu_handle_nav_key(int key, int repeat)
{
    if (snes_netplay_active() &&
        (!snes_netplay_is_host() || !snes_netplay_menu_ready())) return;
    if (!s_open)
        return;
    if (key == (int)SDLK_UP)
        menu_move(-1);
    else if (key == (int)SDLK_DOWN)
        menu_move(1);
    else if (!repeat && key == (int)SDLK_x)
        menu_submit(0);
    else if (!repeat && key == (int)SDLK_s)
        menu_submit(1);
}

void snes_savestate_menu_set_compose(SnesSavestateComposeFn compose)
{
    s_compose = compose;
}

void snes_savestate_menu_note_frame(const uint32_t *fb, int w, int h)
{
    /* A netplay host's menu opens before every peer has run to the pause
     * frame; keep sampling until then so the thumbnail shows that frame. */
    if (!fb || w <= 0 || h <= 0 ||
        (s_open && !(snes_netplay_active() && !snes_netplay_menu_ready())))
        return;
    sample_thumb(fb, w, h);
}

static void sample_thumb(const uint32_t *fb, int w, int h)
{
    int x, y;
    for (y = 0; y < SSM_THUMB_H; y++) {
        const uint32_t *row = fb + (size_t)(y * h / SSM_THUMB_H) * (size_t)w;
        uint32_t *out = s_live_thumb + (size_t)y * SSM_THUMB_W;
        for (x = 0; x < SSM_THUMB_W; x++)
            out[x] = row[x * w / SSM_THUMB_W] | 0xFF000000u;
    }
    s_have_live_thumb = 1;
}

void snes_savestate_menu_note_slot_saved(int slot)
{
    if (slot < 0) return;
    if (s_have_live_thumb) write_thumb(slot, s_live_thumb);
    if (slot >= SSM_SLOTS) return;
    refresh_thumbs();
    s_dirty = 1;
}

void snes_savestate_menu_viewport(int width, int height,
                                 int *x, int *y, int *w, int *h)
{
    int rw = width > 0 && height > 0 ? width : 0;
    int rh = rw ? height : 0;
    if ((int64_t)rw * 3 > (int64_t)rh * 4) rw = (int)((int64_t)rh * 4 / 3);
    else rh = (int)((int64_t)rw * 3 / 4);
    if (x) *x = rw ? (width - rw) / 2 : 0;
    if (y) *y = rh ? (height - rh) / 2 : 0;
    if (w) *w = rw;
    if (h) *h = rh;
}

int snes_savestate_menu_overlay_image(const uint32_t **pixels, int *w, int *h)
{
    if (!s_open) {
        if (pixels) *pixels = NULL;
        if (w) *w = 0;
        if (h) *h = 0;
        return 0;
    }
    if (s_dirty)
        rasterize_panel();
    if (pixels) *pixels = s_panel;
    if (w) *w = SSM_W;
    if (h) *h = SSM_H;
    return 1;
}
