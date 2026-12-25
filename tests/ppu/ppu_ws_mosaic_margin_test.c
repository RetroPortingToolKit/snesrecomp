/* Mosaic in the widescreen margins, with a world provider that offers other
 * tiles than the stale VRAM map. Every column of a mosaic block must show what
 * the non-mosaic renderer draws at the block's source column, for 8x8 and for
 * 16x16 tiles.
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

enum { kVramChar = 2, kHostChar = 4 };
static unsigned provider_calls;

static WsShadowSource provider(void *context, uint32_t x, uint32_t y,
                               uint16_t *entry) {
  (void)context; (void)x; (void)y;
  ++provider_calls;
  *entry = kHostChar;
  return kWsShadowExact;
}

/* Colours base + column, so a wrong source column shows as well. */
static void glyph(Ppu *p, int character, int base, int colours) {
  for (int row = 0; row < 8; ++row) {
    uint16_t planes[4] = {0};
    for (int col = 0; col < 8; ++col)
      for (int plane = 0; plane < 4; ++plane)
        planes[plane] |= (uint16_t)((base + col % colours) >> plane & 1) << (7 - col);
    p->vram[0x2000 + character * 16 + row] = (uint16_t)(planes[0] | planes[1] << 8);
    p->vram[0x2008 + character * 16 + row] = (uint16_t)(planes[2] | planes[3] << 8);
  }
}

static void setup(Ppu *p, int scroll, int size, bool big) {
  ppu_reset(p);
  memset(p->vram, 0, sizeof(p->vram));
  p->bgmode = big ? 0x11 : 0x01;
  p->screenEnabled[0] = 1;
  p->bgXsc[0] = 0;          /* one 32x32 map at word 0 */
  p->bgTileAdr = 2;         /* BG1 characters at word 0x2000 */
  p->hScroll[0] = (uint16_t)scroll;
  for (unsigned i = 0; i < 0x400; ++i) p->vram[i] = kVramChar;
  /* A 16x16 tile takes characters n, n+1, n+16 and n+17. */
  for (int part = 0; part < 4; ++part) {
    const int offset = (part & 1) + (part >> 1) * 16;
    glyph(p, kVramChar + offset, 1, 7);
    glyph(p, kHostChar + offset, 8, 8);
  }
  p->mosaic = (uint8_t)(((size - 1) << 4) | 1);
  for (int i = 0; i < 256; ++i) p->mosaicModulo[i] = (uint8_t)(i - i % size);
}

static void draw(Ppu *p, PpuPixelPrioBufs *out, int left, int right,
                 int scroll, bool big, bool mosaic) {
  PpuSetExtraSpaceCentered(p, kPpuMaxFrameExtra);
  PpuSetExtraSideSpace(p, left, right, 0);
  WsShadowReset();
  WsShadowSetWorld(0, 0x1000u + (uint32_t)scroll, 0x1000u);
  WsShadowSetScroll(0, (uint32_t)scroll, 0);
  WsShadowSetWorldProvider(0, provider, p, false);
  WsShadowFrame(p);
  memset(out, 0, sizeof(*out));
  if (big)
    PpuDrawBackgroundBig(p, out, 1, 0, 0, 4, 0xc000, 0x8000, mosaic);
  else if (mosaic)
    PpuDrawBackground_4bpp_mosaic(p, out, 1, 0, 0, 0xc000, 0x8000);
  else
    PpuDrawBackground_4bpp(p, out, 1, 0, 0, 0xc000, 0x8000);
}

static unsigned check(Ppu *p, bool big) {
  static const int sides[][2] = {{43, 43}, {64, 64}, {80, 0}, {0, 80}};
  PpuPixelPrioBufs reference, result;
  unsigned cases = 0, failures = 0;
  for (int size = 1; size <= 16; ++size)
  for (int scroll = 0; scroll < 64; ++scroll)
  for (unsigned side = 0; side < sizeof(sides) / sizeof(sides[0]); ++side) {
    const int left = sides[side][0], right = sides[side][1];
    setup(p, scroll, size, big);
    /* The reference is wider: the leftmost block starts outside the margin. */
    draw(p, &reference, kPpuMaxFrameExtra, kPpuMaxFrameExtra, scroll, big, false);
    draw(p, &result, left, right, scroll, big, true);
    ++cases;
    for (int x = -left; x < 256 + right; ++x) {
      const int source = x - ((x % size) + size) % size;
      const PpuZbufType want = reference.data[kPpuLineBorder + source];
      const PpuZbufType got = result.data[kPpuLineBorder + x];
      if (got != want) {
        if (failures < 4)
          fprintf(stderr, "%s size=%d scroll=%d margins=%d/%d x=%d source=%d "
                  "got=%04x want=%04x\n", big ? "16x16" : "8x8", size, scroll,
                  left, right, x, source, (unsigned)got, (unsigned)want);
        ++failures;
        break;
      }
    }
  }
  printf("ws mosaic margin %s: %u of %u cases differ\n",
         big ? "16x16" : "8x8", failures, cases);
  return failures;
}

int main(void) {
  Ppu *p = ppu_init();
  if (!p) return 2;
  unsigned failures = check(p, false);
  failures += check(p, true);
  ppu_free(p);
  if (failures || !provider_calls) {
    fprintf(stderr, "ppu_ws_mosaic_margin_test: FAIL (provider calls %u)\n",
            provider_calls);
    return 1;
  }
  printf("ppu_ws_mosaic_margin_test: PASS\n");
  return 0;
}
