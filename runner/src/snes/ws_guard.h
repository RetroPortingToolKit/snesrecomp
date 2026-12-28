#ifndef SNESRECOMP_WS_GUARD_H
#define SNESRECOMP_WS_GUARD_H

#include <stdbool.h>
#include <stdint.h>

#include "ws_shadow.h"

/* A check around a title's margin source (docs/WIDESCREEN_PATTERNS.md, P2f).
 *
 * A WsShadow world provider says what the map holds past the screen edges.
 * Inside the native 256 pixels the right answer is known: it is in VRAM. The
 * guard asks the provider for every visible cell of a layer each drawn frame,
 * compares, and does two things with the difference.
 *
 *  - Verdict. A layer whose provider disagrees in many cells is reading the
 *    wrong room, base or scroll; widening it shows another room's tiles. The
 *    guard says so on that frame, before the margins are drawn.
 *  - Memory. A few cells that disagree are what the game drew straight into
 *    VRAM: an opened door, a lowered bridge. The guard remembers them by world
 *    cell and answers with them when they leave the screen, for as long as the
 *    provider still says what it said there (once the map itself changes, the
 *    map is believed). A run-time tile the player has not seen yet is known
 *    only if the game drew it while its cell was in the margins and
 *    offscreen_writes is on; otherwise it needs the title's own patch data.
 *
 * Presentation only: guest state is never read apart from VRAM and the PPU's
 * registers, and never written. */

typedef struct WsGuard WsGuard;

typedef struct WsGuardConfig {
  int start_percent; /* a refused layer is accepted at or below this share of
                        visible cells in disagreement */
  int keep_percent;  /* an accepted one is refused above this share */
  int start_frames;  /* frames in a row start_percent must hold (>= 1) */
  bool offscreen_writes; /* also remember what the game draws into the map past
                            the screen edges (a bridge that extends before the
                            player has seen it); off by default. Needs a map
                            512 pixels wide or more. */
  int first_line, end_line; /* the screen lines (0-223) this layer shows the
                               world on, end excluded; end 0 = 224. Leave out a
                               status bar's lines: what the game keeps in the
                               map behind it is not the room's. */
} WsGuardConfig;

typedef struct WsGuardStats {
  uint64_t frames, accepted, refusals; /* refusals: accepted -> refused */
  uint64_t remembered;                 /* margin answers served from memory */
  uint64_t offscreen;                  /* cells learnt from offscreen writes */
  int cells, misses;                   /* last check */
  int stored;                          /* cells in memory now */
} WsGuardStats;

/* NULL config: 23 / 46 / 2. Measured on 69 Breath of Fire saves: the right
 * source never disagreed in more than 20% of the cells (a 132-cell bridge); the
 * next room over disagreed in 68% at the median, or matched because the picture
 * repeats, where either answer draws the same. */
WsGuard *WsGuardCreate(const WsGuardConfig *config);
void WsGuardDestroy(WsGuard *guard);
/* Forget everything and start refused. */
void WsGuardReset(WsGuard *guard);

/* Check one layer of 8x8 or 16x16 tiles. world_x/world_y are what the title
 * gives WsShadowSetWorld, source/context what it would give
 * WsShadowSetWorldProvider. scene is any number that changes with the room:
 * a change drops the memory and the verdict. Call it where the layer's scroll
 * is final and before the first widened line. True: widen, and register
 * WsGuardProvide with the guard as context in place of source. */
struct Ppu;
bool WsGuardCheck(WsGuard *guard, const struct Ppu *ppu, int layer,
                  uint32_t world_x, uint32_t world_y, uint32_t scene,
                  WsShadowWorldProvider source, void *context);

/* A WsShadowWorldProvider; context is the guard. Safe from render threads
 * between two checks if source is. */
WsShadowSource WsGuardProvide(void *guard, uint32_t tile_x, uint32_t tile_y,
                              uint16_t *entry);

void WsGuardGetStats(const WsGuard *guard, WsGuardStats *out);

#endif
