/* Coprocessor boards are identified from header bytes only: a renamed image
 * (a translation or a hack) or one without an extended header maps the same
 * way as the original. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cart.h"
#include "snes.h"

static int loaded_type;

void cart_load(Cart *cart, int type, uint8_t *rom, int rom_size, int ram_size) {
  (void)cart;
  (void)rom;
  (void)rom_size;
  (void)ram_size;
  loaded_type = type;
}

static int check(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
  }
  return 0;
}

/* A LoROM header at $7FC0. developer is $FFDA; $33 marks an extended header,
 * whose $FFBF sub-type byte is ex_coprocessor. */
static void make_header(uint8_t *rom, uint8_t map_mode, uint8_t cartridge_type,
                        uint8_t developer, uint8_t ex_coprocessor) {
  const size_t header = 0x7fc0;
  memset(rom, 0, 0x8000);
  memcpy(rom + header, "SYNTHETIC TEST IMAGE ", 21);
  rom[header - 1] = ex_coprocessor;
  rom[header + 0x15] = map_mode;
  rom[header + 0x16] = cartridge_type;
  rom[header + 0x17] = 9;
  rom[header + 0x18] = 3;
  rom[header + 0x19] = 1;
  rom[header + 0x1a] = developer;
  rom[header + 0x1c] = 0x34;
  rom[header + 0x1d] = 0x12;
  rom[header + 0x1e] = 0xcb;
  rom[header + 0x1f] = 0xed;
  rom[header + 0x3c] = 0x00;
  rom[header + 0x3d] = 0x80;
  rom[0] = 0x78;
}

static int expect(Snes *snes, uint8_t *rom, int type, const char *msg) {
  loaded_type = -1;
  return check(snes_loadRom(snes, rom, 0x8000) && loaded_type == type, msg);
}

int main(void) {
  static uint8_t rom[0x8000];
  Snes snes;
  Cart cart;
  int fails = 0;

  memset(&snes, 0, sizeof snes);
  memset(&cart, 0, sizeof cart);
  snes.cart = &cart;

  make_header(rom, 0x32, 0x45, 0x33, 0);
  fails += expect(&snes, rom, CART_SDD1, "S-DD1 $32/$45 with extended header");
  make_header(rom, 0x32, 0x43, 0x01, 0);
  fails += expect(&snes, rom, CART_SDD1, "S-DD1 $32/$43 without extended header");
  make_header(rom, 0x22, 0x45, 0x01, 0);
  fails += expect(&snes, rom, CART_SDD1, "S-DD1 slow-ROM $22/$45");
  make_header(rom, 0x30, 0x45, 0x01, 0);
  fails += expect(&snes, rom, CART_LOROM,
                  "coprocessor id 4 on a plain LoROM map is not S-DD1");

  make_header(rom, 0x20, 0xf3, 0x33, 0x10);
  fails += expect(&snes, rom, CART_CX4, "Cx4 from the $FFBF sub-type");
  make_header(rom, 0x20, 0xf3, 0x01, 0);
  fails += expect(&snes, rom, CART_CX4, "Cx4 $20/$F3 without extended header");
  make_header(rom, 0x30, 0xf6, 0x33, 0x01);
  fails += expect(&snes, rom, CART_LOROM,
                  "other $F sub-types are not taken for Cx4");

  if (fails) return 1;
  puts("chip_header_test: PASS");
  return 0;
}
