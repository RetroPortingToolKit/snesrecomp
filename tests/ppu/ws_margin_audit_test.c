/* Margin audit (ws_shadow.h): a margin tile is judged against the game's own
 * entry when its world cell later scrolls into the native view.
 *
 * Frames follow the per-frame pattern of a title that resets every drawn
 * frame (FFMQ): WsShadowReset, SetWorld/SetScroll/provider, WsShadowFrame,
 * then the renderer's WsShadowTile calls. Scroll stays 0, so world X is
 * SetWorld X + screen X and world Y is SetWorld Y + the wrapped line.
 * A native cell is judged once the game shows the same entry on two
 * consecutive frames, so SEE() draws a native sighting on two frames.
 *
 * Load-bearing assertions:
 *   1. a right resolver: the margin tile is judged once and matches;
 *   2. a resolver one tile off: a mismatch, attributed to "exact";
 *   3. Override / MarginOverride results are never logged;
 *   4. a Miss with a blank tile is logged as "blank" and judged;
 *   5. native observations within 8 px of either edge are not judged;
 *   6. a pillarboxed frame (a reset without WsShadowFrame) ends the run;
 *   7. an observation older than the window, or on the same frame, is not
 *      judged; a prediction is judged only once;
 *   8. the audit never changes the returned entry, and off means no stats;
 *   9. WsShadowAuditBreak ends the run;
 *  10. judged rows limit native observations, not margin logging;
 *  11. a native cell is judged only once stable: a stale first frame is
 *      not a mismatch, and a cell seen natively on one frame is not judged;
 *  12. mosaic larger than 1 on the layer ends the run. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "snes/ppu.h"
#include "snes/ws_shadow.h"

int snes_frame_counter;
static Ppu p;
static int offset;                         /* resolver error, in tiles */
static WsShadowSource result = kWsShadowExact;

static uint16_t truth(uint32_t x, uint32_t y) {
  return (uint16_t)(0x2000 | ((x + y * 3) & 1023));
}
static WsShadowSource provider(void *context, uint32_t x, uint32_t y,
                               uint16_t *entry) {
  (void)context;
  *entry = truth(x + (uint32_t)offset, y);
  return result;
}
static void frame(uint32_t world_x, int blank) {
  WsShadowReset();
  WsShadowSetWorld(0, world_x, 0);
  WsShadowSetScroll(0, 0, 0);
  WsShadowSetWorldProvider(0, provider, &p, false);
  WsShadowSetBlankTile(0, blank);
  WsShadowFrame(&p);
}
/* The game's own entry for the native column at screen x. */
static uint16_t native(uint32_t world_x, int sx, uint32_t line) {
  return WsShadowTile(0, sx, line, 0, 0x5000, truth((world_x + sx) / 8, line / 8));
}
/* Two frames at world_x, running body (native sightings) on each. */
#define SEE(world_x, blank, body) \
  do { frame((world_x), (blank)); body; frame((world_x), (blank)); body; } while (0)
static WsShadowAuditStat stats(void) {
  WsShadowAuditStat s;
  WsShadowGetAuditStats(0, &s);
  return s;
}
static void fresh(void) {
  offset = 0; result = kWsShadowExact;
  WsShadowAuditEnable(true, 120);
}

int main(void) {
  memset(&p, 0, sizeof p);
  p.bgXsc[0] = 0x51;
  const uint32_t line = 16;

  /* 8 + 1: off means no stats, and the entry is the same either way. */
  WsShadowAuditEnable(false, 120);
  frame(0x400, -1);
  const uint16_t off_entry = WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  SEE(0x440, -1, (void)native(0x440, 192, line));
  assert(stats().predictions == 0 && stats().checks == 0);
  fresh();
  frame(0x400, -1);
  assert(WsShadowTile(0, 256, line, 0, 0x5400, 0xdead) == off_entry);
  assert(off_entry == truth(0x500 / 8, line / 8));
  (void)WsShadowTile(0, 256, line + 1, 0, 0x5400, 0xdead); /* same tile */
  assert(stats().predictions == 1);
  SEE(0x440, -1, (void)native(0x440, 192, line);
                 (void)native(0x440, 192, line + 1));       /* judged once */
  frame(0x440, -1);
  (void)native(0x440, 192, line);                            /* still once */
  WsShadowAuditStat s = stats();
  assert(s.checks == 1 && s.mismatches == 0);
  assert(s.checksBySource[kWsAuditExact] == 1);

  /* 2: one tile off. */
  fresh(); offset = 1;
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  SEE(0x440, -1, (void)native(0x440, 192, line));
  s = stats();
  assert(s.checks == 1 && s.mismatches == 1);
  assert(s.mismatchesBySource[kWsAuditExact] == 1);

  /* 3: deliberate substitutions are not judged. */
  fresh(); offset = 1; result = kWsShadowMarginOverride;
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  result = kWsShadowOverride;
  (void)WsShadowTile(0, 264, line, 0, 0x5400, 0xdead);
  assert(stats().predictions == 0);

  /* 4: a Miss with a blank tile is a blank prediction; the game drew art. */
  fresh(); result = kWsShadowMiss;
  frame(0x400, 0x0000);
  assert(WsShadowTile(0, 256, line, 0, 0x5400, 0xdead) == 0x0000);
  SEE(0x440, 0x0000, (void)native(0x440, 192, line));
  s = stats();
  assert(s.mismatches == 1 && s.mismatchesBySource[kWsAuditBlank] == 1);

  /* 5: edge columns are not judged (a column upload may be in flight). */
  fresh();
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);       /* 0x500 */
  (void)WsShadowTile(0, 304, line, 0, 0x5400, 0xdead);       /* 0x530 */
  SEE(0x500, -1, (void)native(0x500, 0, line));               /* edge */
  SEE(0x438, -1, (void)native(0x438, 0x100 - 8, line));       /* 248: edge */
  assert(stats().checks == 0);

  /* 6: a pillarboxed frame in between ends the run. */
  fresh();
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  WsShadowReset();                                             /* 4:3 frame */
  SEE(0x440, -1, (void)native(0x440, 192, line));
  assert(stats().checks == 0);

  /* 7: same frame, and older than the window. */
  fresh();
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  (void)native(0x400 + 64, 192, line);   /* same frame: not judged */
  assert(stats().checks == 0);
  WsShadowAuditEnable(true, 2);
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  frame(0x400, -1);
  frame(0x400, -1);
  SEE(0x440, -1, (void)native(0x440, 192, line));   /* 3 and 4 frames later */
  assert(stats().checks == 0);

  /* 9: WsShadowAuditBreak (a room change) ends the run, even with one
   * reset per frame. */
  fresh();
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  WsShadowAuditBreak();
  SEE(0x440, -1, (void)native(0x440, 192, line));
  assert(stats().predictions == 1 && stats().checks == 0);

  /* 10: judged rows: native cells outside [first, end) are not judged,
   * margins are still logged there; WsShadowReset keeps the limit. */
  fresh(); offset = 1;
  WsShadowAuditSetJudgedRows(0, 0, 16);
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);      /* line 16 */
  (void)WsShadowTile(0, 256, 8, 0, 0x5400, 0xdead);         /* line 8 */
  assert(stats().predictions == 2);
  SEE(0x440, -1, (void)native(0x440, 192, line);             /* skipped */
                 (void)native(0x440, 192, 8));               /* judged */
  s = stats();
  assert(s.checks == 1 && s.mismatches == 1);
  WsShadowAuditEnable(true, 120);                            /* clears it */
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  SEE(0x440, -1, (void)native(0x440, 192, line));
  assert(stats().checks == 1);

  /* 11: stability. The game's first native frame holds a stale tile, then
   * the right one: judged on the second matching frame, no mismatch. */
  fresh();
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  frame(0x440, -1);
  (void)WsShadowTile(0, 192, line, 0, 0x5000, 0x0bad);        /* stale */
  frame(0x440, -1);
  (void)native(0x440, 192, line);
  assert(stats().checks == 0);
  frame(0x440, -1);
  (void)native(0x440, 192, line);
  s = stats();
  assert(s.checks == 1 && s.mismatches == 0);
  /* Seen natively on one frame only, then back in a margin: not judged. */
  fresh(); offset = 1;
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  frame(0x440, -1);
  (void)native(0x440, 192, line);
  frame(0x400, -1);
  assert(stats().checks == 0);

  /* 12: mosaic (size > 1) on the layer ends the run; size 1 does not. */
  fresh(); offset = 1;
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  p.mosaic = 0x31;                                   /* BG1, 4x4 blocks */
  SEE(0x440, -1, (void)native(0x440, 192, line));
  p.mosaic = 0;
  SEE(0x440, -1, (void)native(0x440, 192, line));
  assert(stats().checks == 0);
  fresh(); offset = 1;
  p.mosaic = 0x01;                                   /* BG1, 1x1: no-op */
  frame(0x400, -1);
  (void)WsShadowTile(0, 256, line, 0, 0x5400, 0xdead);
  SEE(0x440, -1, (void)native(0x440, 192, line));
  p.mosaic = 0;
  assert(stats().checks == 1 && stats().mismatches == 1);

  WsShadowAuditEnable(false, 120);
  printf("ws_margin_audit_test: OK\n");
  return 0;
}
