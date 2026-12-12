#include "native_pace_mod.h"
#include "beam_frame_driver.h"
#include "mod_runtime.h"
#include <stdio.h>
#include <stdlib.h>

#define NATIVE_PACE_PACKAGE "snes.enhancement.native-pace"
/* One field: a load that spans several still finishes in fewer. */
#define NATIVE_PACE_DEFAULT_LINES 262u

static void report(void) {
  SnesNativePaceStats s;
  snes_beam_frame_driver_native_pace_stats(&s);
  if (s.fields)
    fprintf(stderr, "[native_pace] %llu of %llu fields held, %llu to the limit, %.1f lines not counted\n",
            (unsigned long long)s.held, (unsigned long long)s.fields, (unsigned long long)s.limit_reached,
            (double)s.uncounted_clocks / 1364.0);
}

static void off(void) { snes_beam_frame_driver_set_native_pace(false, 0); }

static void on(void) {
  char lines[16];
  unsigned long limit = NATIVE_PACE_DEFAULT_LINES;
  if (snes_mod_runtime_feature_option_value_c(NATIVE_PACE_PACKAGE, "native_pace", "limit_lines", lines, sizeof(lines)))
    limit = strtoul(lines, NULL, 10);
  snes_beam_frame_driver_set_native_pace(true, (uint32_t)limit);
}

void snes_native_pace_mod_register(void) {
  static bool registered;
  if (registered) return;
  registered = true;
  atexit(report);
  (void)snes_mod_register_reset_callback(off);
  (void)snes_mod_register_activation_plugin(NATIVE_PACE_PACKAGE, on);
}
