/* The exact beam driver's event deadline (interp_bridge_set_event_deadline)
 * with DRAM refresh at the beam: each slice ends at the line's refresh point,
 * and the first stop after it that is an event -- here the field end -- is
 * what hle_func max_master may not run across. The NMI handler's slice, entered
 * from its vector, ends at a refresh point too and publishes the same. So do
 * the one-instruction slices of the late-NMI watch (NMI off, RDNMI set),
 * which stop only to see the CPU's own $4200 write.
 * Scripted CPU as in exact_rules_test.c: 8-clock instructions. */
#define main hdma_harness_main
#include "../dma/hdma_timing_test.c"
#undef main
#include "../../runner/src/beam_frame_driver.c"
#include "driver_link_stubs.h"
bool aot_oracle_frame(const AotOracleFrameOps *ops) { (void)ops; return false; }
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

Snes *g_snes;
void (*g_interp_bridge_pc_hook)(uint32_t pc24, int m_flag, int x_flag);

void cart_sync_coprocessors(Cart *cart, uint64_t master_clock) { (void)cart; (void)master_clock; }
int cx4_irq_pending(const Cx4 *cx4) { (void)cx4; return 0; }
bool sa1_cpu_irq_pending(const Sa1 *sa1) { (void)sa1; return false; }
void cpu_write8(CpuState *cpu, uint8 bank, uint16 addr, uint8 v) { (void)cpu; (void)bank; (void)addr; (void)v; }
void ppu_runLine(Ppu *ppu, int line) { (void)ppu; (void)line; }
void ppu_rasterBegin(Ppu *ppu) { (void)ppu; }
void ppu_rasterBeginPicture(Ppu *ppu) { (void)ppu; }
bool ppu_rasterReplayReady(void) { return true; }
void ppu_renderRasterLine(Ppu *ppu, int line) { (void)ppu; (void)line; }
void ppu_rasterRenderBegin(Ppu *ppu) { (void)ppu; }
void ppu_rasterRenderEnd(Ppu *ppu) { (void)ppu; }
int ppu_rasterTakeHdmaen(uint8_t *out) { (void)out; return 0; }
void ppu_rasterApplyLine(Ppu *ppu, int line) { (void)ppu; (void)line; }
void snes_refresh_charge(void) {}
void snes_refresh_exempt(void) {}
unsigned snes_last_cycle_clocks(uint32_t pc24, uint32_t next_pc24) { (void)pc24; (void)next_pc24; return 8; }
/* The interrupt entry's region pricing and poll (#389): the live I here. */
uint32_t cpu_region_speed(uint32_t adr) { (void)adr; return 8; }
uint8 interp_bridge_irq_poll_i(const CpuState *cpu) { return cpu->_flag_I; }
void interp_bridge_irq_poll_reset(void) {}
bool snes_idle_cycle_reads_for_interrupt(uint32_t pc24) { (void)pc24; return false; }

static uint64_t s_bridge_deadline, s_event_deadline, s_frame_end;
static uint32_t s_pc = 0x808000;
static int s_slices, s_refresh_slices, s_nmi_slices, s_watch_slices;
void interp_bridge_set_master_deadline(uint64_t master_clock) {
  s_bridge_deadline = master_clock;
  s_event_deadline = 0;   /* as the bridge does */
}
void interp_bridge_set_event_deadline(uint64_t master_clock) { s_event_deadline = master_clock; }
void interp_bridge_set_irq_deadline(uint64_t (*hook)(void)) { (void)hook; }
int interp_bridge_run_until_quiescent(CpuState *cpu, uint32_t entry_pc24) {
  s_slices++;
  /* Every slice of this field: an event deadline, never before the slice's
   * own deadline, and a slice that ends at a refresh point names the field
   * end. */
  assert(s_event_deadline != 0 && s_event_deadline >= s_bridge_deadline);
  if (s_bridge_deadline < s_frame_end) {
    assert(s_event_deadline == s_frame_end);
    if (entry_pc24 == 0) s_nmi_slices++;   /* the NMI vector reads as 0 */
    else if (s_bridge_deadline == cpu->master_cycles + 1u) s_watch_slices++;
    else s_refresh_slices++;
  }
  if (entry_pc24 == 0) return 0;           /* the handler returns at once */
  s_pc = entry_pc24;
  while (cpu->master_cycles < s_bridge_deadline) {
    if (g_interp_bridge_pc_hook) g_interp_bridge_pc_hook(s_pc, 1, 1);
    cpu->master_cycles += 8;
    s_pc++;
  }
  return 0;
}
int interp_bridge_run_interrupt(CpuState *cpu, uint32_t entry_pc24) { (void)cpu; (void)entry_pc24; return 0; }
uint32_t interp_bridge_lle_resume_pc(void) { return s_pc; }
int interp_bridge_lle_took_wai(void) { return 0; }

int main(void) {
  setenv("SNESRECOMP_BEAM_EXACT", "1", 1);
  setenv("SNESRECOMP_REFRESH_AT_BEAM", "1", 1);
  setenv("SNESRECOMP_SHORT_LINE", "0", 1);
  static Snes snes;
  static Dma dma;
  static Ppu ppu;
  snes.dma = &dma;
  snes.ppu = &ppu;
  g_snes = &snes;
  g_ppu = &ppu;
  g_interp_apu_driving = 1;
  snes_beam_frame_driver_set_position(0x808000, false);

  const uint64_t f0 = 1000000;
  snes.vPos = 225; snes.hPos = 0; snes.beamMasterLast = f0; g_cpu.master_cycles = f0;
  snes.nmiEnabled = true;   /* no late-NMI watch: no single-instruction slices */
  s_frame_end = f0 + 357368;
  snes_beam_frame_driver_run_frame();
  /* One refresh point per line: ~262 slices, the NMI handler's among them. */
  assert(s_nmi_slices == 1);
  assert(s_refresh_slices >= 250 && s_refresh_slices <= 263);
  assert(s_watch_slices == 0);

  /* The next field with NMI off and RDNMI left set: watch steps through
   * vblank (RDNMI clears at line 0, about 37 lines of 8-clock steps), each
   * naming the field end, then refresh-point slices again. */
  snes.nmiEnabled = false;
  snes.rdnmiPending = true;
  s_frame_end += 357368;
  const int refresh_before = s_refresh_slices;
  snes_beam_frame_driver_run_frame();
  assert(s_watch_slices > 5000 && s_watch_slices < 7000);
  assert(s_refresh_slices - refresh_before > 200);
  printf("event deadline: %d refresh-point slices, the NMI slice and %d late-NMI watch "
         "steps all name the field end PASS\n", s_refresh_slices, s_watch_slices);
  return 0;
}
