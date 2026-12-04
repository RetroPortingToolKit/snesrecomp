/* Header RAM size decoding in snes_loadRom: $FFD8 is log2(KiB); zero means
 * no RAM, valid sizes are 1 KiB << n up to 256 KiB, and larger or garbage
 * values clamp instead of overflowing the shift. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cart.h"
#include "snes.h"

static int loaded_ram_size;

void cart_load(Cart *cart, int type, uint8_t *rom, int rom_size, int ram_size) {
  (void)cart;
  (void)type;
  (void)rom;
  (void)rom_size;
  loaded_ram_size = ram_size;
}

static int fails;

static void check_ram(const char *what, uint8_t map_mode, uint8_t chipset,
                      uint8_t ram_byte, int want) {
  uint8_t rom[0x8000];
  Snes snes;
  Cart cart;
  const size_t header = 0x7fc0;
  memset(&snes, 0, sizeof snes);
  memset(&cart, 0, sizeof cart);
  snes.cart = &cart;
  memset(rom, 0, sizeof rom);
  memcpy(rom + header, "TEST HEADER          ", 21);
  rom[header + 0x15] = map_mode;
  rom[header + 0x16] = chipset;
  rom[header + 0x17] = 9;
  rom[header + 0x18] = ram_byte;
  rom[header + 0x19] = 1;
  rom[header + 0x1c] = 0x34;
  rom[header + 0x1d] = 0x12;
  rom[header + 0x1e] = 0xcb;
  rom[header + 0x1f] = 0xed;
  rom[header + 0x3c] = 0x00;
  rom[header + 0x3d] = 0x80;
  rom[0] = 0x78;
  loaded_ram_size = -1;
  if (!snes_loadRom(&snes, rom, sizeof rom)) {
    fprintf(stderr, "FAIL: %s: header did not load\n", what);
    fails++;
    return;
  }
  if (loaded_ram_size != want) {
    fprintf(stderr, "FAIL: %s: RAM size %d, want %d\n", what, loaded_ram_size, want);
    fails++;
  }
}

int main(void) {
  /* LoROM, ROM+RAM+battery ($FFD6 low nibble 2). */
  check_ram("size byte 0 is no SRAM", 0x20, 0x02, 0, 0);
  check_ram("size byte 1 is 2 KiB", 0x20, 0x02, 1, 2 * 1024);
  check_ram("size byte 3 is 8 KiB", 0x20, 0x02, 3, 8 * 1024);
  check_ram("size byte 8 is 256 KiB", 0x20, 0x02, 8, 256 * 1024);
  check_ram("size byte 9 clamps to 256 KiB", 0x20, 0x02, 9, 256 * 1024);
  check_ram("size byte 15 clamps to 256 KiB", 0x20, 0x02, 15, 256 * 1024);
  check_ram("garbage size byte 0x20 clamps without overflow", 0x20, 0x02, 0x20, 256 * 1024);
  check_ram("garbage size byte 0xFF clamps without overflow", 0x20, 0x02, 0xff, 256 * 1024);
  /* Cartridge type without RAM keeps ignoring the size byte. */
  check_ram("ROM-only type ignores size byte", 0x20, 0x00, 3, 0);
  /* HiROM goes through the same generic path. */
  check_ram("HiROM size byte 0 is no SRAM", 0x21, 0x02, 0, 0);
  check_ram("HiROM size byte 5 is 32 KiB", 0x21, 0x02, 5, 32 * 1024);
  /* A coprocessor board with its own RAM rule (DSP-1, type $03). */
  check_ram("DSP-1 size byte 0 is no SRAM", 0x20, 0x03, 0, 0);
  check_ram("DSP-1 size byte 1 is 2 KiB", 0x20, 0x03, 1, 2 * 1024);
  check_ram("DSP-1 garbage size byte clamps", 0x20, 0x03, 0xff, 256 * 1024);

  if (fails) return 1;
  puts("sram_size_header_test: PASS");
  return 0;
}
