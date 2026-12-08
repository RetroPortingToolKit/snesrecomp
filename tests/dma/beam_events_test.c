/* Real beam/register implementation; reuse the peripheral-only HDMA stubs. */
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

/* argv[1]: SNESRECOMP_HVBJOY_OPEN_BUS as "on", "off", or "default" (unset:
 * this harness has no master-clock APU timeline, so off). */
int main(int argc, char **argv) {
  const char *bus = argc > 1 ? argv[1] : "on";
  if (strcmp(bus, "default") == 0) unsetenv("SNESRECOMP_HVBJOY_OPEN_BUS");
  else setenv("SNESRECOMP_HVBJOY_OPEN_BUS", strcmp(bus, "off") == 0 ? "0" : "1", 1);
  const bool open_bus = strcmp(bus, "on") == 0;
  Snes s = {0};
  Dma dma = {0};
  s.dma = &dma;
  s.hdmaBeamOff = true;
  /* Legacy block-clocked polling still supplies its compatibility tick. */
  g_interp_apu_driving = 0;
  s.hPos = 960; s.vPos = 12;
  assert(snes_readReg(&s, 0x4212) == 0x40 && s.hPos == 1024);
  /* $4212 bits 1-5 read the CPU's open bus; other registers keep their value.
   * Off (and by default without the master-clock timeline): read as 0. */
  assert(snes_regOpenBus(0x4212, 0xc1, 0x42) == (open_bus ? 0xc3 : 0xc1));
  assert(snes_regOpenBus(0x4212, 0x00, 0xff) == (open_bus ? 0x3e : 0x00));
  assert(snes_regOpenBus(0x4211, 0x00, 0xff) == 0x00);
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
  /* A comparator on either side of HBlank still preempts one clock after
   * the match. The pending master time resumes after the IRQ is disabled. */
  for (unsigned timer = 0; timer < 341; ++timer) {
    s.hPos = 0; s.vPos = 12; s.beamMasterLast = 100;
    s.hIrqEnabled = true; s.hTimer = timer; s.inIrq = false;
    snes_sync_master_clock(&s, 100 + 1400);
    assert(s.hPos == 4 * timer + 1 && s.vPos == 12 && s.inIrq);
    assert(s.beamMasterLast == 100 + 4 * timer + 1);
    assert(snes_readReg(&s, 0x4211) == 0x80 && !s.inIrq);
    s.hIrqEnabled = false;
    snes_sync_master_clock(&s, 100 + 1400);
    assert(s.hPos == 36 && s.vPos == 13);
  }
  /* Keep the existing timer charge when an IRQ consumes a partial span.
   * At h=100 the original HBlank span is 924, not the full 1264 clocks. */
  s.hPos = 100; s.vPos = 12; s.beamMasterLast = 0;
  s.hIrqEnabled = true; s.hTimer = 100; s.autoJoyTimer = 4000;
  snes_advance_master_cycles(&s, 2000);
  assert(s.hPos == 401 && s.vPos == 12 && s.autoJoyTimer == 3076);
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
  puts("beam events: mid-span clocks, HBlank-side IRQs/resume, joypad timer and field latches PASS");
  return 0;
}
