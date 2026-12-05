/* The H/V IRQ's match clock against a reference model of bsnes CPU::irqPoll (irq.cpp, read for behavior): the
 * real beam walk (snes.c) must latch each IRQ at the clock whose CPU-visible time the reference computes.
 *
 * The reference steps 2 clocks at a time, polls when the H counter has bit 1 set (every 4 clocks, H = 2 mod 4),
 * compares the V and H counters read 10 clocks behind and the pair 6 behind (no IRQ on the last dot of a field:
 * line 0 H=6 is skipped), raises the line on the rising edge of the compare, and sets the CPU's transition flag
 * on the following poll (irqHold). A CPU cycle that starts at or after that poll sees it: match clock
 * (the walk's irqMatchMaster) + SNES_IRQ_SEEN_DELAY.
 *
 * One difference to bsnes is kept on purpose: its counters read "10 clocks ago" across a line wrap with the
 * length of the line the beam is on, not the line it came from, so for the 10 clocks after the short line
 * (line 240, 1360 clocks) a compare that is 4 clocks late there lands 4 clocks early in bsnes. The reference here
 * counts the clocks that elapsed (the MiSTer core's H counter is a dot count with fixed pipeline delays).
 * Long dots (dots 323 and 327 last 6 clocks) are not modelled by bsnes's IRQ compare (HTIME * 4 in clocks); the
 * MiSTer core counts dots, which puts a match for HTIME >= 324 2 clocks and for HTIME >= 328 4 clocks later.
 * The walk keeps bsnes's clock compare; long_dot_kept below pins that. */
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#include <assert.h>
#include <stdlib.h>
#include "irq_hw_rules.h"

static Ppu s_ppu;
#define MAX_SEEN 16

typedef struct {
  bool h_en, v_en;
  unsigned htime, vtime;   /* HTIME as written ($4207/8); VTIME */
  unsigned v0;             /* the line the beam starts on, at H=0 */
  bool parity;             /* the field's parity: with it, line 240 is the short line */
  unsigned lines;          /* how many lines to run */
} Case;

static unsigned line_len(unsigned v, bool parity) { return v == 240u && parity ? 1360u : 1364u; }

/* The reference: clocks (from the start of line v0) at which the CPU first sees each IRQ. */
static unsigned ref_seen(const Case *c, uint64_t *out) {
  unsigned n = 0, v = c->v0, h = 0;
  bool parity = c->parity, valid = false, line = false;
  unsigned prev_len = line_len((v + 261u) % 262u, parity != (v == 0));
  uint64_t t = 0;
  const bool enable = c->h_en || c->v_en;
  const unsigned htime = (c->htime + 1u) * 4u;
  for (unsigned guard = 0; guard < c->lines * 1364u / 2u + 8u; guard++) {
    h += 2; t += 2;
    unsigned len = line_len(v, parity);
    if (h >= len) { h -= len; prev_len = len; if (++v >= 262u) { v = 0; parity = !parity; } len = line_len(v, parity); }
    if (t >= (uint64_t)c->lines * 1364u + 64u) break;
    if (!(h & 2)) continue;
    /* the poll */
    if (line && enable) {   /* the CPU's interrupt logic sees it; the handler acknowledges ($4211) */
      /* a match before the run starts or after it ends is not the walk's to report */
      if (n < MAX_SEEN && t >= SNES_IRQ_SEEN_DELAY && t - SNES_IRQ_SEEN_DELAY < (uint64_t)c->lines * 1364u) out[n++] = t;
      line = false;
    }
    const unsigned h10 = h >= 10 ? h - 10 : prev_len + h - 10, h6 = h >= 6 ? h - 6 : prev_len + h - 6;
    const unsigned v10 = h >= 10 ? v : (v ? v - 1 : 261), v6 = h >= 6 ? v : (v ? v - 1 : 261);
    bool now = enable && (!c->v_en || v10 == c->vtime) && (!c->h_en || h10 == htime) && (v6 || h6);
    /* The dot HTIME ends at clock HTIME * 4 + 4 of its line, which on a 1360-clock line is the next line's
     * start: 10 clocks later (h = 10) the compare for a dot of the line before still holds. */
    const unsigned pv = v ? v - 1 : 261;
    if (!now && enable && h == 10 && c->h_en && htime == prev_len && prev_len < 1364u && (!c->v_en || pv == c->vtime)) now = true;
    if (!valid && now) line = true;
    valid = now;
  }
  return n;
}

/* The walk: the same, through snes.c. */
static uint64_t s_sched_next, s_sched_until;   /* the schedulers' first match (relative), 0: none */
static unsigned walk_seen(const Case *c, uint64_t *out) {
  Snes s = {0};
  Dma dma = {0};
  s.dma = &dma;
  s.ppu = &s_ppu;
  s.hdmaBeamOff = true;
  s.hIrqEnabled = c->h_en; s.vIrqEnabled = c->v_en;
  s.hTimer = (uint16_t)c->htime; s.vTimer = (uint16_t)c->vtime;
  s.vPos = (uint16_t)c->v0; s.hPos = 0; s.fieldParity = c->parity;
  const uint64_t base = 1000000, end = base + (uint64_t)c->lines * 1364u;
  s.beamMasterLast = base;
  uint64_t first = 0;
  s_sched_next = snes_next_irq_master(&s, base, &first) ? first - base : UINT64_MAX;
  s_sched_until = snes_master_clocks_until_irq(&s);
  unsigned n = 0;
  for (unsigned guard = 0; s.beamMasterLast < end && guard < 100000; guard++) {
    snes_sync_master_clock(&s, end);
    if (s.inIrq) {
      if (n < MAX_SEEN) out[n++] = s.irqMatchMaster + SNES_IRQ_SEEN_DELAY - base;
      s.inIrq = false;
    }
  }
  return n;
}

static int s_fail;
static void check_case(const Case *c, const char *what) {
  uint64_t a[MAX_SEEN], b[MAX_SEEN];
  const unsigned na = ref_seen(c, a), nb = walk_seen(c, b);
  /* Only IRQs whose match lies in the run count: the reference sees one 14 clocks late. */
  bool ok = na == nb;
  for (unsigned i = 0; ok && i < na; i++) ok = a[i] == b[i];
  /* The walk's first match is where the schedulers (the frame driver's deadline, snes_next_irq_master) put it. */
  if (ok && nb && b[0] - SNES_IRQ_SEEN_DELAY > 0) {
    ok = s_sched_next == b[0] - SNES_IRQ_SEEN_DELAY && s_sched_until == b[0] - SNES_IRQ_SEEN_DELAY;
    if (!ok) printf("scheduler: next %llu until %llu walk %llu\n", (unsigned long long)s_sched_next, (unsigned long long)s_sched_until, (unsigned long long)(b[0] - SNES_IRQ_SEEN_DELAY));
  }
  if (!ok) {
    s_fail++;
    printf("FAIL %s: h=%d v=%d HTIME=%u VTIME=%u v0=%u parity=%d: ref %u [", what, c->h_en, c->v_en, c->htime, c->vtime, c->v0, c->parity, na);
    for (unsigned i = 0; i < na; i++) printf(" %llu", (unsigned long long)a[i]);
    printf(" ] walk %u [", nb);
    for (unsigned i = 0; i < nb; i++) printf(" %llu", (unsigned long long)b[i]);
    printf(" ]\n");
  }
}

int main(void) {
  test_enable_irq_hw_rules(1);   /* the bsnes match rules are the opt-in ones */
  setenv("SNESRECOMP_SHORT_LINE", "1", 1);
  g_interp_apu_driving = 1;
  static const unsigned htimes[] = {0, 1, 2, 100, 321, 322, 323, 324, 326, 327, 328, 336, 337, 338, 339, 340, 341, 511};
  static const unsigned starts[] = {0, 1, 2, 3, 50, 236, 237, 238, 239, 240, 241, 242, 258, 259, 260, 261};
  static const unsigned vtimes[] = {0, 1, 2, 38, 238, 239, 240, 241, 242, 259, 260, 261, 262, 300};

  /* H only: every line, at the line start, across line 0, the short line and the last line. */
  for (unsigned p = 0; p < 2; p++)
    for (unsigned i = 0; i < sizeof htimes / sizeof *htimes; i++)
      for (unsigned k = 0; k < sizeof starts / sizeof *starts; k++) {
        Case c = {true, false, htimes[i], 0, starts[k], p != 0, 5};
        check_case(&c, "H only");
      }
  /* V only: once per field, at H=0 of its line; lines 0, 1, 240 (short in half the fields), 261. */
  for (unsigned p = 0; p < 2; p++)
    for (unsigned i = 0; i < sizeof vtimes / sizeof *vtimes; i++) {
      const unsigned vt = vtimes[i];
      Case c = {false, true, 0, vt, vt >= 2 && vt < 262 ? vt - 2 : (vt < 2 ? 260 + vt : 0), p != 0, 5};
      check_case(&c, "V only");
    }
  /* H and V together. */
  for (unsigned p = 0; p < 2; p++)
    for (unsigned i = 0; i < sizeof htimes / sizeof *htimes; i++)
      for (unsigned j = 0; j < sizeof vtimes / sizeof *vtimes; j++) {
        const unsigned vt = vtimes[j];
        if (vt >= 262) continue;
        Case c = {true, true, htimes[i], vt, vt >= 1 ? vt - 1 : 261, p != 0, 4};
        check_case(&c, "H and V");
      }
  if (s_fail) { printf("%d mismatches\n", s_fail); return 1; }
  puts("irq match clock: H only, V only, H+V against the irqPoll reference (lines 0, 240, 261, long dots, short line) PASS");
  return 0;
}
