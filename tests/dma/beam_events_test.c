/* Real beam/register implementation; reuse the peripheral-only HDMA stubs.
 * $4211 reads the CPU's master clock (g_cpu.master_cycles here). */
#define SNES_TEST_CPU_MASTER_NOW 1
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <string.h>
#include "irq_hw_rules.h"

/* Off the hardware IRQ rules (no SNESRECOMP_BEAM_EXACT, no master-clock
 * timeline) the comparator keeps its previous behaviour: H = HTIME * 4, $4211
 * reads the flag at once and a settings write raises nothing. */
static int legacy_irq_rules(void) {
  Snes s = {0};
  Dma dma = {0};
  s.dma = &dma;
  s.hdmaBeamOff = true;
  test_enable_irq_hw_rules(0);
  for (unsigned timer = 0; timer < 341; ++timer) {
    const unsigned match = 4 * timer;
    s.hPos = 0; s.vPos = 12; s.beamMasterLast = 100;
    s.hIrqEnabled = true; s.vIrqEnabled = false; s.hTimer = timer; s.inIrq = false;
    snes_sync_master_clock(&s, 100 + 1400);
    assert(s.hPos == match + 1 && s.vPos == 12 && s.inIrq);
    g_cpu.master_cycles = 100 + match + 1;   /* before the hardware line delay */
    assert(snes_readReg(&s, 0x4211) == 0x80 && !s.inIrq);
  }
  /* V-only enabled while the beam is on VTIME: nothing until the walk matches. */
  s.hIrqEnabled = false; s.vIrqEnabled = false; s.inIrq = false;
  s.hPos = 500; s.vPos = 100; s.beamMasterLast = 1000;
  snes_writeReg(&s, 0x4209, 100); snes_writeReg(&s, 0x420a, 0);
  snes_writeReg(&s, 0x4200, 0x20);
  assert(!s.inIrq);
  g_cpu.master_cycles = 0;
  puts("beam events (legacy IRQ rules): HTIME * 4 match, immediate $4211, no write re-evaluation PASS");
  return 0;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "legacy"))
    return legacy_irq_rules();
  test_enable_irq_hw_rules(1);
  Snes s = {0};
  Dma dma = {0};
  s.dma = &dma;
  s.hdmaBeamOff = true;
  /* Legacy block-clocked polling still supplies its compatibility tick. */
  g_interp_apu_driving = 0;
  s.hPos = 960; s.vPos = 12;
  assert(snes_readReg(&s, 0x4212) == 0x40 && s.hPos == 1024);
  /* A native caller that charged a real read sees that clock, with no extra
   * 64 clocks. Nested scopes restore the prior caller's ownership. */
  bool previous = snes_set_cpu_read_clocked(&s, true);
  assert(!previous);
  bool nested = snes_set_cpu_read_clocked(&s, true);
  assert(nested);
  snes_set_cpu_read_clocked(&s, nested);
  s.hPos = 960; s.vPos = 12; s.beamMasterLast = 100;
  snes_sync_master_clock(&s, 112);
  assert(snes_readReg(&s, 0x4212) == 0 && s.hPos == 972);
  snes_sync_master_clock(&s, 164);
  assert(snes_readReg(&s, 0x4212) == 0x40 && s.hPos == 1024);
  s.hPos = 1352; s.vPos = 224; s.beamMasterLast = 100;
  s.autoJoyRead = true;
  snes_sync_master_clock(&s, 120);
  assert(snes_readReg(&s, 0x4212) == 0x81);
  assert(s.hPos == 8 && s.vPos == 225 && s.autoJoyTimer == 4216);
  snes_set_cpu_read_clocked(&s, previous);
  assert(!s.cpuReadClocked);
  s.autoJoyRead = false; s.autoJoyTimer = 0; s.inVblank = false;
  g_interp_apu_driving = 1;
  /* Every possible intermediate master-clock read remains observable, even
   * though a frame-model host owns the HDMA transfer at HBlank. */
  for (unsigned h = 0; h < 1364; ++h) {
    s.hPos = 0; s.vPos = 12; s.beamMasterLast = 100;
    snes_sync_master_clock(&s, 100 + h);
    assert(s.hPos == h && s.vPos == 12);
    assert((snes_readReg(&s, 0x4212) & 0xc0) == (h >= 1024 ? 0x40 : 0));
    s.hPos = h; s.vPos = 12; s.beamMasterLast = 100;
    snes_sync_master_clock(&s, 100 + 1364 - h + 37);
    assert(s.hPos == 37 && s.vPos == 13);
    assert(s.beamMasterLast == 100 + 1364 - h + 37);
  }
  /* The comparator matches at H = (HTIME + 1) * 4, on either side of HBlank,
   * and still preempts one clock after the match. $4211 reads the line from
   * SNES_IRQ_LINE_DELAY clocks after the match. The pending master time
   * resumes after the IRQ is disabled. */
  for (unsigned timer = 0; timer < 340; ++timer) {
    const unsigned match = 4 * (timer + 1);
    s.hPos = 0; s.vPos = 12; s.beamMasterLast = 100;
    s.hIrqEnabled = true; s.hTimer = timer; s.inIrq = false;
    snes_sync_master_clock(&s, 100 + 1400);
    assert(s.hPos == match + 1 && s.vPos == 12 && s.inIrq);
    assert(s.beamMasterLast == 100 + match + 1);
    g_cpu.master_cycles = 100 + match + SNES_IRQ_LINE_DELAY - 1;
    assert(snes_readReg(&s, 0x4211) == 0 && s.inIrq);
    g_cpu.master_cycles++;
    assert(snes_readReg(&s, 0x4211) == 0x80 && !s.inIrq);
    g_cpu.master_cycles = 0;
    s.hIrqEnabled = false;
    snes_sync_master_clock(&s, 100 + 1400);
    assert(s.hPos == 36 && s.vPos == 13);
  }
  /* HTIME 340 would match at H = 1364: past the end of a 1364-clock line. */
  s.hPos = 0; s.vPos = 12; s.beamMasterLast = 100;
  s.hIrqEnabled = true; s.hTimer = 340; s.inIrq = false;
  snes_sync_master_clock(&s, 100 + 1400);
  assert(!s.inIrq && s.hPos == 36 && s.vPos == 13);
  s.hIrqEnabled = false;
  /* Keep the existing timer charge when an IRQ consumes a partial span.
   * At h=100 the original HBlank span is 924, not the full 1264 clocks. */
  s.hPos = 100; s.vPos = 12; s.beamMasterLast = 0;
  s.hIrqEnabled = true; s.hTimer = 100; s.autoJoyTimer = 4000;
  snes_advance_master_cycles(&s, 2000);
  assert(s.hPos == 405 && s.vPos == 12 && s.autoJoyTimer == 3076);
  s.hIrqEnabled = false; s.autoJoyTimer = 0;
  s.hPos = 1360; s.vPos = 224; s.autoJoyRead = true;
  snes_advance_master_cycles(&s, 12);
  assert(s.hPos == 8 && s.vPos == 225 && s.inVblank);
  assert(s.rdnmiPending && s.autoJoyTimer == 4216);
  assert((snes_readReg(&s, 0x4212) & 0x81) == 0x81);
  s.autoJoyRead = false;
  s.hPos = 1360; s.vPos = 261;
  snes_advance_master_cycles(&s, 12);
  assert(s.hPos == 8 && s.vPos == 0 && !s.inVblank && !s.rdnmiPending);
  /* Multiplier: RDMPY holds A*B and RDDIV is left holding B, as after the
   * hardware's eight shift steps. A divide replaces RDDIV with its quotient,
   * and the next multiply leaves B there again. */
  snes_writeReg(&s, 0x4202, 0x12);
  snes_writeReg(&s, 0x4203, 0x34);
  assert(snes_readReg(&s, 0x4216) == 0xa8 && snes_readReg(&s, 0x4217) == 0x03);
  assert(snes_readReg(&s, 0x4214) == 0x34 && snes_readReg(&s, 0x4215) == 0x00);
  snes_writeReg(&s, 0x4204, 0x64); snes_writeReg(&s, 0x4205, 0x00);
  snes_writeReg(&s, 0x4206, 0x07);
  assert(snes_readReg(&s, 0x4214) == 14 && snes_readReg(&s, 0x4215) == 0);
  snes_writeReg(&s, 0x4202, 0x56);
  snes_writeReg(&s, 0x4203, 0x78);
  assert(snes_readReg(&s, 0x4214) == 0x78 && snes_readReg(&s, 0x4215) == 0x00);
  assert(snes_readReg(&s, 0x4216) == 0x50 && snes_readReg(&s, 0x4217) == 0x28);

  /* CPU reads: bits a register does not drive are the data bus (open bus). */
  s.inNmi = true;
  assert(snes_readRegOpenBus(&s, 0x4210, 0xFF) == 0xF2 && !s.inNmi);  /* NMI, bus 4-6, version 2 */
  assert(snes_readRegOpenBus(&s, 0x4210, 0x00) == 0x02);
  s.inIrq = false;
  assert(snes_readRegOpenBus(&s, 0x4211, 0x7F) == 0x7F);  /* IRQ flag clear, bus in bits 0-6 */
  assert(snes_readRegOpenBus(&s, 0x4211, 0xFF) == 0x7F);
  assert((snes_readRegOpenBus(&s, 0x4212, 0xFF) & 0x3e) == 0x3e);
  assert((snes_readRegOpenBus(&s, 0x4212, 0x00) & 0x3e) == 0x00);
  assert(snes_readRegOpenBus(&s, 0x4200, 0x5A) == 0x5A);  /* write-only */
  assert(snes_readRegOpenBus(&s, 0x420F, 0xA5) == 0xA5);
  assert(snes_readRegOpenBus(&s, 0x4016, 0xFF) == 0xFC);  /* no pad bits set in this harness */
  assert(snes_readRegOpenBus(&s, 0x4017, 0x00) == 0x1C);  /* bits 2-4 tied high */
  assert(snes_readRegOpenBus(&s, 0x4017, 0xFF) == 0xFC);
  s.divideResult = 0x1234;
  assert(snes_readRegOpenBus(&s, 0x4214, 0xFF) == 0x34);  /* fully driven */
  /* Re-evaluation on a register write: the IRQ rises on the edge of the
   * condition (bsnes irqValid.raise), also when the beam is already on the
   * matching line. A $4200 write is seen by the next poll (H = 2 mod 4); the
   * line rises SNES_IRQ_LINE_DELAY clocks after the match that poll implies. */
  {
    #define IRQ_FIXTURE(h, v) do { s.hPos = (h); s.vPos = (v); s.beamMasterLast = 1000; \
      s.inIrq = false; s.irqMatchMaster = 0; s.hIrqEnabled = s.vIrqEnabled = false; \
      snes_writeReg(&s, 0x4207, 100); snes_writeReg(&s, 0x4208, 0); \
      snes_writeReg(&s, 0x4209, 100); snes_writeReg(&s, 0x420a, 0); } while (0)
    /* (1) V-IRQ only, beam mid-line on VTIME: raised at once. */
    IRQ_FIXTURE(500, 100);
    assert(!s.inIrq);
    snes_writeReg(&s, 0x4200, 0x20);
    assert(s.inIrq && s.irqMatchMaster == 1002 - SNES_IRQ_LINE_DELAY);
    assert(!snes_irq_line_up(&s, 1001) && snes_irq_line_up(&s, 1002));
    /* (4) Already true and rewritten: no second raise after the flag is read. */
    g_cpu.master_cycles = 1002;
    assert(snes_readReg(&s, 0x4211) == 0x80 && !s.inIrq);
    g_cpu.master_cycles = 0;
    snes_writeReg(&s, 0x4200, 0x20);
    snes_writeReg(&s, 0x4209, 100);
    snes_writeReg(&s, 0x420a, 0);
    assert(!s.inIrq);
    /* V-IRQ on another line: nothing. */
    IRQ_FIXTURE(500, 99);
    snes_writeReg(&s, 0x4200, 0x20);
    assert(!s.inIrq);
    /* (3) Moving VTIME (low or high byte) to the current line raises it. */
    snes_writeReg(&s, 0x4209, 99);
    assert(s.inIrq && s.irqMatchMaster == 1000 - SNES_IRQ_LINE_DELAY);
    IRQ_FIXTURE(500, 99);
    snes_writeReg(&s, 0x4200, 0x20);
    snes_writeReg(&s, 0x4209, 0);
    assert(!s.inIrq);
    s.vPos = 256;
    snes_writeReg(&s, 0x420a, 1);
    assert(s.inIrq);
    /* (2) H+V past HTIME on the line: not raised, and the next match is the
     * following field's (HTIME 100 -> H 404 on line 100). */
    IRQ_FIXTURE(700, 100);
    snes_writeReg(&s, 0x4200, 0x30);
    assert(!s.inIrq);
    snes_sync_master_clock(&s, 1000 + 1364 * 261);
    assert(!s.inIrq);
    snes_sync_master_clock(&s, 1000 + 1364 * 262);
    assert(s.inIrq && s.vPos == 100 && s.hPos == 405);
    /* H+V at a position before HTIME: the walk still raises it at the match. */
    IRQ_FIXTURE(200, 100);
    snes_writeReg(&s, 0x4200, 0x30);
    assert(!s.inIrq);
    snes_sync_master_clock(&s, 1000 + 300);
    assert(s.inIrq && s.hPos == 405);
    s.hIrqEnabled = s.vIrqEnabled = false; s.inIrq = false;
    /* (5) NMI: enabling in vblank with the flag unread leaves the host the
     * condition (enabled and RDNMI set) it takes the NMI from; once $4210 was
     * read the flag is gone and enabling raises nothing. */
    s.hPos = 1360; s.vPos = 224; s.beamMasterLast = 1000; s.nmiEnabled = false;
    snes_advance_master_cycles(&s, 12);
    assert(s.vPos == 225 && s.rdnmiPending);
    snes_writeReg(&s, 0x4200, 0x80);
    assert(s.nmiEnabled && s.rdnmiPending);
    snes_writeReg(&s, 0x4200, 0x00);
    assert(!s.nmiEnabled && s.rdnmiPending);
    assert((snes_readReg(&s, 0x4210) & 0x80) && !s.rdnmiPending);
    snes_writeReg(&s, 0x4200, 0x80);
    assert(s.nmiEnabled && !s.rdnmiPending);
    snes_writeReg(&s, 0x4200, 0x00);
    #undef IRQ_FIXTURE
  }
  /* bsnes irqPoll: no IRQ on the last dot of a field. An H match at 1360
   * (HTIME 339) on the field's last line is dropped, on any other line it
   * fires, and the next-edge query agrees. */
  s.hIrqEnabled = true; s.vIrqEnabled = false; s.hTimer = 339; s.inIrq = false;
  s.hPos = 0; s.vPos = 260; s.beamMasterLast = 100;
  snes_sync_master_clock(&s, 100 + 1400);
  assert(s.inIrq && s.hPos == 1361 && s.vPos == 260);
  s.inIrq = false;
  s.hPos = 0; s.vPos = 261; s.beamMasterLast = 100;
  uint64_t next_edge = 0;
  assert(snes_next_irq_master(&s, 100, &next_edge) && next_edge == 100 + 1364 + 1360);
  snes_sync_master_clock(&s, 100 + 1364);
  assert(!s.inIrq && s.vPos == 0 && s.hPos == 0);
  s.hIrqEnabled = false;
  puts("beam events: mid-span clocks, HBlank-side IRQs/resume, joypad timer, field latches and IRQ/NMI re-evaluation PASS");
  return 0;
}
