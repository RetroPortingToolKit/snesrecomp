/* Rooms that share a map sheet (ws_region.h). */
#include <stdio.h>
#include <stdlib.h>

#include "ws_region.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

enum { kW = 16, kH = 6 };
static char s_map[kH][kW + 1] = {
    "................",
    ".aaa...bbb......",
    ".aaa...bbb....d.",
    "....a..bbb...d..",
    "....aa......d...",
    "................",
};
static int s_asked;
static bool Filled(void *context, int x, int y) {
  CHECK(context == s_map && x >= 0 && y >= 0 && x < kW && y < kH);
  s_asked++;
  return s_map[y][x] != '.';
}
static void Expect(const WsRegion *r, const char *rooms) {
  for (int y = -1; y <= kH; y++)
    for (int x = -1; x <= kW; x++) {
      bool want = false;
      if (x >= 0 && y >= 0 && x < kW && y < kH)
        for (const char *p = rooms; *p; p++) want |= s_map[y][x] == *p;
      CHECK(WsRegionHas(r, x, y) == want);
    }
}

int main(void) {
  CHECK(!WsRegionCreate(0, 4) && !WsRegionCreate(4, -1) && !WsRegionHas(NULL, 0, 0));
  WsRegion *r = WsRegionCreate(kW, kH);
  CHECK(r && !WsRegionHas(r, 1, 1));
  /* One room on screen; it is joined to its own far end by a corner. */
  CHECK(WsRegionUpdate(r, 1, 0, 0, 4, 2, Filled, s_map));
  Expect(r, "a");
  /* Nothing new on screen: only the cells on screen are looked at. */
  s_asked = 0;
  CHECK(!WsRegionUpdate(r, 1, 0, 0, 4, 2, Filled, s_map) && s_asked == 15);
  /* The game shows both: both. Then only the second. */
  CHECK(WsRegionUpdate(r, 1, 2, 0, 7, 3, Filled, s_map));
  Expect(r, "ab");
  CHECK(WsRegionUpdate(r, 1, 6, 0, 10, 3, Filled, s_map));
  Expect(r, "b");
  /* View partly off the map; a diagonal chain. */
  CHECK(WsRegionUpdate(r, 1, 14, -3, 20, 2, Filled, s_map));
  Expect(r, "d");
  /* A wall opens off screen: the scene number says so. */
  CHECK(WsRegionUpdate(r, 1, 0, 0, 3, 2, Filled, s_map));
  s_map[1][4] = s_map[1][5] = s_map[1][6] = 'a';
  CHECK(!WsRegionUpdate(r, 1, 0, 0, 3, 2, Filled, s_map));
  CHECK(WsRegionUpdate(r, 2, 0, 0, 3, 2, Filled, s_map));
  Expect(r, "ab");
  /* Nothing on screen, or the view wholly off the map: nothing. */
  CHECK(WsRegionUpdate(r, 2, 0, 5, 3, 5, Filled, s_map));
  Expect(r, "");
  WsRegionUpdate(r, 3, 40, 0, 50, 5, Filled, s_map);
  Expect(r, "");
  WsRegionDestroy(r);
  WsRegionDestroy(NULL);
  puts("ws_region_test: ok");
  return 0;
}
