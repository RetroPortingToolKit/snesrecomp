/* Native Pace (docs/NATIVE_PACE.md) in the beam frame driver's exact rules,
 * against the real beam (snes.c) and a scripted CPU that behaves like a game's
 * main loop: each logical frame it runs `work` clocks of 8-clock instructions
 * that change A and WRAM, then waits for the NMI -- by polling (a read-only
 * loop that compiled code spins to the slice deadline), by WAI, or by a loop
 * that keeps writing a random-number byte after setting a "done" flag. The
 * NMI handler starts the next logical frame if the main loop was waiting, and
 * counts a lag frame if it was not. Every instruction "reads the APU" (the
 * clock rtl_apu_access_master would use) and syncs the beam, as an I/O access
 * does in the bridge. DRAM refresh and the short line are off, so a field is
 * 357,368 clocks.
 *
 * Modes (one per process: the settings are read once):
 *   off      never turned on: the driver never holds; 1.3 fields of work per
 *            logical frame lag; NMIs stay on the field grid.
 *   blocked  turned on, but netplay (or the like) forbids it: as off.
 *   coproc   turned on for a cartridge with a Super FX: as off.
 *   again    turned on, then off again, as the mod's reset callback does.
 *   on       every field holds until the poll, the NMI follows the wait at the
 *            field end, no lag, and the beam and APU never see a clock past
 *            the field end.
 *   wai      the main loop waits with WAI: same.
 *   writes   the wait loop writes WRAM: only the limit ends the hold.
 *   limit    100 lines and 2.5 fields of work: each hold stops there, and the
 *            NMI lands in the work. */
#define SNES_TEST_OWN_NATIVE_PACE 1
#define main hdma_harness_main
#include "../dma/hdma_timing_test.c"
#undef main
#include "../../runner/src/beam_frame_driver.c"
#include "beam_driver_unlinked_stubs.h"
#include <assert.h>
#include <stdlib.h>
#include "snes_cycles.h"

Snes *g_snes;
uint8_t g_ram[0x20000];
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
static int s_refresh_exempts;
void snes_refresh_exempt(void) { s_refresh_exempts++; }
unsigned snes_last_cycle_clocks(uint32_t pc24, uint32_t next_pc24) { (void)pc24; (void)next_pc24; return 8; }
bool snes_idle_cycle_reads_for_interrupt(uint32_t pc24) { (void)pc24; return false; }
uint32_t cpu_region_speed(uint32_t adr) { return (uint32_t)snes_region_speed(adr, 0); }
uint8 interp_bridge_irq_poll_i(const CpuState *cpu) { return cpu->_flag_I; }
void interp_bridge_irq_poll_reset(void) {}

/* The master-clock APU (common_rtl.c): pinned while a hold runs. */
static bool s_apu_held;
static uint64_t s_apu_held_at;
static int s_apu_holds;
void rtl_apu_hold_clock(bool on, uint64_t at) {
  s_apu_held = on;
  s_apu_held_at = at;
  if (on) s_apu_holds++;
}
static uint64_t apu_now(void) { return s_apu_held ? s_apu_held_at : g_cpu.master_cycles; }
static const char *s_blocked;
const char *rtl_native_pace_blocked(void) { return s_blocked; }

#define ENTRY 62u
#define FIELD 357368u
#define WORK_PC 0x808000u
#define WAIT_PC 0x809000u
#define DONE 0x0200u
#define RNG 0x0201u

enum { WAIT_POLL, WAIT_WAI, WAIT_WRITES };
static int s_wait_kind = WAIT_POLL;
static uint64_t s_bridge_deadline;
static uint32_t s_pc = WORK_PC;
static uint64_t s_work, s_work_left;
static bool s_waiting, s_took_wai;
static int s_steps, s_lag_nmis, s_nmis;
static uint64_t s_nmi_at, s_wait_at;     /* the NMI's sequence start, the wait's start */
static int s_waits_past_end;             /* waits reached after V=225 on the CPU's clock */
static uint64_t s_field_end_now;         /* the field the driver is running */
static uint64_t s_apu_max, s_beam_max;   /* the latest clock either saw in this field */

/* The bridge: run to the deadline (compiled code does not yield at a poll). */
void interp_bridge_set_master_deadline(uint64_t master_clock) { s_bridge_deadline = master_clock; }
void interp_bridge_set_irq_deadline(uint64_t (*hook)(void)) { (void)hook; }
static void observe(CpuState *cpu) {
  /* An APU port access and a beam register access by this instruction. */
  if (apu_now() > s_apu_max) s_apu_max = apu_now();
  snes_sync_master_clock(g_snes, cpu->master_cycles);
  if (g_snes->beamMasterLast > s_beam_max) s_beam_max = g_snes->beamMasterLast;
}
/* The driver runs the handler as a slice from its vector: a new logical frame
 * if the main loop got to its wait, a lag frame otherwise; then its RTI. */
static bool s_nmi_entering;
void ppudma_note_interrupt(int is_nmi) { s_nmi_entering = is_nmi != 0; }
static void nmi_handler(void) {
  s_nmis++;
  if (s_waiting) {
    s_waiting = false;
    s_work_left = s_work;
    s_pc = WORK_PC;
    g_ram[DONE] = 0;
  } else {
    s_lag_nmis++;
  }
}
int interp_bridge_run_until_quiescent(CpuState *cpu, uint32_t entry_pc24) {
  (void)entry_pc24;
  if (s_nmi_entering) { s_nmi_entering = false; nmi_handler(); }
  while (!s_bridge_deadline || cpu->master_cycles < s_bridge_deadline) {
    if (!s_waiting) {
      cpu->master_cycles += 8;
      cpu->A++;                          /* the frame's work */
      g_ram[0x10 + (s_pc & 0xFF)]++;
      s_pc = WORK_PC | ((s_pc + 1u) & 0xFFFu);
      s_work_left = s_work_left > 8 ? s_work_left - 8 : 0;
      observe(cpu);
      if (!s_work_left) {
        s_waiting = true;
        s_wait_at = cpu->master_cycles;
        if (s_wait_at > s_field_end_now) s_waits_past_end++;
        s_steps++;
        s_pc = WAIT_PC;
        if (s_wait_kind == WAIT_WRITES) g_ram[DONE] = 0x80;
        if (s_wait_kind == WAIT_WAI) {
          cpu->master_cycles += 8 + 12;  /* WAI: the fetch and two idle cycles */
          s_pc = WAIT_PC + 1u;
          s_took_wai = true;
          return 0;
        }
      }
    } else {
      cpu->master_cycles += 8;           /* LDA $10 / BEQ, or the RNG spin */
      if (s_wait_kind == WAIT_WRITES) g_ram[RNG]++;
      observe(cpu);
    }
    if (!s_bridge_deadline) break;
  }
  return 0;
}
uint32_t interp_bridge_lle_resume_pc(void) { return s_pc; }
int interp_bridge_lle_took_wai(void) { const int v = s_took_wai; s_took_wai = false; return v; }

static void on_nmi(void) { s_nmi_at = g_cpu.master_cycles - ENTRY; }
static void on_start(uint64_t frame_end, bool booting) { (void)booting; s_field_end_now = frame_end; }
static const SnesBeamFrameHooks s_test_hooks = { .nmi_taken = on_nmi, .frame_start = on_start };

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "on";
  const bool limited = !strcmp(mode, "limit");
  const bool off = strcmp(mode, "on") && strcmp(mode, "wai") && strcmp(mode, "writes") && !limited;
  setenv("SNESRECOMP_BEAM_EXACT", "1", 1);
  setenv("SNESRECOMP_REFRESH_AT_BEAM", "0", 1);
  setenv("SNESRECOMP_SHORT_LINE", "0", 1);
  if (strcmp(mode, "off")) snes_beam_frame_driver_set_native_pace(true, limited ? 100u : 262u);
  if (!strcmp(mode, "again")) snes_beam_frame_driver_set_native_pace(false, 0);
  if (!strcmp(mode, "blocked")) s_blocked = "netplay is active";
  if (!strcmp(mode, "wai")) s_wait_kind = WAIT_WAI;
  if (!strcmp(mode, "writes")) s_wait_kind = WAIT_WRITES;

  static Snes snes;
  static Dma dma;
  static Ppu ppu;
  snes.dma = &dma;
  snes.ppu = &ppu;
  static Cart cart;
  static SuperFx superfx;
  if (!strcmp(mode, "coproc")) { cart.superfx = &superfx; snes.cart = &cart; }
  g_snes = &snes;
  g_ppu = &ppu;
  g_interp_apu_driving = 1;
  snes_beam_frame_driver_set_hooks(&s_test_hooks);
  snes_beam_frame_driver_set_position(WORK_PC, false);

  /* 1.3 fields of work per logical frame (2.5 in "limit"). */
  s_work = limited ? FIELD * 5u / 2u : FIELD * 13u / 10u;
  /* The machine starts at a field boundary with the main loop at its wait. */
  s_waiting = true;
  s_pc = WAIT_PC;
  snes_beam_frame_driver_set_position(WAIT_PC, false);
  const uint64_t f0 = 1000000;
  snes.vPos = 225; snes.hPos = 0; snes.beamMasterLast = f0; g_cpu.master_cycles = f0;
  snes.nmiEnabled = true;

  const int fields = 12;
  int nmis_before = 0;
  for (int k = 0; k < fields; k++) {
    s_apu_max = s_beam_max = 0;
    snes_beam_frame_driver_run_frame();
    const uint64_t start = f0 + (uint64_t)k * FIELD, end = start + FIELD;
    assert(s_field_end_now == end);
    /* The field's NMI at its start: always on the field grid. */
    assert(s_nmis == nmis_before + 1);
    nmis_before = s_nmis;
    assert(s_nmi_at >= start && s_nmi_at < start + 64);
    /* The beam ends the field on V=225 and never saw a clock past it. */
    assert(snes.beamMasterLast >= end && snes.vPos == 225);
    assert(s_beam_max <= end + 64);
    if (!off) {
      /* The held clocks: neither the APU nor the beam saw beyond the field
       * end, and the CPU resumes there (or a few clocks on, for the NMI's
       * approach), not where the hold stopped counting. */
      assert(s_apu_max <= end + 64);
      assert(g_cpu.master_cycles <= end + 64);
    }
  }

  printf("native pace (%s): %d fields, %d logical steps, %d lag NMIs, %d holds, %d refresh restarts\n",
         mode, fields, s_steps, s_lag_nmis, s_apu_holds, s_refresh_exempts);
  SnesNativePaceStats stats;
  snes_beam_frame_driver_native_pace_stats(&stats);
  assert(stats.held == (uint64_t)s_apu_holds);
  if (off) {
    assert(stats.fields == 0);
    /* Off: the driver never holds, and the work lags. 1.3 fields a step:
     * every other NMI lands in the work. */
    assert(s_apu_holds == 0);
    assert(s_lag_nmis >= fields / 3);
    assert(s_steps < fields);
  } else if (limited) {
    /* 2.5 fields of work, a 100-line hold each field: the work still
     * overruns, a hold ends at the limit and the NMI lands in the work. */
    assert(s_apu_holds >= fields - 1);
    assert(s_lag_nmis > 0);
    assert(s_steps < fields);
  } else if (!strcmp(mode, "writes")) {
    /* The wait loop writes: nothing but the limit (a whole field of lines)
     * ends the hold, so each step still costs a field of uncounted time. */
    assert(s_apu_holds >= fields / 2);
    assert(stats.limit_reached >= (uint64_t)fields / 2);
  } else {
    /* On: no lag. Every NMI found the main loop waiting, one logical step a
     * field (the first field ran the boot step). */
    assert(s_lag_nmis == 0);
    assert(s_steps >= fields - 1);
    assert(s_apu_holds >= fields - 1);
    /* The NMI right after the wait: each wait was reached in the hold, past
     * V=225 on the CPU's own clock (time the beam and APU never saw), and the
     * NMI that followed was the field end's: no field in between. */
    assert(s_waiting);
    assert(s_waits_past_end >= fields - 2);
  }
  printf("native pace (%s) PASS\n", mode);
  return 0;
}
