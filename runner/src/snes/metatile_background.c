#include "metatile_background.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cart.h"
#include "ppu.h"
#include "snes.h"
#include "ws_shadow.h"
static const SnesMetatileProfile *s_profile;
static Snes *s_snes;
static Ppu *s_ppu;
static uint8_t *s_ram;
static uint16_t s_bg1_repeat_right;
static bool s_bg2_source_canvas;
/* A frame-local memo avoids decoding the same metatile on all eight raster
 * lines. Its size is independent of world height; collisions re-resolve. */
static uint32_t s_tile_keys[4096];
static uint16_t s_tile_values[4096];
static uint32_t s_door_keys[4096];
static uint8_t s_door_values[4096];
static uint16_t wram16(uint32_t addr) {
  return (uint16_t)(s_ram[addr] | (s_ram[addr + 1] << 8));
}

/* Exact tilemap entry for world pixel (px, py), via the game's own walk. */
static uint16_t world_tile(const SnesMetatileStream *s, uint32_t px,
                                 uint32_t py) {
  unsigned screen_shift = s_profile->screen_tiles_log2;
  unsigned cell_shift = s_profile->cell_tiles_log2;
  unsigned screen_pixels = screen_shift + 3;
  unsigned cell_pixels = cell_shift + 3;
  unsigned layout_mask_x = (1u << s_profile->layout_width_log2) - 1;
  unsigned layout_mask_y = (1u << s_profile->layout_height_log2) - 1;
  uint32_t li = (((py >> screen_pixels) & layout_mask_y) << s_profile->layout_width_log2) |
      ((px >> screen_pixels) & layout_mask_x);
  uint8_t sid = s_ram[s->layoutBase + li];
  unsigned cells_log2 = screen_shift - cell_shift;
  unsigned cells_mask = (1u << cells_log2) - 1;
  uint32_t cell = (((py >> cell_pixels) & cells_mask) << cells_log2) |
      ((px >> cell_pixels) & cells_mask);
  uint16_t ba = (uint16_t)(s->screenDefs + ((uint32_t)sid << (cells_log2 * 2 + 1)) + cell * 2);
  uint16_t block = (uint16_t)(s_ram[ba] | (s_ram[(uint16_t)(ba + 1)] << 8));
  uint16_t mt_addr = wram16(s->mtPtrAddr);
  uint8_t mt_bank = s_ram[s->mtPtrAddr + 2];
  unsigned tile_mask = (1u << cell_shift) - 1;
  unsigned sub = (((py >> 3) & tile_mask) << cell_shift) | ((px >> 3) & tile_mask);
  /* Guest data describes a 16-bit table offset in a fixed cartridge bank. */
  uint16_t a = (uint16_t)(mt_addr + ((uint32_t)block << (cell_shift * 2 + 1)) + sub * 2);

  return (uint16_t)(cart_read(s_snes->cart, mt_bank, a) |
                    (cart_read(s_snes->cart, mt_bank, (uint16_t)(a + 1))
                     << 8));
}

/* VRAM word address the 64x32 map stores world pixel (px, py) at. */
static uint16_t vram_word(const SnesMetatileStream *s, uint32_t px,
                                uint32_t py) {
  uint32_t tx = px >> 3, ty = py >> 3;
  return (uint16_t)(s->mapBaseWord + ((tx >> 5) & 1u) * 0x400u +
                    (ty & 0x1F) * 0x20u + (tx & 0x1F));
}

/* The resolver must reproduce the live native view to earn the gutters. */
static bool stream_valid(const SnesMetatileStream *s, int32_t wx, int32_t wy) {
  if (wx < 0 || wy < 0)
    return false;
  /* Boot/menu frames can already have the gameplay BG mode/map bases while
   * the stream-source cluster is still zero. Reject before cart_read so an
   * uninitialized pointer cannot create a false off-rails diagnostic. */
  if (wram16(s->mtPtrAddr) < 0x8000)
    return false;
  int miss = 0, modal = 0;
  uint16_t modal_tile = 0;
  uint16_t got_v[12];
  for (int i = 0; i < 12; i++) {
    uint32_t px = (uint32_t)wx + 10u + (uint32_t)i * 20u;        /* 10..230 */
    uint32_t py = (uint32_t)wy + 12u + (uint32_t)(i % 6) * 36u;  /* 12..192 */
    uint16_t want = world_tile(s, px, py);
    uint16_t got = s_ppu->vram[vram_word(s, px, py) & 0x7FFF];
    got_v[i] = got;
    if (want != got)
      miss++;
  }
  /* One mismatch tolerated: a single in-flight column upload must not
   * flicker the margins off for a frame. Two or more = not our scene. */
  if (miss > 1)
    return false;
  /* BG1 is the terrain stream, including deliberately empty sky during the
   * rocket ascent. Rejecting its uniform native window exposes old circular
   * VRAM columns in the gutters. BG2 normally needs the object-layer
   * safeguard below; a title-selected loaded canvas uses its own source
   * even before its leading edge reaches the native view. */
  if (s == &s_profile->layers[0] || s_bg2_source_canvas)
    return true;
  /* Diversity: a near-uniform native sample proves nothing — some scenes
   * repurpose BG2 as a mostly-transparent object layer. There the provider's
   * "level data" is all blank, matches trivially, and would erase the
   * object in the gutters. Require
   * real structure in the view; otherwise authentic map wrap serves the
   * object correctly. */
  for (int i = 0; i < 12; i++) {
    int same = 0;
    for (int j = 0; j < 12; j++)
      same += (got_v[j] == got_v[i]);
    if (same > modal) {
      modal = same;
      modal_tile = got_v[i];
    }
  }
  if (modal <= 9)
    return true;

  /*
   * A sparse level screen can legitimately make the quick sample almost
   * uniform. Slot 0's vertical fall is mostly empty until the terrain scrolls
   * into view, so the old diversity gate disabled exact gutters and exposed
   * wrapped stale rows at the widescreen edges.
   *
   * Preserve the object-layer safeguard by looking for positive evidence:
   * scan the native view for six source tiles that differ from the modal
   * entry and require each one to reproduce VRAM. A repurposed object layer
   * whose level source is blank finds no proof; one whose live objects
   * disagree with that source fails the comparisons.
   */
  int proof = 0, proof_miss = 0;
  for (uint32_t y = 4; y < 224; y += 8) {
    for (uint32_t x = 4; x < 256; x += 8) {
      uint32_t px = (uint32_t)wx + x;
      uint32_t py = (uint32_t)wy + y;
      uint16_t want = world_tile(s, px, py);
      if (want == modal_tile)
        continue;
      uint16_t got =
          s_ppu->vram[vram_word(s, px, py) & 0x7FFF];
      if (want == got) {
        if (++proof >= 6)
          return true;
      } else if (++proof_miss > 1) {
        return false;
      }
    }
  }
  return false;
}


static uint16_t source_tile(const SnesMetatileStream *stream, uint32_t tx, uint32_t ty) {
  uint32_t key = tx | (ty << 10) | ((stream == &s_profile->layers[1]) << 20);
  unsigned cache = (key * 2654435761u) >> 20;
  if (s_tile_keys[cache] == key + 1) {
    return s_tile_values[cache];
  }
  uint32_t x = tx * 8, y = ty * 8;
  uint16_t entry = world_tile(stream, x, y);
  s_tile_keys[cache] = key + 1;
  s_tile_values[cache] = entry;
  return entry;
}

static bool paired_face(int x, int y) {
  const SnesTilePattern *pattern = s_profile->paired_faces;
  if (!pattern || pattern->columns * pattern->rows > 64) return false;
  unsigned cell_side = 1u << s_profile->cell_tiles_log2;
  unsigned cell_pixels = cell_side * 8;
  unsigned world_w = 1u << (s_profile->layout_width_log2 + s_profile->screen_tiles_log2);
  unsigned world_h = 1u << (s_profile->layout_height_log2 + s_profile->screen_tiles_log2);
  if (x < 0 || y < 0 || (unsigned)x >= world_w * 8 || (unsigned)y >= world_h * 8) return false;
  unsigned tx = (unsigned)x / cell_pixels, ty = (unsigned)y / cell_pixels;
  uint32_t key = tx | (ty << 16);
  unsigned cache = (key * 2654435761u) >> 20;
  if (s_door_keys[cache] == key + 1) return s_door_values[cache];
  bool found = false;
  if (pattern->equal_count) {
    const SnesTileEquality *first = &pattern->equal[0];
    if (first->left < pattern->columns && first->right < pattern->columns &&
        source_tile(&s_profile->layers[0], tx * cell_side + first->left, ty * cell_side) !=
        (uint16_t)(source_tile(&s_profile->layers[0], tx * cell_side + first->right,
            ty * cell_side) ^ first->xor_bits)) goto done;
  }
  unsigned cell_rows = (pattern->rows + cell_side - 1) / cell_side;
  for (unsigned row = 0; row < cell_rows && !found; ++row) {
    int top = (int)ty - (int)row;
    if (top < 0 || (unsigned)top * cell_side + pattern->rows > world_h) continue;
    uint16_t words[64];
    for (unsigned r = 0; r < pattern->rows; ++r)
      for (unsigned q = 0; q < pattern->columns; ++q)
        words[r * pattern->columns + q] = source_tile(&s_profile->layers[0],
            tx * cell_side + q, (unsigned)top * cell_side + r);
    found = SnesTilePatternMatch(pattern, words);
  }
done:
  s_door_keys[cache] = key + 1;
  s_door_values[cache] = found;
  return found;
}

static WsShadowSource world_provider(void *context, uint32_t tx, uint32_t ty,
                                     uint16_t *entry) {
  const SnesMetatileStream *stream = context;
  unsigned world_w = 1u << (s_profile->layout_width_log2 + s_profile->screen_tiles_log2);
  unsigned world_h = 1u << (s_profile->layout_height_log2 + s_profile->screen_tiles_log2);
  if (tx >= world_w || ty >= world_h) return kWsShadowMiss;
  if (stream == &s_profile->layers[1] && s_bg2_source_canvas) {
    /* The original map streamer uploads only the approaching native edge.
     * Its fresh blank entries must not hide the already-loaded object art
     * in a gutter. Map edits (including destroyed parts) remain live. */
    *entry = source_tile(stream, tx, ty);
    return kWsShadowMarginOverride;
  }
  if (stream == &s_profile->layers[0] && s_bg1_repeat_right &&
      tx >= (uint32_t)s_bg1_repeat_right / 8) {
    uint32_t boundary = (uint32_t)s_bg1_repeat_right / 8;
    uint32_t sample = boundary - 32 + ((tx - boundary) & 31);
    *entry = source_tile(stream, sample, ty);
    return kWsShadowMarginOverride;
  }
  int x = (int)tx * 8, y = (int)ty * 8;
  if (stream == &s_profile->layers[0] && paired_face(x, y)) {
    int cell = 8 << s_profile->cell_tiles_log2;
    bool left = paired_face(x - cell, y), right = paired_face(x + cell, y);
    if (left || right) {
      int boundary = (x & ~(cell - 1)) + (right ? cell : 0);
      bool view_left = wram16(stream->worldXAddr) + 128 < boundary;
      /* Retain the face looking into the current room. The outward-facing
       * face samples the wall beyond it, according to the title pattern. */
      if (view_left && left) tx += cell / 8;
      else if (!view_left && right) tx -= cell / 8;
      else { *entry = source_tile(stream, tx, ty); return kWsShadowExact; }
      if (tx >= world_w) return kWsShadowMiss;
      *entry = source_tile(stream, tx, ty);
      return kWsShadowOverride;
    }
  }
  *entry = source_tile(stream, tx, ty);
  return kWsShadowExact;
}

void SnesMetatileConfigureMargins(Snes *snes, Ppu *ppu, uint8_t *ram,
    const SnesMetatileProfile *profile, bool enabled, uint16_t bg1RepeatRight,
    bool bg2SourceCanvas) {
  if (!ppu || !profile || profile->layout_width_log2 > 5 || profile->layout_height_log2 > 5 ||
      profile->screen_tiles_log2 > 6 || profile->cell_tiles_log2 > 2 ||
      profile->layout_width_log2 + profile->screen_tiles_log2 > 10 ||
      profile->layout_height_log2 + profile->screen_tiles_log2 > 10 ||
      profile->cell_tiles_log2 > profile->screen_tiles_log2) return;
  s_profile = profile;
  static int on = -1, debug = -1;
  if (on < 0) {
    /* SNESRECOMP_WS_BG_MARGINS=0: disable filling widescreen BG margins from the game's metatile world map (default on). */
    const char *e=getenv("SNESRECOMP_WS_BG_MARGINS"); on=!e || e[0]!='0';
    /* SNESRECOMP_WS_BG_MARGINS_DEBUG=1: every 120 calls, log whether the metatile margin scene and its two layers are active ([metatile-bg]). */
    e=getenv("SNESRECOMP_WS_BG_MARGINS_DEBUG"); debug=e && e[0]!='0';
  }
  s_snes=snes; s_ppu=ppu; s_ram=ram;
  s_bg2_source_canvas = bg2SourceCanvas;
  s_bg1_repeat_right = bg1RepeatRight >= 256 && !(bg1RepeatRight & 7)
                          ? bg1RepeatRight : 0;
  unsigned mode=ppu->bgmode & 0x37;
  /* Raster effects can switch to mode2 offset-per-tile while keeping
   * the same two 4bpp streams. The renderer supplies the effective raster/
   * tile scroll to WsShadowTile; source validation still applies. */
  bool scene = on && enabled && snes && ppu && ram &&
      (mode < 8 && (profile->modes & (1u << mode))) &&
      ppu->bgXsc[0] == profile->layers[0].bgsc && ppu->bgXsc[1] == profile->layers[1].bgsc;
  bool any=false;
  memset(s_tile_keys,0,sizeof(s_tile_keys));
  memset(s_door_keys,0,sizeof(s_door_keys));
  if (scene) for (unsigned layer=0; layer<2; ++layer) {
    const SnesMetatileStream *stream=&s_profile->layers[layer];
    int32_t wx=wram16(stream->worldXAddr), wy=wram16(stream->worldYAddr);
    /* These streams use 64x32 maps: hardware scrolls alias every512/256
     * pixels, not every1024. Signed parallax can use the
     * equivalent scroll near1024; lifting it in a1024-wide domain selected
     * a negative source and exposed the previous room's VRAM columns. */
    int32_t dx=(ppu->hScroll[layer]-wx)&511, dy=(ppu->vScroll[layer]-wy)&255;
    if (dx>=256) dx-=512;
    if (dy>=128) dy-=256;
    wx+=dx; wy+=dy;
    if (!stream_valid(stream,wx,wy)) continue;
    WsShadowSetWorld(layer,(uint32_t)wx,(uint32_t)wy);
    /* World and hardware origins can differ by a whole map wrap. Subsequent
     * raster deltas must be measured from the actual hardware scroll. */
    WsShadowSetScroll(layer,ppu->hScroll[layer],ppu->vScroll[layer]);
    WsShadowSetWorldProvider(layer,world_provider,(void *)stream,layer==0);
    WsShadowSetBlankTile(layer,-1);
    WsShadowSetRespectGameWrites(layer,60);
    any=true;
  }
  static bool was_active;
  if (!any && was_active) WsShadowReset();
  was_active=any;
  WsShadowFrame(ppu);
  if (debug) {
    static unsigned calls;
    if (!(calls++%120)) fprintf(stderr,"[metatile-bg] scene=%u layers=%u/%u\n",
        scene,WsShadowLayerActive(0),WsShadowLayerActive(1));
  }
}
