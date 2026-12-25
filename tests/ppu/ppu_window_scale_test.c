/* Synthetic regression for PpuSetWidescreenWindowScale.
 *
 * A full-screen wipe (FFMQ's box closing on the hero before a battle) is the
 * colour window: window 1 on the colour layer, $2130 clip-to-black outside
 * it, edges per line. Its edges are native coordinates, so without scaling
 * the margins are black from the wipe's first frame and the box closes over
 * the 4:3 picture only. Scaled about the box's own centre c, native [0, c]
 * maps onto [-left, c] and [c, 256] onto [c, 256 + right].
 *
 * The scene is BG1 with no transparent pixel anywhere, so a frame column is
 * black exactly where the colour window clips it. The load-bearing
 * assertions:
 *   1. without the policy the window keeps native edges (a window pinned at
 *      0/255 already means the screen edge; one pixel in from it, the
 *      margins go black): the default is unchanged;
 *   2. a near-full-screen window [3, 252] scaled covers almost the whole
 *      widened frame, and [0, 255] all of it;
 *   3. a centred box scales proportionally and stays centred;
 *   4. an off-centre box grows on both sides by the room each side has, and
 *      a box shrunk to its centre stays on that point (it closes where the
 *      game closes it);
 *   5. asymmetric margins (a room edge) map 0 and 256 onto the live edges;
 *   6. no margins (budget 0, or margins 0): the policy changes nothing;
 *   7. PpuSetExtraSpace resets the policy, and a zero mask disables it;
 *   8. PpuSetWidescreenWindowOpen makes window 1 the whole live line on its
 *      layers only, also over scaling and for a closed (empty) window.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snes/ppu.h"
#include "snes/snes.h"

Snes *g_snes;

/* ppu.c reaches runtime globals defined elsewhere; none take part here. */
int snes_frame_counter;
unsigned char g_snesrecomp_last_hdmaen;

uint16_t WsShadowTile(int layer, int screen_x, uint32_t wrapped_y,
                      uint16_t hscroll, uint16_t map_word_offset,
                      uint16_t real_tile) {
    (void)layer; (void)screen_x; (void)wrapped_y; (void)hscroll;
    (void)map_word_offset;
    return real_tile;
}
bool WsShadowWorldPixel(int layer, int screen_x, uint32_t y, uint16_t scroll,
                        int32_t *world_x, int32_t *world_y) {
    (void)layer; (void)screen_x; (void)y; (void)scroll;
    (void)world_x; (void)world_y;
    return false;
}
bool WsShadowLayerActive(int layer) { (void)layer; return false; }
uint32_t WsShadowWorldX(int layer) { (void)layer; return 0; }
uint32_t WsShadowPresentWorldY(int layer, int screen_x) {
    (void)layer; (void)screen_x; return 0;
}
uint32_t WsShadowScrollY(int layer) { (void)layer; return 0; }
void WsShadowOnVramWrite(uint16_t word_adr, uint16_t value) {
    (void)word_adr; (void)value;
}

enum {
    kBudget = 43,
    kWide = kPpuXPixels + 2 * kBudget,   /* 342: the 16:9 frame */
    kRows = 24,
    kLine = 20,
    kSlack = 64,
    kCharBaseWords = 0x1000,
};

static int failures;

static void check(bool condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        failures++;
    }
}

static void put_tile_row(Ppu *ppu, int tile, int row, const int *px) {
    uint16_t w0 = 0, w1 = 0;
    for (int p = 0; p < 8; p++) {
        int v = px[p] & 0xf, bit = 7 - p;
        w0 |= (uint16_t)(((v >> 0) & 1) << bit);
        w0 |= (uint16_t)(((v >> 1) & 1) << (bit + 8));
        w1 |= (uint16_t)(((v >> 2) & 1) << bit);
        w1 |= (uint16_t)(((v >> 3) & 1) << (bit + 8));
    }
    ppu->vram[(kCharBaseWords + tile * 16 + row) & 0x7fff] = w0;
    ppu->vram[(kCharBaseWords + tile * 16 + 8 + row) & 0x7fff] = w1;
}

/* Mode 1, BG1 only, 64x64 map of opaque tiles (colours 1..15, none black). */
static void setup_scene(Ppu *ppu) {
    ppu->inidisp = 0x0f;
    ppu->bgmode = 1;
    ppu->screenEnabled[0] = 0x01;
    ppu->screenEnabled[1] = 0x00;
    ppu->screenWindowed[0] = 0x00;
    ppu->screenWindowed[1] = 0x00;
    ppu->bgXsc[0] = 0x03;
    ppu->bgTileAdr = 0x0001;
    ppu->vScroll[0] = 0;
    ppu->hScroll[0] = 128;
    memset(ppu->vram, 0, sizeof ppu->vram);
    ppu->cgram[0] = 0x0000;
    for (int i = 1; i < 256; i++) ppu->cgram[i] = (uint16_t)(0x0421 * ((i & 0x1f) | 1));
    for (int t = 1; t <= 8; t++)
        for (int row = 0; row < 8; row++) {
            int px[8];
            for (int p = 0; p < 8; p++) px[p] = ((t + p + row) % 15) + 1;
            put_tile_row(ppu, t, row, px);
        }
    for (int i = 0; i < 0x1000; i++) ppu->vram[i] = (uint16_t)((i & 7) + 1);
}

typedef struct {
    int budget, left, right;   /* extra space and live margins */
    int wl, wr;                /* window 1 (native coordinates) */
    int mask;                  /* scale layer mask; -1 = never call the API */
    bool reset_after;          /* PpuSetExtraSpace again after the call */
} Case;

static uint8_t s_open;   /* window 1 open layer mask for the next render */

/* Render one line; returns the row (width budget*2+256). */
static const uint32_t *render(Ppu *ppu, uint32_t *buf, const Case *c) {
    const int width = kPpuXPixels + 2 * c->budget;
    const size_t stride = (size_t)(width + kSlack);
    memset(buf, 0, sizeof(uint32_t) * stride * kRows);
    ppu_reset(ppu);
    PpuBeginDrawing(ppu, (uint8_t *)buf, sizeof(uint32_t) * stride,
                    kPpuRenderFlags_NewRenderer);
    setup_scene(ppu);
    PpuSetExtraSpace(ppu, (uint16_t)c->budget);
    PpuSetExtraSideSpace(ppu, c->left, c->right, 0);
    if (c->mask >= 0) PpuSetWidescreenWindowScale(ppu, (uint8_t)c->mask, 0x01);
    PpuSetWidescreenWindowOpen(ppu, s_open);
    if (c->reset_after) {
        PpuSetExtraSpace(ppu, (uint16_t)c->budget);
        PpuSetExtraSideSpace(ppu, c->left, c->right, 0);
    }
    ppu_write(ppu, 0x23, 0x00);
    ppu_write(ppu, 0x24, 0x00);
    ppu_write(ppu, 0x25, 0x20);           /* colour window: window 1 */
    ppu_write(ppu, 0x26, (uint8_t)c->wl);
    ppu_write(ppu, 0x27, (uint8_t)c->wr);
    ppu_write(ppu, 0x30, 0x40);           /* clip to black outside it */
    ppu_runLine(ppu, 0);
    ppu_runLine(ppu, kLine);
    return buf + stride * (size_t)(kLine - 1);
}

/* The lit span of a row, in native coordinates (frame column - extraFrameLeft
 * ... ). Returns false if the lit columns are not one contiguous run. */
static bool lit_span(const Ppu *ppu, const uint32_t *row, int width, int *lo,
                     int *hi) {
    int first = -1, last = -1, runs = 0;
    for (int col = 0; col < width; col++) {
        const bool lit = (row[col] & 0xffffff) != 0;
        if (lit && (col == 0 || !((row[col - 1] & 0xffffff) != 0))) runs++;
        if (lit) { if (first < 0) first = col; last = col; }
    }
    *lo = first - (int)ppu->extraFrameLeft;
    *hi = last - (int)ppu->extraFrameLeft;
    return runs == 1;
}

static void expect_span(Ppu *ppu, uint32_t *buf, const Case *c, int lo, int hi,
                        const char *label) {
    const uint32_t *row = render(ppu, buf, c);
    const int width = kPpuXPixels + 2 * c->budget;
    int a = 0, b = 0;
    char msg[200];
    const bool one = lit_span(ppu, row, width, &a, &b);
    snprintf(msg, sizeof msg, "%s: one lit run", label);
    check(one, msg);
    snprintf(msg, sizeof msg, "%s: lit native span [%d, %d], expected [%d, %d]",
             label, a, b, lo, hi);
    check(a == lo && b == hi, msg);
    for (int i = 0; i < kSlack; i++)
        if (row[width + i]) {
            snprintf(msg, sizeof msg, "%s: nothing past the frame", label);
            check(false, msg);
            break;
        }
}

int main(void) {
    Ppu *ppu = ppu_init();
    if (!ppu) return 2;
    uint32_t *buf = calloc((size_t)(kWide + kSlack) * kRows, sizeof(uint32_t));
    uint32_t *buf2 = calloc((size_t)(kWide + kSlack) * kRows, sizeof(uint32_t));
    if (!buf || !buf2) return 2;
    const int B = kBudget;

    /* 1. Default: native edges. */
    expect_span(ppu, buf, &(Case){B, B, B, 0, 255, -1, false}, -B, 255 + B,
                "no policy, pinned full-screen window");
    expect_span(ppu, buf, &(Case){B, B, B, 3, 252, -1, false}, 3, 252,
                "no policy, near-full-screen window");
    expect_span(ppu, buf, &(Case){B, B, B, 64, 191, -1, false}, 64, 191,
                "no policy, centred box");

    /* 2. Full screen scaled is the whole frame. */
    expect_span(ppu, buf, &(Case){B, B, B, 0, 255, 0x20, false}, -B, 255 + B,
                "scaled full-screen window");
    expect_span(ppu, buf, &(Case){B, B, B, 3, 252, 0x20, false},
                -B + 3 * 342 / 256, (256 + 125 * 342 / 128) / 2 - 1,
                "scaled near-full-screen window");

    /* 3. Centred box: proportional, still centred (342/256 of its width). */
    expect_span(ppu, buf, &(Case){B, B, B, 64, 191, 0x20, false},
                -B + 64 * 342 / 256, (256 + 128 * 342 / 256) / 2 - 1,
                "scaled centred box");
    {
        const uint32_t *row = render(ppu, buf, &(Case){B, B, B, 64, 191, 0x20, false});
        int a, b;
        lit_span(ppu, row, kWide, &a, &b);
        check(a + b >= 254 && a + b <= 256, "scaled centred box stays centred");
        check(b - a + 1 >= 128 * 342 / 256 - 1 && b - a + 1 <= 128 * 342 / 256 + 1,
              "scaled centred box grows by 342/256");
    }

    /* 4. Off-centre box [150, 191] (centre 171): contains its centre and
     * grows on both sides. */
    {
        const uint32_t *row = render(ppu, buf, &(Case){B, B, B, 150, 191, 0x20, false});
        int a, b;
        check(lit_span(ppu, row, kWide, &a, &b), "off-centre box: one lit run");
        check(a < 150 && b > 191, "off-centre box grows on both sides");
        check(a <= 170 && b >= 171, "off-centre box contains its centre");
    }
    {
        const uint32_t *row = render(ppu, buf, &(Case){B, B, B, 170, 171, 0x20, false});
        int a, b;
        check(lit_span(ppu, row, kWide, &a, &b), "box at its centre: one lit run");
        check(a >= 168 && b <= 173 && a <= 170 && b >= 171,
              "box shrunk to its centre stays on that point");
    }

    /* 5. Asymmetric margins (left 0 at a room edge). */
    expect_span(ppu, buf, &(Case){B, 0, B, 3, 252, 0x20, false},
                3 * 299 / 256, (256 + 125 * (2 * 299 - 256) / 128) / 2 - 1,
                "scaled near-full screen, left wall");
    expect_span(ppu, buf, &(Case){B, B, 0, 3, 252, 0x20, false},
                -B + 3 * (256 + 2 * B) / 256, 252, "scaled near-full screen, right wall");

    /* 6. Nothing to scale into. */
    {
        const Case on = {0, 0, 0, 64, 191, 0x20, false}, off = {0, 0, 0, 64, 191, -1, false};
        const uint32_t *a = render(ppu, buf, &on);
        const uint32_t *b = render(ppu, buf2, &off);
        check(!memcmp(a, b, sizeof(uint32_t) * kPpuXPixels),
              "budget 0: scaled row identical to the native one");
    }
    expect_span(ppu, buf, &(Case){B, 0, 0, 64, 191, 0x20, false}, 64, 191,
                "margins 0: native edges");

    /* 7. Reset and mask. */
    expect_span(ppu, buf, &(Case){B, B, B, 64, 191, 0x20, true}, 64, 191,
                "PpuSetExtraSpace resets the policy");
    expect_span(ppu, buf, &(Case){B, B, B, 64, 191, 0x01, false}, 64, 191,
                "colour layer not in the mask: native edges");

    /* 8. Window 1 open. */
    s_open = 0x20;
    expect_span(ppu, buf, &(Case){B, B, B, 64, 191, -1, false}, -B, 255 + B,
                "open window: whole frame");
    expect_span(ppu, buf, &(Case){B, 0, B, 64, 191, 0x20, false}, 0, 255 + B,
                "open window over scaling, left wall");
    expect_span(ppu, buf, &(Case){B, B, B, 200, 100, -1, false}, -B, 255 + B,
                "open window: a closed game window");
    s_open = 0x01;
    expect_span(ppu, buf, &(Case){B, B, B, 64, 191, -1, false}, 64, 191,
                "open window, colour layer not in the mask");
    s_open = 0x20;
    expect_span(ppu, buf, &(Case){B, B, B, 64, 191, -1, true}, 64, 191,
                "PpuSetExtraSpace resets the open window");

    free(buf);
    free(buf2);
    if (failures) {
        fprintf(stderr, "ppu_window_scale_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("ppu_window_scale_test: OK\n");
    return 0;
}
