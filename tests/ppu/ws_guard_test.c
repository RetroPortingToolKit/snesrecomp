/* The check around a title's margin source (ws_guard.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ppu.h"
#include "ws_guard.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static int s_shift_room, s_flip;
static uint16_t Map(uint32_t x, uint32_t y) {
  return (uint16_t)((x * 7 + y * 13 + (x >> 3) * y) & 0x3ff);
}
static WsShadowSource Source(void *context, uint32_t x, uint32_t y, uint16_t *e) {
  (void)context;
  *e = Map(x + (uint32_t)s_shift_room, y);
  if (s_flip && x == 100 && y == 10) *e ^= 0x4000;
  return kWsShadowExact;
}

/* What a game does: stream the visible columns, plus its own run-time tiles. */
static bool s_bridge;
static void Stream(Ppu *ppu, uint32_t wx, uint32_t wy, uint32_t hs, uint32_t vs) {
  ppu->bgXsc[0] = 0x51;
  ppu->bgmode = 1;
  ppu->hScroll[0] = (uint16_t)hs;
  ppu->vScroll[0] = (uint16_t)vs;
  for (uint32_t y = 0; y < 29; y++)
    for (uint32_t x = 0; x < 33; x++) {
      const uint32_t tx = (wx >> 3) + x, ty = (wy >> 3) + y;
      const uint32_t mx = ((hs >> 3) + x) & 63, my = ((vs >> 3) + y) & 31;
      const bool bridge = s_bridge && ty == 10 && tx >= 98 && tx < 106;
      ppu->vram[0x5000 + ((mx & 32) << 5) + my * 32 + (mx & 31)] =
          bridge ? 0x2abc : Map(tx, ty);
    }
}

int main(void) {
  Ppu *ppu = (Ppu *)calloc(1, sizeof(*ppu));
  WsGuard *g = WsGuardCreate(NULL);
  WsGuardStats st;
  uint16_t e;
  CHECK(ppu && g);

  /* World and tilemap scroll differ by whole tiles, as in a strip streamer. */
#define FRAME(wx, wy, scene) (Stream(ppu, wx, wy, (wx) + 40, (wy) + 16), \
                              WsGuardCheck(g, ppu, 0, wx, wy, scene, Source, NULL))
  CHECK(!FRAME(643, 5, 1));      /* one good frame is not enough */
  CHECK(FRAME(644, 5, 1));
  WsGuardGetStats(g, &st);
  CHECK(st.misses == 0 && st.cells == 31 * 27 && st.stored == 0);

  /* A bridge drawn only into VRAM is kept once it leaves the screen. */
  s_bridge = true;
  CHECK(FRAME(700, 5, 1));
  WsGuardGetStats(g, &st);
  CHECK(st.misses == 8 && st.stored == 8);
  CHECK(FRAME(860, 5, 1));
  CHECK(WsGuardProvide(g, 100, 10, &e) == kWsShadowExact && e == 0x2abc);
  CHECK(WsGuardProvide(g, 97, 10, &e) == kWsShadowExact && e == Map(97, 10));
  /* The map itself changed there: the map is believed. */
  s_flip = 1;
  CHECK(WsGuardProvide(g, 100, 10, &e) == kWsShadowExact && e == (Map(100, 10) ^ 0x4000));
  s_flip = 0;
  /* Seen gone: forgotten. */
  s_bridge = false;
  CHECK(FRAME(700, 5, 1));
  WsGuardGetStats(g, &st);
  CHECK(st.stored == 0);
  CHECK(WsGuardProvide(g, 100, 10, &e) == kWsShadowExact && e == Map(100, 10));

  /* The provider reads another room: refused on that very frame. */
  s_shift_room = 5;
  CHECK(!FRAME(700, 5, 1));
  WsGuardGetStats(g, &st);
  CHECK(st.refusals == 1 && st.stored == 0);
  s_shift_room = 0;
  CHECK(!FRAME(701, 5, 1));
  CHECK(FRAME(702, 5, 1));

  /* A new room starts refused and with nothing remembered. */
  s_bridge = true;
  CHECK(FRAME(702, 5, 1));
  s_bridge = false;
  CHECK(!FRAME(702, 5, 2));
  WsGuardGetStats(g, &st);
  CHECK(st.stored == 0);

  /* One flat tile proves nothing. */
  WsGuardReset(g);
  memset(ppu->vram, 0, sizeof(ppu->vram));
  for (int i = 0; i < 4; i++)
    CHECK(!WsGuardCheck(g, ppu, 0, 0, 0, 3, Source, NULL));

  /* Many bridges over time never overflow the table. */
  for (uint32_t s = 0; s < 3; s++) FRAME(800, 5, 9);
  s_bridge = true;
  for (int i = 0; i < 9000; i++) {
    CHECK(FRAME(700 + (uint32_t)(i & 1) * 8, 5, 9));
    s_bridge = !s_bridge;
  }
  WsGuardGetStats(g, &st);
  CHECK(st.stored == 0 || st.stored == 8);
  WsGuardDestroy(g);

  /* offscreen_writes: a bridge the game draws while it is still off screen.
   * The view is 256 pixels from world 640 (columns 80-111); the bridge is at
   * columns 116-119, drawn one tile a frame. */
#define MAP_AT(tx, ty) ppu->vram[0x5000 + ((((tx) + 5) & 32) << 5) + \
                                 (((ty) + 2) & 31) * 32 + (((tx) + 5) & 31)]
  for (int on = 0; on < 2; on++) {
    WsGuardConfig config = {23, 46, 2, on != 0, 0, 0};
    g = WsGuardCreate(&config);
    CHECK(g);
    s_bridge = false;
    for (uint32_t ty = 0; ty < 29; ty++)
      for (uint32_t tx = 80 - 16; tx < 80 + 48; tx++) MAP_AT(tx, ty) = Map(tx, ty);
    FRAME(640, 0, 1);
    CHECK(FRAME(640, 0, 1));
    for (uint32_t tx = 116; tx < 120; tx++) {
      MAP_AT(tx, 10) = 0x2abc;
      CHECK(FRAME(640, 0, 1));
      CHECK(WsGuardProvide(g, tx, 10, &e) == kWsShadowExact);
      CHECK(e == (on ? 0x2abc : Map(tx, 10)));
      CHECK(WsGuardProvide(g, tx + 1, 10, &e) == kWsShadowExact && e == Map(tx + 1, 10));
    }
    /* Drawn over again (an animated bridge), then taken away. */
    MAP_AT(116, 10) = 0x2abd;
    CHECK(FRAME(640, 0, 1));
    CHECK(WsGuardProvide(g, 116, 10, &e) == kWsShadowExact && e == (on ? 0x2abd : Map(116, 10)));
    MAP_AT(116, 10) = Map(116, 10);
    CHECK(FRAME(640, 0, 1));
    CHECK(WsGuardProvide(g, 116, 10, &e) == kWsShadowExact && e == Map(116, 10));
    /* A streamer that writes column 128 over column 64's cells is no bridge. */
    WsGuardGetStats(g, &st);
    CHECK(st.offscreen == (on ? 5u : 0u));
    for (uint32_t ty = 0; ty < 29; ty++) MAP_AT(128, ty) = Map(128, ty);
    CHECK(FRAME(640, 0, 1));
    WsGuardGetStats(g, &st);
    CHECK(st.offscreen == (on ? 5u : 0u));
    CHECK(WsGuardProvide(g, 64, 10, &e) == kWsShadowExact && e == Map(64, 10));
    WsGuardDestroy(g);
  }

  /* A status bar's tiles sit in the map on lines 176-223 (rows 22-27). With the
   * world's lines named they are not learnt; a bridge in the room still is. */
  for (int on = 0; on < 2; on++) {
    WsGuardConfig config = {23, 46, 2, false, on ? 8 : 0, on ? 176 : 0};
    g = WsGuardCreate(&config);
    CHECK(g);
    for (int i = 0; i < 3; i++) {
      s_bridge = true;
      Stream(ppu, 700, 0, 740, 16);
      for (uint32_t ty = 22; ty < 28; ty++)
        for (uint32_t tx = 88; tx < 119; tx++) MAP_AT(tx, ty) = 0x1ee;
      const bool accepted = WsGuardCheck(g, ppu, 0, 700, 0, 1, Source, NULL);
      CHECK(accepted == (i > 0));
    }
    WsGuardGetStats(g, &st);
    CHECK(st.cells == 31 * (on ? 21 : 28));
    CHECK(WsGuardProvide(g, 100, 10, &e) == kWsShadowExact && e == 0x2abc);
    CHECK(WsGuardProvide(g, 100, 23, &e) == kWsShadowExact);
    CHECK(e == (on ? Map(100, 23) : 0x1ee));
    CHECK(WsGuardProvide(g, 100, 0, &e) == kWsShadowExact && e == Map(100, 0));
    WsGuardDestroy(g);
  }
  free(ppu);
  puts("ws_guard_test: ok");
  return 0;
}
