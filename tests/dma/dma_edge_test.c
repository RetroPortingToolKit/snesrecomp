/* How long a general DMA ($420B write) halts the CPU, placed by where the
 * write falls in the CPU's bus cycles (g_snes_dma_edge_hook) -- the rule of
 * bsnes's CPU::dmaEdge, read for behavior. The write's bus cycle ends; the
 * CPU's next bus cycle still runs whole; then the DMA takes the bus before the
 * cycle after that (the preempted cycle): it waits for the next 8-clock
 * boundary of the master clock (1-8 clocks), spends 8 clocks of set-up, 8 per
 * channel and 8 per byte, then waits until a whole number of preempted-speed
 * cycles has passed since it started (1 to that speed). The reference below
 * steps that in 2-clock units, as bsnes does.
 *
 * The snes.c model used to assume a FastROM STA abs followed by a FastROM
 * operand fetch for every write: a slow-ROM program's DMA ended up to 6 clocks
 * off, which moved later H/V counter reads by a dot. Cases: fast ROM, slow ROM,
 * a one-byte instruction after the store (its second cycle is internal: 6
 * clocks), a word store (the $420C byte is the next cycle), and the fallback
 * when the caller cannot place the write, at every phase of the 8-clock grid. */
#define SNES_TEST_CPU_MASTER_NOW 1
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#include <assert.h>

static uint64_t s_charged;
static void charge(Snes *snes, uint64_t clocks) {
  s_charged += clocks;
  g_cpu.master_cycles += clocks;
  snes_sync_master_clock(snes, g_cpu.master_cycles);
}

static SnesDmaEdge s_edge;
static bool s_known;
static bool edge_hook(uint16_t adr, SnesDmaEdge *edge) {
  assert(adr == 0x420b);
  if (!s_known) return false;
  *edge = s_edge;
  return true;
}

/* bsnes's sequence in 2-clock steps, from the instruction's start. */
static uint64_t reference(uint64_t begin, SnesDmaEdge e, uint64_t body) {
  uint64_t clock = begin + e.write_end + e.next, dma = 0;
  do { clock += 2; dma += 2; } while (clock & 7);
  dma += 8 + body;
  do { dma += 2; } while (dma % e.preempted);
  return dma;
}

static Snes s;
static uint64_t run(uint64_t begin, unsigned bytes) {
  memset(&s, 0, sizeof s);
  memset(ram, 0, sizeof ram);
  s.ram = ram;
  s.dma = dma_init(&s);
  assert(s.dma);
  dma_reset(s.dma);
  /* Mid-line, mid-field: no line-0 event and no HDMA. */
  s.vPos = 10;
  s.hPos = 100;
  s.beamMasterLast = g_cpu.master_cycles = begin;
  s.hdmaBeamOff = true;
  dma_write(s.dma, 0x4300, 0x00);
  dma_write(s.dma, 0x4301, 0x18);
  dma_write(s.dma, 0x4302, 0x00);
  dma_write(s.dma, 0x4303, 0x02);
  dma_write(s.dma, 0x4304, 0x7e);
  dma_write(s.dma, 0x4305, (uint8_t)bytes);
  dma_write(s.dma, 0x4306, 0x00);
  s_charged = 0;
  snes_writeReg(&s, 0x420b, 0x01);
  assert(g_cpu.master_cycles == begin + s_charged);
  dma_free(s.dma);
  return s_charged;
}

int main(void) {
  snes_set_master_clock_charge_hook(charge);
  g_snes_dma_edge_hook = edge_hook;
  static const struct { const char *what; bool known; SnesDmaEdge edge; } cases[] = {
    /* STA $420B in fast ROM (6+6+6, then the 6-clock write), fast operand next */
    { "fast ROM", true, {24, 6, 6} },
    /* STY $420B in slow ROM (8+8+8, then the write), slow operand fetch next */
    { "slow ROM", true, {30, 8, 8} },
    /* slow ROM, then a one-byte instruction (RTS): an internal cycle next */
    { "slow ROM, one-byte next", true, {30, 8, 6} },
    /* a word store's low byte: its $420C byte, then the slow opcode fetch */
    { "word store", true, {30, 6, 8} },
    /* a write the caller cannot place: the fast ROM assumption */
    { "unknown placement", false, {24, 6, 6} },
  };
  const uint64_t base = 1000000; /* a multiple of 8 */
  for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
    s_known = cases[k].known;
    s_edge = cases[k].known ? cases[k].edge : (SnesDmaEdge){0, 0, 0};
    for (unsigned bytes = 1; bytes <= 3; bytes++) {
      for (unsigned phase = 0; phase < 8; phase += 2) {
        const uint64_t got = run(base + phase, bytes);
        const uint64_t want = reference(base + phase, cases[k].edge, 8u + 8u * bytes);
        if (got != want) {
          fprintf(stderr, "%s, %u bytes, phase %u: halt %llu, expected %llu\n", cases[k].what, bytes,
                  phase, (unsigned long long)got, (unsigned long long)want);
          return 1;
        }
      }
    }
  }
  /* Worked example: slow ROM, 2 bytes, the instruction starting on the grid.
   * The DMA starts 38 clocks in (6 into an 8-clock unit): 2 to the boundary,
   * 8 set-up, 8 + 16 body = 34, then 6 to a whole number of 8-clock cycles. */
  s_known = true;
  s_edge = (SnesDmaEdge){30, 8, 8};
  assert(run(base, 2) == 40);
  /* The same with the fast ROM assumption ends on the 6-clock grid instead. */
  s_known = false;
  assert(run(base, 2) == 2 + 8 + 24 + 2);
  /* The rule itself, at the four phases of a FastROM start. */
  for (uint64_t start = base; start < base + 8; start += 2) {
    uint64_t startup, tail;
    const uint64_t total = snes_dma_halt_clocks(start, 24, 6, &startup, &tail);
    assert(startup == 8 - (start & 7) + 8 && total == startup + 24 + tail);
    assert(tail >= 1 && tail <= 6 && total % 6 == 0);
  }
  g_snes_dma_edge_hook = NULL;
  snes_set_master_clock_charge_hook(NULL);
  puts("general DMA edge: PASS fast/slow ROM, one-byte next, word store, unknown placement, all phases");
  return 0;
}
