/* $4212 at the access's own clock (SNESRECOMP_HBLANK_EXACT, _HVBJOY_EXACT)
 * and the DRAM refresh points (snes_next_refresh), on the real beam. The
 * access lead is the harness's fallback, 20 clocks. */
#define rtl_cpu_master_now harness_rtl_cpu_master_now
#define joypad_auto_read harness_joypad_auto_read
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#undef joypad_auto_read
#undef rtl_cpu_master_now
#include <assert.h>
#include <stdlib.h>

static uint64_t s_now;
uint64_t rtl_cpu_master_now(void) { return s_now; }

static uint8_t read_at(Snes *s, uint64_t now) { s_now = now; return snes_readReg(s, 0x4212); }

/* The automatic reads the beam walk performs (joypad_auto_read). */
static unsigned s_auto_reads;
void joypad_auto_read(struct Snes *snes) { (void)snes; ++s_auto_reads; }

/* Walk line 224 into line 225 (it starts at `line`) up to `to` clocks into it;
 * return how many automatic reads the walk latched. */
static unsigned walk_vblank(Snes *s, uint64_t line, uint64_t to) {
  s->vPos = 224; s->hPos = 0; s->beamMasterLast = line - 1364;
  s_auto_reads = 0;
  snes_sync_master_clock(s, line + to);
  return s_auto_reads;
}

int main(void) {
  setenv("SNESRECOMP_HBLANK_EXACT", "1", 1);
  setenv("SNESRECOMP_HVBJOY_EXACT", "1", 1);
  Snes s = {0};
  Dma dma = {0};
  s.dma = &dma;
  s.hdmaBeamOff = true;
  g_interp_apu_driving = 1;

  /* Bit 7 at the read's clock, 20 clocks past the instruction's start, while
   * the beam itself is still on line 224. */
  s.vPos = 224; s.hPos = 1300; s.beamMasterLast = 1000;
  assert((read_at(&s, 1000) & 0x80) == 0);       /* H 1320 of line 224 */
  assert((read_at(&s, 1050) & 0x80) == 0x80);    /* H 6 of line 225 */
  assert(s.vPos == 224 && s.hPos == 1300);       /* the beam did not move */

  /* Bit 0: the automatic read from the first clock 128 past a multiple of 256
   * and at least 3 after line 225 began, for 4352 clocks. */
  s.autoJoyRead = true;
  s.vPos = 225; s.hPos = 0; s.beamMasterLast = 256000;
  assert((read_at(&s, 256128 - 20 - 1) & 1) == 0);
  assert((read_at(&s, 256128 - 20) & 1) == 1);
  assert((read_at(&s, 256128 + 4351 - 20) & 1) == 1);
  assert((read_at(&s, 256128 + 4352 - 20) & 1) == 0);
  s.beamMasterLast = 256126;                     /* line 225 at 128 - 2: the next 128 */
  assert((read_at(&s, 256128 - 20) & 1) == 0);
  assert((read_at(&s, 256384 - 20) & 1) == 1);

  /* Bit 6 (H-blank) at the read's clock: from H 1096 (dot 274) to H 3 of the next line. */
  s.autoJoyRead = false;
  s.vPos = 10; s.hPos = 0; s.beamMasterLast = 8000;
  assert((read_at(&s, 8000 + 1095 - 20) & 0x40) == 0);
  assert((read_at(&s, 8000 + 1096 - 20) & 0x40) == 0x40);
  assert((read_at(&s, 8000 + 1363 - 20) & 0x40) == 0x40);
  assert((read_at(&s, 8000 + 1364 + 3 - 20) & 0x40) == 0x40);
  assert((read_at(&s, 8000 + 1364 + 4 - 20) & 0x40) == 0);
  /* Turned on ($4200 bit 0) after the read's decision point, 128 clocks past
   * its start: no read in this field, the bit stays 0. Before it: the read. */
  s.beamMasterLast = 256000;
  s.autoJoyEnableClock = 256128 + 128;
  assert((read_at(&s, 256128 + 1000) & 1) == 0);
  s.autoJoyEnableClock = 256128 + 127;
  assert((read_at(&s, 256128 + 1000) & 1) == 1);
  s.autoJoyEnableClock = 0;

  /* The same decision drives the read itself: the walk reads the pads once, at
   * the decision point (line 225 from 256000: H 256), and not at all in a
   * field whose read was turned on after it. */
  assert(walk_vblank(&s, 256000, 256) == 0);
  snes_sync_master_clock(&s, 256000 + 257);
  assert(s_auto_reads == 1);
  snes_sync_master_clock(&s, 256000 + 4000);
  assert(s_auto_reads == 1);
  s.autoJoyEnableClock = 256000 + 256;
  assert(walk_vblank(&s, 256000, 4000) == 0);
  s.autoJoyEnableClock = 256000 + 255;
  assert(walk_vblank(&s, 256000, 4000) == 1);
  s.autoJoyRead = false;
  assert(walk_vblank(&s, 256000, 4000) == 0);

  /* A $4200 write records its own clock: the CPU's plus the access lead
   * (the harness reports none, so the 20-clock fallback). */
  s.autoJoyEnableClock = 0;
  s.vPos = 224; s.hPos = 0; s.beamMasterLast = 256000 - 1364;
  s_now = 256000 + 235;
  snes_writeReg(&s, 0x4200, 0x01);
  assert(s.autoJoyRead && s.autoJoyEnableClock == 256000 + 255);
  snes_writeReg(&s, 0x4200, 0x01);              /* already on: unchanged */
  assert(s.autoJoyEnableClock == 256000 + 255);
  s_auto_reads = 0;
  snes_sync_master_clock(&s, 256000 + 4000);
  assert(s_auto_reads == 1);
  snes_writeReg(&s, 0x4200, 0x00);
  s_now = 256000 + 236;                          /* 20 later: 256, too late */
  snes_writeReg(&s, 0x4200, 0x01);
  assert(s.autoJoyEnableClock == 256000 + 256);
  assert(walk_vblank(&s, 256000, 4000) == 0);
  assert((read_at(&s, 256000 + 1000) & 1) == 0);

  /* After a reset, load or rollback the clock may run behind the recorded
   * enable: the rebase forgets it, and the read counts as on long since. */
  s.autoJoyEnableClock = 999999999;
  snes_rebase_master_clock(&s, 256000);
  assert(s.beamMasterLast == 256000 && s.autoJoyEnableClock == 0);
  s.vPos = 225; s.hPos = 0;
  assert((read_at(&s, 256128 + 1000) & 1) == 1);
  assert(walk_vblank(&s, 256000, 4000) == 1);
  s.autoJoyEnableClock = 0;

  /* Refresh points: H = 538 - (the line's start & 7). */
  s.vPos = 10; s.hPos = 0; s.beamMasterLast = 8000;          /* start & 7 = 0 */
  assert(snes_next_refresh(&s, 8000) == 8538);
  assert(snes_next_refresh(&s, 8538) == 8000 + 1364 + 538 - 4);
  s.beamMasterLast = 8004;                                   /* start & 7 = 4 */
  assert(snes_next_refresh(&s, 8004) == 8004 + 534);

  puts("$4212 at the access: vblank and auto-joypad edges, one read decision; refresh points PASS");
  return 0;
}
