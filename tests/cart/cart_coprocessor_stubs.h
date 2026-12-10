/* Inert coprocessor entry points so a test can link the real cart.c without
 * the coprocessor implementations. Plain LoROM/HiROM carts never reach them. */
#ifndef CART_COPROCESSOR_STUBS_H
#define CART_COPROCESSOR_STUBS_H

#include <stdbool.h>
#include <stdint.h>

#include "snes/cart.h"
#include "snes/cx4.h"
#include "snes/dsp1.h"
#include "snes/sa1.h"
#include "snes/sdd1.h"
#include "snes/superfx.h"

#define STUB_UNUSED(x) ((void)(x))

Cx4 *cx4_create(const uint8_t *r, uint32_t n, uint8_t *m, uint32_t s) {
  STUB_UNUSED(r); STUB_UNUSED(n); STUB_UNUSED(m); STUB_UNUSED(s); return NULL;
}
void cx4_destroy(Cx4 *c) { STUB_UNUSED(c); }
int cx4_load_firmware(Cx4 *c, const char *p) { STUB_UNUSED(c); STUB_UNUSED(p); return 0; }
int cx4_owns_bus(const Cx4 *c) { STUB_UNUSED(c); return 0; }
uint8_t cx4_read(Cx4 *c, uint16_t a) { STUB_UNUSED(c); STUB_UNUSED(a); return 0; }
uint8_t cx4_read_vector_override(Cx4 *c, uint16_t a) { STUB_UNUSED(c); STUB_UNUSED(a); return 0; }
void cx4_sync(Cx4 *c, uint64_t t) { STUB_UNUSED(c); STUB_UNUSED(t); }
void cx4_write(Cx4 *c, uint16_t a, uint8_t v) { STUB_UNUSED(c); STUB_UNUSED(a); STUB_UNUSED(v); }

Dsp1 *dsp1_create(void) { return NULL; }
void dsp1_destroy(Dsp1 *d) { STUB_UNUSED(d); }
int dsp1_load_firmware(Dsp1 *d, const char *p) { STUB_UNUSED(d); STUB_UNUSED(p); return 0; }
int dsp1_load_variant_firmware(Dsp1 *d, int v, const char *p) {
  STUB_UNUSED(d); STUB_UNUSED(v); STUB_UNUSED(p); return 0;
}
uint8_t dsp1_read(Dsp1 *d, uint16_t a) { STUB_UNUSED(d); STUB_UNUSED(a); return 0; }
void dsp1_sync(Dsp1 *d, uint64_t t) { STUB_UNUSED(d); STUB_UNUSED(t); }
void dsp1_write(Dsp1 *d, uint16_t a, uint8_t v) { STUB_UNUSED(d); STUB_UNUSED(a); STUB_UNUSED(v); }

Sa1 *sa1_create(uint8_t *r, uint32_t n, uint8_t *m, uint32_t s) {
  STUB_UNUSED(r); STUB_UNUSED(n); STUB_UNUSED(m); STUB_UNUSED(s); return NULL;
}
void sa1_destroy(Sa1 *s) { STUB_UNUSED(s); }
uint8_t *sa1_cpu_memory_ptr(Sa1 *s, uint8_t b, uint16_t a) {
  STUB_UNUSED(s); STUB_UNUSED(b); STUB_UNUSED(a); return NULL;
}
uint8_t sa1_cpu_read(Sa1 *s, uint8_t b, uint16_t a, uint8_t ob) {
  STUB_UNUSED(s); STUB_UNUSED(b); STUB_UNUSED(a); return ob;
}
void sa1_cpu_write(Sa1 *s, uint8_t b, uint16_t a, uint8_t d) {
  STUB_UNUSED(s); STUB_UNUSED(b); STUB_UNUSED(a); STUB_UNUSED(d);
}
void sa1_set_cpu_bus_address(Sa1 *s, uint32_t a) { STUB_UNUSED(s); STUB_UNUSED(a); }
void sa1_sync(Sa1 *s, uint64_t t) { STUB_UNUSED(s); STUB_UNUSED(t); }

Sdd1 *sdd1_create(const uint8_t *r, uint32_t n, uint8_t *m, uint32_t s) {
  STUB_UNUSED(r); STUB_UNUSED(n); STUB_UNUSED(m); STUB_UNUSED(s); return NULL;
}
void sdd1_destroy(Sdd1 *s) { STUB_UNUSED(s); }
bool sdd1_cpu_read(Sdd1 *s, uint32_t a, uint8_t *d) { STUB_UNUSED(s); STUB_UNUSED(a); STUB_UNUSED(d); return false; }
uint32_t sdd1_lorom_window_offset(Sdd1 *s, uint8_t b, uint16_t a) {
  STUB_UNUSED(s); STUB_UNUSED(b); STUB_UNUSED(a); return 0;
}
uint32_t sdd1_mmc_offset(Sdd1 *s, uint32_t a) { STUB_UNUSED(s); STUB_UNUSED(a); return 0; }
uint8_t sdd1_mmc_read(Sdd1 *s, uint32_t a) { STUB_UNUSED(s); STUB_UNUSED(a); return 0; }
uint8_t sdd1_read(Sdd1 *s, uint16_t a) { STUB_UNUSED(s); STUB_UNUSED(a); return 0; }
void sdd1_sync(Sdd1 *s, uint64_t t) { STUB_UNUSED(s); STUB_UNUSED(t); }
void sdd1_write(Sdd1 *s, uint16_t a, uint8_t v) { STUB_UNUSED(s); STUB_UNUSED(a); STUB_UNUSED(v); }

SuperFx *superfx_create(uint8_t *r, uint32_t n, uint8_t *m, uint32_t s) {
  STUB_UNUSED(r); STUB_UNUSED(n); STUB_UNUSED(m); STUB_UNUSED(s); return NULL;
}
void superfx_destroy(SuperFx *f) { STUB_UNUSED(f); }
uint8_t superfx_cpu_read_io(SuperFx *f, uint16_t a) { STUB_UNUSED(f); STUB_UNUSED(a); return 0; }
uint8_t superfx_cpu_read_ram(SuperFx *f, uint32_t a, uint8_t ob) { STUB_UNUSED(f); STUB_UNUSED(a); return ob; }
uint8_t superfx_cpu_read_rom(SuperFx *f, uint32_t a, uint8_t ob) { STUB_UNUSED(f); STUB_UNUSED(a); return ob; }
void superfx_cpu_write_io(SuperFx *f, uint16_t a, uint8_t v) { STUB_UNUSED(f); STUB_UNUSED(a); STUB_UNUSED(v); }
void superfx_cpu_write_ram(SuperFx *f, uint32_t a, uint8_t v) { STUB_UNUSED(f); STUB_UNUSED(a); STUB_UNUSED(v); }
void superfx_sync(SuperFx *f, uint64_t t) { STUB_UNUSED(f); STUB_UNUSED(t); }

/* cart_reset and cart_saveload reach these. --gc-sections drops them on ELF
 * and Mach-O, but MinGW's lld still resolves them, so they need bodies. */
struct SaveLoadInfo;
void cx4_reset(Cx4 *c) { STUB_UNUSED(c); }
void cx4_saveload(Cx4 *c, struct SaveLoadInfo *sli) { STUB_UNUSED(c); STUB_UNUSED(sli); }
void dsp1_reset(Dsp1 *d) { STUB_UNUSED(d); }
void dsp1_saveload(Dsp1 *d, struct SaveLoadInfo *sli) { STUB_UNUSED(d); STUB_UNUSED(sli); }
void sa1_reset(Sa1 *s) { STUB_UNUSED(s); }
void sa1_saveload(Sa1 *s, struct SaveLoadInfo *sli) { STUB_UNUSED(s); STUB_UNUSED(sli); }
void sdd1_reset(Sdd1 *s) { STUB_UNUSED(s); }
void sdd1_saveload(Sdd1 *s, struct SaveLoadInfo *sli) { STUB_UNUSED(s); STUB_UNUSED(sli); }
void superfx_reset(SuperFx *f) { STUB_UNUSED(f); }
void superfx_saveload(SuperFx *f, struct SaveLoadInfo *sli) { STUB_UNUSED(f); STUB_UNUSED(sli); }
uint32_t snes_saveload_get_version(void) { return 0; }

#endif
