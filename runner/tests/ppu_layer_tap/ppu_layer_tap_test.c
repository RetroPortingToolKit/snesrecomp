/* Standalone verification for the read-only secondary PPU layer tap.
 * Verifies byte-identical PPU output when tap is off or on, preservation of
 * game-owned overlayRenderBuffer/overlayCaptures, simultaneous widescreen
 * capture of BG1, sub-screen-only BG2, BG3, and OBJ, ppu_reset persistence,
 * and SnesRasterImageCanDefer gating. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snes/ppu.h"
#include "snes/raster_image.h"
#include "snes/snes.h"

Snes *g_snes = NULL;
int snes_frame_counter = 0;
unsigned char g_snesrecomp_last_hdmaen = 0;

uint16_t WsShadowTile(int layer, int screen_x, uint32_t wrapped_y,
                      uint16_t h_scroll, uint16_t map_word_adr,
                      uint16_t real_tile) {
    (void)layer;
    (void)screen_x;
    (void)wrapped_y;
    (void)h_scroll;
    (void)map_word_adr;
    return real_tile;
}

bool WsShadowLayerActive(int layer) {
    (void)layer;
    return false;
}

bool WsShadowWorldPixel(int layer, int screen_x, uint32_t y, uint16_t scroll,
                        int32_t *world_x, int32_t *world_y) {
    (void)layer;
    (void)screen_x;
    (void)y;
    (void)scroll;
    (void)world_x;
    (void)world_y;
    return false;
}

uint32_t WsShadowWorldX(int layer) {
    (void)layer;
    return 0;
}

uint32_t WsShadowWorldY(int layer) {
    (void)layer;
    return 0;
}

uint32_t WsShadowPresentWorldY(int layer, int screen_x) {
    (void)layer;
    (void)screen_x;
    return 0;
}

uint32_t WsShadowScrollX(int layer) {
    (void)layer;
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

static int check(bool cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        return 1;
    }
    return 0;
}

enum {
    kWsExtra = 64,
    kFrameW = kPpuXPixels + kWsExtra * 2, /* 384 */
    kFrameH = 32,
};

static uint32_t s_frame_base[kFrameW * kFrameH];
static uint32_t s_frame_tap[kFrameW * kFrameH];
static uint32_t s_overlay_base[kFrameW * kFrameH];
static uint32_t s_overlay_tap[kFrameW * kFrameH];
static uint32_t s_tap_bufs[kPpuOverlaySource_Count][kFrameW * kFrameH];

static uint32_t expected_argb(const Ppu *ppu, uint16_t bgr15) {
    return 0xff000000u |
           ((uint32_t)ppu->brightnessMult[bgr15 & 0x1f] << 16) |
           ((uint32_t)ppu->brightnessMult[(bgr15 >> 5) & 0x1f] << 8) |
           (uint32_t)ppu->brightnessMult[(bgr15 >> 10) & 0x1f];
}

static void populate_scene(Ppu *ppu) {
    ppu_reset(ppu);
    memset(ppu->vram, 0, sizeof(ppu->vram));
    memset(ppu->cgram, 0, sizeof(ppu->cgram));
    for (int i = 0; i < 128; i++)
        ppu->oam[i * 2] = 0xf000;
    memset(ppu->highOam, 0, sizeof(ppu->highOam));

    /* Distinct RGB555 palette colors:
     * BG1 (palette 0, index 1): red   (0x001f)
     * BG2 (palette 1, index 17): green (0x03e0)
     * BG3 (palette 0, index 2): blue  (0x7c00)
     * OBJ (palette 0, index 0x81): yellow (0x03ff) */
    ppu->cgram[0] = 0x0000;
    ppu->cgram[1] = 0x001f;
    ppu->cgram[2] = 0x7c00;
    ppu->cgram[17] = 0x03e0;
    ppu->cgram[0x81] = 0x03ff;

    /* Tile 1 at VRAM 0x1000 (4bpp, 16 words/tile): solid color index 1 */
    for (int row = 0; row < 8; row++) {
        ppu->vram[0x1000 + 16 + row] = 0x00ff;
        ppu->vram[0x1000 + 16 + 8 + row] = 0x0000;
    }
    /* Tile 2 at VRAM 0x2000 (2bpp, 8 words/tile): solid color index 2 */
    for (int row = 0; row < 8; row++) {
        ppu->vram[0x2000 + 16 + row] = 0xff00;
    }
    /* OBJ tile 1 at VRAM 0x0000 (4bpp, 16 words/tile): solid color index 1 */
    for (int row = 0; row < 8; row++) {
        ppu->vram[16 + row] = 0x00ff;
        ppu->vram[16 + 8 + row] = 0x0000;
    }

    /* Tilemaps:
     * BG1 map at 0x3000 (bgXsc[0] = 0x30): tile 1, palette 0
     * BG2 map at 0x3400 (bgXsc[1] = 0x34): tile 1, palette 1 (bits 10..12 = 1 -> 0x0400)
     * BG3 map at 0x3800 (bgXsc[2] = 0x38): tile 2, palette 0 */
    for (int i = 0; i < 0x400; i++) {
        ppu->vram[0x3000 + i] = 0x0001;
        ppu->vram[0x3400 + i] = 0x0401;
        ppu->vram[0x3800 + i] = 0x0002;
    }

    /* Mode 1, full brightness */
    ppu->inidisp = 0x0f;
    ppu->bgmode = 1;
    ppu->bgXsc[0] = 0x30;
    ppu->bgXsc[1] = 0x34;
    ppu->bgXsc[2] = 0x38;
    /* BG1 & BG2 tiles at 0x1000, BG3 tiles at 0x2000 */
    ppu->bgTileAdr = 0x0211;
    /* OBJ tiles at 0x0000, 8x8 sprites */
    ppu->obsel = 0x00;

    /* Main screen: BG1 (bit 0), BG3 (bit 2), OBJ (bit 4).
     * Sub screen: BG2 ONLY (bit 1), with color math active so subscreen renders
     * (matching SMW castle arches / translucent subscreen layers). */
    ppu->screenEnabled[0] = 0x15;
    ppu->screenEnabled[1] = 0x02;
    ppu->cgwsel = 0x02;  /* addSubscreen = 1 */
    ppu->cgadsub = 0x21; /* math on BG1 + backdrop */

    /* Place one 8x8 sprite at screen (x=40, y=8), tile 1, prio 3 */
    ppu->oam[0] = (uint16_t)((8 << 8) | 40);
    ppu->oam[1] = (uint16_t)(0x3001);

    /* Enable widescreen (384px = 256 + 64 left + 64 right) */
    PpuSetExtraSpace(ppu, kWsExtra);
}

static void run_lines(Ppu *ppu, uint32_t *frame_buf) {
    PpuBeginDrawing(ppu, (uint8_t *)frame_buf, kFrameW * sizeof(uint32_t),
                    kPpuRenderFlags_NewRenderer);
    ppu_runLine(ppu, 0);
    for (int line = 1; line <= kFrameH; line++)
        ppu_runLine(ppu, line);
}

static size_t count_color(const uint32_t *buf, size_t count, uint32_t color) {
    size_t n = 0;
    for (size_t i = 0; i < count; i++)
        if (buf[i] == color) n++;
    return n;
}

int main(void) {
    int failures = 0;
    Ppu *ppu = ppu_init();
    failures += check(ppu != NULL, "ppu_init");
    if (!ppu) return 1;

    /* 1. Argument validation & raster_image deferral gating */
    failures += check(!PpuBindTapSurface(NULL, kPpuOverlaySource_Bg1,
                                         s_tap_bufs[0], kFrameW * 4, kFrameH),
                      "reject NULL ppu");
    failures += check(!PpuBindTapSurface(ppu, kPpuOverlaySource_Count,
                                         s_tap_bufs[0], kFrameW * 4, kFrameH),
                      "reject invalid source");
    failures += check(!PpuBindTapSurface(ppu, kPpuOverlaySource_Bg1,
                                         s_tap_bufs[0], 255 * 4, kFrameH),
                      "reject too-narrow pitch");
    failures += check(!PpuBindTapSurface(ppu, kPpuOverlaySource_Bg1,
                                         s_tap_bufs[0], kFrameW * 4 + 2, kFrameH),
                      "reject unaligned pitch");
    failures += check(!PpuBindTapSurface(ppu, kPpuOverlaySource_Bg1,
                                         s_tap_bufs[0], kFrameW * 4, 0),
                      "reject zero height for non-NULL buffer");

    ppu_reset(ppu);
    failures += check(SnesRasterImageCanDefer(ppu),
                      "raster_image can defer when overlay and tap are off");
    failures += check(PpuBindTapSurface(ppu, kPpuOverlaySource_Bg1,
                                        s_tap_bufs[0], kFrameW * 4, kFrameH),
                      "bind tap BG1");
    failures += check(!SnesRasterImageCanDefer(ppu),
                      "raster_image bypasses deferral when tap is bound");
    PpuClearTapBindings(ppu);
    failures += check(SnesRasterImageCanDefer(ppu),
                      "raster_image defers again after PpuClearTapBindings");

    /* 2. Baseline render: Tap OFF, game-owned overlayRenderBuffer[BG3] ON
     * (with RemoveFromGame, matching Zelda native HUD / SMW Falcon). */
    PpuClearOverlayBindings(ppu);
    PpuClearTapBindings(ppu);
    memset(s_frame_base, 0x33, sizeof(s_frame_base));
    memset(s_overlay_base, 0, sizeof(s_overlay_base));
    populate_scene(ppu);
    failures += check(PpuBindOverlaySurface(ppu, kPpuOverlaySource_Bg3,
                                            (uint8_t *)s_overlay_base,
                                            kFrameW * sizeof(uint32_t)),
                      "bind game overlay BG3");
    failures += check(PpuSetOverlayCapture(ppu, kPpuOverlaySource_Bg3,
                                           0, 0, 64, 16,
                                           kPpuOverlayFlag_RemoveFromGame),
                      "set game overlay BG3 capture");
    run_lines(ppu, s_frame_base);

    const uint32_t c_bg1 = expected_argb(ppu, 0x001f);
    const uint32_t c_bg2 = expected_argb(ppu, 0x03e0);
    const uint32_t c_bg3 = expected_argb(ppu, 0x7c00);
    const uint32_t c_obj = expected_argb(ppu, 0x03ff);
    failures += check(count_color(s_overlay_base, kFrameW * kFrameH, c_bg3) == 64u * 16u,
                      "baseline game overlay BG3 captured 64x16 rect");

    /* 3. Tap ON alongside active game-owned overlayRenderBuffer[BG3]. */
    memset(s_frame_tap, 0x33, sizeof(s_frame_tap));
    memset(s_overlay_tap, 0, sizeof(s_overlay_tap));
    memset(s_tap_bufs, 0xaa, sizeof(s_tap_bufs));
    PpuClearOverlayBindings(ppu);
    populate_scene(ppu);
    failures += check(PpuBindOverlaySurface(ppu, kPpuOverlaySource_Bg3,
                                            (uint8_t *)s_overlay_tap,
                                            kFrameW * sizeof(uint32_t)),
                      "bind game overlay BG3 (tap run)");
    failures += check(PpuSetOverlayCapture(ppu, kPpuOverlaySource_Bg3,
                                           0, 0, 64, 16,
                                           kPpuOverlayFlag_RemoveFromGame),
                      "set game overlay BG3 capture (tap run)");

    for (int s = 0; s < kPpuOverlaySource_Count; s++) {
        failures += check(PpuBindTapSurface(ppu, (PpuOverlaySource)s,
                                            s_tap_bufs[s],
                                            (uint32_t)(kFrameW * sizeof(uint32_t)),
                                            kFrameH),
                          "bind tap surface");
    }

    /* Confirm overlay bindings/captures were completely untouched by tap bind */
    failures += check(ppu->overlayRenderBuffer[kPpuOverlaySource_Bg3] ==
                          (uint8_t *)s_overlay_tap,
                      "overlayRenderBuffer[BG3] untouched by PpuBindTapSurface");
    failures += check(ppu->overlayCaptures[kPpuOverlaySource_Bg3].x1 == 64 &&
                          ppu->overlayCaptures[kPpuOverlaySource_Bg3].y1 == 16 &&
                          ppu->overlayCaptures[kPpuOverlaySource_Bg3].flags ==
                              kPpuOverlayFlag_RemoveFromGame,
                      "overlayCaptures[BG3] untouched by PpuBindTapSurface");

    run_lines(ppu, s_frame_tap);

    /* Byte-identical main PPU frame AND game overlay surface */
    failures += check(memcmp(s_frame_base, s_frame_tap, sizeof(s_frame_base)) == 0,
                      "renderBuffer byte-identical with tap ON vs OFF");
    failures += check(memcmp(s_overlay_base, s_overlay_tap, sizeof(s_overlay_base)) == 0,
                      "game overlayRenderBuffer[BG3] byte-identical with tap ON");

    /* BG1 captured across full widescreen width (left margin, center, right margin) */
    failures += check(s_tap_bufs[kPpuOverlaySource_Bg1][0] == c_bg1 &&
                          s_tap_bufs[kPpuOverlaySource_Bg1][kWsExtra + 10] == c_bg1 &&
                          s_tap_bufs[kPpuOverlaySource_Bg1][kFrameW - 1] == c_bg1,
                      "tap BG1 captured full widescreen row");
    failures += check(count_color(s_tap_bufs[kPpuOverlaySource_Bg1],
                                  kFrameW * kFrameH, c_bg1) == kFrameW * kFrameH,
                      "tap BG1 captured all widescreen pixels");

    /* Sub-screen-only BG2 (TS only) captured across full widescreen width */
    failures += check(s_tap_bufs[kPpuOverlaySource_Bg2][0] == c_bg2 &&
                          s_tap_bufs[kPpuOverlaySource_Bg2][kWsExtra + 10] == c_bg2 &&
                          s_tap_bufs[kPpuOverlaySource_Bg2][kFrameW - 1] == c_bg2,
                      "tap BG2 captured sub-screen-only layer across widescreen");
    failures += check(count_color(s_tap_bufs[kPpuOverlaySource_Bg2],
                                  kFrameW * kFrameH, c_bg2) == kFrameW * kFrameH,
                      "tap BG2 captured all sub-screen pixels");

    /* BG3 captured simultaneously while game overlay also owns BG3 */
    failures += check(count_color(s_tap_bufs[kPpuOverlaySource_Bg3],
                                  kFrameW * kFrameH, c_bg3) == kPpuXPixels * kFrameH,
                      "tap BG3 captured native BG3 pixels alongside game overlay");

    /* OBJ captured sprite at (x=40, y=8..15) placed at frame column kWsExtra+40 */
    failures += check(s_tap_bufs[kPpuOverlaySource_Obj][9 * kFrameW + kWsExtra + 40] == c_obj,
                      "tap OBJ captured sprite at widescreen frame column");
    failures += check(count_color(s_tap_bufs[kPpuOverlaySource_Obj],
                                  kFrameW * kFrameH, c_obj) == 64u,
                      "tap OBJ captured exact 8x8 sprite pixel count");

    /* 4. ppu_reset preserves tap bindings; PpuClearTapBindings preserves overlay */
    ppu_reset(ppu);
    for (int s = 0; s < kPpuOverlaySource_Count; s++) {
        failures += check(ppu->tapRenderBuffer[s] == s_tap_bufs[s] &&
                              ppu->tapRenderPitch[s] == kFrameW * sizeof(uint32_t),
                          "ppu_reset preserved tap bindings");
    }
    PpuClearTapBindings(ppu);
    for (int s = 0; s < kPpuOverlaySource_Count; s++) {
        failures += check(ppu->tapRenderBuffer[s] == NULL &&
                              ppu->tapRenderPitch[s] == 0,
                          "PpuClearTapBindings cleared tap slot");
    }
    failures += check(ppu->overlayRenderBuffer[kPpuOverlaySource_Bg3] ==
                          (uint8_t *)s_overlay_tap,
                      "PpuClearTapBindings preserved game overlayRenderBuffer");

    /* 5. Widescreen BG3 HUD split (Zelda values: 64, 64, 160, always visible,
     * 43 px margin): output with all taps bound must equal output without. */
    {
        enum { kZeldaExtra = 43, kZeldaW = 256 + 2 * kZeldaExtra };
        static uint32_t z_base[kZeldaW * kFrameH];
        static uint32_t z_tap[kZeldaW * kFrameH];
        static uint32_t z_tap_bufs[kPpuOverlaySource_Count][kZeldaW * kFrameH];

        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        ppu->screenEnabled[0] = 0x04;
        PpuSetExtraSpace(ppu, kZeldaExtra);
        PpuSetWidescreenHudSplit(ppu, 64, 64, 160);
        PpuSetWidescreenHudAlwaysVisible(ppu, true);
        memset(z_base, 0, sizeof(z_base));
        PpuBeginDrawing(ppu, (uint8_t *)z_base, kZeldaW * sizeof(uint32_t), 0);
        ppu_runLine(ppu, 0);
        for (int line = 1; line <= kFrameH; line++) ppu_runLine(ppu, line);

        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        ppu->screenEnabled[0] = 0x04;
        PpuSetExtraSpace(ppu, kZeldaExtra);
        PpuSetWidescreenHudSplit(ppu, 64, 64, 160);
        PpuSetWidescreenHudAlwaysVisible(ppu, true);
        memset(z_tap, 0, sizeof(z_tap));
        memset(z_tap_bufs, 0xaa, sizeof(z_tap_bufs));
        for (int s = 0; s < kPpuOverlaySource_Count; s++) {
            failures += check(PpuBindTapSurface(ppu, (PpuOverlaySource)s,
                                                z_tap_bufs[s],
                                                (uint32_t)(kZeldaW * sizeof(uint32_t)),
                                                kFrameH),
                              "bind Zelda HUD-split tap surface");
        }
        PpuBeginDrawing(ppu, (uint8_t *)z_tap, kZeldaW * sizeof(uint32_t), 0);
        ppu_runLine(ppu, 0);
        for (int line = 1; line <= kFrameH; line++) ppu_runLine(ppu, line);

        failures += check(memcmp(z_base, z_tap, sizeof(z_base)) == 0,
                          "Zelda widescreen BG3 HUD split byte-identical with taps bound");
        failures += check((PpuTapLineCapturedMask(ppu, 0) & (1u << kPpuOverlaySource_Bg3)) != 0,
                          "PpuTapLineCapturedMask reports BG3 captured on Mode 1 row");
    }

    /* 6. Legacy fallback line (Mode 4) clears stale tap rows & reports 0 mask */
    {
        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        ppu_write(ppu, 0x05, 0x04); /* BGMODE = Mode 4 (legacy renderer) */
        memset(s_tap_bufs, 0x77, sizeof(s_tap_bufs));
        for (int s = 0; s < kPpuOverlaySource_Count; s++) {
            PpuBindTapSurface(ppu, (PpuOverlaySource)s, s_tap_bufs[s],
                              (uint32_t)(kFrameW * sizeof(uint32_t)), kFrameH);
        }
        run_lines(ppu, s_frame_tap);
        failures += check(s_tap_bufs[kPpuOverlaySource_Bg1][0] == 0 &&
                              s_tap_bufs[kPpuOverlaySource_Bg1][kFrameW * 4 + 10] == 0,
                          "legacy fallback line cleared stale tap rows to 0");
        failures += check(PpuTapLineCapturedMask(ppu, 0) == 0,
                          "legacy fallback line reports 0 captured mask");
    }

    /* 7. OBJ tap still captures sprites removed by a RemoveFromGame overlay */
    {
        static uint32_t obj_ov[kFrameW * kFrameH];
        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        memset(obj_ov, 0, sizeof(obj_ov));
        memset(s_tap_bufs, 0, sizeof(s_tap_bufs));
        failures += check(PpuBindOverlaySurface(ppu, kPpuOverlaySource_Obj,
                                                (uint8_t *)obj_ov,
                                                kFrameW * sizeof(uint32_t)),
                          "bind OBJ overlay surface");
        failures += check(PpuSetOverlayCapture(ppu, kPpuOverlaySource_Obj,
                                               0, 0, 256, kFrameH,
                                               kPpuOverlayFlag_RemoveFromGame),
                          "set OBJ RemoveFromGame overlay");
        failures += check(PpuBindTapSurface(ppu, kPpuOverlaySource_Obj,
                                            s_tap_bufs[kPpuOverlaySource_Obj],
                                            (uint32_t)(kFrameW * sizeof(uint32_t)),
                                            kFrameH),
                          "bind OBJ tap surface");
        run_lines(ppu, s_frame_tap);
        failures += check(count_color(s_tap_bufs[kPpuOverlaySource_Obj],
                                      kFrameW * kFrameH, c_obj) == 64u,
                          "OBJ tap captured sprites even when RemoveFromGame overlay lifted them");
    }

    /* 8. PpuDrawDetachedLine does not clobber live tap rows */
    {
        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        memset(s_tap_bufs, 0x55, sizeof(s_tap_bufs));
        PpuBindTapSurface(ppu, kPpuOverlaySource_Bg1,
                          s_tap_bufs[kPpuOverlaySource_Bg1],
                          (uint32_t)(kFrameW * sizeof(uint32_t)), kFrameH);
        PpuBeginDrawing(ppu, (uint8_t *)s_frame_tap, kFrameW * sizeof(uint32_t), 0);
        PpuDrawDetachedLine(ppu, 0);
        PpuDrawDetachedLine(ppu, 1);
        failures += check(s_tap_bufs[kPpuOverlaySource_Bg1][0] == 0x55555555u,
                          "PpuDrawDetachedLine left bound tap row untouched");
    }

    /* 9. OBJ tap with partial lifting follows OAM order, not higher z */
    {
        static uint32_t obj_ov[kFrameW * kFrameH];
        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        ppu->cgram[0x91] = 0x7C1F; /* magenta for OAM slot 1 */
        const uint32_t c_slot1 = expected_argb(ppu, 0x7C1F);
        /* Slot 0: lower OAM index, priority 0, palette 0 (c_obj) */
        ppu->oam[0] = (uint16_t)((8 << 8) | 40);
        ppu->oam[1] = 0x0001;
        /* Slot 1: higher OAM index, priority 3, palette 1 (c_slot1) */
        ppu->oam[2] = (uint16_t)((8 << 8) | 40);
        ppu->oam[3] = 0x3201;
        memset(obj_ov, 0, sizeof(obj_ov));
        memset(s_tap_bufs, 0, sizeof(s_tap_bufs));
        failures += check(PpuBindOverlaySurface(ppu, kPpuOverlaySource_Obj,
                                                (uint8_t *)obj_ov,
                                                kFrameW * sizeof(uint32_t)),
                          "bind OBJ partial overlay surface");
        failures += check(PpuSetOverlayCapture(ppu, kPpuOverlaySource_Obj,
                                               0, 0, 256, kFrameH,
                                               kPpuOverlayFlag_RemoveFromGame),
                          "set OBJ partial RemoveFromGame overlay");
        failures += check(PpuSetOverlayOamRange(ppu, 0, 1),
                          "limit OBJ overlay to slot 0");
        failures += check(PpuBindTapSurface(ppu, kPpuOverlaySource_Obj,
                                            s_tap_bufs[kPpuOverlaySource_Obj],
                                            (uint32_t)(kFrameW * sizeof(uint32_t)),
                                            kFrameH),
                          "bind OBJ tap for partial lift test");
        run_lines(ppu, s_frame_tap);
        uint32_t got_px = s_tap_bufs[kPpuOverlaySource_Obj][9 * kFrameW + kWsExtra + 40];
        failures += check(got_px == c_obj && got_px != c_slot1,
                          "OBJ partial lift tap follows OAM order (slot 0 wins over prio-3 slot 1)");
    }

    /* 10. PpuTapLineCapturedMask reports OBJ on rows with zero sprites */
    {
        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        for (int i = 0; i < 128; i++) ppu->oam[i * 2] = 0xF000;
        memset(s_tap_bufs, 0, sizeof(s_tap_bufs));
        PpuBindTapSurface(ppu, kPpuOverlaySource_Obj,
                          s_tap_bufs[kPpuOverlaySource_Obj],
                          (uint32_t)(kFrameW * sizeof(uint32_t)), kFrameH);
        run_lines(ppu, s_frame_tap);
        failures += check((PpuTapLineCapturedMask(ppu, 0) & (1u << kPpuOverlaySource_Obj)) != 0,
                          "OBJ captured mask set on sprite-free row when OBJ enabled");
    }

    /* 11. Mode 3 with BG2 overlay capture bound and NO tap renders cleanly */
    {
        static uint32_t m3_base[kFrameW * kFrameH];
        static uint32_t m3_ov[kFrameW * kFrameH];
        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        ppu->bgmode = 3;
        ppu->screenEnabled[0] = 0x03;
        ppu->screenEnabled[1] = 0x00;
        memset(m3_base, 0, sizeof(m3_base));
        run_lines(ppu, m3_base);

        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        ppu->bgmode = 3;
        ppu->screenEnabled[0] = 0x03;
        ppu->screenEnabled[1] = 0x00;
        memset(m3_ov, 0xaa, sizeof(m3_ov));
        memset(s_frame_tap, 0, sizeof(s_frame_tap));
        PpuBindOverlaySurface(ppu, kPpuOverlaySource_Bg2, (uint8_t *)m3_ov,
                              kFrameW * sizeof(uint32_t));
        PpuSetOverlayCapture(ppu, kPpuOverlaySource_Bg2, 0, 0, 64, 16,
                             kPpuOverlayFlag_RemoveFromGame);
        run_lines(ppu, s_frame_tap);
        failures += check(memcmp(m3_base, s_frame_tap, sizeof(m3_base)) == 0,
                          "Mode 3 BG2 overlay capture leaves main frame unchanged with no tap");
        failures += check(m3_ov[0] == 0 && count_color(m3_ov, kFrameW * kFrameH, c_bg2) == 0,
                          "Mode 3 BG2 overlay buffer has zero captured pixels (isolation reverted)");

        /* Also verify Mode 3 BG2 tap is empty and mask bit is 0 when tap is bound */
        PpuClearOverlayBindings(ppu);
        PpuClearTapBindings(ppu);
        populate_scene(ppu);
        ppu->bgmode = 3;
        ppu->screenEnabled[0] = 0x03;
        ppu->screenEnabled[1] = 0x00;
        memset(s_tap_bufs, 0x77, sizeof(s_tap_bufs));
        PpuBindTapSurface(ppu, kPpuOverlaySource_Bg2,
                          s_tap_bufs[kPpuOverlaySource_Bg2],
                          (uint32_t)(kFrameW * sizeof(uint32_t)), kFrameH);
        run_lines(ppu, s_frame_tap);
        failures += check(s_tap_bufs[kPpuOverlaySource_Bg2][0] == 0 &&
                              (PpuTapLineCapturedMask(ppu, 0) & (1u << kPpuOverlaySource_Bg2)) == 0,
                          "Mode 3 BG2 is cleared and not marked captured in tap mask");
    }

    ppu_free(ppu);
    if (failures) {
        fprintf(stderr, "ppu_layer_tap_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("ppu_layer_tap_test: PASS\n");
    return 0;
}
