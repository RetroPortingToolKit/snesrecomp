#ifndef SNESRECOMP_TIMING_HORIZON_H_
#define SNESRECOMP_TIMING_HORIZON_H_

/* Timing horizon: skip timing work that provably does nothing at this clock.
 *
 * Two switches. CMake SNESRECOMP_TIMING_HORIZON (default ON) compiles it in;
 * compiled out (=OFF), every helper here is exactly the reference call. When
 * it is compiled in, the runtime environment variable picks the mode:
 *   SNESRECOMP_TIMING_HORIZON=0       the reference path (the guards never
 *                                     match; slower than compiling it out);
 *   SNESRECOMP_TIMING_HORIZON=1/unset skip;
 *   SNESRECOMP_TIMING_HORIZON=verify  at every skip, run the reference anyway
 *                                     and abort with "[timing_horizon] VERIFY
 *                                     MISMATCH" if it changed anything.
 *
 * The state here is host accounting, never guest state: nothing in it is
 * saved, and every path that moves the guest clock or the refresh watermark
 * by other means clears it (see common_cpu_infra.c). */

#include <stdbool.h>
#include <stdint.h>
#include "cpu_state.h"
#include "common_cpu_infra.h"
#include "snes/snes.h"   /* SNESRECOMP_TIMING_HORIZON default, g_snes_hz */

enum { SNES_TIMING_HORIZON_OFF = 0, SNES_TIMING_HORIZON_ON = 1, SNES_TIMING_HORIZON_VERIFY = 2 };

/* Reads SNESRECOMP_TIMING_HORIZON (SnesInit). A host or test may override it
 * afterwards with snes_timing_horizon_set_mode. Both are no-ops when the
 * horizon is compiled out. */
void snes_timing_horizon_init(void);
void snes_timing_horizon_set_mode(int mode);
int snes_timing_horizon_mode(void);
/* The refresh rule (snes_refresh_at_beam) may have changed. */
void snes_refresh_rule_changed(void);

/* DRAM refresh accounting (common_cpu_infra.c). */
extern uint64_t g_refresh_charged_upto, g_refresh_phase, g_refresh_next, g_refresh_next_from;

#if SNESRECOMP_TIMING_HORIZON
extern uint8_t g_timing_horizon_mode;
/* The master clock the last refresh charge settled at under the rule in
 * force, or UINT64_MAX. A charge at exactly that clock changes nothing
 * (snes_next_refresh is strictly after its argument, and the phase remainder
 * is below one line), so it can be skipped. */
extern uint64_t g_refresh_settled_at;
void snes_refresh_settled_verify(void);

static inline bool snes_refresh_is_settled(void) {
  if (g_cpu.master_cycles != g_refresh_settled_at) return false;
  if (g_timing_horizon_mode == SNES_TIMING_HORIZON_VERIFY) snes_refresh_settled_verify();
  return true;
}

/* A charge at clock m crosses no refresh point (at-beam rule) and no whole
 * line of phase (phase rule): g_snes_hz.refresh is that bound, kept by the
 * refresh code and 0 when unknown or off. */
static inline bool snes_refresh_quiet(uint64_t m) {
  return m < g_snes_hz.refresh && m >= g_refresh_charged_upto;
}

/* What such a charge stores. The bound itself does not move: the at-beam
 * point stays, and watermark + one line - phase is unchanged. */
static inline void snes_refresh_advance_quiet(uint64_t m) {
  if (g_snes_hz.refresh_at_beam) g_refresh_next_from = m;
  else g_refresh_phase += m - g_refresh_charged_upto;
  g_refresh_charged_upto = m;
  g_refresh_settled_at = m;
}
#else
static inline bool snes_refresh_is_settled(void) { return false; }
#endif

/* snes_refresh_charge, unless the refresh is already settled at this clock:
 * after an interpreted opcode, or after the block's own WatchdogCheck. */
static inline void snes_refresh_charge_unless_settled(void) {
  if (!snes_refresh_is_settled()) snes_refresh_charge();
}

#endif  /* SNESRECOMP_TIMING_HORIZON_H_ */
