/* VRAM port access while the PPU is drawing, through ppu_write / ppu_read with
 * the host's exact beam. ROM-free; reuses the raster journal fixture. */
#define main legacy_raster_fixture_main
#include "ppu_raster_journal_test.c"
#undef main

extern bool (*g_ppu_beam_hook)(uint16_t, uint16_t *, uint16_t *);
extern uint8_t g_ppu_wlog_src;
static uint16_t beam_h = 0;
static bool beam_exact = true;
static unsigned beam_calls;
static bool journaling;   /* a journaled field asks the beam for every register */
static bool beam(uint16_t adr, uint16_t *h, uint16_t *v) {
  CHECK(journaling || (adr >= 0x2116 && adr <= 0x2119) || adr == 0x2139 || adr == 0x213a);
  ++beam_calls;
  *h = beam_h; *v = s_snes.vPos; return beam_exact;
}

/* VMAIN: 0 = word increment on the low port, 0x80 on the high port. */
static void fresh(uint8_t vmain, uint8_t inidisp) {
  ppu_reset(&p);
  ppu_write(&p, 0x00, inidisp);
  ppu_write(&p, 0x15, vmain);
  ppu_write(&p, 0x16, 0x10); ppu_write(&p, 0x17, 0x00);
  p.vram[0x10] = 0x1111; p.vram[0x11] = 0x2222;
}
static void line(uint16_t v) { s_snes.vPos = v; }

static void write_dropped(uint8_t reg, uint8_t vmain) {
  const bool high = reg == 0x19;
  fresh(vmain, 0x0f);
  const uint16_t before = p.vram[0x10];
  ppu_write(&p, reg, 0xab);
  CHECK(p.vram[0x10] == before);
  CHECK(p.vramPointer == ((high == (vmain == 0x80)) ? 0x11 : 0x10));
}
static void write_lands(uint8_t reg, uint8_t vmain) {
  const bool high = reg == 0x19;
  fresh(vmain, 0x0f);
  ppu_write(&p, reg, 0xab);
  CHECK(p.vram[0x10] == (high ? 0xab11 : 0x11ab));
  CHECK(p.vramPointer == ((high == (vmain == 0x80)) ? 0x11 : 0x10));
}

int main(void) {
  memset(&s_snes, 0, sizeof(s_snes)); memset(&p, 0, sizeof(p));
  g_snes = &s_snes; s_snes.ppu = &p; s_snes.ppuBeamState = true; ppu_reset(&p);
  g_ppu_beam_hook = beam;

  /* Display on, visible lines (any H, line 0 through 224): dropped, address advances. */
  for (uint16_t v = 0; v <= 224; v += (v == 0 ? 1 : v == 1 ? 222 : 1)) {
    for (uint16_t h = 0; h <= 1300; h += 1300) {
      beam_h = h; line(v);
      write_dropped(0x18, 0); write_dropped(0x19, 0);
      write_dropped(0x18, 0x80); write_dropped(0x19, 0x80);
    }
  }
  /* First vblank line and the rest of the field: accepted. */
  for (uint16_t v = 225; v <= 261; v += 12) {
    line(v);
    write_lands(0x18, 0); write_lands(0x19, 0); write_lands(0x18, 0x80); write_lands(0x19, 0x80);
  }
  line(261); write_lands(0x18, 0);
  /* Forced blank on a visible line: accepted. */
  line(100); fresh(0, 0x8f); ppu_write(&p, 0x18, 0xab);
  CHECK(p.vram[0x10] == 0x11ab && p.vramPointer == 0x11);
  /* Forced blank lifted mid-frame: dropped again. */
  ppu_write(&p, 0x00, 0x0f); ppu_write(&p, 0x18, 0xcd);
  CHECK(p.vram[0x11] == 0x2222 && p.vramPointer == 0x12);

  /* 240-line mode (SETINI bit 2): lines 225..239 are visible, 240 is vblank. */
  line(224); fresh(0, 0x0f); ppu_write(&p, 0x33, 0x04);
  for (uint16_t v = 224; v <= 239; v += 15) {
    line(v); fresh(0, 0x0f); ppu_write(&p, 0x33, 0x04);
    ppu_write(&p, 0x18, 1); CHECK(p.vram[0x10] == 0x1111 && p.vramPointer == 0x11);
  }
  line(240); fresh(0, 0x0f); ppu_write(&p, 0x33, 0x04);
  ppu_write(&p, 0x18, 1); CHECK(p.vram[0x10] == 0x1101 && p.vramPointer == 0x11);
  line(225); fresh(0, 0x0f); ppu_write(&p, 0x33, 0);   /* 225-line mode again */
  ppu_write(&p, 0x18, 1); CHECK(p.vram[0x10] == 0x1101 && p.vramPointer == 0x11);

  /* General DMA goes through the same port write: dropped while drawing. */
  line(100); fresh(0, 0x0f); g_ppu_wlog_src = kPpuWlogDma;
  ppu_write(&p, 0x18, 0xee); CHECK(p.vram[0x10] == 0x1111 && p.vramPointer == 0x11);
  line(230); ppu_write(&p, 0x18, 0xee); CHECK(p.vram[0x11] == 0x22ee);
  /* HDMA is not modeled: it lands. */
  line(100); g_ppu_wlog_src = kPpuWlogHdma; ppu_write(&p, 0x18, 0xdd);
  CHECK(p.vram[0x12] == 0x00dd);
  g_ppu_wlog_src = kPpuWlogCpu;

  /* Prefetch: the address ports and the data ports' reads load 0 while drawing. */
  line(100); fresh(0, 0x0f);
  p.vramReadBuffer = 0x5a5a;
  ppu_write(&p, 0x16, 0x10); CHECK(p.vramReadBuffer == 0);
  p.vramReadBuffer = 0x5a5a;
  ppu_write(&p, 0x17, 0x00); CHECK(p.vramReadBuffer == 0);
  p.vramReadBuffer = 0x3344;
  CHECK(ppu_read(&p, 0x39) == 0x44);                 /* old latch is returned */
  CHECK(p.vramReadBuffer == 0 && p.vramPointer == 0x11);
  p.vramReadBuffer = 0x3344; ppu_write(&p, 0x15, 0x80);
  CHECK(ppu_read(&p, 0x39) == 0x44 && p.vramReadBuffer == 0x3344 && p.vramPointer == 0x11);
  CHECK(ppu_read(&p, 0x3a) == 0x33 && p.vramReadBuffer == 0 && p.vramPointer == 0x12);
  /* Same reads in vblank load real data. */
  line(230); ppu_write(&p, 0x15, 0); ppu_write(&p, 0x16, 0x10);
  CHECK(p.vramReadBuffer == 0x1111);
  CHECK(ppu_read(&p, 0x39) == 0x11 && p.vramReadBuffer == 0x1111 && p.vramPointer == 0x11);

  /* No exact beam (frame-quantized host) or no hook: never gated. */
  line(100); beam_exact = false; write_lands(0x18, 0); write_lands(0x19, 0x80);
  beam_exact = true; g_ppu_beam_hook = NULL; write_lands(0x18, 0);
  g_ppu_beam_hook = beam;
  /* A render-owned host's projected beam is not its NMI/upload boundary. */
  s_snes.ppuBeamState = false;
  write_lands(0x18, 0); write_lands(0x19, 0x80);
  s_snes.ppuBeamState = true;
  /* A PPU that is not the machine's (scratch copy) is not gated. */
  { Ppu scratch; memset(&scratch, 0, sizeof scratch); ppu_reset(&scratch);
    ppu_write(&scratch, 0x00, 0x0f); ppu_write(&scratch, 0x16, 0); ppu_write(&scratch, 0x17, 0);
    ppu_write(&scratch, 0x18, 0x42); CHECK(scratch.vram[0] == 0x0042); }

  /* The decision belongs to the access, not to the renderer: a journaled
   * (memory mode) field replays dropped and landed writes as they were. */
  journaling = true;
  ppu_rasterReset(); ppu_reset(&p); line(225); ppu_rasterBeginPicture(&p);
  ppu_write(&p, 0x15, 0); ppu_write(&p, 0x16, 0x20); ppu_write(&p, 0x17, 0);
  line(225); ppu_write(&p, 0x18, 0x11);               /* vblank: lands, word 0x20 */
  line(228); ppu_write(&p, 0x00, 0x0f);
  line(10);  ppu_write(&p, 0x18, 0x22);               /* drawing: dropped, word 0x21 */
  line(11);  ppu_write(&p, 0x16, 0x30);               /* drawing: prefetch is 0 */
  CHECK(ppu_read(&p, 0x39) == 0 && p.vramPointer == 0x31);
  line(225); ppu_write(&p, 0x18, 0x33);
  const uint16_t live_vram[2] = { p.vram[0x20], p.vram[0x21] };
  CHECK(live_vram[0] == 0x0011 && live_vram[1] == 0);
  ppu_rasterFieldBoundary();
  CHECK(ppu_rasterReplayReady());
  memset(p.vram, 0, sizeof p.vram);
  p.vramPointer = 0; p.vramIncrement = 1; p.vramReadBuffer = 0x7777;
  beam_calls = 0; g_ppu_beam_hook = beam; line(100);   /* the beam is elsewhere now */
  ppu_rasterRenderBegin(&p); ppu_rasterApplyLine(&p, 223);
  CHECK(beam_calls == 0);                              /* replay never asks the beam */
  CHECK(p.vram[0x20] == 0x0011 && p.vram[0x21] == 0 && p.vram[0x31] == 0x0033 && p.vramPointer == 0x32);
  ppu_rasterRenderEnd(&p);

  puts("PPU active-display VRAM access: PASS dropped writes advance the address, prefetch 0, window V<225/240, forced blank, DMA, replay");
  return 0;
}
