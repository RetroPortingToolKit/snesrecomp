/* The S-CPU clock an SA-1 window access ($2200-$23FF, I-RAM) syncs the SA-1
 * to, when a DRAM refresh point falls inside the accessing instruction. The
 * CPU stalls 40 clocks at the point (bsnes checks it after every bus cycle),
 * so an access after the point meets the SA-1 40 clocks later than the
 * instruction's start plus its lead; the CPU's clock pays for the stall only
 * when the instruction ends. Unstalled, an SA-1 IRQ raised by a $2200 write
 * started the SA-1's job 40 clocks early, and the S-CPU then saw the job's
 * done flag one poll early. Whole-program LTO omits the host entry points
 * this does not exercise. */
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

/* The SA-1 side: record the clock each access syncs it to. */
static uint64_t s_synced;
static uint32_t s_lead;
static bool s_hybrid;
bool sa1_timing_is_hybrid(void) { return s_hybrid; }
void cart_sync_coprocessors(Cart *cart, uint64_t master_clock) { (void)cart; s_synced = master_clock; }
void cart_write(Cart *cart, uint8_t bank, uint16_t adr, uint8_t val) { (void)cart; (void)bank; (void)adr; (void)val; }
uint8_t sa1_cpu_read(Sa1 *sa1, uint8_t bank, uint16_t address, uint8_t open_bus) {
  (void)sa1; (void)bank; (void)address; return open_bus;
}
uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback) { (void)adr; (void)fallback; return s_lead; }

/* The rest of the machine this does not exercise. */
void snes_refresh_charge(void) {}
uint8 recomp_read_internal_reg(uint16 reg) { return snes_readReg(g_snes, reg); }
uint8_t g_ppu_wlog_src;
int g_apu_port_log = -1;
void debug_on_wram_write_byte(uint32_t addr, uint8_t old_val, uint8_t new_val) { (void)addr; (void)old_val; (void)new_val; }
int snes_runahead_active(void) { return 0; }
uint8_t cart_read(Cart *cart, uint8_t bank, uint16_t adr) { (void)cart; (void)bank; (void)adr; return 0; }
uint8_t ppu_read(Ppu *ppu, uint8_t adr) { (void)ppu; (void)adr; return 0; }
bool ppu_reg_drives_bus(uint8_t adr) { (void)adr; return true; }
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
void apu_cycle(Apu *apu) { (void)apu; }
bool apu_reference_mesen(void) { return false; }
void apu_runCycles(Apu *apu, uint32_t clocks) { (void)apu; (void)clocks; }
bool apu_enqueuePortWriteAt(Apu *apu, uint8_t port, uint8_t val, uint64_t at) { (void)apu; (void)port; (void)val; (void)at; return true; }
bool apu_runThroughCycle(Apu *apu, uint64_t cycle, uint32_t cap) { (void)apu; (void)cycle; (void)cap; return true; }
void apu_writePortNow(Apu *apu, uint8_t port, uint8_t val) { (void)apu; (void)port; (void)val; }

static uint64_t write_at(uint64_t start, uint32_t lead) {
  g_cpu.master_cycles = start; s_lead = lead;
  WriteReg(0x2200, 0x80);
  assert(g_cpu.master_cycles == start);  /* the stall is the instruction's to pay */
  return s_synced;
}

static uint64_t read_at(uint64_t start, uint32_t lead) {
  g_cpu.master_cycles = start; s_lead = lead;
  (void)ReadRegOpenBus(0x3189, 0);
  return s_synced;
}

int main(void) {
  setenv("SNESRECOMP_REFRESH_AT_BEAM", "1", 1);
  static Snes s;
  static Dma dma;
  static Cpu cpu;
  static Cart cart;
  static uint8_t sa1_placeholder;
  cart.type = CART_SA1;
  cart.sa1 = (Sa1 *)&sa1_placeholder;  /* only tested for presence here */
  s.cpu = &cpu; s.dma = &dma; s.cart = &cart; s.hdmaBeamOff = true;
  g_snes = &s;
  /* Line 10 starts at clock 8000: its refresh point is H 538. */
  s.vPos = 10; s.hPos = 0; s.beamMasterLast = 8000;
  assert(snes_next_refresh(&s, 8000) == 8538);

  /* A write lands at the end of its bus cycle, 4 clocks after its lead. */
  assert(write_at(8500, 30) == 8534);        /* lands before the point */
  assert(write_at(8500, 34) == 8538 + 40);   /* lands at the point: after the stall */
  assert(write_at(8500, 50) == 8554 + 40);
  /* A read samples at its lead. */
  assert(read_at(8500, 36) == 8536);
  assert(read_at(8500, 38) == 8538 + 40);
  /* An instruction that starts after the point stalls nothing. */
  assert(read_at(8540, 20) == 8560);
  assert(write_at(8540, 20) == 8564);
  /* The hybrid model syncs at the CPU's clock as it stands. */
  s_hybrid = true;
  assert(write_at(8540, 20) == 8540);

  puts("SA-1 window access after a refresh point inside the instruction PASS");
  return 0;
}
