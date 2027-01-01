/* The SPC's place on the master clock (s_apu_spc_offset) belongs to a state
 * and to a console reset. Without it a load or a reset left the SPC's cycle
 * count measured from another anchor, and the SPC ran ahead. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../runner/src/common_rtl.c"

static Snes machine;
static Apu apu;
Snes *g_snes = &machine;
CpuState g_cpu;
SpcPlayer *g_spc_player;
int snes_frame_counter;
/* The rest of the residue is other subsystems' state; this test has none. */
void snes_mod_audio_stop_all(void) {}
void apu_port_sched_save(const Apu *a, ApuPortSched *out) { out->clock = a->portClock; }
void apu_port_sched_restore(Apu *a, const ApuPortSched *in) { a->portClock = in->clock; }
void snes_refresh_state_get(uint64_t *phase, uint64_t *upto) { *phase = *upto = 0; }
void snes_refresh_state_set(uint64_t phase, uint64_t upto) { (void)phase; (void)upto; }
size_t interp_bridge_rb_state_size(void) { return 0; }
void interp_bridge_rb_state_save(void *out) { (void)out; }
void interp_bridge_rb_state_load(const void *in) { (void)in; }
void InterpExecutionObserveCpu(void) {}
void InterpExecutionRebaseCpu(void) {}
uint8_t dma_hdma_pending_init_get(const Dma *dma) { (void)dma; return 0; }
void dma_hdma_pending_init_set(Dma *dma, uint8_t mask) { (void)dma; (void)mask; }
void ppu_rb_residue_get(const Ppu *ppu, PpuRollbackResidue *out) { (void)ppu; (void)out; }
void ppu_rb_residue_set(Ppu *ppu, const PpuRollbackResidue *in) { (void)ppu; (void)in; }

static int64_t spc_cycle_now(void) {
  return rtl_apu_spc_cycle((int64_t)rtl_apu_half_of_master(g_cpu.master_cycles));
}
static void reset_at(uint64_t master) {
  g_cpu.master_cycles = master;
  apu.portClock = 0;
  rtl_reset_host_pacing();
}

/* The runtime re-anchors by itself when the SPC would have to go back or run
 * more than 4 million cycles, so both cases use a two second difference. */
int main(void) {
  static RtlRollbackResidue state;
  const uint64_t hour = 3600ull * RTL_MASTER_PER_SEC, second = RTL_MASTER_PER_SEC;
  const int64_t spc_second = (int64_t)(RTL_SMP_HALF_PER_SEC / 2);
  machine.apu = &apu;

  /* Two resets two seconds apart: each starts the SPC at cycle 0. */
  reset_at(hour);
  assert(spc_cycle_now() == 0);
  reset_at(hour + 2 * second);
  const int64_t after_reset = spc_cycle_now();
  printf("SPC cycle after the second reset: %lld\n", (long long)after_reset);

  /* A state saved one second later, loaded while an earlier anchor is in use. */
  g_cpu.master_cycles += second;
  apu.portClock = (uint64_t)spc_second;
  s_apu_spc_offset = (int64_t)(rtl_apu_half_of_master(hour + 2 * second) / 2);
  const int64_t saved = spc_cycle_now();
  assert(saved == spc_second);
  rtl_rb_residue_capture(&state);
  s_apu_spc_offset = (int64_t)(rtl_apu_half_of_master(hour) / 2);
  apu.portClock = 0;
  rtl_rb_residue_apply(&state);
  const int64_t after_load = spc_cycle_now();
  printf("SPC cycles run ahead by the load: %lld\n", (long long)(after_load - saved));

  if (after_reset != 0 || after_load != saved) {
    puts("APU clock anchor: FAIL");
    return 1;
  }
  puts("APU clock anchor: kept by a state and restarted by a reset PASS");
  return 0;
}
