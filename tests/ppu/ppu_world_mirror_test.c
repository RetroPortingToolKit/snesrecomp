/* Synthetic regression for PpuSetWidescreenLayerWorldMirrorBand
 * (WIDESCREEN_PATTERNS P2b: bounded arenas reflect about the authored world
 * edge, not the viewport edge).
 *
 * The scene is a GWED-shaped Mode 1 BG1: a 64x64 tilemap authored only over
 * map px [64, 448), tile 0 either side, with the camera clamped so that the
 * authentic 256 columns never leave the authored span and only the widescreen
 * margins can. No game ROM, generated code, or platform frontend is needed.
 *
 * The load-bearing assertions:
 *   1. every pixel whose tilemap X is inside the authored world renders
 *      byte-identically to the no-policy render (this is what a viewport-space
 *      mirror gets wrong mid-scroll: it discards real authored margin art);
 *   2. every pixel outside it equals the reflected source column;
 *   3. at the camera walls the outermost margin column is non-blank, and
 *      differs from what a viewport-space fold would have produced;
 *   4. with no band configured the wide output is unchanged, and clamp /
 *      mirror bands still win over a world band that overlaps them.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snes/ppu.h"
#include "snes/snes.h"

Snes *g_snes;

/* ppu.c reaches runtime globals defined in snes.c / common_rtl.c and the
 * ws_shadow streaming-tilemap helpers. This harness links ppu.c on its own;
 * none of them participate in the world-mirror policy. */
int snes_frame_counter;
unsigned char g_snesrecomp_last_hdmaen;

uint16_t WsShadowTile(int layer, int screen_x, uint32_t wrapped_y,
                      uint16_t hscroll, uint16_t map_word_offset,
                      uint16_t real_tile) {
    (void)layer; (void)screen_x; (void)wrapped_y; (void)hscroll;
    (void)map_word_offset;
    return real_tile;
}
bool WsShadowLayerActive(int layer) { (void)layer; return false; }
bool WsShadowWorldPixel(int layer, int screen_x, uint32_t y, uint16_t scroll,
                        int32_t *world_x, int32_t *world_y) {
  (void)layer; (void)screen_x; (void)y; (void)scroll;
  (void)world_x; (void)world_y;
  return false;
}
uint32_t WsShadowWorldX(int layer) { (void)layer; return 0; }
uint32_t WsShadowPresentWorldY(int layer, int screen_x) {
    (void)layer; (void)screen_x; return 0;
}
uint32_t WsShadowScrollY(int layer) { (void)layer; return 0; }
void WsShadowOnVramWrite(uint16_t word_adr, uint16_t value) {
    (void)word_adr; (void)value;
}

enum {
    kExtra = 43,                 /* GWED's 16:9 margin, per side */
    kWide = kPpuXPixels + kExtra * 2,
    kWorldLeft = 64,             /* first authored map pixel */
    kWorldRight = 448,           /* one past the last authored map pixel */
    kLine = 1,                   /* ppu_runLine(1) renders framebuffer row 0 */
    kMapBaseWords = 0x0000,
    kCharBaseWords = 0x1000,
};

static int failures;

static void check(bool condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        failures++;
    }
}

/* Write one 4bpp tile row. Pixel 0 is leftmost (plane bit 7), matching the
 * hardware bit order the renderer decodes. */
static void put_tile_row(Ppu *ppu, int tile, int row, const int *px) {
    uint16_t w0 = 0, w1 = 0;
    for (int p = 0; p < 8; p++) {
        int v = px[p] & 0xf;
        int bit = 7 - p;
        w0 |= (uint16_t)(((v >> 0) & 1) << bit);
        w0 |= (uint16_t)(((v >> 1) & 1) << (bit + 8));
        w1 |= (uint16_t)(((v >> 2) & 1) << bit);
        w1 |= (uint16_t)(((v >> 3) & 1) << (bit + 8));
    }
    ppu->vram[(kCharBaseWords + tile * 16 + row) & 0x7fff] = w0;
    ppu->vram[(kCharBaseWords + tile * 16 + 8 + row) & 0x7fff] = w1;
}

/* A 64x64 Mode 1 BG1 whose tilemap holds art only in map px [64,448). Every
 * authored 8px column gets its own tile, so a pixel identifies its source
 * column and a reflection cannot be confused with a fold. */
static void setup_arena_bg1(Ppu *ppu) {
    ppu->inidisp = 0x0f;
    ppu->bgmode = 1;
    ppu->screenEnabled[0] = 0x01;   /* BG1 on the main screen only */
    ppu->screenEnabled[1] = 0x00;
    ppu->screenWindowed[0] = 0x00;
    ppu->screenWindowed[1] = 0x00;
    ppu->bgXsc[0] = 0x03;           /* map at word 0, 64x64 */
    ppu->bgTileAdr = 0x0001;        /* BG1 char base = word 0x1000 */
    ppu->vScroll[0] = 0;

    memset(ppu->vram, 0, sizeof ppu->vram);
    ppu->cgram[0] = 0x0000;
    for (int i = 1; i < 16; i++)
        ppu->cgram[i] = (uint16_t)(0x0421 * i);

    /* 48 authored tile columns, tiles 1..48. Tile n's rows are a shifted ramp
     * so both the tile index and the pixel position are recoverable. */
    for (int t = 1; t <= 48; t++) {
        for (int row = 0; row < 8; row++) {
            int px[8];
            for (int p = 0; p < 8; p++)
                px[p] = ((t * 3 + p * 5 + row) % 15) + 1;
            put_tile_row(ppu, t, row, px);
        }
    }
    /* Tile 0 stays all-zero: transparent, exactly like GWED's unauthored
     * tilemap columns. */
    for (int scr = 0; scr < 2; scr++) {
        for (int row = 0; row < 32; row++) {
            for (int col = 0; col < 32; col++) {
                int tx = scr * 32 + col;         /* 0..63 */
                int tile = 0;
                if (tx >= kWorldLeft / 8 && tx < kWorldRight / 8)
                    tile = tx - kWorldLeft / 8 + 1;
                ppu->vram[kMapBaseWords + scr * 0x400 + row * 32 + col] =
                    (uint16_t)tile;
            }
        }
    }
}

static void render_wide(Ppu *ppu, uint32_t *out, int hscroll,
                        bool world_band, bool clamp_band, bool mirror_band) {
    memset(out, 0, sizeof(uint32_t) * kWide);
    ppu_reset(ppu);
    PpuBeginDrawing(ppu, (uint8_t *)out, sizeof(uint32_t) * kWide,
                    kPpuRenderFlags_NewRenderer);
    setup_arena_bg1(ppu);
    PpuSetExtraSpace(ppu, kExtra);   /* resets layer policies: must come first */
    if (clamp_band)
        PpuSetWidescreenLayerClampBand(ppu, 0, 0, 225);
    if (mirror_band)
        PpuSetWidescreenLayerMirror(ppu, 0x01);
    if (world_band)
        PpuSetWidescreenLayerWorldMirrorBand(ppu, 0, 0, 225, kWorldLeft,
                                             kWorldRight);
    ppu->hScroll[0] = (uint16_t)hscroll;
    ppu_runLine(ppu, 0);
    ppu->hScroll[0] = (uint16_t)hscroll;
    ppu_runLine(ppu, kLine);
}

/* One camera position: compare the world-mirrored render against the
 * unpolicied one, pixel by pixel, using the reflection rule as the oracle. */
static void check_camera(Ppu *ppu, int hscroll, const char *label,
                         bool expect_out_of_world) {
    uint32_t *base = malloc(sizeof(uint32_t) * kWide);
    uint32_t *out = malloc(sizeof(uint32_t) * kWide);
    if (!base || !out) { fprintf(stderr, "FAIL: oom\n"); failures++; return; }

    render_wide(ppu, base, hscroll, false, false, false);
    render_wide(ppu, out, hscroll, true, false, false);

    const int a = kWorldLeft - hscroll;    /* screen x of the world's left edge */
    const int b = kWorldRight - hscroll;   /* screen x one past its right edge */
    int inside_mismatch = 0, reflected_mismatch = 0, reflected_pixels = 0;
    int viewport_fold_differs = 0;
    char msg[160];

    for (int x = -kExtra; x < kPpuXPixels + kExtra; x++) {
        uint32_t got = out[x + kExtra];
        if (x >= a && x < b) {
            if (got != base[x + kExtra])
                inside_mismatch++;
            continue;
        }
        int sx = (x < a) ? 2 * a - 1 - x : 2 * b - 1 - x;
        if (sx < a || sx >= b || sx < -kExtra || sx >= kPpuXPixels + kExtra) {
            if (got != 0)
                reflected_mismatch++;   /* nothing to sample: stays backdrop */
            continue;
        }
        reflected_pixels++;
        if (got != base[sx + kExtra])
            reflected_mismatch++;
        /* What PpuSetWidescreenLayerMirror would have shown here. */
        int fold = (x < 0) ? -x : (2 * kPpuXPixels - 2 - x);
        if (fold >= -kExtra && fold < kPpuXPixels + kExtra &&
            base[fold + kExtra] != got)
            viewport_fold_differs++;
    }

    snprintf(msg, sizeof msg,
             "%s: in-world columns render naturally (byte-identical)", label);
    check(inside_mismatch == 0, msg);
    snprintf(msg, sizeof msg,
             "%s: out-of-world columns equal the reflected source", label);
    check(reflected_mismatch == 0, msg);
    if (expect_out_of_world) {
        snprintf(msg, sizeof msg, "%s: some columns leave the world", label);
        check(reflected_pixels > 0, msg);
        snprintf(msg, sizeof msg,
                 "%s: outermost margin column is non-blank", label);
        check(a > -kExtra ? out[0] != 0 : out[kWide - 1] != 0, msg);
        snprintf(msg, sizeof msg,
                 "%s: world reflection differs from a viewport fold", label);
        check(viewport_fold_differs > 0, msg);
    } else {
        snprintf(msg, sizeof msg,
                 "%s: nothing leaves the world, so nothing is synthesized",
                 label);
        check(reflected_pixels == 0, msg);
        snprintf(msg, sizeof msg, "%s: output identical to no policy at all",
                 label);
        check(memcmp(base, out, sizeof(uint32_t) * kWide) == 0, msg);
    }
    free(base);
    free(out);
}

/* An independent-scrolling BG2/BG3 canvas must follow the physical room's
 * BG1 phase for containment, while keeping all genuine canvas pixels. */
static void render_clipped_canvas_windows(Ppu *ppu, uint32_t *out, int layer,
                                  bool big, bool mosaic, int reference_scroll,
                                  int policy, int extra, uint8_t windows,
                                  int window_op) {
    memset(out, 0, sizeof(uint32_t) * kWide);
    ppu_reset(ppu);
    PpuBeginDrawing(ppu, (uint8_t *)out, sizeof(uint32_t) * kWide,
                    kPpuRenderFlags_NewRenderer);
    setup_arena_bg1(ppu);
    ppu->screenEnabled[0] = (uint8_t)(1u << layer);
    if (windows) {
        ppu->screenWindowed[0] = (uint8_t)(1u << layer);
        ppu->windowsel = (uint32_t)windows << (layer * 4);
        ppu->window1left = 0;
        ppu->window1right = 80;
        ppu->window2left = 160;
        ppu->window2right = 255;
        ppu->wbgobjlog = (uint16_t)(window_op << (layer * 2));
    }
    ppu->bgXsc[layer] = ppu->bgXsc[0];
    ppu->bgTileAdr = (uint16_t)(1u << (layer * 4));
    if (big) ppu->bgmode |= (uint8_t)(0x10u << layer);
    if (mosaic) ppu->mosaic = (uint8_t)(0x30u | (1u << layer));
    PpuSetExtraSpace(ppu, (uint16_t)extra);
    ppu->hScroll[0] = 128; /* Change after configuring: use live PPU phase. */
    if (policy) {
        PpuSetWidescreenLayerWorldClipBand(ppu, (uint8_t)layer, 0, 225,
                                          policy == 5 ? 4 : 0,
                                          kWorldLeft, kWorldRight);
        if (policy == 3)
            PpuSetWidescreenLayerWorldMirrorBand(ppu, (uint8_t)layer, 0, 225,
                                                 kWorldLeft, kWorldRight);
        if (policy == 4) PpuSetExtraSpace(ppu, (uint16_t)extra);
        if (policy == 6) {
            PpuSetWidescreenLayerWorldMirrorBand(ppu, (uint8_t)layer,
                                                 0, 0, 0, 0);
            PpuSetWidescreenLayerWorldClipBandSlot(ppu, 1, (uint8_t)layer,
                                                  0, 225, 0,
                                                  kWorldLeft, kWorldRight);
        }
    }
    if (layer == 2) PpuSetWidescreenBg3Widen(ppu, 1);
    ppu->hScroll[0] = (uint16_t)reference_scroll;
    ppu->hScroll[layer] = big ? 256 : 128;
    ppu_runLine(ppu, 0);
    ppu->hScroll[0] = (uint16_t)reference_scroll;
    ppu->hScroll[layer] = big ? 256 : 128;
    ppu_runLine(ppu, kLine);
}

static void render_clipped_canvas(Ppu *ppu, uint32_t *out, int layer,
                                  bool big, bool mosaic, int reference_scroll,
                                  int policy, int extra) {
    render_clipped_canvas_windows(ppu, out, layer, big, mosaic,
                                  reference_scroll, policy, extra, 0, 0);
}

static void check_world_clip(Ppu *ppu) {
    uint32_t raw[kWide], clipped[kWide];
    const int scrolls[] = {64, 128, 192, 61, 195, 512};
    for (int layer = 1; layer <= 2; ++layer) {
        for (int big = 0; big <= 1; ++big) {
            for (int mosaic = 0; mosaic <= 1; ++mosaic) {
                for (unsigned s = 0; s < sizeof(scrolls)/sizeof(scrolls[0]); ++s) {
                    int scroll = scrolls[s], outside = 0;
                    int kept_bad = 0, clipped_bad = 0;
                    char message[160];
                    render_clipped_canvas(ppu, raw, layer, big, mosaic,
                                          scroll, 0, kExtra);
                    render_clipped_canvas(ppu, clipped, layer, big, mosaic,
                                          scroll, 1, kExtra);
                    for (int x = -kExtra; x < 256 + kExtra; ++x) {
                        int world = scroll + x, index = x + kExtra;
                        if ((x >= 0 && x < 256) ||
                            (world >= kWorldLeft && world < kWorldRight)) {
                            kept_bad += raw[index] != clipped[index];
                        } else {
                            clipped_bad += clipped[index] != 0;
                            outside += raw[index] != 0;
                        }
                    }
                    snprintf(message, sizeof message,
                             "clip layer%d big%d mosaic%d ref%d preserves native/in-room art",
                             layer, big, mosaic, scroll);
                    check(kept_bad == 0, message);
                    snprintf(message, sizeof message,
                             "clip layer%d big%d mosaic%d ref%d hides out-of-room copies",
                             layer, big, mosaic, scroll);
                    check(clipped_bad == 0, message);
                    if (scroll != 128) {
                        snprintf(message, sizeof message,
                                 "clip layer%d big%d mosaic%d ref%d exercises nonblank overflow",
                                 layer, big, mosaic, scroll);
                        check(outside > 0, message);
                    }
                }
            }
        }
        render_clipped_canvas(ppu, raw, layer, false, false, 61, 0, 0);
        render_clipped_canvas(ppu, clipped, layer, false, false, 61, 1, 0);
        check(memcmp(raw, clipped, sizeof raw) == 0,
              "world clip is inert at native width, including camera shake");
        render_clipped_canvas(ppu, raw, layer, false, false, 64, 1, kExtra);
        render_clipped_canvas(ppu, clipped, layer, false, false, 64, 6, kExtra);
        check(memcmp(raw, clipped, sizeof raw) == 0,
              "world clip second slot has the same rendered contract");
        render_clipped_canvas(ppu, raw, layer, false, false, 64, 0, kExtra);
        for (int policy = 3; policy <= 5; ++policy) {
            render_clipped_canvas(ppu, clipped, layer, false, false, 64,
                                  policy, kExtra);
            check(memcmp(raw, clipped, sizeof raw) == 0,
                  policy == 3 ? "mirror setter clears previous canvas clip/reference" :
                  policy == 4 ? "per-frame reset removes canvas clip" :
                                "invalid reference disables canvas clip");
        }
        const uint8_t window_flags[] = {2, 3, 8, 10, 15};
        for (unsigned w = 0; w < sizeof(window_flags); ++w) {
            for (int op = 0; op < 4; ++op) {
                for (int scroll = 61; scroll <= 195; scroll += 134) {
                    render_clipped_canvas_windows(ppu, raw, layer, false,
                        false, scroll, 0, kExtra, window_flags[w], op);
                    render_clipped_canvas_windows(ppu, clipped, layer, false,
                        false, scroll, 1, kExtra, window_flags[w], op);
                    int kept_bad = 0, clipped_bad = 0;
                    for (int x = -kExtra; x < 256 + kExtra; ++x) {
                        int world = scroll + x, index = x + kExtra;
                        if ((x >= 0 && x < 256) ||
                            (world >= kWorldLeft && world < kWorldRight))
                            kept_bad += raw[index] != clipped[index];
                        else
                            clipped_bad += clipped[index] != 0;
                    }
                    check(kept_bad == 0 && clipped_bad == 0,
                          "world clip preserves hardware windows, inverse masks and pinned edges");
                }
            }
        }
    }
}

static void render_world_repeat(Ppu *ppu, uint32_t *out, int layer,
                                bool big, bool mosaic, int scroll,
                                int policy, int extra, int strip) {
    const int width=256+extra*2;
    memset(out,0,sizeof(uint32_t)*(size_t)width);
    ppu_reset(ppu);
    PpuBeginDrawing(ppu,(uint8_t *)out,sizeof(uint32_t)*(size_t)width,
                    kPpuRenderFlags_NewRenderer);
    setup_arena_bg1(ppu);
    /* A destroyed interior section must remain real, never copied outside
     * the room when repeating its undamaged edge strips. */
    for (int y=0;y<32;++y)
        for (int x=24;x<28;++x) ppu->vram[y*32+x]=0;
    ppu->screenEnabled[0]=(uint8_t)(1u<<layer);
    ppu->bgXsc[layer]=ppu->bgXsc[0];
    ppu->bgTileAdr=(uint16_t)(1u<<(layer*4));
    if (big) ppu->bgmode|=(uint8_t)(0x10u<<layer);
    if (mosaic) ppu->mosaic=(uint8_t)(0x30u|(1u<<layer));
    PpuSetExtraSpace(ppu,(uint16_t)extra);
    if (policy) {
        PpuSetWidescreenLayerWorldRepeatBandSlot(ppu,policy==2?1:0,
            (uint8_t)layer,0,225,kWorldLeft,kWorldRight,(uint16_t)strip);
        if (policy==3) PpuSetExtraSpace(ppu,(uint16_t)extra);
        if (policy==4) PpuSetWidescreenLayerWorldMirrorBand(ppu,(uint8_t)layer,0,0,0,0);
        if (policy==5) PpuSetWidescreenLayerWorldClipBand(ppu,(uint8_t)layer,0,0,0,0,0);
        if (policy==6) PpuSetWidescreenLayerWorldRepeatBand(ppu,(uint8_t)layer,0,225,kWorldRight,kWorldLeft,32);
        if (policy==7) PpuSetWidescreenLayerWorldRepeatBand(ppu,(uint8_t)layer,0,225,kWorldLeft,kWorldRight,0);
    }
    if (layer==2) PpuSetWidescreenBg3Widen(ppu,1);
    ppu->hScroll[layer]=(uint16_t)scroll;ppu_runLine(ppu,0);
    ppu->hScroll[layer]=(uint16_t)scroll;ppu_runLine(ppu,kLine);
}

/* Which way a mirrored margin moves when the camera does. The world band
 * reflects about a place on the map, so its margins move with the picture; the
 * viewport mirror reflects about the screen edge, so its margins move against
 * it (and suits only a layer that does not scroll). */
static void check_mirror_motion(Ppu *ppu) {
    enum { kStep = 4 };
    uint32_t before[kWide], after[kWide];
    int world_bad = 0, fold_with = 0, fold_against = 0;
    render_wide(ppu, before, 192 - kStep, true, false, false);
    render_wide(ppu, after, 192, true, false, false);
    for (int i = 0; i < kWide - kStep; i++)
        world_bad += after[i] != before[i + kStep];
    render_wide(ppu, before, 192 - kStep, false, false, true);
    render_wide(ppu, after, 192, false, false, true);
    for (int i = kExtra + kPpuXPixels + kStep; i < kWide - kStep; i++) {
        fold_with += after[i] == before[i + kStep];
        fold_against += after[i] == before[i - kStep];
    }
    check(world_bad == 0, "world mirror: margins move with the picture");
    check(fold_against == kExtra - 2 * kStep && fold_with < fold_against,
          "viewport mirror: margins move against the picture");
}

static void check_world_repeat(Ppu *ppu) {
    enum { extra=214,width=256+extra*2 };
    uint32_t raw[width],repeated[width],slot1[width];
    const int scrolls[]={64,128,192,61,195,512};
    const int strips[]={1,8,32,999};
    for (int layer=0;layer<=2;++layer) {
        for (int big=0;big<=1;++big) for (int mosaic=0;mosaic<=1;++mosaic)
            for (unsigned s=0;s<sizeof scrolls/sizeof scrolls[0];++s)
                for (unsigned w=0;w<sizeof strips/sizeof strips[0];++w) {
                    int scroll=scrolls[s],a=kWorldLeft-scroll,b=kWorldRight-scroll;
                    int strip=strips[w]<b-a?strips[w]:b-a;
                    render_world_repeat(ppu,raw,layer,big,mosaic,scroll,0,extra,strips[w]);
                    render_world_repeat(ppu,repeated,layer,big,mosaic,scroll,1,extra,strips[w]);
                    int bad=0;
                    for (int x=-extra;x<256+extra;++x) {
                        int sx=x;
                        if (x<0||x>=256) {
                            if (x<a) sx=a+strip-1-((a-x-1)%strip);
                            else if (x>=b) sx=b-strip+((x-b)%strip);
                        }
                        uint32_t expected=sx < -extra || sx>=256+extra?0:raw[sx+extra];
                        bad+=repeated[x+extra]!=expected;
                    }
                    check(!bad,"world repeat preserves native/in-room damage and repeats only edge strips (4bpp/2bpp/big/mosaic/shake)");
                }
        render_world_repeat(ppu,repeated,layer,false,false,64,1,extra,32);
        render_world_repeat(ppu,slot1,layer,false,false,64,2,extra,32);
        check(!memcmp(repeated,slot1,sizeof repeated),"world repeat second slot equivalence");
        render_world_repeat(ppu,raw,layer,false,false,61,0,extra,32);
        for (int policy=3;policy<=7;++policy) {
            render_world_repeat(ppu,repeated,layer,false,false,61,policy,extra,32);
            check(!memcmp(raw,repeated,sizeof raw),"world repeat reset/replacement/invalid input clears mode");
        }
        render_world_repeat(ppu,raw,layer,false,false,61,0,0,32);
        render_world_repeat(ppu,repeated,layer,false,false,61,1,0,32);
        check(!memcmp(raw,repeated,256*sizeof(uint32_t)),"world repeat native width/quake is inert");
    }
}

int main(void) {
    Ppu *ppu = ppu_init();
    if (!ppu) return 2;

    /* Left wall: the camera cannot scroll further left, so the whole left
     * margin is off the end of the authored tilemap. */
    check_camera(ppu, 64, "left wall (hScroll 64)", true);
    /* Right wall: mirror image of the above. */
    check_camera(ppu, 192, "right wall (hScroll 192)", true);
    /* Mid-scroll: both margins hold genuine authored art. This is the case a
     * viewport-space mirror or repeat band destroys. */
    check_camera(ppu, 128, "mid-scroll (hScroll 128)", false);

    /* Precedence: a clamp band and a layer mirror each keep the layer out of
     * the margins, so a world band overlapping them must be inert -- the
     * output has to match the clamp/mirror configuration on its own. */
    {
        uint32_t *a = malloc(sizeof(uint32_t) * kWide);
        uint32_t *b = malloc(sizeof(uint32_t) * kWide);
        if (a && b) {
            render_wide(ppu, a, 64, false, true, false);
            render_wide(ppu, b, 64, true, true, false);
            check(memcmp(a, b, sizeof(uint32_t) * kWide) == 0,
                  "clamp band wins over an overlapping world band");
            render_wide(ppu, a, 64, false, false, true);
            render_wide(ppu, b, 64, true, false, true);
            check(memcmp(a, b, sizeof(uint32_t) * kWide) == 0,
                  "layer mirror wins over an overlapping world band");
        } else {
            fprintf(stderr, "FAIL: oom\n");
            failures++;
        }
        free(a);
        free(b);
    }

    /* Inert at authentic width: configuring a world band with no margin must
     * not change the 256-wide picture. */
    {
        uint32_t native[kPpuXPixels], banded[kPpuXPixels];
        for (int pass = 0; pass < 2; pass++) {
            uint32_t *dst = pass ? banded : native;
            memset(dst, 0, sizeof native);
            ppu_reset(ppu);
            PpuBeginDrawing(ppu, (uint8_t *)dst,
                            sizeof(uint32_t) * kPpuXPixels,
                            kPpuRenderFlags_NewRenderer);
            setup_arena_bg1(ppu);
            if (pass)
                PpuSetWidescreenLayerWorldMirrorBand(ppu, 0, 0, 225,
                                                     kWorldLeft, kWorldRight);
            ppu->hScroll[0] = 64;
            ppu_runLine(ppu, 0);
            ppu->hScroll[0] = 64;
            ppu_runLine(ppu, kLine);
        }
        check(memcmp(native, banded, sizeof native) == 0,
              "world band is inert at authentic 256 width");
    }

    /* The disable form must clear the slot rather than leave it half set. */
    {
        ppu_reset(ppu);
        PpuSetExtraSpace(ppu, kExtra);
        PpuSetWidescreenLayerWorldMirrorBand(ppu, 0, 0, 225, kWorldLeft,
                                             kWorldRight);
        check(PpuWidescreenLayerWorldBandAt(ppu, 0, kLine) == 0,
              "a configured band is reported for its scanlines");
        PpuSetWidescreenLayerWorldMirrorBand(ppu, 0, 0, 0, kWorldLeft,
                                             kWorldRight);
        check(PpuWidescreenLayerWorldBandAt(ppu, 0, kLine) < 0,
              "an empty band disables the slot");
        PpuSetWidescreenLayerWorldMirrorBandSlot(ppu, 1, 0, 0, 225,
                                                 kWorldRight, kWorldLeft);
        check(PpuWidescreenLayerWorldBandAt(ppu, 0, kLine) < 0,
              "an inverted world span disables the slot");
        PpuSetWidescreenLayerWorldMirrorBandSlot(ppu, 1, 0, 100, 200,
                                                 kWorldLeft, kWorldRight);
        check(PpuWidescreenLayerWorldBandAt(ppu, 0, 150) == 1 &&
              PpuWidescreenLayerWorldBandAt(ppu, 0, 50) < 0,
              "slot 1 is independently addressable");
    }

    check_world_clip(ppu);
    check_mirror_motion(ppu);
    check_world_repeat(ppu);
    ppu_free(ppu);
    printf("ppu_world_mirror_test: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
