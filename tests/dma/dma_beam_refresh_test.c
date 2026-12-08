/* The beam a PPU rule sees for each byte of a timed general DMA
 * (snes_ppu_beam, SNESRECOMP_DMA_BEAM), across a DRAM refresh point.
 *
 * Line 10 starts at master clock 13640 (a multiple of 8): its refresh point is
 * H 538. A $420B write at H 400 waits 30 clocks for the next opcode fetch
 * (H 430), aligns to the next 8-clock boundary (H 432), then spends 8 clocks
 * of setup and 8 for the channel: byte n's slot ends at H 448 + 8 n. The
 * refresh point lies 2 clocks into the slot from H 536, so bytes 1-10 (up to
 * H 528) see the beam unstalled and bytes 11 on (H 536 and later) 40 later.
 * argv[1] "off" (SNESRECOMP_DMA_BEAM=0): every byte at the CPU's clock, which
 * has not charged the 30-clock wait nor the refresh yet. */
#define rtl_cpu_master_now harness_rtl_cpu_master_now
#define rtl_apu_master_clock harness_rtl_apu_master_clock
#define ppu_write harness_ppu_write
#define main hdma_harness_main
#include "hdma_timing_test.c"
#undef main
#undef ppu_write
#undef rtl_apu_master_clock
#undef rtl_cpu_master_now
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

enum { LINE = 10, LINE_START = 13640, WRITE_H = 400, BYTES = 16 };

static uint64_t s_now;
uint64_t rtl_cpu_master_now(void) { return s_now; }
/* The master-clock APU timeline: the beam hook answers, refresh points on. */
bool rtl_apu_master_clock(void) { return true; }

static uint16_t s_h[BYTES], s_v[BYTES];
static unsigned s_bytes;
void ppu_write(Ppu *ppu, uint8_t adr, uint8_t val) {
  (void)ppu; (void)val;
  if (adr != 0x18) return;
  uint16_t h, v;
  assert(s_bytes < BYTES && g_ppu_beam_hook && g_ppu_beam_hook(0x2118, &h, &v));
  s_h[s_bytes] = h;
  s_v[s_bytes] = v;
  ++s_bytes;
}

/* The CPU owns the clock: each charged slot advances it and the beam. */
static void charge(Snes *snes, uint64_t clocks) {
  s_now += clocks;
  snes_sync_master_clock(snes, s_now);
}

int main(int argc, char **argv) {
  const bool beam = !(argc > 1 && strcmp(argv[1], "off") == 0);
  static Snes s;
  s.ram = ram;
  s.dma = dma_init(&s);
  assert(s.dma);
  snes_reset(&s, false);               /* installs the PPU beam hook */
  s.hdmaBeamOff = false;               /* the beam owns HDMA: slot-timed DMA */
  s.vPos = LINE; s.hPos = WRITE_H;
  s.beamMasterLast = s_now = LINE_START + WRITE_H;
  snes_set_master_clock_charge_hook(charge);

  /* Channel 0: 16 bytes from $7E:0100 to $2118, mode 0. */
  dma_write(s.dma, 0x4300, 0x00); dma_write(s.dma, 0x4301, 0x18);
  dma_write(s.dma, 0x4302, 0x00); dma_write(s.dma, 0x4303, 0x01);
  dma_write(s.dma, 0x4304, 0x7e);
  dma_write(s.dma, 0x4305, BYTES); dma_write(s.dma, 0x4306, 0x00);
  snes_writeReg(&s, 0x420b, 0x01);

  assert(s_bytes == BYTES);
  for (unsigned i = 0; i < BYTES; i++) {
    const unsigned n = i + 1;
    unsigned want;
    if (beam) want = 448 + 8 * n + (n >= 11 ? 40 : 0);
    else want = WRITE_H + (432 - 430) + 8 + 8 + 8 * n + (n >= 15 ? 40 : 0);
    /* Even the CPU-clock view settles refresh when its access crosses H 538. */
    if (s_h[i] != want || s_v[i] != LINE) {
      fprintf(stderr, "byte %u: H %u line %u, want H %u line %u\n",
              n, s_h[i], s_v[i], want, LINE);
      return 1;
    }
  }
  dma_free(s.dma);
  printf("timed DMA beam per byte across a refresh point (%s) PASS\n", beam ? "on" : "off");
  return 0;
}
