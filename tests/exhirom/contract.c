/* Compile against the current engine. Coprocessor stubs are never selected. */
#include "cart_coprocessor_stubs.h"
#include "snes/exhirom.h"
#include <stdio.h>
#include <stdlib.h>

static Snes machine;
static Cart cart;
static uint8_t backing[0x800000];

void cpu_trace_offrails(const char *what, uint32_t pc) {
    (void)what; (void)pc;
}

static void mismatch(const char *kind, unsigned bank, unsigned addr,
                     unsigned actual, unsigned expected) {
    fprintf(stderr, "%s $%02x:%04x got %x expected %x\n",
            kind, bank, addr, actual, expected);
    exit(1);
}

int detects_plain(const uint8_t *image, size_t size) {
    return plain_exhirom_header(image, size);
}

int verify_header(const uint8_t *file, int size, int prefix, unsigned expected_ram) {
    machine.cart = &cart;
    if (!snes_loadRom(&machine, file, size + prefix)) return 0;
    fflush(stdout);
    return cart.type == CART_EXHIROM && cart.romImageSize == (unsigned)size &&
           cart.ramSize == expected_ram &&
           cart_read(&cart, 0, 0xfffc) == 0x34 && cart_read(&cart, 0, 0xfffd) == 0x92;
}

void begin_rom_geometry(unsigned size, int lj3m) {
    cart.type = CART_EXHIROM;
    cart.rom = backing;
    cart.romSize = sizeof backing;
    cart.romImageSize = size;
    cart.exhiromBoard = lj3m ? EXHIROM_BOARD_LJ3M_01 : EXHIROM_BOARD_GENERIC;
}

int32_t runtime_offset(uint8_t bank, uint16_t address) {
    const uint8_t *p = cart_getRomPtr(&cart, bank, address);
    return p ? (int32_t)(p - backing) : -1;
}

void finish_loaded_cart(void) {
    free(cart.rom);
    free(cart.ram);
    cart.rom = NULL;
    cart.ram = NULL;
}

void verify_sram(unsigned size, int lj3m) {
    begin_rom_geometry(0x600000, lj3m);
    cart.ramSize = size;
    cart.ram = size ? calloc(size, 1) : NULL;
    if (size && !cart.ram) abort();
    /* Pass 0 exercises every hole first. Any stray write remains visible in
     * the raw RAM scan. Pass 1 tests each mapped address independently. */
    for (unsigned pass = 0; pass <= 1; ++pass) {
        for (unsigned bank = 0; bank < 256; ++bank) {
            int wired = lj3m ? (bank >= 0x80 && bank <= 0xbf) :
                ((bank >= 0x20 && bank <= 0x3f) || (bank >= 0xa0 && bank <= 0xbf));
            for (unsigned addr = 0; addr <= 0xffff; ++addr) {
                int mapped = size && wired && addr >= 0x6000 && addr < 0x8000;
                if ((unsigned)mapped != pass) continue;
                unsigned expected = pass ? 0xb7 : 0;
                cart_write(&cart, bank, addr, 0xb7);
                unsigned got = cart_read(&cart, bank, addr);
                if (got != expected) mismatch("SRAM bus", bank, addr, got, expected);
                if (pass) {
                    unsigned slot = ((bank % 64) * 8192 + addr - 0x6000) % size;
                    if (cart.ram[slot] != expected)
                        mismatch("SRAM offset", bank, addr, cart.ram[slot], expected);
                    cart.ram[slot] = 0;
                }
            }
        }
        for (unsigned i = 0; i < size; ++i) {
            if (cart.ram[i]) mismatch("unexpected SRAM write", 0, i, cart.ram[i], 0);
        }
    }
    free(cart.ram);
    cart.ram = NULL;
}
