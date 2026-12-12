#ifndef SNESRECOMP_BEAM_FRAME_DRIVER_H
#define SNESRECOMP_BEAM_FRAME_DRIVER_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Beam-aligned frame driver for whole-program LLE ports.
 *
 * One host frame is one PPU field, cut where hardware raises NMI: the beam's
 * vblank edge (V=225). The CPU half runs the guest against the real beam,
 * taking every interrupt where it latches -- raster H/V matches and a
 * coprocessor holding the IRQ line (SuperFX, Cx4, SA-1) -- and lets hardware
 * time pass while the guest is parked, so the beam, APU and coprocessors get
 * the whole field. The render half rasterizes that field from the raster
 * complete picture journal (ppu.c). Real HDMA and PPU line/status work run
 * only on the CPU beam; rendering cannot consume channels or guest ports.
 *
 * new_project scaffolds call these from src/game_rtl.c; a title replaces
 * them only when it needs something they do not do (see
 * docs/FRAME_MODEL_HOSTS.md). */

void snes_beam_frame_driver_run_frame(void);
void snes_beam_frame_driver_draw_ppu_frame(void);
/* Observe the display state that actually produced each visible line, after
 * replaying the preceding line's captured effects. The PPU is read-only and the
 * callback must not advance the machine or change guest memory/registers.
 * `line` is 1..224, corresponding to output row line-1. No observer is kept
 * between calls; the regular draw entry point is identical to passing NULL. */
struct Ppu;
typedef void SnesBeamRasterObserver(const struct Ppu *ppu, unsigned line, void *context);
void snes_beam_frame_driver_draw_ppu_frame_observed(
    SnesBeamRasterObserver *observer, void *context);
/* MesenCE's interrupt and field rules (SNESRECOMP_BEAM_EXACT; default: on
 * with the master-clock APU timeline, RtlApuUseMasterClock). With them
 * snes_beam_frame_driver_run_frame
 *  - charges the interrupt sequence: 8 cycles (7 in emulation mode), each
 *    priced by the region it accesses (cpu_interrupt_entry_clocks), and a
 *    DRAM refresh point inside it stalls it;
 *  - takes the field's NMI after the first instruction that starts a cycle
 *    from V=225 H=6 on (snes/last_cycle.h), not after the first to end past
 *    V=225;
 *  - fires an NMI that is enabled inside vblank (the RDNMI flag still set)
 *    after the next instruction, in that field, not a field later;
 *  - runs the CPU in slices that end at each DRAM refresh point
 *    (snes_refresh_at_beam), so each stall falls between the right
 *    instructions, and keeps the beam where the CPU is after each slice. */
bool snes_beam_frame_driver_exact(void);

/* Late-NMI event stop (opt-in; SNESRECOMP_LATE_NMI_EVENT overrides either
 * way). While an NMI enabled inside vblank could still fire, the exact rules
 * run one instruction per slice to find the instruction that enables it, so
 * compiled code yields at once and the rest of vblank runs interpreted. With
 * this on, the $4200 write that raises NMITIMEN.7 (the only CPU action that
 * can fire it) ends the slice at the next instruction boundary instead, the
 * NMI follows one instruction later as before, and the slices between run
 * compiled. */
void snes_beam_frame_driver_set_late_nmi_event(bool on);

/* Native Pace: lag-frame removal, opt-in (docs/NATIVE_PACE.md). When the
 * field reaches the end of its last visible line (256 clocks before V=225)
 * with the main loop still running, the beam and the APU stop there while the CPU runs on to its wait, then the NMI
 * comes; the extra time is not counted. Changes game timing on purpose.
 *
 * SNESRECOMP_NATIVE_PACE overrides the host either way ('0' too). Without it,
 * set_native_pace(true) turns it on unless set_native_pace_replay(true) says an
 * input replay is running (a recording made without it must replay without
 * it). Forced off for SA-1, Super FX and Cx4 carts, netplay, an armed rollback
 * probe, the compiled-code oracle and the frame-quantized APU timeline.
 * SNESRECOMP_NATIVE_PACE_CAP: the most lines one hold runs (default 262).
 * SNESRECOMP_NATIVE_PACE_STAT=1: a stderr line per 60 fields. */
void snes_beam_frame_driver_set_native_pace(bool on);
void snes_beam_frame_driver_set_native_pace_replay(bool replay);
/* The port's own "main loop is at its wait" signal, either or both, checked
 * between slices (at least once a line during a hold):
 *  - WRAM byte at `wram_offset` ($0000-$1FFFF): (byte & mask) == value.
 *    mask 0 removes it.
 *  - the resume PC within [lo, hi] (24-bit). lo > hi, or both 0, removes it.
 * With a signal declared, a field whose main loop already signals its wait is
 * never held, so a wait loop that keeps writing (a random-number spin) is
 * recognised. A quiescent poll or a WAI still ends a hold. */
void snes_beam_frame_driver_set_native_pace_wait_flag(uint32_t wram_offset, uint8_t mask, uint8_t value);
void snes_beam_frame_driver_set_native_pace_wait_pc(uint32_t lo, uint32_t hi);
/* Whether the next field may be held (the settings above, after the forced-off
 * cases). */
bool snes_beam_frame_driver_native_pace_active(void);

/* Field-end load (SNESRECOMP_LAGSTAT=1, or a file path): a line per 60 fields
 * counting the fields that ended with the CPU still running guest code. */

/* Host hooks for the exact rules, all optional: instrumentation and host
 * features, never needed for correctness. */
typedef struct SnesBeamFrameHooks {
  /* A field begins; `frame_end` is its V=225 (master clock). */
  void (*frame_start)(uint64_t frame_end, bool booting);
  /* An interrupt is about to be taken: its return frame is not pushed yet. */
  void (*interrupt_entry)(bool nmi);
  /* An NMI was taken: frame pushed, sequence charged, handler not yet run. */
  void (*nmi_taken)(void);
  /* The field's NMI is due at its start. True: the host took it itself (a
   * machine loaded inside its NMI handler resumes that handler instead). */
  bool (*field_nmi)(uint64_t frame_end);
  /* A CPU slice ended (refresh charged). True: the host took the slice's time
   * back, so it does not count against the field's slice budget. */
  bool (*slice_end)(void);
} SnesBeamFrameHooks;
void snes_beam_frame_driver_set_hooks(const SnesBeamFrameHooks *hooks);
/* The slice's deadline and its first stop that is not a DRAM refresh (0: no
 * slice runs), for host code that must not run past either. */
void snes_beam_frame_driver_deadlines(uint64_t *deadline, uint64_t *hard);
/* The last instruction the current slice started (0: none yet). */
uint32_t snes_beam_frame_driver_last_pc(void);

/* Forget the booted machine: the next frame starts from the reset vector. */
void snes_beam_frame_driver_reset(void);

/* Execution position is host state, separate from the Snes device blob. */
void snes_beam_frame_driver_get_position(uint32_t *pc, bool *wai);
void snes_beam_frame_driver_set_position(uint32_t pc, bool wai);
/* The clocks a halted WAI resumes from (beam_frame_driver.c, wai_wake): the
 * master clock the WAI completed at and the clock the waking IRQ matched,
 * both 0 when unknown or not halted. Part of the saved state: the resume clock
 * is a function of them. set_position clears them; set after it. */
void snes_beam_frame_driver_get_wai_clocks(uint64_t *done, uint64_t *rise);
void snes_beam_frame_driver_set_wai_clocks(uint64_t done, uint64_t rise);
/* The last instruction the current slice started (0: none) and the DMA
 * clocks charged since it started (0 with no instruction). Part of the saved
 * state: an interrupt taken before the next instruction is timed from them,
 * so a rollback that left them behind resumed a few clocks off. */
void snes_beam_frame_driver_get_last_instruction(uint32_t *pc, uint64_t *dma_since);
void snes_beam_frame_driver_set_last_instruction(uint32_t pc, uint64_t dma_since);
struct SaveLoadInfo;
/* Wire all of these hooks into a whole-program host's RtlGameInfo. The
 * guarded, build-specific chunk includes CPU registers/clocks and bridge
 * scheduling context; older device-only snapshots are safely rejected. */
void snes_beam_frame_driver_state_save(struct SaveLoadInfo *sli);
void snes_beam_frame_driver_state_load(struct SaveLoadInfo *sli, uint32_t version);
void snes_beam_frame_driver_state_loaded(uint32_t version);
const char *snes_beam_frame_driver_state_identity(void);
bool snes_beam_frame_driver_state_preflight(const void *data, size_t size);

/* Identity strings must remain alive for the application's lifetime. Titles
 * without extra CPU hooks share scheduling and snapshot wiring too. */
struct RtlGameInfo;
const struct RtlGameInfo *snes_beam_frame_driver_game_info(
    const char *title, const char *save_name_prefix);

#endif /* SNESRECOMP_BEAM_FRAME_DRIVER_H */
