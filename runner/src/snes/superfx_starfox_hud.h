#ifndef SNESRECOMP_SUPERFX_STARFOX_HUD_H
#define SNESRECOMP_SUPERFX_STARFOX_HUD_H

#include "superfx.h"

/* Original semantic primitives, before any presentation interpolation. These
 * inputs also drive the separately composed logical timing model. */
typedef struct SuperFxStarFoxHudLine {
  uint16_t x0, y0, x1, y1;
  uint8_t colour;
} SuperFxStarFoxHudLine;

typedef bool SuperFxStarFoxHudPoint(void *context, uint8_t x, uint8_t y,
                                   bool minor_step);
/* Retail D8B3 whole line producer. Pixel coordinates wrap as GSU PLOT does;
 * no host viewport clipping is introduced. minor_step records the original
 * line algorithm's conditional secondary-axis update, not a host raster count. */
bool superfx_starfox_hud_line_points(const SuperFxStarFoxHudLine *line,
                                     SuperFxStarFoxHudPoint *point,
                                     void *context);

typedef struct SuperFxStarFoxMeterInputs {
  uint8_t boost, damage, boss_max, boss_current;
  bool boss_clamped;
} SuperFxStarFoxMeterInputs;

typedef struct SuperFxStarFoxHudInputs {
  bool active;
  uint16_t angle_word, colour_word, flags_word;
  /* Four source line pairs, each original and reflected. These are actual
   * source-rotated coordinates, not presentation-renderer camera results. */
  SuperFxStarFoxHudLine lines[8];
} SuperFxStarFoxHudInputs;

/* Components only: private output, never native admission or publication.
 * Caller runs them in original wrapper order and composes complete timing. */
bool superfx_starfox_boost_meter(SuperFxSemanticOutput *out,
                                SuperFxStarFoxMeterInputs *inputs);
bool superfx_starfox_damage_meter(SuperFxSemanticOutput *out,
                                 SuperFxStarFoxMeterInputs *inputs);
bool superfx_starfox_boss_meter(SuperFxSemanticOutput *out,
                               SuperFxStarFoxMeterInputs *inputs);
bool superfx_starfox_hud(SuperFxSemanticOutput *out,
                        SuperFxStarFoxHudInputs *inputs);

#endif
