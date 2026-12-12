/* LoROM Game Pak RAM must be symmetric: every address a read reaches in
 * banks $70-$7D and $F0-$FF ($0000-$7FFF) is also reachable by a write. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snes/cart.h"
#include "snes/snes.h"
#include "cart_coprocessor_stubs.h"

/* cart_reset and cart_saveload reach these; the PE linker keeps them even
 * though this test never calls either. */
uint32_t snes_saveload_get_version(void) { abort(); }
void superfx_saveload(SuperFx *fx, struct SaveLoadInfo *sli) { (void)fx; (void)sli; abort(); }
void cx4_saveload(Cx4 *c, struct SaveLoadInfo *sli) { (void)c; (void)sli; abort(); }
void dsp1_saveload(Dsp1 *d, struct SaveLoadInfo *sli) { (void)d; (void)sli; abort(); }
void sdd1_saveload(Sdd1 *s, struct SaveLoadInfo *sli) { (void)s; (void)sli; abort(); }
void sa1_saveload(Sa1 *s, struct SaveLoadInfo *sli) { (void)s; (void)sli; abort(); }
void sa1_reset(Sa1 *s) { (void)s; abort(); }
void cx4_reset(Cx4 *c) { (void)c; abort(); }
void dsp1_reset(Dsp1 *d) { (void)d; abort(); }
void sdd1_reset(Sdd1 *s) { (void)s; abort(); }
void superfx_reset(SuperFx *f) { (void)f; abort(); }

static int g_failures;

static void check(int cond, const char *what) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", what);
    g_failures++;
  }
}

int main(void) {
  static uint8_t rom[0x8000];
  static Snes snes;
  static Cart cart;
  memset(&snes, 0, sizeof snes);
  memset(&cart, 0, sizeof cart);
  snes.cart = &cart;
  cart.snes = &snes;
  rom[0] = 0x11;
  cart_load(&cart, CART_LOROM, rom, sizeof rom, 0x2000);

  /* Bank $F0 write is visible through $F0 and through its $70 mirror. */
  cart_write(&cart, 0xf0, 0x0000, 0xa5);
  check(cart_read(&cart, 0xf0, 0x0000) == 0xa5, "write $F0:0000 reads back via $F0");
  check(cart_read(&cart, 0x70, 0x0000) == 0xa5, "write $F0:0000 reads back via $70");
  cart_write(&cart, 0xf0, 0x1234, 0x5a);
  check(cart_read(&cart, 0x70, 0x1234) == 0x5a, "write $F0:1234 reads back via $70");

  /* Neighboring banks keep working: $70 write seen in $F0, $F1 distinct slot. */
  cart_write(&cart, 0x70, 0x0100, 0x3c);
  check(cart_read(&cart, 0xf0, 0x0100) == 0x3c, "write $70:0100 reads back via $F0");
  cart_write(&cart, 0xf1, 0x0200, 0x77);
  check(cart_read(&cart, 0xf1, 0x0200) == 0x77, "write $F1:0200 reads back via $F1");

  /* $8000-$FFFF in bank $F0 is ROM, not RAM: the write must not land. */
  cart_write(&cart, 0xf0, 0x8000, 0xee);
  check(cart_read(&cart, 0xf0, 0x8000) == 0x11, "write $F0:8000 does not touch ROM");

  if (g_failures) return 1;
  puts("cart_lorom_sram_test: PASS");
  return 0;
}
