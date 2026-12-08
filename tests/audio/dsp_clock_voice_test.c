/* Per-clock S-DSP voice state that a reference emulator compares: what a voice holds before its first key-on. */
#include <stdio.h>
#include <stdlib.h>
#include "snes/dsp.h"
int snes_frame_counter;
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}

int main(void) {
  uint8_t *ram = calloc(65536, 1);
  Dsp *dsp = ram ? dsp_init(ram) : NULL;
  if (!dsp) { fputs("allocation failed\n", stderr); return 1; }
  dsp_reset(dsp);
  /* Before any key-on a voice's BRR offset is 1, the value a key-on sets. */
  for (int v = 0; v < 8; v++) {
    if (dsp->clk.v[v].brrOff != 1) {
      fprintf(stderr, "voice %d: BRR offset %u after reset, want 1\n", v, dsp->clk.v[v].brrOff);
      return 1;
    }
  }
  /* A silent voice that is never keyed on keeps it. */
  for (int i = 0; i < 32 * 64; i++) dsp_clock(dsp);
  for (int v = 0; v < 8; v++) {
    if (dsp->clk.v[v].brrOff != 1) {
      fprintf(stderr, "voice %d: BRR offset %u after 64 samples without key-on, want 1\n", v, dsp->clk.v[v].brrOff);
      return 1;
    }
  }
  dsp_free(dsp);
  free(ram);
  puts("per-clock DSP voice state PASS");
  return 0;
}
