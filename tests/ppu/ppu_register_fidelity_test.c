/* PPU register rules a CPU or DMA access sees, one per switch (the argument
 * names the rules switched off). Reuse the existing PPU fixture's host stubs. */
#define main ppu_sprite_limit_harness_main
#include "ppu_sprite_limit_test.c"
#undef main
#include <assert.h>
#include <stdlib.h>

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
    ppu_write(p, 0, 0x8f); /* forced blank: every access lands */

    /* CGRAM words have 15 bits. */
    cgram_write(p, 3, 0x34, 0xff);
    assert(p->cgram[3] == (rule_on(argc, argv, "cgram15") ? 0x7f34 : 0xff34));

    ppu_free(p);
    puts("register fidelity PASS");
    return 0;
}
