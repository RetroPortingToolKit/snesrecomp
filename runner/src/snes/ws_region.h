#ifndef SNESRECOMP_WS_REGION_H
#define SNESRECOMP_WS_REGION_H

#include <stdbool.h>
#include <stdint.h>

/* Which cells of a shared map belong to the place on screen
 * (docs/WIDESCREEN_PATTERNS.md, P2h).
 *
 * Many games keep several rooms on one map sheet with empty cells between
 * them. The console never shows two at once; a wider view does. The margin
 * source is right about every cell, so no comparison with VRAM can catch it.
 *
 * The region is every filled cell connected (diagonals too) to a filled cell
 * the native picture shows. A margin source answers cells outside it with the
 * map's own empty cell. When the game itself brings the neighbour on screen,
 * the neighbour joins the region.
 *
 * A cell is whatever unit the map is laid out in: a tile, a metatile, a
 * 256-pixel chunk. Host-only; never reads or writes guest state itself. */

typedef struct WsRegion WsRegion;

/* True when the map has something at this cell. Only asked inside the map. */
typedef bool (*WsRegionFilled)(void *context, int x, int y);

/* A map of width x height cells; NULL when out of memory or not positive. */
WsRegion *WsRegionCreate(int width, int height);
void WsRegionDestroy(WsRegion *region);

/* Call once a drawn frame with the cells the native picture touches, first and
 * last included (they may lie partly outside the map). The region is worked
 * out again only when scene changes or the filled cells on screen do; scene is
 * any number that changes with the map's contents. Returns true if it was. */
bool WsRegionUpdate(WsRegion *region, uint32_t scene, int first_x, int first_y,
                    int last_x, int last_y, WsRegionFilled filled,
                    void *context);

/* False for empty cells, other rooms and anything outside the map. Safe from
 * render threads between two updates. */
bool WsRegionHas(const WsRegion *region, int x, int y);

#endif
