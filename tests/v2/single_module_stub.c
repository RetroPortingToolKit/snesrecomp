/* Program-module registry for harnesses that link exactly one (unprefixed)
 * program and never switch modules: the active module is always the stock
 * one, so mod_hook.c / mod_operand.c see every registration as active.
 * Harnesses that switch modules link runner/src/program_module.c instead
 * (tests/v2/test_mod_site_guards.py). */
#include "program_module.h"

const char *snes_program_module_active_prefix(void) { return ""; }
int snes_program_module_add_select_listener(SnesProgramModuleListener listener) {
  (void)listener;
  return 1;
}
