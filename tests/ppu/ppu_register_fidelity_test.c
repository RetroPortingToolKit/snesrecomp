/* PPU register rules a CPU or DMA access sees, one per switch (the argument
 * names the rules switched off). Reuse the existing PPU fixture's host stubs. */
#define main ppu_sprite_limit_harness_main
#include "ppu_sprite_limit_test.c"
#undef main
#include <assert.h>
#include <stdlib.h>

extern bool (*g_ppu_beam_hook)(uint16_t, uint16_t *, uint16_t *);
static uint16_t clock_h = 128, clock_v = 1;
static bool beam(uint16_t adr, uint16_t *h, uint16_t *v) {
    (void)adr; *h = clock_h; *v = clock_v; return true;
}

static bool rule_on(int argc, char **argv, const char *name) {
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], name) == 0) return false;
    return true;
}

static void cgram_write(Ppu *p, uint8_t index, uint8_t lo, uint8_t hi) {
    ppu_write(p, 0x21, index);
    ppu_write(p, 0x22, lo);
    ppu_write(p, 0x22, hi);
}

int main(int argc, char **argv) {
    Ppu *p = ppu_init(); assert(p); ppu_reset(p);
    Snes snes = {0};
    snes.ppu = p;
    g_snes = &snes;
    ppu_write(p, 0, 0x8f); /* forced blank: every access lands */

    /* CGRAM words have 15 bits. */
    cgram_write(p, 3, 0x34, 0xff);
    assert(p->cgram[3] == (rule_on(argc, argv, "cgram15") ? 0x7f34 : 0xff34));

    /* PPU2 open bus: the bits $213B-$213D and $213F do not drive read the last
     * value read from PPU2. */
    const bool bus = true; /* both PPU buses are hardware state */
    p->cgram[4] = 0x0283;
    ppu_write(p, 0x21, 4);
    assert(ppu_read(p, 0x3b) == 0x83);
    assert(ppu_read(p, 0x3b) == (bus ? 0x82 : 0x02));
    p->hCount = 0x1a5; p->hCountSecond = false;
    assert(ppu_read(p, 0x3c) == 0xa5);
    assert(ppu_read(p, 0x3c) == (bus ? 0xa5 : 0x01));
    p->evenFrame = false; p->countersLatched = false;
    assert(ppu_read(p, 0x3f) == (bus ? 0x23 : 0x03)); /* bit 5 from $A5 */
    p->vCount = 0x100; p->vCountSecond = true;
    assert(ppu_read(p, 0x3d) == (bus ? 0x23 : 0x01)); /* bits 1-7 from $23 */

    /* A colour completed during rendering lands on the one the PPU reads (the
     * backdrop, no sub screen layer); the CPU's address still advances. */
    const bool cgw = rule_on(argc, argv, "cgramwrites");
    g_ppu_beam_hook = beam;
    ppu_write(p, 0, 0x0f);
    p->screenEnabled[1] = 0;
    p->cgram[0] = 0x1111; p->cgram[6] = 0x2222;
    cgram_write(p, 6, 0x45, 0x23);
    assert(p->cgram[0] == (cgw ? 0x2345 : 0x1111) && p->cgram[6] == (cgw ? 0x2222 : 0x2345));
    assert(p->cgramPointer == 7);
    p->cgram[0] = 0x1111;
    clock_h = 1096; cgram_write(p, 6, 0x67, 0x45); /* H-blank */
    assert(p->cgram[6] == 0x4567 && p->cgram[0] == 0x1111);
    clock_h = 128; clock_v = 0; cgram_write(p, 6, 0x00, 0x11); /* line 0 */
    assert(p->cgram[6] == 0x1100);
    clock_v = 225; cgram_write(p, 6, 0x00, 0x22); /* vblank */
    assert(p->cgram[6] == 0x2200);
    clock_v = 1; ppu_write(p, 0, 0x8f); cgram_write(p, 6, 0x00, 0x33); /* forced blank */
    assert(p->cgram[6] == 0x3300 && p->cgram[0] == 0x1111);
    ppu_write(p, 0, 0x0f);
    p->screenEnabled[1] = 1; cgram_write(p, 6, 0x00, 0x44); /* partial model (TODO in ppu.c): the CPU's address */
    assert(p->cgram[6] == 0x4400 && p->cgram[0] == 0x1111);
    p->screenEnabled[1] = 0;

    /* VRAM writes outside vblank and forced blank are dropped; the address
     * still advances. */
    const bool vw = rule_on(argc, argv, "vramwrites");
    ppu_write(p, 0x15, 0x80); /* increment after $2119 */
    ppu_write(p, 0x16, 0x10); ppu_write(p, 0x17, 0x00);
    p->vram[0x10] = 0x1234;
    clock_h = 1200; clock_v = 100; /* H-blank does not help */
    ppu_write(p, 0x18, 0xaa); ppu_write(p, 0x19, 0xbb);
    assert(p->vram[0x10] == (vw ? 0x1234 : 0xbbaa) && p->vramPointer == 0x11);
    clock_v = 225;
    ppu_write(p, 0x18, 0xcc); ppu_write(p, 0x19, 0xdd);
    assert(p->vram[0x11] == 0xddcc && p->vramPointer == 0x12);
    clock_v = 100; ppu_write(p, 0, 0x8f);
    ppu_write(p, 0x18, 0xee); ppu_write(p, 0x19, 0xff);
    assert(p->vram[0x12] == 0xffee && p->vramPointer == 0x13);
    ppu_write(p, 0, 0x0f);
    clock_v = 0; /* line 0 is not vblank */
    p->vram[0x13] = 0x1234;
    ppu_write(p, 0x18, 0x11); ppu_write(p, 0x19, 0x22);
    assert(p->vram[0x13] == (vw ? 0x1234 : 0x2211) && p->vramPointer == 0x14);
    clock_v = 100; /* replayed raster writes keep their effect */
    g_ppu_wlog_src = kPpuWlogReplay;
    ppu_write(p, 0x18, 0x33); ppu_write(p, 0x19, 0x44);
    g_ppu_wlog_src = kPpuWlogCpu;
    assert(p->vram[0x14] == 0x4433 && p->vramPointer == 0x15);
    g_ppu_beam_hook = NULL; /* a host without the beam hook stores as before */
    ppu_write(p, 0x18, 0x55); ppu_write(p, 0x19, 0x66);
    assert(p->vram[0x15] == 0x6655 && p->vramPointer == 0x16);
    g_ppu_beam_hook = beam;

    ppu_free(p);
    puts("register fidelity PASS");
    return 0;
}
