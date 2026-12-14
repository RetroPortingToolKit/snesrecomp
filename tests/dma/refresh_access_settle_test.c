/* Compiled code charges a block's clocks ahead of the block's register
 * accesses and settles DRAM refresh only at the next block. An access after a
 * refresh point inside the block must see the clock with that stall paid, as
 * the beam it syncs to and the stamps it takes follow that clock. Whole-program
 * LTO omits the host entry points this does not exercise. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../posix_env_compat.h"
#include "../../runner/src/common_rtl.c"
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}
SpcPlayer *g_spc_player;
Snes *g_snes;
CpuState g_cpu;

/* The rest of the machine this does not exercise. */
uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback) { (void)adr; return fallback; }
uint8 recomp_read_internal_reg(uint16 reg) { return snes_readReg(g_snes, reg); }
uint8_t g_ppu_wlog_src;
int g_apu_port_log = -1;
void debug_on_wram_write_byte(uint32_t addr, uint8_t old_val, uint8_t new_val) { (void)addr; (void)old_val; (void)new_val; }
int snes_runahead_active(void) { return 0; }
uint8_t cart_read(Cart *cart, uint8_t bank, uint16_t adr) { (void)cart; (void)bank; (void)adr; return 0; }
void cart_write(Cart *cart, uint8_t bank, uint16_t adr, uint8_t val) {
  (void)cart; (void)bank; (void)adr; (void)val; abort();
}
uint8_t ppu_read(Ppu *ppu, uint8_t adr) { (void)ppu; (void)adr; return 0; }
void ppu_write(Ppu *ppu, uint8_t adr, uint8_t val) { (void)ppu; (void)adr; (void)val; }
void ppu_runLineState(Ppu *ppu, int line) { (void)ppu; (void)line; }
bool ppu_checkOverscan(Ppu *ppu) { (void)ppu; return false; }
void ppu_handleVblank(Ppu *ppu) { (void)ppu; }
void ppu_rasterFieldBoundary(void) {}
#include "../dma/unused_refresh_writes.h"
uint8_t joypad_read_iobit(void) { return 0; }
uint8_t joypad_read_port(struct Snes *snes, unsigned port) { (void)snes; (void)port; return 0; }
void joypad_auto_read(struct Snes *snes) { (void)snes; }
uint8_t joypad_auto_read_reg_addr(struct Snes *snes, uint16_t reg) { (void)snes; (void)reg; return 0; }
bool apu_reference_mesen(void) { return false; }
bool ppu_reg_drives_bus(uint8_t adr) { (void)adr; return true; }
void apu_cycle(Apu *apu) { (void)apu; }
void apu_runCycles(Apu *apu, uint32_t clocks) { (void)apu; (void)clocks; }
bool apu_enqueuePortWriteAt(Apu *apu, uint8_t port, uint8_t val, uint64_t at) { (void)apu; (void)port; (void)val; (void)at; return true; }
bool apu_runThroughCycle(Apu *apu, uint64_t cycle, uint32_t cap) { (void)apu; (void)cycle; (void)cap; return true; }
void apu_writePortNow(Apu *apu, uint8_t port, uint8_t val) { (void)apu; (void)port; (void)val; }
/* Reached only from paths this does not take; the PE linker keeps them. */
bool apu_reference_mesen(void) { abort(); }
bool ppu_reg_drives_bus(uint8_t adr) { (void)adr; abort(); }

int main(void) {
  setenv("SNESRECOMP_REFRESH_AT_BEAM", "1", 1);
  static Snes s;
  static Dma dma;
  static Cpu cpu;
  s.cpu = &cpu; s.dma = &dma; s.hdmaBeamOff = true;
  g_snes = &s;
  /* Line 10 starts at clock 8000: its refresh point is H 538. */
  s.vPos = 10; s.hPos = 0; s.beamMasterLast = 8000;
  g_cpu.master_cycles = 8000;
  snes_refresh_exempt();

  /* A block that ends short of the point: its access owes nothing. */
  g_cpu.master_cycles = 8530;
  (void)ReadRegOpenBus(0x4212, 0);
  assert(g_cpu.master_cycles == 8530 && s.beamMasterLast == 8530);

  /* A block whose charged clocks run past the point: the access follows the
   * stall, so the clock it syncs the beam to includes the 40 clocks, once. */
  g_cpu.master_cycles = 8560;
  (void)ReadRegOpenBus(0x4212, 0);
  assert(g_cpu.master_cycles == 8600 && s.beamMasterLast == 8600);
  (void)ReadRegOpenBus(0x4212, 0);
  assert(g_cpu.master_cycles == 8600 && s.beamMasterLast == 8600);

  puts("register access after a refresh point inside a block PASS");
  return 0;
}
