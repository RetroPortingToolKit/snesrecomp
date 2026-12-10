/* The beam frame driver's exact rules (SNESRECOMP_BEAM_EXACT=1) against the
 * real beam (snes.c), with a scripted CPU in place of the bridge: every
 * instruction lasts 8 master clocks and its last cycle 8 (an 8-clock access).
 * DRAM refresh is off here (SNESRECOMP_REFRESH_AT_BEAM=0, the charge is
 * snesrecomp's runtime, not linked); the short line too, so a field is 357,368.
 *
 *  - the field's NMI follows the first instruction whose last cycle starts at
 *    V=225 H=6 or later, and the interrupt sequence costs 62 clocks (a read
 *    at the slow-ROM resume PC, an internal cycle, four pushes and two vector
 *    bytes: cpu_interrupt_entry_clocks);
 *  - an NMI enabled inside vblank, RDNMI still set, fires after the next
 *    instruction, in that field. */
#define main hdma_harness_main
#include "../dma/hdma_timing_test.c"
#undef main
#include "../../runner/src/beam_frame_driver.c"
#include "driver_link_stubs.h"
/* The compiled-code oracle (snes/aot_oracle.c) is not linked here: off. */
bool aot_oracle_frame(const AotOracleFrameOps *ops) { (void)ops; return false; }
#include <assert.h>
#include <stdlib.h>
#include "snes_cycles.h"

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
bool snes_idle_cycle_reads_for_interrupt(uint32_t pc24) { (void)pc24; return false; }
uint32_t cpu_region_speed(uint32_t adr) { return (uint32_t)snes_region_speed(adr, 0); }
uint8 interp_bridge_irq_poll_i(const CpuState *cpu) { return cpu->_flag_I; }
void interp_bridge_irq_poll_reset(void) {}
#define ENTRY 62u

/* The scripted CPU: main-line PCs count up from $808000; the NMI vector reads
 * as 0 (cart_read), and its handler returns at once. */
static uint64_t s_bridge_deadline, s_nmi_at, s_enable_from;
static uint64_t (*s_irq_hook)(void);
static uint32_t s_pc = 0x808000;
static int s_nmis;
void interp_bridge_set_master_deadline(uint64_t master_clock) { s_bridge_deadline = master_clock; }
void interp_bridge_set_event_deadline(uint64_t master_clock) { (void)master_clock; }
void interp_bridge_set_irq_deadline(uint64_t (*hook)(void)) { s_irq_hook = hook; }
int interp_bridge_run_until_quiescent(CpuState *cpu, uint32_t entry_pc24) {
  if (entry_pc24 == 0) {
    /* A handler entered through run_until_quiescent can execute main-line
     * code after RTI: it must not lose either slice observer. */
    assert(g_interp_bridge_pc_hook == record_pc && s_irq_hook == next_irq_latch);
    return 0;
  }
  s_pc = entry_pc24;
  while (!s_bridge_deadline || cpu->master_cycles < s_bridge_deadline) {
    if (g_interp_bridge_pc_hook) g_interp_bridge_pc_hook(s_pc, 1, 1);
    /* An instruction that enables NMI ($4200) from s_enable_from on. */
    if (s_enable_from && cpu->master_cycles >= s_enable_from) { g_snes->nmiEnabled = true; s_enable_from = 0; }
    cpu->master_cycles += 8;
    s_pc = 0x808000u | ((s_pc + 1u) & 0x7FFFu); /* stays in slow ROM: the entry reads there */
    if (!s_bridge_deadline) break;
  }
  return 0;
}
int interp_bridge_run_interrupt(CpuState *cpu, uint32_t entry_pc24) { (void)cpu; (void)entry_pc24; return 0; }
uint32_t interp_bridge_lle_resume_pc(void) { return s_pc; }
int interp_bridge_lle_took_wai(void) { return 0; }

static void on_nmi(void) { s_nmi_at = g_cpu.master_cycles; s_nmis++; }
static const SnesBeamFrameHooks s_test_hooks = { .nmi_taken = on_nmi };

int main(void) {
  setenv("SNESRECOMP_BEAM_EXACT", "1", 1);
  setenv("SNESRECOMP_REFRESH_AT_BEAM", "0", 1);
  setenv("SNESRECOMP_SHORT_LINE", "0", 1);
  static Snes snes;
  static Dma dma;
  static Ppu ppu;
  snes.dma = &dma;
  snes.ppu = &ppu;
  g_snes = &snes;
  g_ppu = &ppu;
  g_interp_apu_driving = 1;
  snes_beam_frame_driver_set_hooks(&s_test_hooks);
  snes_beam_frame_driver_set_position(0x808000, false);

  /* Field 1 from V=225 H=0 at clock 1,000,000, NMI on. */
  const uint64_t f0 = 1000000;
  snes.vPos = 225; snes.hPos = 0; snes.beamMasterLast = f0; g_cpu.master_cycles = f0;
  snes.nmiEnabled = true;
  snes_beam_frame_driver_run_frame();
  assert(s_nmis == 1 && s_nmi_at == f0 + ENTRY);
  assert(g_interp_bridge_pc_hook == NULL && s_irq_hook == NULL);
  const uint64_t f1 = f0 + 357368;
  /* The CPU ran past V=225 to the instruction NMI follows; the next field
   * takes it there, ENTRY clocks later. Instructions start at f0 + ENTRY + 8k. */
  snes_beam_frame_driver_run_frame();
  assert(s_nmis == 2);
  const uint64_t end = s_nmi_at - ENTRY, last_start = end - 8;
  assert(last_start >= f1 + 6 && last_start - 8 < f1 + 6);
  assert((end - (f0 + ENTRY)) % 8 == 0);

  /* NMI off: enabled by an instruction 300 clocks into vblank, it fires after
   * the next instruction, in that field. */
  const uint64_t f2 = f1 + 357368, f3 = f2 + 357368;
  snes_beam_frame_driver_run_frame();   /* field 2: NMI taken at its start, still on */
  assert(s_nmis == 3);
  snes.nmiEnabled = false;              /* the handler turned it off */
  s_enable_from = f3 + 300;
  snes_beam_frame_driver_run_frame();   /* field 3 starts at f3, NMI off: the late NMI in it */
  assert(s_nmis == 4 && s_nmi_at > f3 + 300 && s_nmi_at < f3 + 300 + 8 + 8 + ENTRY + 8);
  /* the enabling instruction (it starts within 8 clocks of f3 + 300, where
   * the 8-clock grid falls), one more, then the sequence */
  assert((s_nmi_at - ENTRY) - (f3 + 300) >= 2 * 8 && (s_nmi_at - ENTRY) - (f3 + 300) < 3 * 8);

  /* The IRQ deadline with the beam synced to the match clock itself: the walk
   * has not latched it yet (it latches on its next clock), so the match is
   * one clock ahead, not a field away. Compiled code synced there yields at
   * the next boundary, as the interpreter takes it. */
  {
    const uint64_t at = 5000000;
    snes.inIrq = false;
    snes.nmiEnabled = false; snes.hIrqEnabled = false; snes.vIrqEnabled = true; snes.vTimer = 36;
    snes.vPos = 36; snes.hPos = 0; snes.beamMasterLast = at; g_cpu.master_cycles = at;
    assert(next_irq_latch() == at + 1);   /* V only: the match is H=0 of V=36 */
    snes.vPos = 35; snes.hPos = 1363;
    assert(next_irq_latch() == at + 2);   /* one clock before it */
    snes.vPos = 36; snes.hPos = 0;
    snes_sync_master_clock(&snes, at + 1);  /* the walk agrees: latched one clock on */
    assert(snes.inIrq);
    assert(next_irq_latch() == 0);          /* pending: no deadline ahead */
    snes.inIrq = false; snes.vIrqEnabled = false;
  }

  puts("exact rules: NMI after the instruction with a cycle from H=6, 62-clock sequence, late NMI in its field, IRQ deadline at the match clock PASS");
  return 0;
}
