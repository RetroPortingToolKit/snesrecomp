/* Which columns of the widescreen margins may keep the VRAM map's entry.
 *
 * A source tile the native picture shows, even in part, keeps its real entry.
 * A tile wholly in a margin takes the world's entry, also in the columns less
 * than a tile away from the native edge. The VRAM map is stale here, and each
 * column of a tile has its own colour, so both a wrong entry and a wrong pixel
 * phase show.
 *
 * Links the production ws_shadow.c and includes ppu.c for its renderers. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "snes/snes.h"
#include "snes/ws_shadow.h"

Snes *g_snes;
int snes_frame_counter;
unsigned char g_snesrecomp_last_hdmaen;

#include "../../runner/src/snes/ppu.c"

enum { kChar = 2, kStalePalette = 7, kFilterPalette = 6, kWorld = 0x1000,
       kAnchorLeft = 61, kAnchorRight = 195 };
typedef enum { kBig, kBig2bpp, kOpt, kOptBig, kFast } Renderer;
typedef enum { kProvider, kFilter, kFold, kAnchor } Source;
static const char *const kRenderers[] = {"16x16 4bpp", "16x16 2bpp", "OPT 8x8",
                                         "OPT 16x16", "8x8 4bpp"};
static const char *const kSources[] = {"provider", "filter", "fold",
                                       "provider, anchored"};

static uint16_t entry(unsigned palette) {
  return (uint16_t)(palette << 10 | kChar);
}
static unsigned world_palette(int tile) { return 1 + (unsigned)tile % 5; }

static WsShadowSource provider(void *context, uint32_t x, uint32_t y,
                               uint16_t *out) {
  (void)context; (void)y;
  *out = entry(world_palette((int)x));
  return kWsShadowExact;
}
static uint16_t filter(void *context, uint16_t address, uint16_t real) {
  (void)context; (void)address; (void)real;
  return entry(kFilterPalette);
}

static unsigned colour(int column, int bpp) {
  return 1 + (unsigned)column % (bpp == 4 ? 15 : 3);
}

static void glyphs(Ppu *p, int bpp) {
  for (int part = 0; part < 4; ++part)
  for (int row = 0; row < 8; ++row) {
    uint16_t planes[4] = {0};
    for (int col = 0; col < 8; ++col)
      for (int plane = 0; plane < bpp; ++plane)
        planes[plane] |= (uint16_t)((colour(col + (part & 1) * 8, bpp)
                                     >> plane & 1) << (7 - col));
    const int at = 0x2000 + (kChar + (part & 1) + (part >> 1) * 16) * bpp * 4 + row;
    p->vram[at] = (uint16_t)(planes[0] | planes[1] << 8);
    if (bpp == 4) p->vram[at + 8] = (uint16_t)(planes[2] | planes[3] << 8);
  }
}

/* `delta` is this line's scroll minus the scroll latched for the frame. */
static unsigned check(Ppu *p, Renderer renderer, Source source, int delta) {
  static const int sides[][2] = {{43, 43}, {3, 3}, {80, 0}, {0, 80}};
  static PpuPixelPrioBufs result;
  const bool big = renderer == kBig || renderer == kBig2bpp || renderer == kOptBig;
  const bool opt = renderer == kOpt || renderer == kOptBig;
  const int bpp = renderer == kBig2bpp ? 2 : 4, size = big ? 16 : 8;
  unsigned cases = 0, failures = 0;
  for (int scroll = 0; scroll < 64; ++scroll)
  for (unsigned side = 0; side < sizeof(sides) / sizeof(sides[0]); ++side) {
    const int left = sides[side][0], right = sides[side][1];
    /* A fold needs no world, so BG2 never gets one. */
    const int layer = source == kFold ? 1 : 0;
    const int line = scroll + delta;
    ppu_reset(p);
    memset(p->vram, 0, sizeof(p->vram));
    p->bgmode = (uint8_t)((opt ? 2 : 1) | (big ? 0x30 : 0));
    p->screenEnabled[0] = (uint8_t)(1 << layer);
    p->bgTileAdr = 0x22;
    for (unsigned i = 0; i < 0x400; ++i) p->vram[i] = entry(kStalePalette);
    p->bgXsc[2] = 0x10;    /* BG3: empty offset map at word 0x1000 */
    glyphs(p, bpp);
    PpuSetExtraSpaceCentered(p, kPpuMaxFrameExtra);
    PpuSetExtraSideSpace(p, left, right, 0);
    p->hScroll[layer] = (uint16_t)scroll;
    WsShadowReset();
    if (source == kFold) {
      WsShadowSetPeriodicFold(1);
      WsShadowFrame(p);
    } else {
      /* A filtered layer's last world is stale and may have another phase. */
      WsShadowSetWorld(0, kWorld + (uint32_t)(source == kFilter ? 5 : scroll),
                       kWorld);
      WsShadowSetScroll(0, (uint32_t)scroll, 0);
      if (source != kFilter)
        WsShadowSetWorldProvider(0, provider, p, false);
      WsShadowFrame(p);
      if (source == kFilter) WsShadowUseFilteredVram(0, p, filter, p);
    }
    if (source == kAnchor)
      PpuSetWidescreenLayerAnchorBand(p, (uint8_t)layer, 0, 224, kAnchorLeft,
                                      kAnchorRight);
    p->hScroll[layer] = (uint16_t)line;
    memset(&result, 0, sizeof(result));
    if (opt) {
      memset(&p->bgBuffers[0], 0, sizeof(p->bgBuffers[0]));
      PpuDrawBackground_4bpp_opt(p, 1, 0, layer, 0xc000, 0x8000);
      result = p->bgBuffers[0];
    } else if (big) {
      PpuDrawBackgroundBig(p, &result, 1, 0, layer, bpp, 0xc000, 0x8000, false);
    } else {
      PpuDrawBackground_4bpp(p, &result, 1, 0, layer, 0xc000, 0x8000);
    }
    ++cases;
    for (int x = -left; x < 256 + right; ++x) {
      int column = x;
      bool gap = false;
      if (source == kAnchor && left + right) {
        /* The outer chunks move to the frame edges and show their native
         * columns there; nothing is drawn in the gaps they leave. */
        if (x < kAnchorLeft - left) column = x + left;
        else if (x >= kAnchorRight + right) column = x - right;
        else gap = x < kAnchorLeft || x >= kAnchorRight;
      }
      const int phase = (line + column) & (size - 1), start = column - phase;
      bool margin = start + size <= 0 || start >= 256;
      /* The OPT renderer gives the margin part of a tile that crosses the
       * right edge the world's entry; the native part stays real. */
      if (opt && column >= 256) margin = true;
      unsigned palette = kStalePalette;
      if (margin && source != kFilter && source != kFold)
        palette = world_palette((kWorld + line + start) / size);
      else if (margin && source == kFilter)
        palette = kFilterPalette;
      const unsigned want =
          gap ? 0 : (palette << bpp) + colour(phase, bpp);
      const unsigned got = result.data[kPpuLineBorder + x] & 0xff;
      if (got != want) {
        if (failures < 3)
          fprintf(stderr, "%s, %s: scroll=%d%+d margins=%d/%d x=%d got=%02x "
                  "want=%02x\n", kRenderers[renderer], kSources[source], scroll,
                  delta, left, right, x, got, want);
        ++failures;
        break;
      }
    }
  }
  printf("%s, %s, line scroll %+d: %u of %u cases differ\n",
         kRenderers[renderer], kSources[source], delta, failures, cases);
  return failures;
}

int main(void) {
  Ppu *p = ppu_init();
  if (!p) return 2;
  unsigned failures = 0;
  for (int renderer = kBig; renderer <= kFast; ++renderer)
    for (int delta = 0; delta <= 21; delta += 7)
      failures += check(p, (Renderer)renderer, kProvider, delta);
  for (int source = kFilter; source <= kFold; ++source) {
    failures += check(p, kBig, (Source)source, 0);
    failures += check(p, kBig2bpp, (Source)source, 0);
    failures += check(p, kOptBig, (Source)source, 0);
  }
  failures += check(p, kFast, kAnchor, 0);
  failures += check(p, kOpt, kAnchor, 0);
  failures += check(p, kOptBig, kAnchor, 0);
  ppu_free(p);
  if (failures) {
    fprintf(stderr, "ppu_ws_tile_column_test: FAIL\n");
    return 1;
  }
  printf("ppu_ws_tile_column_test: PASS\n");
  return 0;
}
