/* Current-build per-clock DSP save/load must resume the same simulation. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "snes/dsp.h"
#include "execution_mode.h"
int snes_frame_counter;
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}

typedef struct {
  SaveLoadInfo base;
  unsigned char data[sizeof(Dsp) * 2];
  size_t position;
  int loading;
} Snapshot;
static void transfer(SaveLoadInfo *info, void *data, size_t size) {
  Snapshot *s = (Snapshot *)info;
  assert(s->position + size <= sizeof(s->data));
  if (s->loading) memcpy(data, s->data + s->position, size);
  else memcpy(s->data + s->position, data, size);
  s->position += size;
}

static void capture(Snapshot *s, Dsp *dsp) {
  s->base.func = transfer; s->position = 0; s->loading = 0;
  dsp_saveload(dsp, &s->base);
}
static void restore(Snapshot *s, Dsp *dsp) {
  s->position = 0; s->loading = 1;
  dsp_saveload(dsp, &s->base);
}

static Dsp *live_setup(uint8_t *ram, uint8_t first, uint8_t second) {
  memset(ram, 0, 65536);
  ram[0x2001] = ram[0x2003] = 0x21;
  ram[0x2100] = 0x74; memset(ram + 0x2101, 0x77, 8);
  ram[0x2107] = first; ram[0x2108] = second;
  ram[0x2109] = 0x73; memset(ram + 0x210a, 0x55, 8);
  Dsp *dsp = dsp_init(ram); assert(dsp); dsp_reset(dsp);
  dsp_write(dsp, 0x6c, 0x20); dsp_write(dsp, 0x5d, 0x20);
  dsp_write(dsp, 0x00, 127); dsp_write(dsp, 0x01, 127);
  dsp_write(dsp, 0x0c, 127); dsp_write(dsp, 0x1c, 127);
  dsp_write(dsp, 0x03, 0x10); dsp_write(dsp, 0x05, 0); dsp_write(dsp, 0x07, 0x7f);
  dsp_write(dsp, 0x4c, 1);
  for (unsigned i = 0; i < 8; ++i) dsp_cycle(dsp);
  assert(dsp->channel[0].pitchCounter == 0x1000 && dsp->channel[0].gain);
  return dsp;
}
static void live_refresh(void) {
  if (dsp_perClock()) return;
  uint8_t *ram = malloc(65536), *new_ram = malloc(65536), *ref_ram = malloc(65536);
  Snapshot *saved = calloc(1, sizeof(*saved)); assert(ram && new_ram && ref_ram && saved);
  Dsp *dsp = live_setup(ram, 0x77, 0x77);
  Dsp *expected = live_setup(new_ram, 0x12, 0x34);
  Dsp *reference = dsp_init(ref_ram); assert(reference);
  capture(saved, dsp); restore(saved, reference); memcpy(ref_ram, ram, 65536);
  int16_t prefix[15], played[16];
  memcpy(prefix, dsp->channel[0].decodeBuffer, sizeof(prefix));
  memcpy(played, dsp->sampleBuffer, sizeof(played));
  const uint64_t count = dsp_liveRefreshes(), clocks = dsp_referenceClocks();
  const unsigned fallbacks = snesrecomp_execution_fallback_count();
  ram[0x2107] = ref_ram[0x2107] = 0x12;
  ram[0x2108] = ref_ram[0x2108] = 0x34;
  dsp_cycle(dsp); dsp_cycle(expected);
  assert(!dsp_usesClock(dsp) && dsp_liveRefreshes() == count + 1);
  assert(dsp_referenceClocks() == clocks && snesrecomp_execution_fallback_count() == fallbacks);
  assert(!memcmp(prefix, dsp->channel[0].decodeBuffer, sizeof(prefix)));
  assert(!memcmp(played, dsp->sampleBuffer, sizeof(played)));
  assert(!memcmp(dsp->channel[0].decodeBuffer, expected->channel[0].decodeBuffer, sizeof(dsp->channel[0].decodeBuffer)));
  assert(dsp->channel[0].old == dsp->channel[0].decodeBuffer[18]);
  assert(dsp->channel[0].older == dsp->channel[0].decodeBuffer[17]);
  /* Cheap same-state reference check: import the unchanged prefix; its step 4
   * on the sixth sample fetches/decodes the changed group (3) from live RAM
   * into ring slots 4..7 (import continues native output, so it runs in
   * native's interpolation frame, not the key-on-aligned one). */
  dsp_test_forceFallback(reference, 0);
  for (unsigned i = 0; i < 6; ++i) dsp_cycle(reference);
  for (unsigned i = 0; i < 4; ++i)
    assert(reference->clk.v[0].buf[4 + i] == dsp->channel[0].decodeBuffer[15 + i] * 2);
  for (unsigned i = 0; i < 7; ++i) { dsp_cycle(dsp); dsp_cycle(expected); }
  assert(dsp_available(dsp) == dsp_available(expected));
  assert(!memcmp(dsp->sampleBuffer, expected->sampleBuffer, dsp_available(dsp) * 2 * sizeof(int16_t)));
  /* Loading a pre-event state must not hide a DIFFERENT committed change
   * at the same sample index. Suppressed executions still count nothing. */
  const uint64_t replay_count = dsp_liveRefreshes();
  restore(saved, dsp); memcpy(ram, ref_ram, 65536);
  ram[0x2107] = 0x56; ram[0x2108] = 0x78;
  dsp_cycle(dsp);
  assert(dsp_liveRefreshes() == replay_count + 1);
  restore(saved, dsp); memcpy(ram, ref_ram, 65536);
  ram[0x2107] = 0x56; ram[0x2108] = 0x78;
  dsp_set_output_suppressed(dsp, true); dsp_cycle(dsp);
  assert(dsp_liveRefreshes() == replay_count + 1);
  dsp_set_output_suppressed(dsp, false);
  assert(dsp_liveRefreshes() == replay_count + 1);
  dsp_free(dsp); dsp_free(expected); dsp_free(reference);
  /* Groups the hardware fetched on earlier samples keep their old bytes: one
   * sample after the key-on delay it holds groups 0-2 (dsp_clock.c step3c). */
  dsp = live_setup(ram, 0x77, 0x77); expected = live_setup(new_ram, 0x77, 0x77);
  assert(dsp_brr_groups_fetched(dsp->channel[0].pitchCounter, dsp->channel[0].lastPitch) == 3);
  int16_t fetched[19]; memcpy(fetched, dsp->channel[0].decodeBuffer, sizeof(fetched));
  ram[0x2103] = 0x12; ram[0x2106] = 0x34;
  const uint64_t fetched_count = dsp_liveRefreshes();
  dsp_cycle(dsp); dsp_cycle(expected);
  assert(!dsp_usesClock(dsp) && dsp_liveRefreshes() == fetched_count + 1);
  assert(!memcmp(fetched, dsp->channel[0].decodeBuffer, sizeof(fetched)));
  for (unsigned i = 0; i < 7; ++i) { dsp_cycle(dsp); dsp_cycle(expected); }
  assert(!memcmp(dsp->sampleBuffer, expected->sampleBuffer, dsp_available(dsp) * 2 * sizeof(int16_t)));
  dsp_free(dsp); dsp_free(expected);
  /* All four groups already read: even a changed header is provenance only. */
  dsp = live_setup(ram, 0x77, 0x77); expected = live_setup(new_ram, 0x77, 0x77);
  for (unsigned i = 0; i < 10; ++i) { dsp_cycle(dsp); dsp_cycle(expected); }
  assert(dsp_brr_groups_fetched(dsp->channel[0].pitchCounter, dsp->channel[0].lastPitch) == 4);
  int16_t history[19]; memcpy(history, dsp->channel[0].decodeBuffer, sizeof(history));
  ram[0x2100] |= 1; ram[0x2103] ^= 0x55;
  const uint64_t read_count = dsp_liveRefreshes();
  for (unsigned i = 0; i < 4; ++i) { dsp_cycle(dsp); dsp_cycle(expected); }
  assert(!dsp_usesClock(dsp) && dsp_liveRefreshes() == read_count + 1);
  assert(!memcmp(history, dsp->channel[0].decodeBuffer, sizeof(history)));
  assert(dsp->channel[0].previousFlags == 0 && !dsp->endPending[0]);
  assert(dsp->coverage.brr[0][0] == ram[0x2100]);
  assert(!memcmp(dsp->sampleBuffer, expected->sampleBuffer, dsp_available(dsp) * 2 * sizeof(int16_t)));
  dsp_free(dsp); dsp_free(expected);
  /* A live END on an unread group is latched and releases at the block end. */
  dsp = live_setup(ram, 0x77, 0x77); dsp_write(dsp, 0x7c, 0); ram[0x2100] |= 1;
  const uint64_t end_count = dsp_liveRefreshes(), end_clocks = dsp_referenceClocks();
  dsp_cycle(dsp);
  assert(dsp->channel[0].previousFlags == 1 && dsp->endPending[0]);
  assert(dsp_liveRefreshes() == end_count + 1 && !dsp_usesClock(dsp));
  for (unsigned i = 0; i < 20; ++i) dsp_cycle(dsp);
  assert(dsp->channel[0].adsrState == 4 && dsp->channel[0].gain == 0);
  assert(dsp->ram[0x7c] & 1); assert(dsp_referenceClocks() == end_clocks);
  dsp_free(dsp); free(saved); free(ram); free(new_ram); free(ref_ram);
}

/* Observe the real reference step 4, never the native/import group formula.
 * Its ring retains only twelve samples, so keep the four actual fetches of
 * this block in the fixture before an old group rotates out. */
typedef struct {
  Dsp *native, *reference;
  uint8_t *ram, *ref_ram;
  unsigned voice, seen;
  int16_t fetched[4][4], native_samples[16];
  uint8_t flags;
  uint16_t next;
} BrrSweep;

static void sweep_clocks(BrrSweep *s) {
  for (unsigned i = 0; i < 32; ++i) {
    DspClockVoice *v = &s->reference->clk.v[s->voice];
    const unsigned step = s->reference->clk.step;
    const bool decode = step == (s->voice ? 2u : 31u) && v->pos >= 0x4000;
    const uint16_t block = v->brrAdr;
    const unsigned offset = v->brrOff, slot = v->bufPos;
    dsp_clock(s->reference);
    if (decode && block == 0x2100) {
      assert(offset == 1 || offset == 3 || offset == 5 || offset == 7);
      const unsigned group = (offset - 1) / 2;
      for (unsigned j = 0; j < 4; ++j)
        s->fetched[group][j] = v->buf[slot + j] >> 1;
      s->seen |= 1u << group;
      if (group == 3) {
        s->flags = s->reference->clk.brrHeader & 3;
        s->next = v->brrAdr;
      }
    }
  }
}

static void sweep_write(BrrSweep *s, unsigned reg, unsigned value) {
  dsp_write(s->native, (uint8_t)reg, (uint8_t)value);
  dsp_clockWrite(s->reference, (uint8_t)reg, (uint8_t)value);
}

static void sweep_start(BrrSweep *s, unsigned pitch, bool pmon) {
  memset(s, 0, sizeof(*s));
  s->voice = pmon ? 1 : 0;
  s->ram = calloc(1, 65536); s->ref_ram = calloc(1, 65536);
  assert(s->ram && s->ref_ram);
  /* Target: ordinary filter-1 block, separate linear and loop successors. */
  const unsigned entry = 0x2000 + 4 * s->voice;
  s->ram[entry] = 0; s->ram[entry + 1] = 0x21;
  s->ram[entry + 2] = 0; s->ram[entry + 3] = 0x23;
  s->ram[0x2100] = s->ram[0x2109] = s->ram[0x2300] = 0x74;
  for (unsigned i = 0; i < 8; ++i) {
    s->ram[0x2101 + i] = (uint8_t)(0x17 + 29 * i);
    s->ram[0x210a + i] = 0x55; s->ram[0x2301 + i] = 0x33;
  }
  if (pmon) {
    /* Constant, nonzero source: both native/reference quantize its PMON
     * factor to +1. This exercises effective pitch without conflating the
     * pre-existing interpolation/envelope differences of the two mixers. */
    s->ram[0x2000] = s->ram[0x2002] = 0;
    s->ram[0x2001] = s->ram[0x2003] = 0x24;
    s->ram[0x2400] = 0x33; memset(s->ram + 0x2401, 0x77, 8);
  }
  memcpy(s->ref_ram, s->ram, 65536);
  s->native = dsp_init(s->ram); s->reference = dsp_init(s->ref_ram);
  assert(s->native && s->reference);
  dsp_reset(s->native); dsp_reset(s->reference);
  sweep_write(s, 0x6c, 0x20); sweep_write(s, 0x5d, 0x20);
  if (pmon) {
    sweep_write(s, 0x03, 0x10); sweep_write(s, 0x05, 0);
    sweep_write(s, 0x07, 0x7f); sweep_write(s, 0x4c, 1);
    for (unsigned i = 0; i < 64; ++i) { dsp_cycle(s->native); sweep_clocks(s); }
    assert((s->native->channel[0].sampleOut >> 4) == 1);
    assert((s->reference->clk.voiceOut >> 5) == 1);
    sweep_write(s, 0x2d, 2);
  }
  const unsigned base = s->voice * 16;
  sweep_write(s, base + 2, pitch & 0xff); sweep_write(s, base + 3, pitch >> 8);
  sweep_write(s, base + 4, s->voice); sweep_write(s, base + 5, 0);
  sweep_write(s, base + 7, 0x7f); sweep_write(s, 0x4c, 1u << s->voice);
  /* Independently start both from their genuine key-on prefetch, not from
   * an import. Voice 1's staggered clock latches KON a sample later. Align
   * the first post-delay consume point, with zero interpolation position. */
  do { dsp_cycle(s->native); } while (!(s->native->coverage.valid & (1u << s->voice)));
  do { sweep_clocks(s); } while (s->seen != 7 || s->reference->clk.v[s->voice].konDelay);
  assert(s->native->channel[s->voice].pitchCounter == 0);
  assert(s->native->channel[s->voice].lastPitch == 0);
  assert(s->reference->clk.v[s->voice].pos == 0);
  memcpy(s->native_samples, s->native->channel[s->voice].decodeBuffer + 3,
         sizeof(s->native_samples));
  sweep_write(s, 0x7c, 0);
}

static void sweep_fail(unsigned pitch, unsigned position, unsigned byte,
                       unsigned value, unsigned voice, const char *why,
                       unsigned group, int native, int reference) {
  fprintf(stderr, "BRR sweep FAIL pitch=%04X position=%u byte=%u value=%02X voice=%u %s group=%u native=%d reference=%d\n",
          pitch, position, byte, value, voice, why, group, native, reference);
  exit(4);
}

static void sweep_row(unsigned pitch, unsigned position, unsigned byte,
                      unsigned value, bool pmon, unsigned *comparisons) {
  BrrSweep s; sweep_start(&s, pitch, pmon);
  for (unsigned i = 0; i < position; ++i) { dsp_cycle(s.native); sweep_clocks(&s); }
  DspChannel *n = &s.native->channel[s.voice];
  assert((uint16_t)(n->decodeOffset - 9) == 0x2100);
  unsigned fetched = 0; for (unsigned i = 0; i < 4; ++i) fetched += (s.seen >> i) & 1;
  if (dsp_brr_groups_fetched(n->pitchCounter, n->lastPitch) != fetched)
    sweep_fail(pitch, position, byte, value, s.voice, "fetch position", 0,
               (int)dsp_brr_groups_fetched(n->pitchCounter, n->lastPitch), (int)fetched);
  if (pmon && position) assert(n->lastPitch != n->pitch);
  s.ram[0x2100 + byte] = s.ref_ram[0x2100 + byte] = (uint8_t)value;
  unsigned left_flags = 0;
  do {
    left_flags = n->previousFlags;
    dsp_cycle(s.native); sweep_clocks(&s);
    if ((uint16_t)(n->decodeOffset - 9) == 0x2100)
      memcpy(s.native_samples, n->decodeBuffer + 3, sizeof(s.native_samples));
    for (unsigned group = 0; group < 4; ++group) if (s.seen & (1u << group))
      for (unsigned j = 0; j < 4; ++j) {
        (*comparisons)++;
        if (s.native_samples[group * 4 + j] != s.fetched[group][j])
          sweep_fail(pitch, position, byte, value, s.voice, "decoded sample", group,
                     s.native_samples[group * 4 + j], s.fetched[group][j]);
      }
  } while ((uint16_t)(n->decodeOffset - 9) == 0x2100);
  assert(s.seen == 15);
  if (left_flags != s.flags)
    sweep_fail(pitch, position, byte, value, s.voice, "latched flags", 3, (int)left_flags, s.flags);
  if ((uint16_t)(n->decodeOffset - 9) != s.next)
    sweep_fail(pitch, position, byte, value, s.voice, "loop/linear successor", 3,
               (uint16_t)(n->decodeOffset - 9), s.next);
  const bool native_release = n->adsrState == 4 && n->gain == 0;
  const DspClockVoice *r = &s.reference->clk.v[s.voice];
  const bool reference_release = r->mode == 0 && r->env == 0;
  if (native_release != reference_release)
    sweep_fail(pitch, position, byte, value, s.voice, "release outcome", 3, native_release, reference_release);
  const unsigned mask = 1u << s.voice;
  if ((s.native->ram[0x7c] & mask) != (s.reference->ram[0x7c] & mask))
    sweep_fail(pitch, position, byte, value, s.voice, "ENDX outcome", 3,
               s.native->ram[0x7c] & mask, s.reference->ram[0x7c] & mask);
  dsp_free(s.native); dsp_free(s.reference); free(s.ram); free(s.ref_ram);
}

static void brr_fetch_sweep(void) {
  if (dsp_perClock()) return;
  static const unsigned pitches[] = {0x0400, 0x0800, 0x1000, 0x1800, 0x2000, 0x3000, 0x3fff};
  static const unsigned headers[] = {0xb8, 0x75, 0x76, 0x77};
  unsigned rows = 0, comparisons = 0;
  for (unsigned p = 0; p < sizeof(pitches) / sizeof(*pitches); ++p) {
    const unsigned positions = (0x10000u + pitches[p] - 1) / pitches[p];
    for (unsigned pos = 0; pos < positions; ++pos) {
      for (unsigned h = 0; h < sizeof(headers) / sizeof(*headers); ++h) {
        sweep_row(pitches[p], pos, 0, headers[h], false, &comparisons); rows++;
      }
      for (unsigned byte = 1; byte < 9; ++byte) {
        sweep_row(pitches[p], pos, byte, (0x17 + 29 * (byte - 1)) ^ 0xa5, false, &comparisons); rows++;
      }
    }
  }
  /* Nonzero PMON and the immediate post-key-on guard are included; the
   * sweep also covers position zero of every unmodulated pitch. */
  for (unsigned pos = 0; pos < 16; ++pos)
    for (unsigned byte = 0; byte < 9; ++byte) {
      sweep_row(0x1000, pos, byte, byte ? (0x17 + 29 * (byte - 1)) ^ 0xa5 : 0xb8,
                true, &comparisons); rows++;
    }
  printf("BRR reference fetch sweep PASS rows=%u sample_comparisons=%u pitches=7 bytes=9 key_on=covered pmon=nonzero\n",
         rows, comparisons);
}

static void fallback_snapshot(Dsp *dsp, uint8_t *ram) {
  if (dsp_perClock()) return;
  Snapshot *before = calloc(1, sizeof(*before));
  Snapshot *after = calloc(1, sizeof(*after));
  Snapshot *expected = calloc(1, sizeof(*expected));
  Snapshot *replayed = calloc(1, sizeof(*replayed));
  uint8_t *before_ram = malloc(65536), *after_ram = malloc(65536);
  uint8_t *expected_ram = malloc(65536);
  assert(before && after && expected && replayed && before_ram && after_ram && expected_ram);
  assert(dsp_set_output_voices(dsp, 0xff));
  memset(ram, 0, 65536); dsp_reset(dsp);
  ram[0] = 0x5a; ram[1] = 0xa5; ram[2] = 0x3c; ram[3] = 0xc3;
  ram[0x2001] = ram[0x2003] = 0x21;
  ram[0x2100] = 0x73; memset(ram + 0x2101, 0x77, 8);
  ram[0x2005] = 0x22; ram[0x2007] = 0x23;
  ram[0x2200] = 0x71; memset(ram + 0x2201, 0x66, 8); /* one-shot END, no LOOP */
  ram[0x2300] = 0x73; memset(ram + 0x2301, 0x33, 8);
  memset(ram + 0x3000, 0x10, 0x800);
  dsp_write(dsp, 0x6c, 0x1f);
  dsp_write(dsp, 0x4d, 1); dsp_write(dsp, 0x2c, 64); dsp_write(dsp, 0x3c, 64);
  dsp_write(dsp, 0x0d, 32); dsp_write(dsp, 0x0f, 64);
  dsp_write(dsp, 0x6d, 0x30); dsp_write(dsp, 0x7d, 1);
  dsp_write(dsp, 0x0c, 127); dsp_write(dsp, 0x1c, 127);
  dsp_write(dsp, 0x5d, 0x20);
  for (unsigned v = 0; v < 2; ++v) {
    dsp_write(dsp, v * 16, 127); dsp_write(dsp, v * 16 + 1, 127);
    dsp_write(dsp, v * 16 + 3, 0x10); dsp_write(dsp, v * 16 + 7, 0x7f);
    dsp_write(dsp, v * 16 + 5, 0); /* live GAIN source */
  }
  dsp_write(dsp, 0x20, 16); dsp_write(dsp, 0x21, 16);
  dsp_write(dsp, 0x23, 0x08); dsp_write(dsp, 0x25, 0); dsp_write(dsp, 0x27, 0x3f);
  dsp_write(dsp, 0x3d, 4); dsp_write(dsp, 0x4c, 5);
  dsp_write(dsp, 0x30, 32); dsp_write(dsp, 0x31, 32);
  dsp_write(dsp, 0x33, 0x10); dsp_write(dsp, 0x34, 1);
  dsp_write(dsp, 0x35, 0); dsp_write(dsp, 0x37, 0x7f);
  const uint64_t native_clocks = dsp_referenceClocks();
  for (unsigned i = 0; i < 22; ++i) dsp_cycle(dsp);
  dsp_write(dsp, 0x4c, 8);
  for (unsigned i = 0; i < 18; ++i) dsp_cycle(dsp);
  dsp_write(dsp, 0x4c, 2);
  for (unsigned i = 0; i < 3; ++i) dsp_cycle(dsp);
  assert(dsp->konDelay[1] >= 2);
  assert(dsp->firBufferL[(dsp->firBufferIndex + 7u) & 7u] != 0);
  assert(dsp->channel[2].useNoise && dsp->channel[2].gain != 0);
  assert(dsp->channel[3].previousFlags == 1 && dsp->channel[3].gain != 0);
  assert(dsp->channel[3].pitchCounter >= 0xc000);
  assert(!dsp_usesClock(dsp) && dsp_referenceClocks() == native_clocks);
  capture(before, dsp); memcpy(before_ram, ram, 65536);
  /* A bank upload over a fully released voice is still native. Refresh
   * only its provenance: do not change the cached END flags or ENDX timing. */
  uint8_t *idle_ram = malloc(65536); assert(idle_ram);
  Dsp *idle = dsp_init(idle_ram); assert(idle);
  restore(before, idle); memcpy(idle_ram, before_ram, 65536);
  dsp_write(idle, 0x5c, 8);
  for (unsigned i = 0; i < 32; ++i) dsp_cycle(idle);
  assert(idle->channel[3].adsrState == 4 && idle->channel[3].gain == 0);
  assert(idle->channel[3].previousFlags == 3);
  dsp_write(idle, 0x7c, 0);
  const uint64_t refreshes = dsp_silentRefreshes();
  const uint16_t idle_block = (uint16_t)(idle->channel[3].decodeOffset - 9);
  assert(idle_block == 0x2300);
  idle_ram[idle_block] ^= 2; /* END+LOOP -> END; native has already decoded it */
  dsp_cycle(idle);
  assert(!dsp_usesClock(idle) && dsp_referenceClocks() == native_clocks);
  assert(dsp_silentRefreshes() == refreshes + 1);
  assert(idle->coverage.brr[3][0] == idle_ram[idle_block]);
  assert(idle->channel[3].previousFlags == 3 && idle->ram[0x7c] == 0);
  dsp_free(idle); free(idle_ram);
  /* Run-ahead can execute the same future miss repeatedly. Its counter and
   * service report must stay unchanged until that transition is committed. */
  const unsigned fallbacks = snesrecomp_execution_fallback_count();
  for (unsigned repeat = 0; repeat < 2; ++repeat) {
    dsp_set_output_suppressed(dsp, true);
    restore(before, dsp); memcpy(ram, before_ram, 65536);
    ram[0x2104] ^= 0x11; dsp_test_forceFallback(dsp, 0); dsp_cycle(dsp);
    assert(dsp_usesClock(dsp));
    assert(snesrecomp_execution_fallback_count() == fallbacks);
  }
  restore(before, dsp); memcpy(ram, before_ram, 65536);
  dsp_set_output_suppressed(dsp, false);
  ram[0x2104] ^= 0x11; /* exercise linked handover through a fixture-only reason */
  dsp_test_forceFallback(dsp, 0);
  const uint32_t samples = dsp_available(dsp);
  const uint16_t next_echo = (uint16_t)(dsp->echoBufferIndex * 4u);
  dsp_cycle(dsp);
  assert(dsp_usesClock(dsp) && dsp->coverage.referenceReason == DSP_REFERENCE_TEST);
  assert(dsp_referenceClocks() == native_clocks + 96);
  assert(snesrecomp_execution_fallback_count() == fallbacks + 1);
  assert(dsp_available(dsp) == samples + 1);
  assert(dsp->clk.echoOff == next_echo);
  assert(ram[0] == 0x5a && ram[1] == 0xa5 && ram[2] == 0x3c && ram[3] == 0xc3);
  assert(dsp->clk.v[3].mode == 0 && dsp->clk.v[3].env == 0 && dsp->clk.v[3].envPrev == 0);
  capture(after, dsp); memcpy(after_ram, ram, 65536);
  /* Rollback replay may cross an already-committed miss. The host latch is
   * not loaded with guest state, so the transition is not reported again. */
  dsp_set_output_suppressed(dsp, true);
  restore(before, dsp); memcpy(ram, before_ram, 65536);
  ram[0x2104] ^= 0x11; dsp_test_forceFallback(dsp, 0); dsp_cycle(dsp);
  assert(snesrecomp_execution_fallback_count() == fallbacks + 1);
  restore(after, dsp); memcpy(ram, after_ram, 65536);
  dsp_set_output_suppressed(dsp, false);
  assert(snesrecomp_execution_fallback_count() == fallbacks + 1);
  restore(before, dsp); memcpy(ram, before_ram, 65536);
  assert(!dsp_usesClock(dsp));
  ram[0x2104] ^= 0x11; dsp_test_forceFallback(dsp, 0); dsp_cycle(dsp); capture(replayed, dsp);
  assert(after->position == replayed->position);
  assert(!memcmp(after->data, replayed->data, after->position));
  assert(!memcmp(after_ram, ram, 65536));
  /* Loading the preceding snapshot must restore native coverage, not retain
   * a process-wide fallback. An unchanged source executes no reference work. */
  restore(before, dsp); memcpy(ram, before_ram, 65536);
  const uint64_t before_native = dsp_referenceClocks();
  dsp_cycle(dsp);
  assert(!dsp_usesClock(dsp) && dsp_referenceClocks() == before_native);
  /* Resume a reference snapshot in the middle of a sample, including a
   * delayed second key-on, noise/counter/echo and the output queue. */
  restore(after, dsp); memcpy(ram, after_ram, 65536);
  for (unsigned i = 0; i < 11; ++i) dsp_clock(dsp);
  capture(after, dsp); memcpy(after_ram, ram, 65536);
  for (unsigned i = 0; i < 347; ++i) dsp_clock(dsp);
  assert(dsp->clk.v[3].env == 0); /* one-shot never sustains its loop target */
  capture(expected, dsp); memcpy(expected_ram, ram, 65536);
  restore(after, dsp); memcpy(ram, after_ram, 65536);
  assert(dsp_usesClock(dsp));
  for (unsigned i = 0; i < 347; ++i) dsp_clock(dsp);
  capture(replayed, dsp);
  assert(expected->position == replayed->position);
  assert(!memcmp(expected->data, replayed->data, expected->position));
  assert(!memcmp(expected_ram, ram, 65536));
  bool audible = false;
  for (unsigned i = samples; i < dsp_available(dsp); ++i) {
    int16_t l, r; dsp_peek(dsp, i, &l, &r); audible |= l || r;
  }
  assert(audible);
  /* A provider/counter-only implementation could replay its own mistake.
   * From the same reference snapshot, changing only the live BRR byte back
   * must change later audio when that compressed group is fetched again. */
  Dsp *control = dsp_init(before_ram); assert(control);
  restore(after, control); memcpy(before_ram, after_ram, 65536);
  before_ram[0x2104] ^= 0x11;
  restore(after, dsp); memcpy(ram, after_ram, 65536);
  dsp_trimSamples(control, 0); dsp_trimSamples(dsp, 0);
  for (unsigned i = 0; i < 1024; ++i) { dsp_clock(dsp); dsp_clock(control); }
  assert(dsp_available(dsp) == dsp_available(control));
  bool changed_audio = false;
  for (unsigned i = 0; i < dsp_available(dsp); ++i) {
    int16_t l, r, cl, cr;
    dsp_peek(dsp, i, &l, &r); dsp_peek(control, i, &cl, &cr);
    changed_audio |= l != cl || r != cr;
  }
  assert(changed_audio); dsp_free(control);
  Dsp *other = dsp_init(before_ram); assert(other); dsp_reset(other);
  assert(!dsp_usesClock(other)); dsp_free(other);
  dsp_reset(dsp); assert(!dsp_usesClock(dsp));
  free(before); free(after); free(expected); free(replayed);
  free(before_ram); free(after_ram); free(expected_ram);
}

int main(void) {
  uint8_t *ram = calloc(65536, 1);
  Dsp *dsp = dsp_init(ram);
  Snapshot *snapshot = calloc(1, sizeof(*snapshot));
  assert(ram && dsp && snapshot);
  snapshot->base.func = transfer;
  for (unsigned phase = 0; phase < 32; ++phase) {
  memset(snapshot, 0, sizeof(*snapshot)); snapshot->base.func = transfer;
  memset(ram, 0, 65536);
  ram[0x2001] = ram[0x2003] = 0x21;
  ram[0x2100] = 0x73;
  memset(ram + 0x2101, 0x77, 8);
  dsp_reset(dsp);
  dsp_write(dsp, 0x6c, 0x20); /* disable echo RAM writes */
  dsp_write(dsp, 0x00, 127); dsp_write(dsp, 0x01, 127);
  dsp_write(dsp, 0x03, 0x10); dsp_write(dsp, 0x05, 0); dsp_write(dsp, 0x07, 0x7f);
  dsp_write(dsp, 0x0c, 127); dsp_write(dsp, 0x1c, 127);
  dsp_write(dsp, 0x5d, 0x20); dsp_write(dsp, 0x5c, 0); dsp_write(dsp, 0x4c, 1);
  for (unsigned i = 0; i < 1024 + phase; ++i) {
    if (dsp_perClock()) dsp_clock(dsp); else dsp_cycle(dsp);
  }
  assert(dsp_available(dsp) > 0);
  bool audible = false;
  for (unsigned i = 0; i < dsp_available(dsp); ++i) {
    int16_t l, r; dsp_peek(dsp, i, &l, &r);
    audible |= l != 0 || r != 0;
  }
  if (!audible) {
    fprintf(stderr, "voice setup silent: per_clock=%d phase=%u samples=%u env=%d legacy_gain=%u mode=%u kon=%u kof=%u gain_reg=%u\n",
      dsp_perClock(), phase, dsp_available(dsp), dsp->clk.v[0].env,
      dsp->channel[0].gain, dsp->clk.v[0].mode, dsp->clk.kon, dsp->clk.kof, dsp->clk.regs[7]);
    return 2;
  }
  DspClock saved = dsp->clk;
  dsp_saveload(dsp, &snapshot->base);
  for (unsigned i = 0; i < 347; ++i) {
    if (dsp_perClock()) dsp_clock(dsp); else dsp_cycle(dsp);
  }
  DspClock expected = dsp->clk;
  DspOutputRing *output = malloc(sizeof(*output)); assert(output);
  dsp_output_ring_save(dsp, output);
  snapshot->position = 0; snapshot->loading = 1;
  dsp_saveload(dsp, &snapshot->base);
  if (memcmp(&saved, &dsp->clk, sizeof(saved))) {
    fprintf(stderr, "DSP clock snapshot lost simulation state: saved step=%u loaded=%u\n",
            saved.step, dsp->clk.step);
    return 1;
  }
  for (unsigned i = 0; i < 347; ++i) {
    if (dsp_perClock()) dsp_clock(dsp); else dsp_cycle(dsp);
  }
  assert(memcmp(&expected, &dsp->clk, sizeof(expected)) == 0);
  DspOutputRing *replayed = malloc(sizeof(*replayed)); assert(replayed);
  dsp_output_ring_save(dsp, replayed);
  assert(memcmp(output, replayed, sizeof(*output)) == 0);
  free(output); free(replayed);
  }
  /* An enabled native echo must also follow the selected output voices,
   * while canonical echo RAM and the synthesis pipeline remain unchanged. */
  dsp_write(dsp, 0x4d, 1); dsp_write(dsp, 0x2c, 127); dsp_write(dsp, 0x3c, 127);
  dsp_write(dsp, 0x0f, 64); dsp_write(dsp, 0x6d, 0x30); dsp_write(dsp, 0x7d, 1);
  dsp_write(dsp, 0x6c, 0);
  for (unsigned i = 0; i < 512; ++i) {
    if (dsp_perClock()) dsp_clock(dsp); else dsp_cycle(dsp);
  }
  snapshot->position = 0; snapshot->loading = 0;
  dsp_saveload(dsp, &snapshot->base);
  uint8_t *saved_ram = malloc(65536), *masked_ram = malloc(65536);
  assert(saved_ram && masked_ram); memcpy(saved_ram, ram, 65536);
  assert(dsp_set_output_voices(dsp, 0));
  dsp_trimSamples(dsp, 0);
  for (unsigned i = 0; i < 128; ++i) {
    if (dsp_perClock()) dsp_clock(dsp); else dsp_cycle(dsp);
  }
  assert(dsp_available(dsp));
  for (unsigned i = 0; i < dsp_available(dsp); ++i) {
    int16_t l, r; dsp_peek(dsp, i, &l, &r);
    if (l || r) { fprintf(stderr, "voice mask ignored: per_clock=%d PCM=%d/%d\n", dsp_perClock(), l, r); return 3; }
  }
  DspClock masked_clock = dsp->clk; memcpy(masked_ram, ram, 65536);
  snapshot->position = 0; snapshot->loading = 1;
  dsp_saveload(dsp, &snapshot->base); memcpy(ram, saved_ram, 65536);
  assert(dsp_set_output_voices(dsp, 0xff)); dsp_trimSamples(dsp, 0);
  for (unsigned i = 0; i < 128; ++i) {
    if (dsp_perClock()) dsp_clock(dsp); else dsp_cycle(dsp);
  }
  assert(!memcmp(&masked_clock, &dsp->clk, sizeof(masked_clock)));
  assert(!memcmp(masked_ram, ram, 65536));
  bool unfiltered_audible = false;
  for (unsigned i = 0; i < dsp_available(dsp); ++i) {
    int16_t l, r; dsp_peek(dsp, i, &l, &r); unfiltered_audible |= l || r;
  }
  assert(unfiltered_audible); free(saved_ram); free(masked_ram);
  live_refresh();
  brr_fetch_sweep();
  fallback_snapshot(dsp, ram);
  dsp_reportServices(stdout, dsp_referenceClocks());
  dsp_free(dsp); free(ram); free(snapshot);
  puts("per-clock DSP snapshot and continuation PASS");
  return 0;
}
