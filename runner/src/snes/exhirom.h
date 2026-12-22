#ifndef SNES_EXHIROM_H
#define SNES_EXHIROM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Input is the headerless image in linear cartridge order. RTC and other
 * enhanced boards also use mode 5, but need their own device mappings. */
static inline bool plain_exhirom_header(const uint8_t *image, size_t size) {
  if (size < 0x410000 || size > 0x800000) return false;
  const uint8_t *h = image + 0x40ffc0;
  unsigned reset = h[0x3c] | ((unsigned)h[0x3d] << 8);
  return (h[0x15] == 0x25 || h[0x15] == 0x35) && h[0x16] <= 2 &&
         reset >= 0x8000 && reset != 0xffff;
}

#endif
