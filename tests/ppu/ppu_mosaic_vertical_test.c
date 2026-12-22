/* Vertical mosaic must follow the hardware counter, not the scanline
 * number (ares sfc/ppu/mosaic.cpp + io.cpp):
 *
 *   - line 1 starts a fresh block (vcounter = size + 1, then ticked);
 *   - when the counter runs out it reloads with the CURRENT $2106 size;
 *   - writing $2106 with mosaic going disabled -> enabled reloads the
 *     counter, so the next line starts a fresh block at that line.
 *
 * The regression this guards: deriving the source row from y
 * (mosaicModulo[y]) snaps rows inside a block to the new size grid when
 * HDMA changes the size mid-field. Star Ocean's battle transition does
 * exactly that and tore into garbage bands. The block origin line must
 * keep serving its row until its countdown expires.
 *
 * The oracle below is an independent counter simulation, stepped once
 * per line 1..N with the same size-change points the test applies to
 * the PPU through ppu_write($2106). Drawn pixels are compared against
 * a non-mosaic reference rendered at the oracle's source row. */
#define main composition_fixture_main
#include "ppu_composition_regression_test.c"
#undef main

/* Independent oracle for the ares counter. */
typedef struct VOracle {
  int size;      /* current $2106 size */
  int enabled;   /* any layer enable bit */
  int vcounter;  /* 0 = inactive */
} VOracle;

static int voracle_offset(VOracle *o) {
  return o->enabled ? o->size - o->vcounter : 0;
}

/* One visible line, ares Mosaic::scanline(). */
static void voracle_line(VOracle *o, int line) {
  if (line == 1)
    o->vcounter = o->enabled ? o->size + 1 : 0;
  if (o->vcounter && !--o->vcounter)
    o->vcounter = o->enabled ? o->size : 0;
}

/* ares io.cpp $2106 write. */
static void voracle_write(VOracle *o, uint8_t val) {
  const int was = o->enabled;
  o->enabled = (val & 0x0f) != 0;
  o->size = (val >> 4) + 1;
  if (!was && o->enabled)
    o->vcounter = o->size + 1;
}

static void setup(Ppu *p) {
  ppu_reset(p);
  memset(p->vram, 0, sizeof(p->vram));
  p->bgmode = 1;
  p->screenEnabled[0] = 1;
  p->bgXsc[0] = 1; /* two horizontally adjacent tile maps */
  p->bgTileAdr = 0x200; /* tiles at word $200 << ... see setup below */
  p->hScroll[0] = 0;
  p->vScroll[0] = 0;
  for (unsigned i = 0; i < 2048; ++i)
    p->vram[i] = (uint16_t)(((i * 7 + 3) % 64) | ((i % 8) << 10) |
                            ((i & 1) ? 0x2000 : 0));
  for (unsigned tile = 0; tile < 64; ++tile) {
    for (unsigned row = 0; row < 8; ++row) {
      for (unsigned x = 0; x < 8; ++x) {
        unsigned color = 1 + ((tile + x * 3) % 15);
        for (int plane = 0; plane < 4; ++plane) {
          unsigned word = 0x2000 + tile * 16 + row * 2 + (plane / 2) * 8;
          if (color & (1u << plane))
            p->vram[word] |= (uint16_t)(1u << (7 - x + (plane & 1) * 8));
        }
      }
    }
  }
}

static void draw_ref(Ppu *p, PpuPixelPrioBufs *out, int y) {
  memset(out, 0, sizeof(*out));
  PpuDrawBackground_4bpp(p, out, y, 0, 0, 0xc000, 0x8000);
}

static void draw_mos(Ppu *p, PpuPixelPrioBufs *out, int y) {
  memset(out, 0, sizeof(*out));
  PpuDrawBackground_4bpp_mosaic(p, out, y, 0, 0, 0xc000, 0x8000);
}

/* A register file copied per line (raster_image.h, a title's detached Ppu)
 * carries $2106 but no ppu_write, so no reload. Turning mosaic on that way must
 * still start a fresh block at that line, also when it was on before. */
static unsigned check_register_copy(void) {
  static const struct { int line; uint8_t mosaic; } steps[] = {
      {1, 0x00}, {50, 0x71}, {90, 0x00}, {93, 0x31}, {120, 0x51}};
  Ppu *live = ppu_init(), *copy = ppu_init();
  unsigned failures = 0, step = 0;
  setup(live); setup(copy);
  for (int line = 1; line <= 224; ++line) {
    if (step < countof(steps) && steps[step].line == line)
      ppu_write(live, MOSAIC, steps[step++].mosaic);
    memcpy(copy, live, PPU_SAVESTATE_REGS_SIZE);
    PpuAdvanceMosaic(live, line);
    PpuAdvanceMosaic(copy, line);
    if (live->mosaicVoffset != copy->mosaicVoffset ||
        (line == 50 && live->mosaicVoffset != 0)) {
      if (failures++ < 8)
        fprintf(stderr, "copy line=%d: live offset %d, copied %d\n", line,
                live->mosaicVoffset, copy->mosaicVoffset);
    }
  }
  ppu_free(live); ppu_free(copy);
  return failures;
}

/* The compatibility renderer reads its rows from the same counter. Each block
 * origin column must equal the unmosaicked picture of the source row. */
static unsigned check_compatibility_renderer(int mode) {
  static uint32_t mosaic_px[256 * 240], plain_px[256 * 240];
  Ppu *p = ppu_init(), *plain = ppu_init();
  VOracle o = {0, 0, 0};
  unsigned failures = 0;
  setup(p); setup(plain);
  for (int i = 0; i < 2; ++i) {
    Ppu *q = i ? plain : p;
    q->bgmode = (uint8_t)mode; q->inidisp = 15;
    for (int c = 0; c < 256; ++c) q->cgram[c] = (uint16_t)(c * 257 & 0x7fff);
    for (int v = 0; mode == 7 && v < 0x4000; ++v)
      q->vram[v] = (uint16_t)(v * 2654435761u >> 16);
    q->m7matrix[0] = q->m7matrix[3] = 0x100;
    q->renderPitch = 256 * 4;
    q->renderBuffer = (uint8_t *)(i ? plain_px : mosaic_px);
  }
  ppu_write(p, MOSAIC, 0x71); voracle_write(&o, 0x71);
  for (int line = 1; line <= 200; ++line) {
    if (line == 30) { ppu_write(p, MOSAIC, 0x41); voracle_write(&o, 0x41); }
    if (line == 77) { ppu_write(p, MOSAIC, 0xb1); voracle_write(&o, 0xb1); }
    voracle_line(&o, line);
    PpuAdvanceMosaic(p, line);
    ppu_draw_whole_line_legacy(p, line);
    const int src = line - voracle_offset(&o);
    ppu_draw_whole_line_legacy(plain, src);
    for (int x = 0; x < 256; x += o.size) {
      if (mosaic_px[(line - 1) * 256 + x] == plain_px[(src - 1) * 256 + x]) continue;
      if (failures++ < 8)
        fprintf(stderr, "compatibility mode=%d line=%d src=%d x=%d differs\n",
                mode, line, src, x);
      break;
    }
  }
  ppu_free(p); ppu_free(plain);
  return failures;
}

int main(void) {
  /* (size passed to $2106, line it takes effect from). Line 1 always
   * starts with size 8, layer 0 enabled. */
  static const struct { int size; int from_line; } script_a[] = {
    {8, 1}, {4, 6},   /* shrink inside the first block (rows 1-8) */
    {12, 20}, {2, 21},/* grow, then shrink again one line later */
    {16, 40}, {1, 41},/* grow big, then disable mosaic vertically */
  };
  static const struct { int size; int from_line; } script_b[] = {
    {3, 1}, {7, 5}, {7, 9}, {5, 15}, {5, 15},
  };
  const void *scripts[] = {script_a, script_b};
  const int counts[] = {6, 5};
  const int last_line[] = {48, 24};

  Ppu *p = ppu_init();
  unsigned cases = 0, failures = 0;
  if (!p) return 2;
  test_shadow_active = false;

  for (int s = 0; s < 2; ++s) {
    const struct { int size; int from_line; } *script = scripts[s];
    VOracle o = {0, 0, 0};
    setup(p);
    /* $2106 write before the field: mosaic was disabled, so this also
     * exercises the ares re-enable reload path. */
    uint8_t v0 = (uint8_t)(((script[0].size - 1) << 4) | 1u);
    ppu_write(p, MOSAIC, v0);
    voracle_write(&o, v0);
    PpuSetExtraSpaceCentered(p, 0);

    int step = 1;
    for (int line = 1; line <= last_line[s]; ++line) {
      if (step < counts[s] && line == script[step].from_line) {
        uint8_t v = (uint8_t)(((script[step].size - 1) << 4) | 1u);
        ppu_write(p, MOSAIC, v);
        voracle_write(&o, v);
        ++step;
      }
      voracle_line(&o, line);
      PpuAdvanceMosaic(p, line);
      const int src = line - voracle_offset(&o);
      ++cases;
      if (p->mosaicVoffset != voracle_offset(&o)) {
        if (failures < 8)
          fprintf(stderr, "script=%d line=%d offset: got %d want %d "
                          "(size=%d)\n", s, line, p->mosaicVoffset,
                  voracle_offset(&o), o.size);
        ++failures;
        continue;
      }
      PpuPixelPrioBufs reference, result;
      draw_ref(p, &reference, src);
      draw_mos(p, &result, line);
      for (int x = 0; x < 256; ++x) {
        /* Horizontal mosaic repeats the first column of each block;
         * compare block origins, where both renderers must agree. */
        if (x % o.size != 0) continue;
        PpuZbufType expected = reference.data[kPpuLineBorder + x];
        PpuZbufType actual = result.data[kPpuLineBorder + x];
        if (actual != expected) {
          if (failures < 8)
            fprintf(stderr, "script=%d line=%d src=%d x=%d size=%d "
                            "actual=%04x expected=%04x\n", s, line, src, x,
                    o.size, (unsigned)actual, (unsigned)expected);
          ++failures;
          break;
        }
      }
    }
  }
  ppu_free(p);
  failures += check_register_copy();
  failures += check_compatibility_renderer(1);
  failures += check_compatibility_renderer(7);
  if (failures) {
    fprintf(stderr, "ppu_mosaic_vertical_test: %u failures across %u "
                    "cases\n", failures, cases);
    return 1;
  }
  printf("ppu_mosaic_vertical_test: PASS (%u cases)\n", cases);
  return 0;
}
