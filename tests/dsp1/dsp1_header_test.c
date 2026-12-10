#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cart.h"
#include "snes.h"

static int loaded_type;
static int loaded_rom_size;
static int loaded_ram_size;

void cart_load(Cart *cart, int type, uint8_t *rom, int rom_size, int ram_size) {
  (void)cart;
  (void)rom;
  loaded_type = type;
  loaded_rom_size = rom_size;
  loaded_ram_size = ram_size;
}

static int check(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
  }
  return 0;
}

static void make_lorom_header(uint8_t *rom, uint8_t map_mode,
                              uint8_t cartridge_type) {
  const size_t header = 0x7fc0;
  memset(rom, 0, 0x8000);
  memcpy(rom + header, "SUPER MARIO KART     ", 21);
  rom[header + 0x15] = map_mode;
  rom[header + 0x16] = cartridge_type;
  rom[header + 0x17] = 9;
  rom[header + 0x18] = 1;
  rom[header + 0x19] = 1;
  rom[header + 0x1c] = 0x34;
  rom[header + 0x1d] = 0x12;
  rom[header + 0x1e] = 0xcb;
  rom[header + 0x1f] = 0xed;
  rom[header + 0x3c] = 0x00;
  rom[header + 0x3d] = 0x80;
  rom[0] = 0x78;
}

int main(void) {
  uint8_t rom[0x8000];
  Snes snes;
  Cart cart;
  int fails = 0;

  memset(&snes, 0, sizeof snes);
  memset(&cart, 0, sizeof cart);
  snes.cart = &cart;

  make_lorom_header(rom, 0x20, 0x03);
  fails += check(snes_loadRom(&snes, rom, sizeof rom),
                 "DSP-1 header loads");
  fails += check(loaded_type == CART_DSP1,
                 "$FFD6 low nibble identifies NEC DSP");
  fails += check(loaded_rom_size == 0x8000,
                 "synthetic ROM keeps its power-of-two size");
  fails += check(loaded_ram_size == 0x800,
                 "SMK header declares 2 KiB SRAM");

  make_lorom_header(rom, 0x31, 0x05);
  fails += check(snes_loadRom(&snes, rom, sizeof rom),
                 "$31/$05 HiROM DSP-1 header loads");
  fails += check(loaded_type == CART_DSP1_HIROM,
                 "SMK $31/$05 header selects HiROM DSP-1 mapping");
  fails += check(loaded_ram_size == 0x800,
                 "converted SMK keeps 2 KiB SRAM");

  /* The board comes from the header fields, not the title: a renamed image
   * (a translation or a hack) with a HiROM DSP signature maps the same way. */
  static const uint8_t hirom_dsp[][2] = {{0x31, 0x05}, {0x31, 0x03}, {0x21, 0x03}};
  for (size_t i = 0; i < sizeof hirom_dsp / sizeof hirom_dsp[0]; i++) {
    loaded_type = 0;
    make_lorom_header(rom, hirom_dsp[i][0], hirom_dsp[i][1]);
    memcpy(rom + 0x7fc0, "ANOTHER TITLE        ", 21);
    char msg[96];
    snprintf(msg, sizeof msg, "renamed $%02X/$%02X header loads as HiROM DSP-1",
             hirom_dsp[i][0], hirom_dsp[i][1]);
    fails += check(snes_loadRom(&snes, rom, sizeof rom) &&
                   loaded_type == CART_DSP1_HIROM, msg);
  }

  loaded_type = 0;
  loaded_ram_size = -1;
  make_lorom_header(rom, 0x23, 0x00);
  fails += check(snes_loadRom(&snes, rom, sizeof rom),
                 "plain LoROM header loads");
  fails += check(loaded_type == CART_LOROM,
                 "$FFD5 map nibble is not mistaken for a DSP");
  fails += check(loaded_ram_size == 0,
                 "plain ROM does not gain phantom SRAM");

  /* DSP-2 and DSP-4 headers use the LoROM NEC DSP board. */
  loaded_type = 0;
  make_lorom_header(rom, 0x30, 0x03);
  fails += check(snes_loadRom(&snes, rom, sizeof rom) &&
                     loaded_type == CART_DSP1,
                 "$30/$03 header loads on the LoROM NEC DSP board");
  loaded_type = 0;
  make_lorom_header(rom, 0x20, 0x05);
  fails += check(snes_loadRom(&snes, rom, sizeof rom) &&
                     loaded_type == CART_DSP1,
                 "$20/$05 header loads on the LoROM NEC DSP board");

  /* $30/$05 is DSP-1 on a fast LoROM board unless the developer id ($FFDA)
   * is $B2, which marks DSP-3. */
  loaded_type = 0;
  make_lorom_header(rom, 0x30, 0x05);
  fails += check(snes_loadRom(&snes, rom, sizeof rom) &&
                     loaded_type == CART_DSP1,
                 "$30/$05 header loads as LoROM DSP-1");
  loaded_type = 0;
  make_lorom_header(rom, 0x30, 0x05);
  rom[0x7fda] = 0xb2;
  fails += check(snes_loadRom(&snes, rom, sizeof rom) &&
                     loaded_type == CART_DSP1,
                 "$30/$05 with developer id $B2 loads on the LoROM NEC DSP board");

  /* Variant rules: map mode, cartridge type, developer id. */
  static const struct {
    uint8_t map, type, dev;
    NecDspVariant want;
  } variants[] = {
      {0x20, 0x03, 0x00, NEC_DSP_1}, {0x20, 0x05, 0x00, NEC_DSP_2},
      {0x30, 0x05, 0x00, NEC_DSP_1}, {0x30, 0x05, 0xb1, NEC_DSP_1},
      {0x30, 0x05, 0xb2, NEC_DSP_3}, {0x30, 0x03, 0x00, NEC_DSP_4},
      {0x30, 0x03, 0xb2, NEC_DSP_4}, {0x21, 0x03, 0x00, NEC_DSP_1},
      {0x21, 0x05, 0x00, NEC_DSP_1}, {0x31, 0x03, 0x00, NEC_DSP_1},
      {0x31, 0x05, 0xb2, NEC_DSP_1}, {0x20, 0x00, 0x00, NEC_DSP_NONE},
      {0x23, 0x03, 0x00, NEC_DSP_NONE}, {0x30, 0x00, 0x00, NEC_DSP_NONE},
      {0x31, 0x00, 0x00, NEC_DSP_NONE}, {0x20, 0x13, 0x00, NEC_DSP_NONE},
      {0x30, 0x25, 0x00, NEC_DSP_NONE}, {0x20, 0xf3, 0x00, NEC_DSP_NONE},
      {0x35, 0x03, 0x00, NEC_DSP_NONE},
  };
  for (size_t i = 0; i < sizeof variants / sizeof variants[0]; i++) {
    char msg[96];
    snprintf(msg, sizeof msg, "variant for map $%02X type $%02X dev $%02X",
             variants[i].map, variants[i].type, variants[i].dev);
    fails += check(cart_nec_dsp_variant(variants[i].map, variants[i].type,
                                        variants[i].dev) == variants[i].want,
                   msg);
  }
  /* Non-DSP headers are not claimed. */
  loaded_type = 0;
  make_lorom_header(rom, 0x20, 0x00);
  fails += check(snes_loadRom(&snes, rom, sizeof rom) &&
                     loaded_type == CART_LOROM,
                 "plain $20/$00 header stays LoROM");

  /* $30/$05 is DSP-1 on a fast LoROM board unless the developer id ($FFDA)
   * is $B2, which marks DSP-3. */
  loaded_type = 0;
  make_lorom_header(rom, 0x30, 0x05);
  fails += check(snes_loadRom(&snes, rom, sizeof rom) &&
                     loaded_type == CART_DSP1,
                 "$30/$05 header loads as LoROM DSP-1");
  loaded_type = 0;
  make_lorom_header(rom, 0x30, 0x05);
  rom[0x7fda] = 0xb2;
  fails += check(snes_loadRom(&snes, rom, sizeof rom) &&
                     loaded_type == CART_DSP1,
                 "$30/$05 with developer id $B2 loads on the LoROM NEC DSP board");

  if (fails) return 1;
  puts("dsp1_header_test: PASS");
  return 0;
}
