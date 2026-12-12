#include "execution_mode.h"

#include <stdio.h>
#include <stdlib.h>

#ifndef SNESRECOMP_ENGINE_PATH
#define SNESRECOMP_ENGINE_PATH "hle"
#endif
#ifndef SNESRECOMP_BUILD_PROFILE
#define SNESRECOMP_BUILD_PROFILE "unspecified"
#endif
#ifndef SNESRECOMP_DEBUG_RINGS
#define SNESRECOMP_DEBUG_RINGS 0
#endif
#ifndef SNESRECOMP_QA_STOP_ON_MISS
#define SNESRECOMP_QA_STOP_ON_MISS 0
#endif

const char *snesrecomp_execution_mode_name(SnesrecompExecutionMode mode) {
  switch (mode) {
    case SNESRECOMP_EXECUTION_MODE_OFF:    return "off";
    case SNESRECOMP_EXECUTION_MODE_ON:     return "on";
    case SNESRECOMP_EXECUTION_MODE_FORCE:  return "qa-stop";
    case SNESRECOMP_EXECUTION_MODE_VERIFY: return "verify";
    case SNESRECOMP_EXECUTION_MODE_AUTO:   return "auto";
  }
  return "off";
}

bool snesrecomp_execution_optimized_allowed(SnesrecompExecutionMode mode) {
  /* VERIFY runs the replacement — it just does not publish its result. */
  return mode != SNESRECOMP_EXECUTION_MODE_OFF;
}

bool snesrecomp_execution_publishes_floor(SnesrecompExecutionMode mode) {
  return mode == SNESRECOMP_EXECUTION_MODE_OFF ||
         mode == SNESRECOMP_EXECUTION_MODE_VERIFY;
}

bool snesrecomp_execution_fallback_is_failure(SnesrecompExecutionMode mode) {
  (void)mode;
  return SNESRECOMP_QA_STOP_ON_MISS != 0;
}

/* Registered optimized replacements. Names are borrowed, not copied — call
 * sites pass string literals. */
enum { kMaxOptimizations = 32 };
static const char *s_optimizations[kMaxOptimizations];
static unsigned s_optimization_count;

void snesrecomp_execution_register_optimization(const char *name) {
  if (!name || !name[0])
    return;
  if (s_optimization_count < kMaxOptimizations)
    s_optimizations[s_optimization_count] = name;
  s_optimization_count++;
  fprintf(stderr, "[execution_mode] registered optimization: %s\n", name);
}

unsigned snesrecomp_execution_optimization_count(void) {
  return s_optimization_count;
}

static unsigned s_fallbacks;

unsigned snesrecomp_execution_note_fallback(const char *what) {
  /* Callers report on the committed timeline; speculative/rollback work
   * must not re-count a service transition already visible to the player. */
  s_fallbacks++;
  /* Loud, but not unbounded: the first few name themselves, then the running
   * total is what matters. A miss storm must not become the log. */
  if (s_fallbacks <= 8u || (s_fallbacks % 256u) == 0u) {
    fprintf(stderr, "[execution_mode] FALLBACK to floor: %s (total %u)\n",
            what ? what : "(unnamed)", s_fallbacks);
  }
#if SNESRECOMP_QA_STOP_ON_MISS
  fprintf(stderr, "[execution_mode] qa-stop: unsupported native operation\n");
  exit(2);
#endif
  return s_fallbacks;
}

unsigned snesrecomp_execution_fallback_count(void) { return s_fallbacks; }

SnesrecompExecutionMode snesrecomp_execution_mode(
    SnesrecompExecutionMode default_mode) {
  static int resolved = 0;
  const SnesrecompExecutionMode mode = SNESRECOMP_EXECUTION_DEFAULT_MODE;
  (void)default_mode;
  if (resolved)
    return mode;

  /* SNESRECOMP_EXECUTION_MODE: retired; any non-empty value makes startup exit with an error (choose the engine path at build time). */
  const char *value = getenv("SNESRECOMP_EXECUTION_MODE");
  /* SNESRECOMP_FORCE_FLOOR: retired; any value not starting with 0 makes startup exit with
   * an error (build the LLE engine path instead). */
  const char *floor_env = getenv("SNESRECOMP_FORCE_FLOOR");
  if ((value && value[0]) ||
      (floor_env && floor_env[0] && floor_env[0] != '0')) {
    fprintf(stderr, "[execution_mode] runtime execution overrides are retired; "
                    "build SNESRECOMP_ENGINE_PATH=lle or qa-stop explicitly\n");
    exit(2);
  }

  fprintf(stderr,
          "[execution_mode] path=%s build_profile=%s debug_rings=%d "
          "interpreter_fallback=linked optimized=%s publishes=%s registered=%u\n",
          SNESRECOMP_ENGINE_PATH, SNESRECOMP_BUILD_PROFILE,
          SNESRECOMP_DEBUG_RINGS,
          snesrecomp_execution_optimized_allowed(mode) ? "allowed" : "blocked",
          snesrecomp_execution_publishes_floor(mode) ? "floor" : "optimized",
          s_optimization_count);
  if (s_optimization_count) {
    unsigned i;
    const unsigned shown = s_optimization_count < kMaxOptimizations
                               ? s_optimization_count
                               : kMaxOptimizations;
    for (i = 0; i < shown; i++)
      fprintf(stderr, "[execution_mode]   optimization[%u]=%s\n", i,
              s_optimizations[i]);
  }

  resolved = 1;
  return mode;
}
