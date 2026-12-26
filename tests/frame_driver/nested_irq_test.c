/* Interrupt handlers that are not a call ending at their RTI (beam_frame_driver.c), against the real beam
 * (snes.c) with a scripted CPU in place of the bridge, for the exact driver ("exact") and the plain one
 * ("plain"):
 *
 * - a V-IRQ handler that saves its state, CLIs and WAITs for an H-IRQ on the same line, and only then
 *   restores and RTIs (Final Fantasy Mystic Quest's raster handlers). The nested handler must run at that WAI,
 *   before the outer handler's tail, and return into it;
 * - a handler that never returns and becomes the main thread: the field still ends on time, and the next
 *   field's NMI interrupts it there.
 *
 * Every instruction lasts 8 master clocks. */
#define main hdma_harness_main
#include "../dma/hdma_timing_test.c"
#undef main
#include "../../runner/src/beam_frame_driver.c"
#include "beam_driver_unlinked_stubs.h"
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


/* The scripted program, one letter logged per phase:
 *   MAIN    M  the main thread, forever
 *   OUTER   O, O, CLI and the H-IRQ armed, WAI, T (the tail), RTI
 *   NESTED  N, RTI
 *   STAY    S  a handler that CLIs and stays, forever
 *   NMI     V, RTI */
enum { MAIN = 0xC08000, OUTER = 0xC01000, NESTED = 0xC02000, STAY = 0xC03000, NMI = 0xC04000 };
static char s_log[64];
static size_t s_logged;
static void note(char c) {
  if (s_logged && s_log[s_logged - 1] == c) return;
  if (s_logged + 1 < sizeof s_log) s_log[s_logged++] = c;
}
static uint32_t s_ret[4];
static uint8 s_ret_i[4];
static int s_depth, s_max_depth, s_irqs;
static bool s_stay;
static uint32_t s_entering;   /* the handler the driver is about to run, 0 = none */
static uint64_t s_bridge_deadline;
static uint32_t s_pc = MAIN;
static bool s_took_wai;

void interp_bridge_set_master_deadline(uint64_t master_clock) { s_bridge_deadline = master_clock; }
void interp_bridge_set_irq_deadline(uint64_t (*hook)(void)) { (void)hook; }
uint32_t interp_bridge_lle_resume_pc(void) { return s_pc; }
int interp_bridge_lle_took_wai(void) { const int v = s_took_wai; s_took_wai = false; return v; }
void ppudma_note_interrupt(int is_nmi) {
  assert(s_depth < 4);
  s_ret[s_depth] = s_resume_pc;   /* the driver's: the frame it pushed */
  s_ret_i[s_depth++] = 0;         /* only I-clear code is interrupted here, but for the NMI */
  if (s_depth > s_max_depth) s_max_depth = s_depth;
  g_cpu._flag_I = 1;
  s_entering = is_nmi ? NMI : s_stay ? STAY : s_irqs++ ? NESTED : OUTER;
}

static void rti(void) { s_pc = s_ret[--s_depth]; g_cpu._flag_I = s_ret_i[s_depth]; }
static void step(void) {
  switch (s_pc) {
    case OUTER: note('O'); g_snes->inIrq = false; s_pc++; break;
    case OUTER + 1:
      g_snes->hIrqEnabled = true; g_snes->hTimer = 200;   /* the same line's H-IRQ */
      s_pc++; break;
    case OUTER + 2: g_cpu._flag_I = 0; s_pc++; break;
    case OUTER + 3: s_took_wai = true; s_pc++; break;
    case OUTER + 4: note('T'); s_pc++; break;
    case OUTER + 5: rti(); break;
    case NESTED: note('N'); g_snes->inIrq = false; s_pc++; break;
    case NESTED + 1: g_snes->hIrqEnabled = g_snes->vIrqEnabled = false; rti(); break;
    case STAY: note('S'); g_snes->inIrq = false; g_snes->vIrqEnabled = false; s_pc++; break;
    case STAY + 1: g_cpu._flag_I = 0; s_pc++; break;
    case STAY + 2: break;
    case NMI: note('V'); s_pc++; break;
    case NMI + 1: rti(); break;
    default: note('M'); break;
  }
}
int interp_bridge_run_until_quiescent(CpuState *cpu, uint32_t entry_pc24) {
  s_pc = s_entering ? s_entering : entry_pc24;
  s_entering = 0;
  for (int steps = 0;; steps++) {
    if (steps && g_snes->inIrq && !cpu->_flag_I) break;
    if (s_bridge_deadline && cpu->master_cycles >= s_bridge_deadline) break;
    if (g_interp_bridge_pc_hook) g_interp_bridge_pc_hook(s_pc, 1, 1);
    cpu->master_cycles += 8;
    step();
    snes_sync_master_clock(g_snes, cpu->master_cycles);
    if (s_took_wai) break;
  }
  return 1;
}

static void field(bool stay) {
  static uint64_t clock = 5000000;
  clock += 4 * 357368;
  g_snes->vPos = 0; g_snes->hPos = 0; g_snes->beamMasterLast = clock;
  g_cpu.master_cycles = clock;
  g_cpu._flag_I = 0;
  g_snes->inIrq = false; g_snes->nmiEnabled = false; g_snes->rdnmiPending = false;
  g_snes->hIrqEnabled = false; g_snes->vIrqEnabled = true; g_snes->vTimer = 38;
  s_logged = 0; memset(s_log, 0, sizeof s_log);
  s_depth = s_max_depth = s_irqs = 0; s_entering = 0; s_took_wai = false;
  s_stay = stay; s_pc = MAIN;
  snes_beam_frame_driver_reset();
  snes_beam_frame_driver_set_position(MAIN, false);
  snes_beam_frame_driver_run_frame();
}

int main(int argc, char **argv) {
  const bool exact = argc < 2 || strcmp(argv[1], "plain") != 0;
  setenv("SNESRECOMP_BEAM_EXACT", exact ? "1" : "0", 1);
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

  field(false);
  printf("%s: WAI in a handler: %s\n", exact ? "exact" : "plain", s_log);
  assert(!strcmp(s_log, "MONTM"));   /* the nested handler before the tail */
  assert(s_max_depth == 2 && s_depth == 0 && s_irqs == 2);
  assert(snes.vPos == 225 && snes.hPos < 64);   /* the field ends on time */

  field(true);
  printf("%s: a handler that stays: %s\n", exact ? "exact" : "plain", s_log);
  assert(!strcmp(s_log, "MS") && s_depth == 1 && s_resume_pc == STAY + 2);
  assert(snes.vPos == 225 && snes.hPos < 64);   /* the field ends on time */
  snes.nmiEnabled = true;
  snes_beam_frame_driver_run_frame();
  printf("%s: and its NMI: %s\n", exact ? "exact" : "plain", s_log);
  assert(!strcmp(s_log, "MSV") && s_depth == 1 && s_resume_pc == STAY + 2);

  puts("nested IRQ inside a handler's WAI, and a handler that becomes the main thread PASS");
  return 0;
}
