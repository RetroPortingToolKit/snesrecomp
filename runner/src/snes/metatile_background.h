#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "tile_pattern.h"
struct Snes;
struct Ppu;
typedef struct SnesMetatileStream {
  uint16_t layoutBase, screenDefs, mtPtrAddr, worldXAddr, worldYAddr;
  uint8_t bgsc;
  uint16_t mapBaseWord;
} SnesMetatileStream;
typedef struct SnesMetatileProfile {
  SnesMetatileStream layers[2];
  /* Layout dimensions in screens, and screen/cell dimensions in 8px tiles. */
  uint8_t layout_width_log2, layout_height_log2, screen_tiles_log2, cell_tiles_log2;
  uint8_t modes;
  const SnesTilePattern *paired_faces;
} SnesMetatileProfile;
void SnesMetatileConfigureMargins(struct Snes *snes, struct Ppu *ppu,
    uint8_t *ram, const SnesMetatileProfile *profile, bool enabled,
    uint16_t repeat_right_boundary, bool second_layer_canvas);
