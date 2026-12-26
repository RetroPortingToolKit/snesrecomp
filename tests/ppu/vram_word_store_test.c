/* A 16-bit STA $2118 from compiled code (WriteRegWord) is two byte writes on
 * the bus, $2118 then $2119. Both must reach the raster journal: a beam-owned
 * host draws a field by restoring its start and replaying the journal, so a
 * word that reached live VRAM but not the journal is drawn one field late
 * (Secret of Evermore: tiles uploaded word by word in the NMI handler, after
 * its DMAs, showed up a field after MesenCE drew them). */
#include <assert.h>
#include "../../runner/src/common_rtl.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

/* The test links the PPU alone: the beam does not move (the test sets vPos
 * itself) and the widescreen shadow is not under test. */
Snes *g_snes;
CpuState g_cpu;
void snes_sync_master_clock(Snes *snes, uint64_t master_clock) { (void)snes; (void)master_clock; }
void snes_refresh_charge(void) {}
/* The APU port log's switch (apu.c is not linked): the PE linker keeps it too. */
int g_apu_port_log = -1;
/* WriteReg's SA-1 window clock (no SA-1 here): the PE linker keeps it. */
bool sa1_timing_is_hybrid(void) { abort(); }
uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback) {
  (void)adr; (void)fallback; abort();
}
uint32_t snes_refresh_stall(const Snes *snes, uint64_t start, uint32_t lead) {
  (void)snes; (void)start; (void)lead; abort();
}
static unsigned shadow_writes;
void WsShadowOnVramWrite(uint16_t address, uint16_t value) { (void)address; (void)value; ++shadow_writes; }

static Snes s_test_snes;
static Ppu s_test_ppu;

static void set_vmain(Ppu *p, uint8_t vmain, uint16_t word) {
  ppu_write(p, 0x15, vmain);
  ppu_write(p, 0x16, (uint8_t)word);
  ppu_write(p, 0x17, (uint8_t)(word >> 8));
}

int main(void) {
  Ppu *p = &s_test_ppu;
  memset(&s_test_snes, 0, sizeof(s_test_snes));
  g_snes = &s_test_snes; s_test_snes.ppu = p; g_ppu = p;
  ppu_reset(p);
  p->inidisp = 0x80; /* forced blank: VRAM is writable on every line */

  /* Increment after the high byte (VMAIN bit 7): one word per store. */
  s_test_snes.vPos = 225; ppu_rasterBeginPicture(p);
  s_test_snes.vPos = 230;
  set_vmain(p, 0x80, 0x1000);
  WriteRegWord(0x2118, 0xbeef);
  WriteRegWord(0x2118, 0x1234);
  CHECK(p->vram[0x1000] == 0xbeef && p->vram[0x1001] == 0x1234);
  CHECK(p->vramPointer == 0x1002);

  /* The field's replay starts from the field's own start (no words yet) and
   * must reproduce both words from the journal alone. */
  s_test_snes.vPos = 225; ppu_rasterFieldBoundary();
  CHECK(ppu_rasterReplayReady());
  ppu_rasterRenderBegin(p);
  CHECK(p->vram[0x1000] == 0 && p->vram[0x1001] == 0);
  ppu_rasterApplyLine(p, 0);
  CHECK(p->vram[0x1000] == 0xbeef && p->vram[0x1001] == 0x1234);
  ppu_rasterRenderEnd(p);
  CHECK(p->vram[0x1000] == 0xbeef && p->vramPointer == 0x1002);
  CHECK(shadow_writes == 4); /* one per byte, as for two byte stores; the replay adds none */

  /* Increment after the low byte: the high byte lands in the next word, as
   * two byte stores put it. */
  set_vmain(p, 0x00, 0x2000);
  WriteRegWord(0x2118, 0x5678);
  CHECK(p->vram[0x2000] == 0x0078 && p->vram[0x2001] == 0x5600);
  CHECK(p->vramPointer == 0x2001);

  puts("VRAM word store: PASS two byte writes, journaled for the field's replay, VMAIN increment rule");
  return 0;
}
