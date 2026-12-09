/* ROM-free catalog fixtures register no compiled program. The real selector
 * and native-plan fingerprint are exercised by tests/v2/test_source_selection. */
#include "program_sources.h"

extern "C" const char *snes_program_sources_fingerprint(void) { return ""; }
