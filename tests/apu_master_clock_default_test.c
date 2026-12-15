/* The master-clock APU timeline is the runtime default; the env var
 * SNESRECOMP_APU_MASTER_CLOCK=0 and RtlApuUseMasterClock(false, ...) select
 * the frame-quantized model. The default is decided once, on the first query,
 * so each case runs in its own process: argv[1] names it. */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../runner/src/common_rtl.c"

/* The fork's timing horizon hears refresh-rule changes; not linked here. */
void snes_refresh_rule_changed(void) {}

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "";
  if (!strcmp(mode, "default")) {
    unsetenv("SNESRECOMP_APU_MASTER_CLOCK");
    assert(rtl_apu_master_clock());
  } else if (!strcmp(mode, "env0")) {
    setenv("SNESRECOMP_APU_MASTER_CLOCK", "0", 1);
    assert(!rtl_apu_master_clock());
  } else if (!strcmp(mode, "env1") || !strcmp(mode, "envempty")) {
    setenv("SNESRECOMP_APU_MASTER_CLOCK", mode[3] == '1' ? "1" : "", 1);
    assert(rtl_apu_master_clock());
  } else if (!strcmp(mode, "api_false")) {
    unsetenv("SNESRECOMP_APU_MASTER_CLOCK");
    RtlApuUseMasterClock(false, 0);          /* the first call into the runtime */
    assert(!rtl_apu_master_clock());
    RtlApuUseMasterClock(true, 0);
    assert(rtl_apu_master_clock());
  } else if (!strcmp(mode, "api_over_env")) {
    setenv("SNESRECOMP_APU_MASTER_CLOCK", "0", 1);
    RtlApuUseMasterClock(true, 0);
    assert(rtl_apu_master_clock());
  } else {
    fprintf(stderr, "unknown mode %s\n", mode);
    return 2;
  }
  printf("apu master clock default: %s PASS\n", mode);
  return 0;
}
