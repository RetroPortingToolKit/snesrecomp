#include "ws_guard.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "ppu.h"

/* Open addressing, never more than half full. A cell is removed by marking it
 * dead (its slot stays its own), and the table is cleared with the scene. */
enum { kSlots = 8192, kMaxUsed = kSlots / 2 };
enum { kFree, kLive, kDead };
enum { kMapCells = 64 * 64 }; /* the largest tilemap */

typedef struct Cell {
  uint32_t x, y;
  uint16_t said, seen; /* the provider's answer then, and VRAM's */
  uint8_t state;
} Cell;

struct WsGuard {
  WsGuardConfig config;
  WsGuardStats stats;
  atomic_ullong remembered;
  WsShadowWorldProvider source;
  void *context;
  uint32_t scene;
  bool has_scene, accepted;
  int streak, used;
  Cell cells[kSlots];
  /* offscreen_writes: each margin cell of the tilemap at the last check, and
   * the world cell it stood for then. */
  bool held[kMapCells];
  uint16_t held_entry[kMapCells];
  uint32_t held_x[kMapCells], held_y[kMapCells];
};

static void Forget(WsGuard *g) {
  memset(g->cells, 0, sizeof(g->cells));
  g->used = g->stats.stored = 0;
  memset(g->held, 0, sizeof(g->held));
}

WsGuard *WsGuardCreate(const WsGuardConfig *config) {
  WsGuard *g = (WsGuard *)calloc(1, sizeof(*g));
  if (!g) return NULL;
  g->config = config ? *config : (WsGuardConfig){23, 46, 2, false, 0, 224};
  if (g->config.start_frames < 1) g->config.start_frames = 1;
  if (g->config.keep_percent < g->config.start_percent)
    g->config.keep_percent = g->config.start_percent;
  if (g->config.first_line < 0) g->config.first_line = 0;
  if (g->config.end_line <= 0 || g->config.end_line > 224) g->config.end_line = 224;
  atomic_init(&g->remembered, 0);
  return g;
}

void WsGuardDestroy(WsGuard *guard) { free(guard); }

void WsGuardReset(WsGuard *g) {
  Forget(g);
  g->accepted = g->has_scene = false;
  g->streak = 0;
}

static uint32_t Hash(uint32_t x, uint32_t y) {
  uint32_t h = x * 0x9E3779B1u ^ y * 0x85EBCA77u;
  return (h ^ h >> 15) & (kSlots - 1);
}

/* The slot of a cell, live or dead, or NULL. */
static Cell *Slot(WsGuard *g, uint32_t x, uint32_t y) {
  for (uint32_t i = Hash(x, y);; i = (i + 1) & (kSlots - 1)) {
    Cell *c = &g->cells[i];
    if (c->state == kFree) return NULL;
    if (c->x == x && c->y == y) return c;
  }
}

static Cell *Find(WsGuard *g, uint32_t x, uint32_t y) {
  Cell *c = Slot(g, x, y);
  return c && c->state == kLive ? c : NULL;
}

static void Remember(WsGuard *g, uint32_t x, uint32_t y, uint16_t said,
                     uint16_t seen) {
  Cell *c = Slot(g, x, y);
  if (!c) {
    if (g->used >= kMaxUsed) Forget(g);
    uint32_t i = Hash(x, y);
    while (g->cells[i].state != kFree) i = (i + 1) & (kSlots - 1);
    c = &g->cells[i];
    g->used++;
  }
  if (c->state != kLive) g->stats.stored++;
  *c = (Cell){x, y, said, seen, kLive};
}

static uint16_t Native(const Ppu *ppu, int layer, uint32_t col, uint32_t row) {
  uint32_t a = PPU_bgTilemapAdr(ppu, layer) + (row & 31) * 32 + (col & 31);
  const bool wide = PPU_bgTilemapWider(ppu, layer) != 0;
  if (wide && (col & 32)) a += 0x400;
  if (PPU_bgTilemapHigher(ppu, layer) && (row & 32)) a += wide ? 0x800 : 0x400;
  return ppu->vram[a & 0x7fff];
}

/* What the game drew into the map past the screen edges since the last check.
 * A tilemap wider than the screen has room for the margins, and a cell there
 * stands for one world cell. If it held the map's own tile and now holds
 * another, the game drew over it in place. The exception is a streamer that
 * leads by so much that it writes the column coming up on the far side: that
 * tile is the map's own, one tilemap width away. */
static void NoteOffscreen(WsGuard *g, const Ppu *ppu, int layer, uint32_t x0,
                          uint32_t x1, uint32_t y0, uint32_t y1,
                          uint32_t map_x, uint32_t map_y) {
  const uint32_t width = PPU_bgTilemapWider(ppu, layer) ? 64 : 32;
  const uint32_t height = PPU_bgTilemapHigher(ppu, layer) ? 64 : 32;
  /* The two cells the picture cuts belong to neither side. */
  if (width < x1 - x0 + 4 || height < y1 - y0) return;
  const uint32_t side = (width - (x1 - x0) - 2) / 2;
  for (uint32_t y = y0; y < y1; y++)
    for (uint32_t i = 0; i < 2 * side; i++) {
      const uint32_t x = i < side ? x0 - 2 - i : x1 + 1 + (i - side);
      const uint32_t at = ((y + map_y) & (height - 1)) * 64 + ((x + map_x) & (width - 1));
      const uint16_t now = Native(ppu, layer, x + map_x, y + map_y);
      const uint16_t before = g->held_entry[at];
      const bool same = g->held[at] && g->held_x[at] == x && g->held_y[at] == y;
      g->held[at] = true;
      g->held_x[at] = x;
      g->held_y[at] = y;
      g->held_entry[at] = now;
      if (!same || before == now) continue;
      uint16_t said = 0, far_said = 0;
      if (g->source(g->context, x, y, &said) == kWsShadowMiss) continue;
      Cell *c = Find(g, x, y);
      if (now == said) { /* the game put the map's own tile back */
        if (c) { c->state = kDead; g->stats.stored--; }
        continue;
      }
      if (before != said && !(c && c->said == said && c->seen == before)) continue;
      const uint32_t far_x = i < side ? x + width : x - width;
      if (g->source(g->context, far_x, y, &far_said) != kWsShadowMiss && far_said == now)
        continue;
      Remember(g, x, y, said, now);
      g->stats.offscreen++;
    }
}

typedef struct Miss { uint32_t x, y; uint16_t said, seen; } Miss;

bool WsGuardCheck(WsGuard *g, const Ppu *ppu, int layer, uint32_t world_x,
                  uint32_t world_y, uint32_t scene,
                  WsShadowWorldProvider source, void *context) {
  if (!g || !ppu || !source || layer < 0 || layer > 3) return false;
  if (!g->has_scene || g->scene != scene) {
    WsGuardReset(g);
    g->has_scene = true;
    g->scene = scene;
  }
  g->source = source;
  g->context = context;
  const int shift = PPU_bigTiles(ppu, layer) ? 4 : 3, size = 1 << shift;
  /* Only cells wholly on screen: a cell the picture cuts may be one the game
   * has not drawn yet, or no longer keeps. */
  const uint32_t x0 = (world_x + size - 1) >> shift, x1 = (world_x + 256) >> shift;
  const uint32_t y0 = (world_y + g->config.first_line + size - 1) >> shift;
  const uint32_t y1 = (world_y + g->config.end_line) >> shift;
  const uint32_t map_x = (ppu->hScroll[layer] - world_x) >> shift;
  const uint32_t map_y = (ppu->vScroll[layer] - world_y) >> shift;
  Miss missed[33 * 29];
  int cells = 0, misses = 0;
  bool varied = false;
  const uint16_t first = Native(ppu, layer, x0 + map_x, y0 + map_y);
  for (uint32_t y = y0; y < y1; y++)
    for (uint32_t x = x0; x < x1; x++) {
      const uint16_t seen = Native(ppu, layer, x + map_x, y + map_y);
      uint16_t said = 0;
      cells++;
      varied |= seen != first;
      if (source(context, x, y, &said) == kWsShadowMiss || said != seen) {
        missed[misses++] = (Miss){x, y, said, seen};
      } else {
        Cell *c = Find(g, x, y);
        if (c) { c->state = kDead; g->stats.stored--; }
      }
    }
  g->stats.frames++;
  g->stats.cells = cells;
  g->stats.misses = misses;
  if (g->accepted) {
    if (misses * 100 > g->config.keep_percent * cells) {
      g->accepted = false;
      g->streak = 0;
      g->stats.refusals++;
    }
  } else {
    /* One flat tile proves nothing about where the provider reads. */
    g->streak = varied && misses * 100 <= g->config.start_percent * cells
                    ? g->streak + 1 : 0;
    g->accepted = g->streak >= g->config.start_frames;
  }
  if (g->accepted) {
    g->stats.accepted++;
    for (int i = 0; i < misses; i++)
      Remember(g, missed[i].x, missed[i].y, missed[i].said, missed[i].seen);
    if (g->config.offscreen_writes)
      NoteOffscreen(g, ppu, layer, x0, x1, y0, y1, map_x, map_y);
  } else {
    memset(g->held, 0, sizeof(g->held));
  }
  return g->accepted;
}

WsShadowSource WsGuardProvide(void *guard, uint32_t tile_x, uint32_t tile_y,
                              uint16_t *entry) {
  WsGuard *g = (WsGuard *)guard;
  uint16_t said = 0;
  const WsShadowSource source = g->source(g->context, tile_x, tile_y, &said);
  const Cell *c = Find(g, tile_x, tile_y);
  if (c && c->said == said) {
    atomic_fetch_add_explicit(&g->remembered, 1, memory_order_relaxed);
    *entry = c->seen;
    return source == kWsShadowMiss ? kWsShadowExact : source;
  }
  if (source != kWsShadowMiss) *entry = said;
  return source;
}

void WsGuardGetStats(const WsGuard *guard, WsGuardStats *out) {
  *out = guard->stats;
  out->remembered = atomic_load_explicit(&((WsGuard *)guard)->remembered,
                                         memory_order_relaxed);
}
