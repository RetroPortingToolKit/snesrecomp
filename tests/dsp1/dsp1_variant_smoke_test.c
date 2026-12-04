/* Runs user-supplied DSP-2/3/4 firmware on the low-level core and checks that
 * the chip reaches its idle handshake. Firmware is never bundled: each chip is
 * tested only when SNESRECOMP_DSP2_ROM / _DSP3_ROM / _DSP4_ROM names a file. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "cart.h"
#include "dsp1.h"

enum { kRqm = 0x80 };

int main(void) {
  int tested = 0, fails = 0;
  for (int v = NEC_DSP_2; v <= NEC_DSP_4; v++) {
    char env[32];
    snprintf(env, sizeof env, "SNESRECOMP_DSP%d_ROM", v);
    const char *path = getenv(env);
    if (!path || !path[0]) {
      printf("dsp1_variant_smoke_test: SKIP DSP-%d (%s is unset)\n", v, env);
      continue;
    }
    tested++;
    Dsp1 *d = dsp1_create();
    if (!d) return 2;
    if (!dsp1_load_variant_firmware(d, v, NULL)) {
      fprintf(stderr, "FAIL: DSP-%d firmware did not load\n", v);
      fails++;
      dsp1_destroy(d);
      continue;
    }
    dsp1_reset(d);
    uint64_t clock = 0;
    int ready = 0;
    for (unsigned i = 0; i < 100000 && !ready; i++) {
      clock += 128;
      dsp1_sync(d, clock);
      ready = (dsp1_read(d, 1) & kRqm) != 0;
    }
    /* The idle handshake persists with no host traffic. */
    for (unsigned i = 0; i < 1000 && ready; i++) {
      clock += 128;
      dsp1_sync(d, clock);
      ready = (dsp1_read(d, 1) & kRqm) != 0;
    }
    if (!ready || dsp1_instructions_executed(d) == 0 || dsp1_hle_active(d)) {
      fprintf(stderr, "FAIL: DSP-%d did not reach its idle handshake\n", v);
      fails++;
    } else {
      printf("dsp1_variant_smoke_test: DSP-%d ready after %llu instructions\n",
             v, (unsigned long long)dsp1_instructions_executed(d));
    }
    dsp1_destroy(d);
  }
  if (fails) return 1;
  if (!tested) {
    puts("dsp1_variant_smoke_test: SKIP (no DSP-2/3/4 firmware variables set)");
    return 0;
  }
  puts("dsp1_variant_smoke_test: PASS");
  return 0;
}
