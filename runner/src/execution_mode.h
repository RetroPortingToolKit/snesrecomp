#ifndef SNESRECOMP_EXECUTION_MODE_H
#define SNESRECOMP_EXECUTION_MODE_H

#include <stdbool.h>

/*
 * The build fixes the execution path: hle (default), lle (reference), or
 * qa-stop (native with an explicit stop on an unsupported operation).
 * Every player build links the counted interpreter and continues on a miss.
 * LLE stays buildable as its own named build; it is not a runtime switch.
 */
typedef enum SnesrecompExecutionMode {
  /* Force the faithful floor. No promoted replacement runs. */
  SNESRECOMP_EXECUTION_MODE_OFF = 0,
  /* Promoted fast paths run; an unsupported case falls back loudly. */
  SNESRECOMP_EXECUTION_MODE_ON = 1,
  /* Legacy source/ABI value. The named qa-stop build owns stopping policy. */
  SNESRECOMP_EXECUTION_MODE_FORCE = 2,
  /* Run optimized and faithful from the same input, publish the FAITHFUL
   * result, and count/stop on mismatch. */
  SNESRECOMP_EXECUTION_MODE_VERIFY = 3,
  /* Use a promoted backend when its host requirements are met, else report
   * why and use the floor. */
  SNESRECOMP_EXECUTION_MODE_AUTO = 4,
} SnesrecompExecutionMode;

/* Legacy spellings kept so existing callers and docs that say "lle"/"hle"
 * keep working: lle is the floor (off), hle is promoted-with-fallback (on). */
#define SNESRECOMP_EXECUTION_MODE_LLE SNESRECOMP_EXECUTION_MODE_OFF
#define SNESRECOMP_EXECUTION_MODE_HLE SNESRECOMP_EXECUTION_MODE_ON

/*
 * Read the process's compiled path. The argument remains for source
 * compatibility and cannot override the engine's selection. Prints the
 * build/profile identity on first use. Obsolete runtime overrides fail
 * loudly so an old comparison command cannot run native on both sides.
 */
SnesrecompExecutionMode snesrecomp_execution_mode(
    SnesrecompExecutionMode default_mode);

/*
 * Set by SNESRECOMP_ENGINE_PATH in the engine, never by a title's frame loop.
 */
#ifndef SNESRECOMP_EXECUTION_DEFAULT_MODE
#define SNESRECOMP_EXECUTION_DEFAULT_MODE SNESRECOMP_EXECUTION_MODE_ON
#endif
static inline SnesrecompExecutionMode snesrecomp_execution_policy(void) {
  return snesrecomp_execution_mode(SNESRECOMP_EXECUTION_DEFAULT_MODE);
}

/* Display name for an existing source/ABI value. */
const char *snesrecomp_execution_mode_name(SnesrecompExecutionMode mode);

/* True when a promoted replacement may run at all. False for OFF — and note
 * VERIFY is true here: verify RUNS the replacement, it just does not publish
 * its result. Callers deciding "may I execute the fast path" want this. */
bool snesrecomp_execution_optimized_allowed(SnesrecompExecutionMode mode);

/* True when the faithful result is the one that must be published. OFF and
 * VERIFY both publish the floor. Callers deciding "whose answer ships" want
 * this, and it is the guard that keeps VERIFY from changing behavior. */
bool snesrecomp_execution_publishes_floor(SnesrecompExecutionMode mode);

/* True only in the named qa-stop build, independent of a caller's mode. */
bool snesrecomp_execution_fallback_is_failure(SnesrecompExecutionMode mode);

/*
 * Register an optimized replacement that exists in this build.
 *
 * Call once per replacement during startup, BEFORE the first policy query.
 * `name` should be stable and greppable (e.g. "apu.brr_shadow").
 */
void snesrecomp_execution_register_optimization(const char *name);

/* Explicitly registered services; compiled CPU/device paths have their own counters. */
unsigned snesrecomp_execution_optimization_count(void);

/*
 * Record that a promoted path could not handle an input and the floor ran
 * instead. `what` names the subsystem/entry (stable, greppable). Never let a
 * miss be silent — PRINCIPLES.md "HLE Dispatch Is an Allowlist — Make Misses
 * Loud". Returns the running total for that call site's convenience.
 */
unsigned snesrecomp_execution_note_fallback(const char *what);

/* Total loud fallbacks recorded this process. 0 with mode ON is the steady
 * state worth asserting in a gate run. */
unsigned snesrecomp_execution_fallback_count(void);

#endif
