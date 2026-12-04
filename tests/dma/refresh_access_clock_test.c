/* An access `lead` clocks into an instruction that crosses a DRAM refresh
 * point is stamped after the 40-clock stall: the beam a PPU register access
 * sees (g_ppu_beam_hook), the H/V latch ($2137) and the stall the APU access
 * clock adds all agree. The clock pays for the stall only when the
 * instruction ends, so the access has to add it itself. */
#define rtl_apu_master_clock harness_rtl_apu_master_clock
#define rtl_cpu_master_now harness_rtl_cpu_master_now
#define interp_bridge_access_lead harness_interp_bridge_access_lead
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#undef rtl_apu_master_clock
#undef rtl_cpu_master_now
#undef interp_bridge_access_lead
#include <assert.h>
#include <stdlib.h>

static uint64_t s_start;
static uint32_t s_lead;
bool rtl_apu_master_clock(void) { return true; }
uint64_t rtl_cpu_master_now(void) { return s_start; }
uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback) { (void)adr; (void)fallback; return s_lead; }

static uint16_t beam_h(uint64_t start, uint32_t lead, uint16_t *v) {
  uint16_t h;
  s_start = start; s_lead = lead;
  assert(g_ppu_beam_hook(0x2138, &h, v));
  return h;
}
static uint16_t latch_dot(uint64_t start, uint32_t lead) {
  uint16_t dot, v;
  s_start = start; s_lead = lead;
  g_ppu_latch_position_hook(&dot, &v);
  return dot;
}

int main(void) {
  setenv("SNESRECOMP_REFRESH_AT_BEAM", "1", 1);
  Cpu cpu = {0};
  Dma dma = {0};
  Snes s = {0};
  s.cpu = &cpu; s.dma = &dma; s.ram = ram; s.hdmaBeamOff = true;
  snes_reset(&s, false);
  /* Line 10 starts at clock 8000 (a multiple of 8): its refresh point is H 538. */
  s.vPos = 10; s.hPos = 0; s.beamMasterLast = 8000;
  assert(snes_next_refresh(&s, 8000) == 8538);
  uint16_t v;

  /* Access ends before the point: no stall. */
  assert(snes_refresh_stall(&s, 8510, 20) == 0);
  assert(beam_h(8510, 20, &v) == 530 && v == 10);
  assert(latch_dot(8510, 20) == 530 >> 2);
  /* The same instruction, its access past the point: the 40 clocks are in. */
  assert(snes_refresh_stall(&s, 8510, 30) == 40);
  assert(beam_h(8510, 30, &v) == 580 && v == 10);
  assert(latch_dot(8510, 30) == 580 >> 2);
  /* The point is the instruction's first clock. */
  assert(snes_refresh_stall(&s, 8538, 2) == 40);
  assert(beam_h(8538, 2, &v) == 580);
  /* An instruction that began after the point stalls nothing. */
  assert(snes_refresh_stall(&s, 8539, 30) == 0);
  assert(beam_h(8539, 30, &v) == 569);

  puts("refresh point inside an instruction: the access follows the stall PASS");
  return 0;
}
