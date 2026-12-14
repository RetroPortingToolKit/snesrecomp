#ifndef CART_H
#define CART_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct Cart Cart;
typedef struct SuperFx SuperFx;
typedef struct Cx4 Cx4;
typedef struct Dsp1 Dsp1;
typedef struct Sa1 Sa1;
typedef struct Sdd1 Sdd1;

#include "snes.h"

typedef enum {
  EXHIROM_BOARD_GENERIC,
  EXHIROM_BOARD_LJ3M_01
} ExHiRomBoard;

struct Cart {
  Snes* snes;
  uint8_t type;
  /* Set by the host after loading when the PCB wiring is known. */
  ExHiRomBoard exhiromBoard;

  uint8_t* rom;
  uint32_t romSize;
  /* Headerless source bytes, before power-of-two bus mirroring. Host metadata. */
  uint32_t romImageSize;
  uint8_t* ram;
  uint32_t ramSize;
  const uint64_t* masterClock;
  uint32_t cpuBusAddress;
  SuperFx* superfx;
  Cx4* cx4;
  Dsp1* dsp1;
  Sa1* sa1;
  Sdd1* sdd1;
};

#define CART_LOROM        1
#define CART_HIROM        2
#define CART_SUPERFX      3
#define CART_CX4          4
#define CART_DSP1         5
#define CART_DSP1_HIROM   6
#define CART_SA1          7
#define CART_SDD1 8
#define CART_EXHIROM 9

/* Plain cartridge RAM area. If no SRAM decodes here, the A-bus is undriven. */
static inline bool cart_is_plain_ram_area(const Cart *cart, uint8_t bank, uint16_t adr) {
  return cart && (cart->type == CART_LOROM || cart->type == CART_HIROM ||
                  cart->type == CART_EXHIROM) && !(bank & 0x40) &&
         adr >= 0x6000 && adr < 0x8000;
}

static inline bool cart_is_hirom_sram_window(const Cart *cart, uint8_t bank, uint16_t adr) {
  if (!cart || adr < 0x6000 || adr >= 0x8000 || (bank & 0x40)) return false;
  if (cart->type == CART_HIROM) return true;
  if (cart->type != CART_EXHIROM) return false;
  if (cart->exhiromBoard == EXHIROM_BOARD_LJ3M_01) return bank >= 0x80;
  return (bank & 0x20) != 0;
}

/* NEC uPD7725 DSP family. The boards are wired alike; the firmware differs.
 * The variant comes from the header alone: map mode ($FFD5), cartridge type
 * ($FFD6) and developer id ($FFDA).
 *   LoROM $20/$03 -> DSP-1        LoROM $20/$05 -> DSP-2
 *   LoROM $30/$05 -> DSP-1, or DSP-3 when the developer id is $B2
 *   LoROM $30/$03 -> DSP-4
 *   HiROM $21/$31 with type $03 or $05 -> DSP-1 */
typedef enum NecDspVariant {
  NEC_DSP_NONE = 0,
  NEC_DSP_1,
  NEC_DSP_2,
  NEC_DSP_3,
  NEC_DSP_4,
} NecDspVariant;

static inline NecDspVariant cart_nec_dsp_variant(uint8_t map_mode,
                                                 uint8_t cartridge_type,
                                                 uint8_t developer_id) {
  bool dsp_type = cartridge_type == 0x03 || cartridge_type == 0x05;
  switch (map_mode) {
    case 0x20:
      if (cartridge_type == 0x03) return NEC_DSP_1;
      if (cartridge_type == 0x05) return NEC_DSP_2;
      return NEC_DSP_NONE;
    case 0x30:
      if (cartridge_type == 0x03) return NEC_DSP_4;
      if (cartridge_type == 0x05)
        return developer_id == 0xb2 ? NEC_DSP_3 : NEC_DSP_1;
      return NEC_DSP_NONE;
    case 0x21:
    case 0x31:
      return dsp_type ? NEC_DSP_1 : NEC_DSP_NONE;
    default:
      return NEC_DSP_NONE;
  }
}

/* True for the HiROM-mapped NEC DSP board (map mode low nibble 1). */
static inline bool cart_nec_dsp_map_is_hirom(uint8_t map_mode) {
  return (map_mode & 0x0f) == 1;
}

static inline bool cart_has_sa1(const Cart *cart) {
  return cart && cart->type == CART_SA1 && cart->sa1;
}

static inline bool cart_has_sdd1(const Cart *cart) {
  return cart && cart->type == CART_SDD1 && cart->sdd1;
}

static inline bool cart_has_dsp1(const Cart* cart) {
  return cart &&
         (cart->type == CART_DSP1 || cart->type == CART_DSP1_HIROM);
}

/* True when (bank, adr) lands in the Capcom Cx4's CPU-visible window:
 * banks $00-$3F / $80-$BF, address $6000-$7FFF. Callers on the fast bus
 * paths (cpu_state.c) use this to route to cart_read/cart_write instead of
 * falling through to a ROM pointer. */
static inline bool cart_is_cx4_window(const Cart* cart, uint8_t bank,
                                      uint16_t adr) {
  return cart && cart->type == CART_CX4 && adr >= 0x6000 && adr < 0x8000 &&
         (bank < 0x40 || (bank >= 0x80 && bank < 0xc0));
}

/* Game Pak RAM's second CPU-visible view on a SuperFX board: banks
 * $00-$3F / $80-$BF, $6000-$7FFF, an 8 KB mirror of the first 8 KB of GSU RAM
 * (the $70-$71 banks are the full view). Titles that keep CPU-side state in
 * Game Pak RAM address it here, through the data bank, rather than long. */
static inline bool cart_is_superfx_ram_window(const Cart* cart, uint8_t bank,
                                              uint16_t adr) {
  return cart && cart->type == CART_SUPERFX && cart->superfx &&
         adr >= 0x6000 && adr < 0x8000 &&
         (bank < 0x40 || (bank >= 0x80 && bank < 0xc0));
}

/* NEC DSP host port. Two board layouts:
 * - HiROM: banks $00-$1F / $80-$9F, $6000-$7FFF. A12 selects the register:
 *   $6000-$6FFF is DR and $7000-$7FFF is SR. Battery RAM is at
 *   $20-$3F / $A0-$BF:$6000-$7FFF.
 * - LoROM: with up to 1 MB of ROM, banks $20-$3F / $A0-$BF, $8000-$FFFF;
 *   with more ROM, banks $60-$6F / $E0-$EF, $0000-$7FFF. A14 selects the
 *   register (DR in the lower 16 KB, SR in the upper). Battery RAM is in the
 *   usual LoROM $70-$7D window. */
static inline bool cart_is_dsp1_window(const Cart* cart, uint8_t bank,
                                       uint16_t adr) {
  if (!cart_has_dsp1(cart)) return false;
  const uint8_t b = bank & 0x7f;
  if (cart->type == CART_DSP1_HIROM)
    return adr >= 0x6000 && adr < 0x8000 && b < 0x20;
  if (cart->romSize > 0x100000)
    return adr < 0x8000 && b >= 0x60 && b < 0x70;
  return adr >= 0x8000 && b >= 0x20 && b < 0x40;
}

static inline uint16_t cart_dsp1_register(const Cart* cart, uint16_t adr) {
  return (uint16_t)((adr >> (cart->type == CART_DSP1_HIROM ? 12 : 14)) & 1u);
}

/* HiROM DSP boards keep battery RAM apart from the DSP port, at
 * $20-$3F / $A0-$BF:$6000-$7FFF. LoROM DSP boards use the usual $70-$7D window. */
static inline bool cart_is_dsp1_sram_window(const Cart* cart, uint8_t bank,
                                            uint16_t adr) {
  return cart && cart->type == CART_DSP1_HIROM && adr >= 0x6000 && adr < 0x8000 &&
         ((bank >= 0x20 && bank < 0x40) ||
          (bank >= 0xa0 && bank < 0xc0));
}

/* S-DD1 decompression chip registers:
 * banks $00-$3F / $80-$BF, addresses $4800-$4807. */
static inline bool cart_is_sdd1_window(const Cart* cart, uint8_t bank,
                                       uint16_t adr) {
  return cart && cart->type == CART_SDD1 && adr >= 0x4800 && adr < 0x4808 &&
         (bank < 0x40 || (bank >= 0x80 && bank < 0xc0));
}

void cart_sync_coprocessors(Cart *cart, uint64_t master_clock);
void cart_set_master_clock_source(Cart *cart, const uint64_t *master_clock);
void cart_note_cpu_bus(Cart *cart, uint8_t bank, uint16_t address);

// TODO: how to handle reset & load? (especially where to init ram)

Cart* cart_init(Snes* snes);
void cart_free(Cart* cart);
void cart_reset(Cart* cart); // will reset special chips etc, general reading is set up in load
void cart_load(Cart* cart, int type, uint8_t* rom, int romSize, int ramSize); // TODO: figure out how to handle (battery, cart-chips etc)
uint8_t cart_read(Cart* cart, uint8_t bank, uint16_t adr);
void cart_write(Cart* cart, uint8_t bank, uint16_t adr, uint8_t val);
void cart_saveload(Cart *cart, SaveLoadInfo *sli);
// Resolve a CPU-visible address to stable cartridge storage. Standard carts
// return ROM only; SA-1 may also return its I-RAM or BW-RAM backing. Returns
// NULL for I/O and switched-vector bytes.
uint8_t *cart_getRomPtr(Cart *cart, uint8_t bank, uint16_t adr);
#endif
