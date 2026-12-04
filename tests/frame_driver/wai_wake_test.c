/* Where a halted WAI resumes, against the beam (snes.c) and a scripted CPU,
 * for the plain driver ("plain") and the exact one ("exact").
 *
 * The CPU idles after WAI's opcode fetch in whole 6-clock cycles and tests the
 * interrupt transition at the start of each (WDC65816::instructionWait,
 * CPU::lastCycle). A line that rose by the start of idle cycle k is acted on
 * when that cycle ends, and one more idle cycle follows; the interrupt
 * sequence, or the next instruction when I is set, starts after that. The
 * reference below runs that loop cycle by cycle. The driver used to resume at
 * the rise clock itself (one past it for an IRQ), early by 12 to 17 clocks,
 * a different amount for each phase of the rise against the cycle grid.
 *
 * Cases: the V+H IRQ comparator at four H targets (rise phases 0, 4, 2, 0
 * against the grid), with I set and clear; the field's NMI after WAIs at three
 * offsets into the field; a line already up when the WAI runs. */
#define main hdma_harness_main
#include "../dma/hdma_timing_test.c"
#undef main
#include "../../runner/src/beam_frame_driver.c"
#include "../dma/irq_hw_rules.h"
/* The compiled-code oracle (snes/aot_oracle.c) is not linked here: off. */
bool aot_oracle_frame(const AotOracleFrameOps *ops) { (void)ops; return false; }
/* The bridge's event deadline (interp_bridge.c): this scripted CPU has none. */
void interp_bridge_set_event_deadline(uint64_t master_clock) { (void)master_clock; }
/* The interrupt entry pricing and poll (#389, #417): live I, slow region. */
uint32_t cpu_region_speed(uint32_t adr) { (void)adr; return 8; }
uint8 interp_bridge_irq_poll_i(const CpuState *cpu) { return cpu->_flag_I; }
void interp_bridge_irq_poll_reset(void) {}
bool snes_idle_cycle_reads_for_interrupt(uint32_t pc24) { (void)pc24; return false; }
#include <assert.h>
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
/* The frame driver's save-state and render entry points are linked in with it
 * but not exercised here. */
bool PpuPixelsRequested(void) { return false; }
void snes_beam_frame_driver_state_save(struct SaveLoadInfo *sli) { (void)sli; }
void snes_beam_frame_driver_state_load(struct SaveLoadInfo *sli, uint32_t version) { (void)sli; (void)version; }
void snes_beam_frame_driver_state_loaded(uint32_t version) { (void)version; }
const char *snes_beam_frame_driver_state_identity(void) { return ""; }
bool snes_beam_frame_driver_state_preflight(const void *data, size_t size) { (void)data; (void)size; return true; }

/* WAI is its fetch and two idle cycles. */
#define WAI_TAIL_CLOCKS 12u

/* The scripted CPU: instructions of 8 clocks; when s_wai is set, s_pre of them
 * and then a WAI (an 8-clock fetch and its two idle cycles) in the first slice. */
static uint64_t s_bridge_deadline;
static uint32_t s_pc = 0x808000;
static bool s_wai, s_took_wai, s_exact;
static int s_pre;
static uint64_t s_fetch_end;     /* the clock the WAI's opcode fetch ended */
static uint64_t s_resume_at;     /* first instruction after the wake, 0 until it runs */
static uint64_t s_int_at;        /* interrupt sequence start, 0 until taken */
void interp_bridge_set_master_deadline(uint64_t master_clock) { s_bridge_deadline = master_clock; }
void interp_bridge_set_irq_deadline(uint64_t (*hook)(void)) { (void)hook; }
int interp_bridge_run_until_quiescent(CpuState *cpu, uint32_t entry_pc24) {
  if (entry_pc24 == 0) return 0;
  s_pc = entry_pc24;
  if (s_wai) {
    s_wai = false;
    cpu->master_cycles += 8u * (uint64_t)s_pre + 8u;
    s_fetch_end = cpu->master_cycles;
    cpu->master_cycles += WAI_TAIL_CLOCKS;
    s_pc++;
    s_took_wai = true;
    return 0;
  }
  if (!s_resume_at) s_resume_at = cpu->master_cycles;
  while (!s_bridge_deadline || cpu->master_cycles < s_bridge_deadline) {
    if (g_interp_bridge_pc_hook) g_interp_bridge_pc_hook(s_pc, 1, 1);
    cpu->master_cycles += 8;
    s_pc++;
    if (!s_bridge_deadline) break;
  }
  return 0;
}
int interp_bridge_run_interrupt(CpuState *cpu, uint32_t entry_pc24) {
  (void)entry_pc24;
  if (!s_exact && !s_int_at) s_int_at = cpu->master_cycles;
  g_snes->inIrq = false; /* the handler read $4211 */
  return 0;
}
uint32_t interp_bridge_lle_resume_pc(void) { return s_pc; }
int interp_bridge_lle_took_wai(void) { const int v = s_took_wai; s_took_wai = false; return v; }

/* The exact driver's interrupt sequence starts where this hook runs. */
static void on_entry(bool nmi) { (void)nmi; if (!s_int_at) s_int_at = g_cpu.master_cycles; }
static const SnesBeamFrameHooks s_test_hooks = { .interrupt_entry = on_entry };

/* WDC65816::instructionWait on the 6-clock idle grid: the line is seen when it
 * rose at or before the start of an idle cycle; that cycle completes and one
 * more follows. */
static uint64_t reference_resume(uint64_t fetch_end, uint64_t rise) {
  uint64_t t = fetch_end;
  for (;;) {
    const bool seen = rise <= t; /* lastCycle() at the cycle's start */
    t += 6;                      /* idle() */
    if (seen) break;
  }
  return t + 6;                  /* the idle() after the loop */
}

static void new_field(uint64_t f) {
  g_snes->vPos = 225; g_snes->hPos = 0; g_snes->fieldParity = false;
  g_snes->beamMasterLast = f; g_cpu.master_cycles = f;
  g_snes->inIrq = false; g_snes->rdnmiPending = false;
  g_snes->hIrqEnabled = g_snes->vIrqEnabled = false; g_snes->nmiEnabled = false;
  s_resume_at = s_int_at = 0;
  snes_beam_frame_driver_set_position(0x808000, false);
}

static uint64_t s_clock = 1000000;

static void irq_case(uint16_t htime, bool i_flag) {
  new_field(s_clock);
  g_cpu._flag_I = i_flag;
  g_snes->hIrqEnabled = g_snes->vIrqEnabled = true;
  g_snes->hTimer = htime; g_snes->vTimer = 50;
  const uint64_t rise = s_clock + snes_master_clocks_until_irq(g_snes) + BFD_WAI_IRQ_SEEN_CLOCKS;
  s_pre = 0; s_wai = true;
  snes_beam_frame_driver_run_frame();
  const uint64_t want = reference_resume(s_fetch_end, rise);
  const uint64_t got = i_flag ? s_resume_at : s_int_at;
  fflush(stdout); printf("%s irq h=%u I=%d: rise +%llu from the fetch, resumes %llu, hardware %llu\n",
         s_exact ? "exact" : "plain", htime, i_flag,
         (unsigned long long)(rise - s_fetch_end), (unsigned long long)got,
         (unsigned long long)want);
  fflush(stdout);
  assert(got == want);
  s_clock += 357368;
}

/* The line is up before the WAI runs: it ends after its own two idle cycles. */
static void pending_case(void) {
  new_field(s_clock);
  g_cpu._flag_I = true;
  g_snes->inIrq = true;
  s_pre = 0; s_wai = true;
  snes_beam_frame_driver_run_frame();
  assert(s_resume_at == s_fetch_end + WAI_TAIL_CLOCKS);
  assert(s_resume_at == reference_resume(s_fetch_end, 0));
  s_clock += 357368;
}

static void nmi_case(int pre) {
  new_field(s_clock);
  s_pre = pre; s_wai = true;
  snes_beam_frame_driver_run_frame();            /* WAI halts, parks to V=225 */
  assert(s_fetch_end);
  const uint64_t f1 = s_clock + 357368;
  assert(g_snes->vPos == 225 && g_snes->hPos == 0 && g_snes->beamMasterLast == f1);
  g_cpu._flag_I = true;                          /* NMI ignores I */
  g_snes->nmiEnabled = true;
  snes_beam_frame_driver_run_frame();
  const uint64_t want = reference_resume(s_fetch_end, f1 + BFD_NMI_LINE_CLOCKS);
  printf("%s nmi pre=%d: rise +%llu from the fetch, enters %llu, hardware %llu\n",
         s_exact ? "exact" : "plain", pre,
         (unsigned long long)(f1 + BFD_NMI_LINE_CLOCKS - s_fetch_end),
         (unsigned long long)s_int_at, (unsigned long long)want);
  assert(s_int_at == want);
  s_clock = f1 + 357368;
}

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "exact";
  s_exact = strcmp(mode, "exact") == 0;
  test_enable_irq_hw_rules(1);   /* the WAI wake clock is part of the opt-in rules */
  setenv("SNESRECOMP_BEAM_EXACT", s_exact ? "1" : "0", 1);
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
  assert(snes_beam_frame_driver_exact() == s_exact);
  snes_beam_frame_driver_set_hooks(&s_test_hooks);

  for (uint16_t h = 30; h < 34; h++) {
    irq_case(h, true);
    irq_case(h, false);
  }
  pending_case();
  for (int pre = 0; pre < 3; pre++) nmi_case(pre);

  printf("WAI wake (%s): the 6-clock idle grid, one cycle to see the line, one after PASS\n", mode);
  return 0;
}
