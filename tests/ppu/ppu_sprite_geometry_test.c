/* Synthetic regression for OBJ range geometry: rectangular OBSEL sizes,
 * X = -256, and the 32-sprite / 34-tile limits. The renderer's per-line
 * evaluation is driven through ppu_runLine, so no ROM is required. */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "snes/ppu.h"
#include "snes/snes.h"

Snes *g_snes;

/* ppu.c references these runtime globals, but this harness links ppu.c alone. */
int snes_frame_counter;
unsigned char g_snesrecomp_last_hdmaen;

uint16_t WsShadowTile(int layer, int screen_x, uint32_t wrapped_y,
                      uint16_t real_tile) {
    (void)layer;
    (void)screen_x;
    (void)wrapped_y;
    return real_tile;
}

bool WsShadowLayerActive(int layer) {
    (void)layer;
    return false;
}

bool WsShadowWorldPixel(int layer, int screen_x, uint32_t y, uint16_t scroll,
                        int32_t *world_x, int32_t *world_y) {
  (void)layer; (void)screen_x; (void)y; (void)scroll;
  (void)world_x; (void)world_y;
  return false;
}

uint32_t WsShadowWorldX(int layer) {
    (void)layer;
    return 0;
}

uint32_t WsShadowPresentWorldY(int layer, int screen_x) {
    (void)layer;
    (void)screen_x;
    return 0;
}

uint32_t WsShadowScrollY(int layer) {
    (void)layer;
    return 0;
}

void WsShadowOnVramWrite(uint16_t word_adr, uint16_t value) {
    (void)word_adr;
    (void)value;
}

static int check(bool condition, const char *message) {
    if (!condition) fprintf(stderr, "FAIL: %s\n", message);
    return condition ? 0 : 1;
}

enum { kPitch = kPpuXPixels * 4 };

static void put_obj(Ppu *ppu, int slot, int raw_x, int y, bool large,
                    uint16_t oam1) {
    int hi = slot >> 2, shift = (slot & 3) * 2;
    ppu->oam[slot * 2] = (uint16_t)((y << 8) | (raw_x & 0xff));
    ppu->oam[slot * 2 + 1] = oam1;
    ppu->highOam[hi] &= (uint8_t)~(3u << shift);
    ppu->highOam[hi] |= (uint8_t)((((raw_x >> 8) & 1) | (large ? 2 : 0)) << shift);
}

/* Tile (row r, column c) of the 16x16-tile sheet is solid color r + 1. */
static void setup(Ppu *ppu, uint8_t *pixels, int obsel_mode) {
    ppu_reset(ppu);
    PpuBeginDrawing(ppu, pixels, kPitch, kPpuRenderFlags_NewRenderer);
    ppu->inidisp = 0x0f;
    ppu->obsel = (uint8_t)(obsel_mode << 5);
    memset(ppu->highOam, 0, sizeof ppu->highOam);
    for (int slot = 0; slot < 128; slot++) ppu->oam[slot * 2] = 0x6400;  /* clear of line 0 at every size */
    for (int r = 0; r < 16; r++)
        for (int c = 0; c < 16; c++) {
            uint8_t color = (uint8_t)(r + 1);
            uint16_t lo = 0, hi = 0;
            for (int bit = 0; bit < 8; bit++) {
                if (color & 1) lo |= (uint16_t)(1u << bit);
                if (color & 2) lo |= (uint16_t)(1u << (8 + bit));
                if (color & 4) hi |= (uint16_t)(1u << bit);
                if (color & 8) hi |= (uint16_t)(1u << (8 + bit));
            }
            for (int row = 0; row < 8; row++) {
                ppu->vram[(r * 16 + c) * 16 + row] = lo;
                ppu->vram[(r * 16 + c) * 16 + 8 + row] = hi;
            }
        }
}

/* Evaluate and draw the line on which a sprite placed at y = 256 - row shows
 * its row `row`. */
static void run_line(Ppu *ppu) {
    ppu_runLine(ppu, 0);
    ppu_runLine(ppu, 1);
}

static int px(Ppu *ppu, int x) { return ppu->objBuffer.data[kPpuLineBorder + x] & 0xf; }

static int count_pixels(Ppu *ppu) {
    int n = 0;
    for (size_t i = 0; i < kPpuBufWidth; i++)
        if ((ppu->objBuffer.data[i] & 0xf) != 0) n++;
    return n;
}

int main(void) {
    uint8_t pixels[kPitch];
    Ppu *ppu = ppu_init();
    int f = 0;
    if (!ppu) return 2;

    /* (4) A normal 8x8 sprite: exactly columns 10..17, no limit flags. */
    setup(ppu, pixels, 0);
    put_obj(ppu, 0, 10, 0, false, 0);
    run_line(ppu);
    f += check(px(ppu, 9) == 0 && px(ppu, 10) == 1 && px(ppu, 17) == 1 &&
               px(ppu, 18) == 0, "normal 8x8 sprite covers columns 10..17");
    f += check(!ppu->rangeOver && !ppu->timeOver, "normal sprite sets no limit flag");
    /* A square 32x32 (mode 3 large) keeps its geometry. */
    setup(ppu, pixels, 3);
    put_obj(ppu, 0, 0, 256 - 31, true, 0);
    run_line(ppu);
    f += check(px(ppu, 31) == 4 && px(ppu, 32) == 0, "square 32x32 width unchanged");

    /* (3) Rectangular sizes. Rows below are relative to the sprite's Y. */
    struct { int mode; bool large; int w, h; } rect[] = {
        {6, false, 16, 32}, {6, true, 32, 64}, {7, false, 16, 32}, {7, true, 32, 32},
    };
    for (unsigned i = 0; i < sizeof rect / sizeof rect[0]; i++) {
        char msg[96];
        int row_hit[] = { 0, rect[i].h / 2, rect[i].h - 1 };
        for (unsigned k = 0; k < 3; k++) {
            setup(ppu, pixels, rect[i].mode);
            put_obj(ppu, 0, 0, 256 - row_hit[k], rect[i].large, 0);
            run_line(ppu);
            snprintf(msg, sizeof msg, "mode %d %s: row %d on the line", rect[i].mode,
                     rect[i].large ? "large" : "small", row_hit[k]);
            f += check(px(ppu, 0) != 0, msg);
            snprintf(msg, sizeof msg, "mode %d %s: width %d", rect[i].mode,
                     rect[i].large ? "large" : "small", rect[i].w);
            f += check(px(ppu, rect[i].w - 1) != 0 && px(ppu, rect[i].w) == 0, msg);
        }
        setup(ppu, pixels, rect[i].mode);
        put_obj(ppu, 0, 0, 256 - rect[i].h, rect[i].large, 0);
        run_line(ppu);
        snprintf(msg, sizeof msg, "mode %d %s: row %d is past the sprite", rect[i].mode,
                 rect[i].large ? "large" : "small", rect[i].h);
        f += check(count_pixels(ppu) == 0, msg);
    }
    /* Vertical flip of a rectangular sprite flips each square half in place:
     * row 0 shows tile row 1 (rows 15..8), row 16 shows tile row 3. */
    setup(ppu, pixels, 6);
    put_obj(ppu, 0, 0, 0, false, 0x8000);
    run_line(ppu);
    f += check(px(ppu, 0) == 2, "rectangular vflip, first half");
    setup(ppu, pixels, 6);
    put_obj(ppu, 0, 0, 256 - 16, false, 0x8000);
    run_line(ppu);
    f += check(px(ppu, 0) == 4, "rectangular vflip, second half");

    /* The tile row wraps within the 16-row character page: character row 12
     * plus sprite tile rows 4..7 lands on page rows 0..3. */
    setup(ppu, pixels, 6);
    put_obj(ppu, 0, 0, 256 - 32, true, 0xc0);
    run_line(ppu);
    f += check(px(ppu, 0) == 1, "tile row wraps within the character page (row 16 -> 0)");
    setup(ppu, pixels, 6);
    put_obj(ppu, 0, 0, 256 - 63, true, 0xc0);
    run_line(ppu);
    f += check(px(ppu, 0) == 4, "tile row wraps within the character page (row 19 -> 3)");

    /* (1) 32 normal sprites plus one at X = -256: the 33rd in OAM order is
     * dropped and the range flag is set. */
    setup(ppu, pixels, 0);
    put_obj(ppu, 0, 256, 0, false, 0);
    for (int s = 1; s <= 31; s++) put_obj(ppu, s, 5 * s, 0, false, 0);
    put_obj(ppu, 32, 192, 0, false, 0);
    run_line(ppu);
    f += check(ppu->rangeOver, "X=-256 sprite counts toward the 32-sprite limit");
    f += check(px(ppu, 5 * 31) != 0, "sprite 31 is kept");
    f += check(px(ppu, 192) == 0, "sprite 32 is dropped");
    /* Without the X=-256 sprite the same 32 fit. */
    setup(ppu, pixels, 0);
    for (int s = 1; s <= 32; s++) put_obj(ppu, s, s == 32 ? 192 : 5 * s, 0, false, 0);
    run_line(ppu);
    f += check(!ppu->rangeOver && px(ppu, 192) != 0, "32 sprites alone are not over");

    /* (2) An X = -256 sprite draws nothing, at any width. */
    for (int mode = 0; mode < 8; mode++) {
        setup(ppu, pixels, mode);
        put_obj(ppu, 0, 256, 0, true, 0);
        put_obj(ppu, 1, 256, 0, false, 0);
        run_line(ppu);
        f += check(count_pixels(ppu) == 0, "X=-256 sprite draws no pixels");
    }

    /* Its tiles take 34-tile budget: 4 sprites of 8 tiles fit, a fifth
     * 8-tile sprite at X = -256 does not. */
    setup(ppu, pixels, 2);
    for (int s = 1; s <= 4; s++) put_obj(ppu, s, 64 * (s - 1), 0, true, 0);
    run_line(ppu);
    f += check(!ppu->timeOver, "32 tiles are within the limit");
    setup(ppu, pixels, 2);
    put_obj(ppu, 0, 256, 0, true, 0);
    for (int s = 1; s <= 4; s++) put_obj(ppu, s, 64 * (s - 1), 0, true, 0);
    run_line(ppu);
    f += check(ppu->timeOver, "X=-256 tiles count toward the 34-tile limit");

    if (f) fprintf(stderr, "%d check(s) failed\n", f);
    else printf("ppu_sprite_geometry_test: ok\n");
    return f ? 1 : 0;
}
