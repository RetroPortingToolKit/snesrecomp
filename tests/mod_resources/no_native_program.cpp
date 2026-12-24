/* ROM-free catalog fixtures register no compiled program. The real selector
 * and native-plan fingerprint are exercised by tests/v2/test_source_selection. */
#include "program_sources.h"

extern "C" const char *snes_program_sources_fingerprint(void) { return ""; }

#include "mod_group.h"
/* No feature groups in catalog-only fixtures (mod_group.c and its decisions
 * are exercised by tests/v2/test_mod_groups.py). Every entry mod_runtime.cpp
 * uses. */
extern "C" void snes_mod_group_reset(void) {}
extern "C" void snes_mod_group_defer(bool defer) { (void)defer; }
