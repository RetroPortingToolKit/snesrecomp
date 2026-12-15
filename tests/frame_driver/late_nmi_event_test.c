/* The late-NMI event stop (snes_beam_frame_driver_set_late_nmi_event): with
 * NMI off and RDNMI set, the exact rules watch one instruction per slice for
 * the $4200 write that enables NMI; the event stop runs ordinary slices and
 * lets that write end the slice instead. Either way the NMI must be taken at
 * the same clock, after the instruction that follows the write.
 * Scripted CPU as in event_deadline_test.c: 8-clock instructions. */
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
uint32_t cpu_region_speed(uint32_t adr) { (void)adr; return 8; }
uint8 interp_bridge_irq_poll_i(const CpuState *cpu) { return cpu->_flag_I; }
void interp_bridge_irq_poll_reset(void) {}
bool snes_idle_cycle_reads_for_interrupt(uint32_t pc24) { (void)pc24; return false; }

static uint64_t s_bridge_deadline, s_event_deadline, s_write_at;
static uint32_t s_pc = 0x808000, s_write_pc, s_nmi_pc;
static uint64_t s_nmi_clock;
static int s_single_slices, s_written;
void interp_bridge_set_master_deadline(uint64_t master_clock) {
  s_bridge_deadline = master_clock;
  s_event_deadline = 0;   /* as the bridge does */
}
void interp_bridge_set_event_deadline(uint64_t master_clock) { s_event_deadline = master_clock; }
void interp_bridge_set_irq_deadline(uint64_t (*hook)(void)) { (void)hook; }
int interp_bridge_run_until_quiescent(CpuState *cpu, uint32_t entry_pc24) {
  if (entry_pc24 == 0) {                    /* the NMI vector reads as 0 */
    if (!s_nmi_clock) {
      s_nmi_clock = cpu->master_cycles;
      s_nmi_pc = s_pc;
    }
    return 0;                               /* the handler returns at once */
  }
  if (s_bridge_deadline == cpu->master_cycles + 1u) s_single_slices++;
  s_pc = entry_pc24;
  /* The bridge stops at the first boundary at or past its deadline, which
   * the write below may lower while its instruction runs. */
  while (cpu->master_cycles < s_bridge_deadline) {
    if (g_interp_bridge_pc_hook) g_interp_bridge_pc_hook(s_pc, 1, 1);
    if (!s_written && cpu->master_cycles >= s_write_at) {
      s_written = 1;
      s_write_pc = s_pc;
      snes_writeReg(g_snes, 0x4200, 0x80);  /* STA $4200: NMITIMEN.7 on */
      assert(s_event_deadline >= s_bridge_deadline);
    }
    cpu->master_cycles += 8;
    s_pc++;
  }
  return 0;
}
int interp_bridge_run_interrupt(CpuState *cpu, uint32_t entry_pc24) { (void)cpu; (void)entry_pc24; return 0; }
uint32_t interp_bridge_lle_resume_pc(void) { return s_pc; }
int interp_bridge_lle_took_wai(void) { return 0; }

typedef struct { uint64_t nmi_at; uint32_t write_pc, nmi_pc; int single; } Field;

/* One field from V=225: NMI off, RDNMI set, the CPU enables NMI `lead`
 * clocks in. */
static Field run_field(Snes *snes, uint64_t f0, uint64_t lead) {
  snes->vPos = 225; snes->hPos = 0; snes->beamMasterLast = f0; g_cpu.master_cycles = f0;
  snes->nmiEnabled = false;
  snes->rdnmiPending = true;
  s_write_at = f0 + lead;
  s_written = 0; s_nmi_clock = 0; s_single_slices = 0;
  snes_beam_frame_driver_run_frame();
  assert(s_written && s_nmi_clock);
  return (Field){s_nmi_clock - f0, s_write_pc, s_nmi_pc, s_single_slices};
}

int main(void) {
  setenv("SNESRECOMP_BEAM_EXACT", "1", 1);
  setenv("SNESRECOMP_REFRESH_AT_BEAM", "1", 1);
  setenv("SNESRECOMP_SHORT_LINE", "0", 1);
  unsetenv("SNESRECOMP_LATE_NMI_EVENT");
  static Snes snes;
  static Dma dma;
  static Ppu ppu;
  snes.dma = &dma;
  snes.ppu = &ppu;
  g_snes = &snes;
  g_ppu = &ppu;
  g_interp_apu_driving = 1;
  snes_beam_frame_driver_set_position(0x808000, false);

  const uint64_t frame = 357368;
  uint64_t f0 = 1000000;
  /* Leads inside vblank: just past the NMI line, mid-line, near line 0. */
  const uint64_t leads[] = {200, 9000, 20004, 46000};
  for (unsigned i = 0; i < sizeof leads / sizeof leads[0]; i++) {
    snes_beam_frame_driver_set_late_nmi_event(false);
    const Field watch = run_field(&snes, f0, leads[i]);
    f0 += frame;
    snes_beam_frame_driver_set_late_nmi_event(true);
    const Field event = run_field(&snes, f0, leads[i]);
    f0 += frame;
    /* Same NMI clock, after the instruction that follows the write. */
    assert(watch.nmi_at == event.nmi_at);
    assert(watch.nmi_pc - watch.write_pc == 2 && event.nmi_pc - event.write_pc == 2);
    /* The watch single-steps up to the write; the event stop only steps the
     * instruction after it. */
    assert(watch.single > 10 && event.single == 1);
    printf("late NMI at +%llu: NMI at +%llu both ways, single-instruction slices %d -> %d\n",
           (unsigned long long)leads[i], (unsigned long long)event.nmi_at,
           watch.single, event.single);
  }
  printf("late-NMI event stop PASS\n");
  return 0;
}
