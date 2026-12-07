/* Beam-aligned frame driver. See beam_frame_driver.h.
 *
 * Brought up on Doom (SuperFX 2), whose frame is a raster IRQ chain: a split
 * at line 23 ends the top forced-blank border, one at line 199 starts the
 * bottom one and DMAs the GSU's frame to VRAM through vblank, and each GSU
 * STOP raises an IRQ that starts the next GSU task. Measured against Mesen2
 * (tools/mesen_scene, irq_log=1): 2-4 IRQs per field at those lines. Each
 * rule below is a way the scaffold's earlier driver broke that chain. */
#include "beam_frame_driver.h"
#include <string.h>
#include <stddef.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "common_cpu_infra.h"
#include "common_rtl.h"
#include "cpu_state.h"
#include "snes/cart.h"
#include "snes/cx4.h"
#include "snes/dma.h"
#include "snes/aot_oracle.h"
#include "snes/interp_bridge.h"
#include "snes/last_cycle.h"
#include "snes/ppu.h"
#include "snes/sa1.h"
#include "snes/snes.h"
#include "snes/superfx.h"

extern CpuState g_cpu;
extern Ppu *g_ppu;

/* One NTSC scanline: 1364 master clocks, except the short line 240
 * (snes_line_clocks). */
#define BFD_MASTER_CYCLES_PER_LINE 1364u
#define BFD_VBLANK_LINE 225u

/* The 65816's reset sequence: the first instruction starts at master clock
 * 186 while the beam starts at 0 (MesenCE, from power-on). SNESRECOMP_RESET_CLOCK;
 * default: on with the master-clock APU timeline (RtlApuUseMasterClock). */
#define BFD_RESET_CLOCKS 186u
static bool reset_clock_rule(void) {
  static int env = -2;
  if (env == -2) {
    const char *e = getenv("SNESRECOMP_RESET_CLOCK");
    env = e ? e[0] != '0' : -1;
  }
  return env >= 0 ? env : rtl_apu_master_clock();
}

/* Bounds the run/park loop: a field holds 262 one-line park steps plus the
 * slices and interrupts between them. Only a pathological guest reaches it. */
#define BFD_MAX_SLICES_PER_FIELD 1024

/* 0 until the first frame has booted from the reset vector. */
static uint32_t s_resume_pc;

/* The CPU executed WAI and is halted until an interrupt line asserts. */
static bool s_wai_halted;

static uint32_t read_vector(uint32_t addr) {
  /* Through the guest bus, so a mapper or coprocessor window resolves the
   * vector the way the CPU sees it. */
  uint32_t lo = snes_read(g_snes, addr);
  uint32_t hi = snes_read(g_snes, addr + 1u);
  return (hi << 8) | lo;
}

static uint32_t reset_vector(void) { return read_vector(0x00FFFCu); }
static uint32_t nmi_vector(void) { return read_vector(cpu_interrupt_vector_address(&g_cpu, 1)); }
static uint32_t irq_vector(void) { return read_vector(cpu_interrupt_vector_address(&g_cpu, 0)); }

static void update_resume_pc(void) {
  uint32_t resume = interp_bridge_lle_resume_pc();
  if (resume)
    s_resume_pc = resume;
}

/* A cartridge coprocessor holding the CPU IRQ line. The bridge yields to this
 * scheduler the moment one is pending with I clear, so the CPU half has to
 * deliver it -- Doom chains its GSU tasks off exactly this interrupt. */
static bool cart_irq_pending(void) {
  const Cart *cart = g_snes->cart;
  if (!cart)
    return false;
  if (cart->superfx && cart->superfx->irq_pending)
    return true;
  if (cart->cx4 && cx4_irq_pending(cart->cx4))
    return true;
  if (cart->sa1 && sa1_cpu_irq_pending(cart->sa1))
    return true;
  return false;
}

static bool irq_line_asserted(void) {
  return g_snes->inIrq || cart_irq_pending();
}

/* The IRQ is taken at this boundary: the line is asserted and the last
 * instruction's poll saw I clear (after CLI one instruction later, after SEI
 * still; interp_bridge_irq_poll_i). */
static bool irq_wanted(void) {
  return !interp_bridge_irq_poll_i(&g_cpu) && irq_line_asserted();
}

/* Master clocks the CPU has spent that the beam has not walked yet: the walk
 * stops one clock past an IRQ latch and owes the rest. */
static uint64_t beam_debt(void) {
  return g_cpu.master_cycles > g_snes->beamMasterLast
             ? g_cpu.master_cycles - g_snes->beamMasterLast
             : 0;
}

/* The master clock at which the beam walk latches the next H/V match, 0 when
 * none is ahead: +1 because the walk stops one clock past the match, the
 * park step's rule below. The interpreter sees the latch at the first
 * boundary at or after this clock; region-paced compiled code yields there
 * too (interp_bridge_set_irq_deadline). A beam synced to the match clock
 * itself has not latched it yet, so that match is still ahead, one clock
 * away. Polled at every compiled boundary: O(1). */
static uint64_t next_irq_latch(void) {
  if (snes_irq_match_at_beam(g_snes)) return g_snes->beamMasterLast + 1u;
  uint32_t to_irq = snes_master_clocks_until_irq(g_snes);
  return to_irq ? g_snes->beamMasterLast + to_irq + 1u : 0;
}

static uint32_t s_last_pc;

/* Parked time: the beam, APU and coprocessors advance; the CPU does not. */
static void advance_parked(uint64_t until) {
  if (snes_irq_hw_timing()) s_last_pc = 0; /* no instruction ran: nothing to finish before an interrupt */
  g_cpu.master_cycles = until;
  snes_refresh_exempt();
  snes_sync_master_clock_parked(g_snes, g_cpu.master_cycles);
  cart_sync_coprocessors(g_snes->cart, g_cpu.master_cycles);
}

/* ── WAI wake clock ──────────────────────────────────────────────────────────
 * The 65816 idles in whole 6-clock cycles after WAI's opcode fetch and tests
 * the interrupt transition at the start of each one. A line that rises inside
 * idle cycle k is therefore seen by the start of cycle k+1, which still
 * completes; one more idle cycle follows the loop, and then the next
 * instruction or the interrupt sequence begins. WAI itself is the fetch plus
 * two idle cycles, so with the line already up it ends at BFD_WAI_TAIL_CLOCKS
 * after the fetch, which is what the CPU clock holds when it halts here.
 *
 * Waking at the rise clock itself (or one clock past it, as the IRQ park step
 * does) loses the 0..5 clocks to the end of the idle cycle and the 12 of the
 * two cycles after it: every interrupt out of WAI entered early by that much,
 * by a different amount for every phase of the rise against the cycle grid. */
#define BFD_WAI_IDLE_CLOCKS 6u
#define BFD_WAI_TAIL_CLOCKS (2u * BFD_WAI_IDLE_CLOCKS)

/* Master clock the CPU halted at (WAI complete), 0 when not known (a state
 * loaded while halted): such a wake is not quantized. */
static uint64_t s_wai_done;
/* Clock the IRQ comparator matched while parked in WAI, 0 when none. */
static uint64_t s_wai_rise;

static void wai_halt(void) {
  s_wai_halted = true;
  s_wai_done = g_cpu.master_cycles;
  s_wai_rise = 0;
}

/* DRAM refresh inside a halted WAI: the refresh point stretches the idle
 * cycle it falls in by the 40-clock stall, so every later cycle of the grid
 * moves by 40 (4 clocks against the 6-clock cycle). */
static bool wai_refresh_in(uint64_t b, uint64_t e) {
  return snes_refresh_at_beam() && snes_next_refresh(g_snes, b) <= e;
}

/* One idle cycle from the boundary `b`: where it ends. */
static uint64_t wai_idle_cycle(uint64_t b) {
  const uint64_t e = b + BFD_WAI_IDLE_CLOCKS;
  return wai_refresh_in(b, e) ? e + 40u : e;
}

/* The end of the first idle cycle from the boundary `b` that ends at or after
 * `at`, stepping from refresh point to refresh point. */
static uint64_t wai_idle_until(uint64_t b, uint64_t at) {
  while (b < at) {
    const uint64_t p = snes_refresh_at_beam() ? snes_next_refresh(g_snes, b) : UINT64_MAX;
    const uint64_t to = p < at ? p : at;
    b += ((to - b + BFD_WAI_IDLE_CLOCKS - 1u) / BFD_WAI_IDLE_CLOCKS) * BFD_WAI_IDLE_CLOCKS;
    if (p <= b) b += 40u;
  }
  return b;
}

/* The clock a halted CPU resumes at for a line that rose at `rise` (0: up
 * before the WAI ran): the cycle that sees it and one more. */
static uint64_t wai_resume_clock(uint64_t done, uint64_t rise) {
  const uint64_t start = done - BFD_WAI_TAIL_CLOCKS; /* end of the fetch */
  const uint64_t seen = rise > start ? wai_idle_until(start, rise) : start;
  return wai_idle_cycle(wai_idle_cycle(seen));
}

/* End the halt for a line that rose at `rise`, moving the CPU clock on to
 * where hardware resumes; the beam and coprocessors run on with it. */
static void wai_wake(uint64_t rise) {
  s_wai_halted = false;
  if (!snes_irq_hw_timing() || !s_wai_done) return;   /* the opt-in rules (snes.h) */
  const uint64_t at = wai_resume_clock(s_wai_done, rise);
  if (at > g_cpu.master_cycles) advance_parked(at);
}

/* The rise clock of the line that just asserted under a halted CPU. */
static uint64_t wai_irq_rise(void) {
  if (s_wai_rise) return s_wai_rise;
  /* No park step ran: it was up already. Otherwise a coprocessor line seen at
   * the park stop. */
  return g_cpu.master_cycles > s_wai_done ? g_cpu.master_cycles : 0;
}

/* Clocks from a comparator match to the CPU's interrupt logic seeing the line:
 * where the beam models bsnes's late compare and 4-clock poll (snes.h), that
 * delay; the line is seen at the match otherwise. */
#ifdef SNES_IRQ_SEEN_DELAY
#define BFD_WAI_IRQ_SEEN_CLOCKS SNES_IRQ_SEEN_DELAY
#else
#define BFD_WAI_IRQ_SEEN_CLOCKS 0u
#endif

/* A park step from `from` to `next` passes the comparator match `to_match`
 * clocks ahead of `from` (0: none); the CPU sees the line that much later. */
static void wai_note_rise(uint32_t to_match, uint64_t from, uint64_t next) {
  if (s_wai_halted && to_match && from + to_match < next)
    s_wai_rise = from + to_match + BFD_WAI_IRQ_SEEN_CLOCKS;
}

static void run_interrupt(uint32_t vector, uint64_t deadline) {
  /* The beam keeps running through the handler, as on hardware. A held beam
   * cannot satisfy a handler that polls it -- Doom's reads OPVCT to choose its
   * split, then waits for H-blank -- and the handler spins to the step cap.
   * The bridge yields at the instruction that latched the IRQ, so the handler
   * already starts where the real CPU would take it. */
  interp_bridge_irq_poll_reset();
  cpu_push_interrupt_frame_at(&g_cpu, s_resume_pc);
  interp_bridge_set_master_deadline(deadline);
  /* The interpreter leaves the handler when the IRQ line asserts with I clear;
   * compiled code the handler calls polls the next latch for the same stop. */
  interp_bridge_set_irq_deadline(next_irq_latch);
  (void)interp_bridge_run_interrupt(&g_cpu, vector);
  interp_bridge_set_irq_deadline(NULL);
  /* A deadline left armed stays true for every AOT block prologue afterwards
   * and turns each compiled body into an immediate yield. */
  interp_bridge_set_master_deadline(0);
  update_resume_pc();
  /* A handler can WAI for the next interrupt and finish only after it:
   * Final Fantasy Mystic Quest's raster handlers save X, CLI/WAI for the
   * same line's H-IRQ (which runs nested and loads X), then restore X and
   * RTI. Resuming the handler's tail at once ran that tail before the nested
   * IRQ, so the nested one then fired over the main thread and clobbered its
   * X. Halt until the line asserts, as the main-thread WAI path does. */
  if (interp_bridge_lle_took_wai())
    s_wai_halted = true;
}

/* ── MesenCE's interrupt and field rules (beam_frame_driver.h) ───────────── */

bool snes_beam_frame_driver_exact(void) {
  static int env = -2;
  if (env == -2) {
    const char *e = getenv("SNESRECOMP_BEAM_EXACT");
    env = e ? e[0] != '0' : -1;
  }
  return env >= 0 ? env : rtl_apu_master_clock();
}

static const SnesBeamFrameHooks *s_hooks;
void snes_beam_frame_driver_set_hooks(const SnesBeamFrameHooks *hooks) { s_hooks = hooks; }

/* The interrupt sequence (cpu_interrupt_entry_clocks): a read at the resume
 * PC, one internal cycle, PB (native mode only), PCH, PCL and P pushed and the
 * vector read, each access priced by its region. Native mode from slow ROM or
 * WRAM with the stack in WRAM: 62 clocks; from FastROM: 60. */

/* The NMI line rises at H=6 of line 225 and the CPU sees it at the start of
 * its next cycle: the NMI follows the first instruction with a cycle starting
 * there or later. The CPU half runs on to H=12 (a 6-clock last cycle starting
 * at 6), and one instruction more when the last one's last cycle started
 * before 6. */
#define BFD_NMI_LINE_CLOCKS 6u
#define BFD_NMI_SEEN_CLOCKS 12u
/* Single-instruction slices while a late NMI enable is possible: a vblank
 * holds ~37 lines of them. */
#define BFD_MAX_LATE_NMI_STEPS 200000

static uint64_t s_deadline, s_hard_deadline;
/* `event` is the bridge's event deadline (interp_bridge_set_event_deadline):
 * the first stop at which something besides the CPU's own instructions acts.
 * An hle_func max_master helper may run across the stops before it -- a DRAM
 * refresh point, or a late-NMI watch step, which only looks for the CPU's own
 * $4200 write -- and never across it. */
static void set_slice_deadline(uint64_t clock, uint64_t hard, uint64_t event) {
  s_deadline = clock;
  s_hard_deadline = hard;
  interp_bridge_set_master_deadline(clock);
  interp_bridge_set_event_deadline(event);
}
void snes_beam_frame_driver_deadlines(uint64_t *deadline, uint64_t *hard) {
  if (deadline) *deadline = s_deadline;
  if (hard) *hard = s_hard_deadline;
}

/* The instructions a slice starts: the last one decides the field's NMI. */
static void (*s_prev_pc_hook)(uint32_t pc24, int m_flag, int x_flag);
static uint64_t s_last_dma; /* g_snes_dma_charged as the last instruction started */
uint32_t snes_beam_frame_driver_last_pc(void) { return s_last_pc; }
static inline void record_pc_here(uint32_t pc24) {
  s_last_pc = pc24;
  s_last_dma = g_snes_dma_charged;
}
/* An outer hook (a coverage host) is rare. Out of line, so the per-
 * instruction call without one needs no frame to keep pc24 across a call. */
SNESRECOMP_COLD static void record_pc_chained(uint32_t pc24, int m_flag, int x_flag) {
  s_prev_pc_hook(pc24, m_flag, x_flag);
  record_pc_here(pc24);
}
static void record_pc(uint32_t pc24, int m_flag, int x_flag) {
  if (s_prev_pc_hook) {
    record_pc_chained(pc24, m_flag, x_flag);
    return;
  }
  record_pc_here(pc24);
}

/* One CPU slice to `deadline`; `hard` is the first stop that is not a DRAM
 * refresh, `event` the first that is an event (set_slice_deadline). True when
 * the host's slice_end hook took its time back. */
static bool run_slice_at(uint32_t entry, uint64_t deadline, uint64_t hard, uint64_t event) {
  s_prev_pc_hook = g_interp_bridge_pc_hook;
  g_interp_bridge_pc_hook = record_pc;
  s_last_pc = 0;
  set_slice_deadline(deadline, hard, event);
  interp_bridge_set_irq_deadline(next_irq_latch);
  (void)interp_bridge_run_until_quiescent(&g_cpu, entry);
  interp_bridge_set_irq_deadline(NULL);
  set_slice_deadline(0, 0, 0);
  g_interp_bridge_pc_hook = s_prev_pc_hook;
  snes_refresh_charge();
  const bool taken_back = s_hooks && s_hooks->slice_end && s_hooks->slice_end();
  update_resume_pc();
  if (interp_bridge_lle_took_wai())
    wai_halt();
  /* The beam where the CPU is: RDNMI and $4212 for the next decision. */
  snes_sync_master_clock(g_snes, g_cpu.master_cycles);
  return taken_back;
}

static bool run_slice(uint64_t deadline, uint64_t hard, uint64_t event) {
  return run_slice_at(s_resume_pc, deadline, hard, event);
}

static uint64_t next_refresh_stop(uint64_t now) {
  return snes_refresh_at_beam() ? snes_next_refresh(g_snes, now) + 1u : UINT64_MAX;
}

static void take_interrupt(uint64_t frame_end, bool nmi) {
  if (s_hooks && s_hooks->interrupt_entry) s_hooks->interrupt_entry(nmi);
  const uint32_t vector_address = cpu_interrupt_vector_address(&g_cpu, nmi);
  const uint32_t vector = read_vector(vector_address);
  const unsigned cycles = cpu_interrupt_entry_cycles(&g_cpu);
  uint32_t clocks = cpu_interrupt_entry_clocks(&g_cpu, s_resume_pc, vector_address);
  /* The interrupted instruction's last (internal) cycle read the next opcode instead: its region's speed, not 6. */
  if (s_last_pc && snes_idle_cycle_reads_for_interrupt(s_last_pc)) {
    const uint32_t read = cpu_region_speed(s_resume_pc);
    if (read > 6u) clocks += read - 6u;
  }
  interp_bridge_irq_poll_reset();
  cpu_push_interrupt_frame_at(&g_cpu, s_resume_pc);
  g_cpu.cycles += cycles;
  g_cpu.master_cycles += clocks;
  snes_refresh_charge(); /* a refresh point inside the sequence stalls it */
  if (nmi && s_hooks && s_hooks->nmi_taken) s_hooks->nmi_taken();
  if (nmi) {
    /* The NMI handler is an ordinary slice from its vector: it stops at the
     * next refresh point like every other one and goes on in the field's
     * slices, rather than running whole to its RTI with its refresh charged
     * afterwards. */
    const uint64_t refresh = next_refresh_stop(g_cpu.master_cycles);
    const uint64_t stop = refresh < frame_end ? refresh : frame_end;
    /* RTI may continue into the main-line code in this same slice. It needs
     * the same mutable IRQ deadline and last-instruction observer as a slice
     * entered at the saved cursor. Its first stop that is not a refresh is the
     * field end, as for the main loop's slices. */
    (void)run_slice_at(vector, stop, frame_end, frame_end);
    return;
  } else {
    set_slice_deadline(frame_end, frame_end, frame_end);
    interp_bridge_set_irq_deadline(next_irq_latch); /* as in run_interrupt */
    (void)interp_bridge_run_interrupt(&g_cpu, vector);
    interp_bridge_set_irq_deadline(NULL);
  }
  set_slice_deadline(0, 0, 0);
  snes_refresh_charge();
  update_resume_pc();
  /* The handler stopped at a WAI (see run_interrupt): halt until the next
   * interrupt line asserts instead of running the handler's tail now. */
  if (interp_bridge_lle_took_wai())
    s_wai_halted = true;
}

static void take_nmi(uint64_t frame_end) {
  g_snes->inNmi = true;
  s_wai_halted = false;
  take_interrupt(frame_end, true);
  g_snes->inNmi = false;
}

/* After the slice that reached V=225 H=12: one instruction more when the last
 * one's last cycle started before H=6. A DMA that instruction started ($420B)
 * runs in the next instruction's first cycle on hardware: its clocks, charged
 * to the write here, are not a cycle of this instruction. */
static void finish_nmi_approach(uint64_t frame_end) {
  if (!s_last_pc || g_cpu.master_cycles < frame_end + BFD_NMI_SEEN_CLOCKS) return;
  const uint64_t dma = g_snes_dma_charged - s_last_dma;
  const unsigned last = snes_last_cycle_clocks(s_last_pc, s_resume_pc);
  if (g_cpu.master_cycles - dma - last >= frame_end + BFD_NMI_LINE_CLOCKS) return;
  (void)run_slice(g_cpu.master_cycles + 1u, g_cpu.master_cycles + 1u, g_cpu.master_cycles + 1u);
}

/* The H/V IRQ is taken after the instruction whose last bus cycle starts at or
 * after the CPU sees the line (snes.h, SNES_IRQ_SEEN_DELAY after the match), as
 * the NMI is (finish_nmi_approach); the bridge yields at the first boundary past
 * the match, so the instruction it stopped after may still run ahead of the
 * handler, and with a short instruction one more. A coprocessor's IRQ line keeps
 * its own rule, as does a CPU that ran no instruction (parked, WAI). */
static bool irq_seen_by_last_instruction(void) {
  if (cart_irq_pending() || !g_snes->inIrq || !g_snes->irqMatchMaster || !s_last_pc) return true;
  const uint64_t seen = g_snes->irqMatchMaster + SNES_IRQ_SEEN_DELAY;
  const uint64_t dma = g_snes_dma_charged - s_last_dma;
  const unsigned last = snes_last_cycle_clocks(s_last_pc, s_resume_pc);
  return g_cpu.master_cycles - dma - last >= seen;
}

static void finish_irq_approach(void) {
  for (int ran = 0, tries = 0; ran < 4 && tries < 8 && irq_wanted() && !irq_seen_by_last_instruction(); tries++) {
    /* A slice can end with no instruction run: the bridge stopped at the
     * pending IRQ with the instruction still to execute (a compiled routine
     * that handed its first instruction back to the interpreter). The
     * instruction that ran before it is still the last one, and the next slice
     * runs it. Without this, no last instruction reads as "parked" and the IRQ
     * is taken one instruction early. */
    const uint64_t before = g_cpu.master_cycles, dma = s_last_dma;
    const uint32_t last_pc = s_last_pc;
    (void)run_slice(before + 1u, before + 1u, before + 1u);
    if (g_cpu.master_cycles == before && !s_last_pc) {
      s_last_pc = last_pc;
      s_last_dma = dma;
    } else {
      ran++;
    }
  }
}

/* NMI can still fire late in this field: it is off and RDNMI is still set. */
static bool late_nmi_possible(void) { return !g_snes->nmiEnabled && g_snes->rdnmiPending; }

/* Late-NMI event stop (beam_frame_driver.h). */
static bool s_late_nmi_event_host;
void snes_beam_frame_driver_set_late_nmi_event(bool on) { s_late_nmi_event_host = on; }
static bool late_nmi_event_on(void) {
  static int env = -2;
  if (env == -2) {
    const char *e = getenv("SNESRECOMP_LATE_NMI_EVENT");
    env = e ? e[0] != '0' : -1;
  }
  return env >= 0 ? env : s_late_nmi_event_host;
}
/* The enabling write's instruction is running: end the slice at the next
 * boundary, in either tier. The NMI is an event there, so no hle_func helper
 * may run across it either. */
static void stop_after_nmi_enable(void) {
  const uint64_t now = g_cpu.master_cycles;
  if (!s_deadline || now >= s_deadline) return;
  s_deadline = now;
  if (now < s_hard_deadline) s_hard_deadline = now;
  interp_bridge_set_master_deadline(now);
  interp_bridge_set_event_deadline(now);
}

/* The field's NMI line rises at H=BFD_NMI_LINE_CLOCKS of V=225. */
static void wai_wake_for_nmi(void) {
  if (!s_wai_halted || !snes_irq_hw_timing()) return;
  const bool at_field_start = g_snes->vPos == BFD_VBLANK_LINE && g_snes->hPos == 0;
  wai_wake(at_field_start ? g_snes->beamMasterLast + BFD_NMI_LINE_CLOCKS
                          : g_cpu.master_cycles);
}

/* Clocks from the beam to its next V=225. On V=225 H=0 itself that is a whole
 * field, which is not always 357,368 clocks: with the short line
 * (SNESRECOMP_SHORT_LINE) every other field is 4 shorter, and a fixed field
 * left the beam 4 clocks into line 225 and the NMI that much late. Line 224
 * always lasts 1364. */
static uint64_t clocks_to_field_end(void) {
  const uint32_t to_vblank = snes_master_clocks_until_line(g_snes, BFD_VBLANK_LINE);
  if (to_vblank) return to_vblank;
  return (uint64_t)snes_master_clocks_until_line(g_snes, BFD_VBLANK_LINE - 1u) +
         BFD_MASTER_CYCLES_PER_LINE;
}

static void run_frame_exact(void) {
  const bool booting = s_resume_pc == 0;
  int slices = 0, late_steps = 0;
  uint64_t frame_end = g_snes->beamMasterLast + clocks_to_field_end();
  if (s_hooks && s_hooks->frame_start) s_hooks->frame_start(frame_end, booting);
  if (booting) {
    s_resume_pc = reset_vector();
    if (reset_clock_rule() && g_cpu.master_cycles < BFD_RESET_CLOCKS)
      advance_parked(BFD_RESET_CLOCKS);
  }
  snes_set_hdma_beam_enabled(g_snes, true);
  snes_set_ppu_beam_enabled(g_snes, true);
  snes_set_raster_irq_beam_enabled(true);
  ppu_rasterBeginPicture(g_ppu);
  if (booting) ppu_runLineState(g_ppu, 0);
  if (!booting && g_snes->nmiEnabled)
    wai_wake_for_nmi();
  if (!booting && g_snes->nmiEnabled &&
      !(s_hooks && s_hooks->field_nmi && s_hooks->field_nmi(frame_end)))
    take_nmi(frame_end);

  const uint64_t cpu_end = frame_end + BFD_NMI_SEEN_CLOCKS;
  while (g_cpu.master_cycles < cpu_end && slices++ < BFD_MAX_SLICES_PER_FIELD) {
    if (s_wai_halted && irq_line_asserted())
      wai_wake(wai_irq_rise());
    if (!s_wai_halted && !irq_wanted()) {
      /* While a late NMI is possible, one instruction per slice, or (event
       * stop) ordinary slices that the enabling write ends. */
      const bool late = !booting && late_nmi_possible();
      const bool event = late && late_nmi_event_on();
      const bool watch = late && !event && late_steps < BFD_MAX_LATE_NMI_STEPS;
      const uint64_t before = g_cpu.master_cycles;
      uint64_t deadline = watch ? before + 1u : next_refresh_stop(before);
      if (deadline > cpu_end) deadline = cpu_end;
      /* A refresh stop before the field end: only the field end is hard. A
       * watch step is hard, but only the CPU can act at it. */
      const uint64_t hard = watch || deadline >= frame_end ? deadline : frame_end;
      if (event) g_snes_late_nmi_hook = stop_after_nmi_enable;
      if (run_slice(deadline, hard, deadline < frame_end ? frame_end : hard))
        slices--;
      if (event) g_snes_late_nmi_hook = NULL;
      if (!s_wai_halted) finish_nmi_approach(frame_end);
      if (event && g_cpu.master_cycles > before && g_cpu.master_cycles < frame_end &&
          g_snes->nmiEnabled && g_snes->rdnmiPending) {
        /* The slice ended after the enabling write: as the watch step below. */
        slices--;
        (void)run_slice(g_cpu.master_cycles + 1u, g_cpu.master_cycles + 1u,
                        g_cpu.master_cycles + 1u);
        take_nmi(frame_end);
        continue;
      }
      if (watch && g_cpu.master_cycles > before && g_cpu.master_cycles < frame_end) {
        late_steps++;
        slices--;
        if (g_snes->nmiEnabled && g_snes->rdnmiPending) {
          /* MesenCE ($4200 write, SnesCpu::DetectNmiSignalEdge): the NMI comes
           * after the next instruction. */
          (void)run_slice(g_cpu.master_cycles + 1u, g_cpu.master_cycles + 1u,
                          g_cpu.master_cycles + 1u);
          take_nmi(frame_end);
        }
        continue;
      }
      if (!watch && deadline < cpu_end && g_cpu.master_cycles > before && g_cpu.master_cycles < cpu_end) {
        slices--; /* a refresh stop, not a park */
        continue;
      }
    }
    /* A WAI that began with its line already up wakes now, not after a park
     * step. */
    if (s_wai_halted && irq_line_asserted() && snes_irq_hw_timing())
      continue;
    if (g_cpu.master_cycles >= frame_end)
      break;
    if (!s_wai_halted && snes_irq_hw_timing()) finish_irq_approach();
    if (g_cpu.master_cycles >= frame_end)
      break;
    if (irq_wanted()) {
      s_wai_halted = false;
      take_interrupt(frame_end, false);
      continue;
    }
    if (beam_debt()) {
      snes_sync_master_clock(g_snes, g_cpu.master_cycles);
      cart_sync_coprocessors(g_snes->cart, g_cpu.master_cycles);
      continue;
    }
    /* A parked CPU wakes where it sees the line. */
    const uint32_t match = snes_master_clocks_until_irq(g_snes);
    uint32_t to_irq = match;
    if (to_irq)
      to_irq += snes_irq_hw_timing() ? SNES_IRQ_SEEN_DELAY : 1u;
    if (to_irq == 0 || to_irq > BFD_MASTER_CYCLES_PER_LINE)
      to_irq = BFD_MASTER_CYCLES_PER_LINE;
    uint64_t next = g_cpu.master_cycles + to_irq;
    if (next > frame_end)
      next = frame_end;
    wai_note_rise(match, g_cpu.master_cycles, next);
    advance_parked(next);
  }

  {
    int walk = 0;
    if (g_cpu.master_cycles < frame_end)
      advance_parked(frame_end);
    while (g_snes->beamMasterLast < frame_end && walk++ < 1200) {
      uint64_t before = g_snes->beamMasterLast;
      uint64_t want = frame_end - before;
      snes_advance_master_cycles(g_snes, want > UINT32_MAX ? UINT32_MAX : (uint32_t)want);
      if (g_snes->beamMasterLast == before)
        break;
    }
    cart_sync_coprocessors(g_snes->cart, g_cpu.master_cycles);
  }
}

/* The compiled-code oracle (snes/aot_oracle.c) can run each frame twice from
 * one machine; it keeps this driver's own state between the runs. */
typedef struct {
  uint32_t resume_pc;      /* the frame's result: where the CPU resumes, */
  uint32_t wai_halted;     /* and whether it is halted on WAI */
  uint32_t last_pc;        /* bookkeeping from here on */
  uint64_t deadline, hard_deadline, last_dma;
} DriverKeep;
static void driver_keep_save(void *out) {
  DriverKeep k;
  memset(&k, 0, sizeof k);
  k.resume_pc = s_resume_pc; k.wai_halted = s_wai_halted; k.last_pc = s_last_pc;
  k.deadline = s_deadline; k.hard_deadline = s_hard_deadline; k.last_dma = s_last_dma;
  memcpy(out, &k, sizeof k);
}
static void driver_keep_restore(const void *in) {
  DriverKeep k;
  memcpy(&k, in, sizeof k);
  s_resume_pc = k.resume_pc; s_last_pc = k.last_pc; s_wai_halted = k.wai_halted;
  s_deadline = k.deadline; s_hard_deadline = k.hard_deadline; s_last_dma = k.last_dma;
}
static void run_frame_body(void);

void snes_beam_frame_driver_run_frame(void) {
  static const AotOracleFrameOps ops = {run_frame_body, driver_keep_save, driver_keep_restore, sizeof(DriverKeep),
                                         offsetof(DriverKeep, last_pc)};
  if (aot_oracle_frame(&ops))
    return;
  run_frame_body();
}

static void run_frame_body(void) {
  if (snes_beam_frame_driver_exact()) {
    run_frame_exact();
    return;
  }
  const bool booting = s_resume_pc == 0;
  int slices = 0;
  uint64_t frame_end;

  /* The field ends at the beam's next V=225, measured from the BEAM: the
   * walk below leaves it exactly there, and the CPU clock may already be past
   * it (a long instruction, or clocks owed after a latch). A boundary kept on
   * a CPU-time grid drifted from the field, so NMI arrived wherever the
   * previous frame happened to stop: Doom brackets each VRAM upload with
   * INIDISP=$80 ... $0F in vblank, the $80 landed before a raster walk and the
   * $0F after it, and two of every seven gameplay frames drew black. */
  frame_end = g_snes->beamMasterLast + clocks_to_field_end();

  if (booting) {
    s_resume_pc = reset_vector();
    if (reset_clock_rule() && g_cpu.master_cycles < BFD_RESET_CLOCKS)
      advance_parked(BFD_RESET_CLOCKS);
  }
  /* Actual HDMA and live PPU status belong to this CPU/beam timeline. The
   * later renderer only replays its complete picture history. */
  snes_set_hdma_beam_enabled(g_snes, true);
  snes_set_ppu_beam_enabled(g_snes, true);
  snes_set_raster_irq_beam_enabled(true);
  ppu_rasterBeginPicture(g_ppu);
  if (booting) ppu_runLineState(g_ppu, 0);

  /* NMITIMEN gates NMI; nothing is delivered before reset has run, since
   * there is no instruction stream to interrupt yet. */
  if (!booting && g_snes->nmiEnabled) {
    wai_wake_for_nmi();
    g_snes->inNmi = true;
    s_wai_halted = false;
    run_interrupt(nmi_vector(), frame_end);
    g_snes->inNmi = false;
  }

  /* Run out the field, taking each interrupt at the beam position it latches
   * at -- not from the render walk afterwards, where the beam is parked at
   * V=225 and a handler that reads OPVCT sees the wrong line. */
  while (g_cpu.master_cycles < frame_end && slices++ < BFD_MAX_SLICES_PER_FIELD) {
    uint64_t next;
    uint32_t to_irq;

    /* WAI halts the CPU until an interrupt line asserts -- NMI (next field),
     * a raster match or a coprocessor IRQ. With I set the IRQ wakes it
     * without taking the vector. Resuming it after a park step instead made
     * every WAI last one scanline: Doom times its title hold as a countdown
     * of WAIs (`WAI / DEX / BPL`), which then ran out within the first field
     * and skipped the title. */
    if (s_wai_halted && irq_line_asserted())
      wai_wake(wai_irq_rise());
    if (!s_wai_halted && !irq_wanted()) {
      interp_bridge_set_master_deadline(frame_end);
      interp_bridge_set_irq_deadline(next_irq_latch);
      (void)interp_bridge_run_until_quiescent(&g_cpu, s_resume_pc);
      interp_bridge_set_irq_deadline(NULL);
      interp_bridge_set_master_deadline(0);
      update_resume_pc();
      if (interp_bridge_lle_took_wai())
        wai_halt();
    }
    /* Past the boundary, an interrupt belongs to the next frame. Delivering
     * one with the deadline already spent made the handler yield on its first
     * instruction, and the next delivery stacked a second interrupt frame on
     * top: Doom's bottom split DMAs from line 199 across V=225 (the forced-
     * blank borders exist to give it that time), so this was every field. */
    if (s_wai_halted && irq_line_asserted() && snes_irq_hw_timing())
      continue;
    if (g_cpu.master_cycles >= frame_end)
      break;
    if (irq_wanted()) {
      s_wai_halted = false;
      run_interrupt(irq_vector(), frame_end);
      continue;
    }
    /* Pay the beam what it owes first: those clocks can latch the next
     * split. */
    if (beam_debt()) {
      snes_sync_master_clock(g_snes, g_cpu.master_cycles);
      cart_sync_coprocessors(g_snes->cart, g_cpu.master_cycles);
      continue;
    }
    /* Parked on a poll or halted on WAI with field time left: hardware time
     * still passes.
     * Ending the CPU half here instead also took that time from the
     * coprocessors, which run on the same master clock. Step to the next H/V
     * match when it is nearer than a line (+1: the comparator window excludes
     * its end), a line otherwise, so a raster IRQ or a GSU STOP is seen
     * within a line of hardware raising it. */
    const uint32_t match = snes_master_clocks_until_irq(g_snes);
    to_irq = match;
    if (to_irq)
      to_irq += 1;
    if (to_irq == 0 || to_irq > BFD_MASTER_CYCLES_PER_LINE)
      to_irq = BFD_MASTER_CYCLES_PER_LINE;
    next = g_cpu.master_cycles + to_irq;
    if (next > frame_end)
      next = frame_end;
    wai_note_rise(match, g_cpu.master_cycles, next);
    advance_parked(next);
  }

  /* Walk the beam to the boundary -- not past it: clocks the CPU spent
   * beyond it belong to the next field. Reaching V=225 closes this field's
   * raster journal (ppu_rasterFieldBoundary). */
  {
    int walk = 0;
    if (g_cpu.master_cycles < frame_end) /* slices exhausted */
      advance_parked(frame_end);
    while (g_snes->beamMasterLast < frame_end && walk++ < 1200) {
      uint64_t before = g_snes->beamMasterLast;
      snes_sync_master_clock_boundary(g_snes, frame_end);
      if (g_snes->beamMasterLast == before)
        break;
    }
    cart_sync_coprocessors(g_snes->cart, g_cpu.master_cycles);
  }
}

void snes_beam_frame_driver_draw_ppu_frame(void) {
  snes_beam_frame_driver_draw_ppu_frame_observed(NULL, NULL);
}

void snes_beam_frame_driver_draw_ppu_frame_observed(
    SnesBeamRasterObserver *observer, void *context) {
  int line;

  if (!PpuPixelsRequested()) return;

  if (!ppu_rasterReplayReady()) {
    fprintf(stderr, "[snes] incomplete beam picture history; refusing a stale field\n");
    g_fail = true;
    return;
  }
  /* DMA channels, guest ports and memory already hold the CPU's final state.
   * Replay their observed PPU effects, never execute another real transfer. */
  ppu_rasterRenderBegin(g_ppu);
  for (line = 1; line <= 224; line++) {
    /* A split is written in H-blank after its line is drawn, so the previous
     * line's entries take effect on this one. */
    ppu_rasterApplyLine(g_ppu, line - 1);
    ppu_renderRasterLine(g_ppu, line);
    if (observer)
      observer(g_ppu, (unsigned)line, context);
  }
  ppu_rasterRenderEnd(g_ppu);
}

void snes_beam_frame_driver_reset(void) {
  s_resume_pc = 0;
  s_wai_halted = false;
  s_last_pc = 0; /* as a fresh process: no instruction has started */
  s_last_dma = 0;
}

const RtlGameInfo *snes_beam_frame_driver_game_info(
    const char *title, const char *save_name_prefix) {
  static RtlGameInfo info;
  info = (RtlGameInfo){
      .title = title, .save_name_prefix = save_name_prefix,
      .initialize = snes_beam_frame_driver_reset,
      .session_reset = snes_beam_frame_driver_reset,
      .run_frame = snes_beam_frame_driver_run_frame,
      .draw_ppu_frame = snes_beam_frame_driver_draw_ppu_frame,
      .state_save_extra = snes_beam_frame_driver_state_save,
      .state_load_extra = snes_beam_frame_driver_state_load,
      .on_state_loaded = snes_beam_frame_driver_state_loaded,
      .snapshot_guard_identity = snes_beam_frame_driver_state_identity,
      .snapshot_preflight = snes_beam_frame_driver_state_preflight,
  };
  return &info;
}

void snes_beam_frame_driver_get_position(uint32_t *pc, bool *wai) {
  *pc = s_resume_pc;
  *wai = s_wai_halted;
}

void snes_beam_frame_driver_get_wai_clocks(uint64_t *done, uint64_t *rise) {
  *done = s_wai_halted ? s_wai_done : 0;
  *rise = s_wai_halted ? s_wai_rise : 0;
}

void snes_beam_frame_driver_set_wai_clocks(uint64_t done, uint64_t rise) {
  s_wai_done = s_wai_halted ? done : 0;
  s_wai_rise = s_wai_halted ? rise : 0;
}

void snes_beam_frame_driver_set_position(uint32_t pc, bool wai) {
  s_resume_pc = pc;
  s_wai_halted = wai;
  s_wai_done = 0; /* the halt clocks follow in set_wai_clocks */
  s_wai_rise = 0;
}

/* The DMA counter is a host total that no state carries: the saved form is
 * the clocks charged since the instruction started, 0 with no instruction. */
void snes_beam_frame_driver_get_last_instruction(uint32_t *pc, uint64_t *dma_since) {
  *pc = s_last_pc;
  *dma_since = s_last_pc ? g_snes_dma_charged - s_last_dma : 0;
}

void snes_beam_frame_driver_set_last_instruction(uint32_t pc, uint64_t dma_since) {
  s_last_pc = pc;
  s_last_dma = g_snes_dma_charged - (pc ? dma_since : 0);
}
