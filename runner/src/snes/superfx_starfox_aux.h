#ifndef SNESRECOMP_SUPERFX_STARFOX_AUX_H
#define SNESRECOMP_SUPERFX_STARFOX_AUX_H

#include "superfx_starfox_raster.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Whole selected auxiliary object. Unsupported services decline the entire
 * private RenderObjects result; no partial output/deadline is published. */
bool superfx_starfox_aux_object(SuperFxStarFoxRaster *raster,
    SuperFxSemanticOutput *out, SuperFxSemanticTiming *timing,
    SuperFxViewSemanticStage stage, const SuperFxStarFoxObject *object);

/* Original mssprite CCA8 semantic decisions. Code-fetch summaries below are
 * composed at whole projection/crop/row boundaries, never from host time or
 * a walk of original instructions. CCA8 is prefetched on entry; AEF1 is
 * prefetched after the final pop. The common material callee is shared9076. */
typedef struct SuperFxStarFoxSpriteStart {
  uint16_t shift;
  uint8_t doublings;
  bool depth_rejected, initial_zero, far_clamped;
  bool projected_zero, width_clamped;
} SuperFxStarFoxSpriteStart;
typedef struct SuperFxStarFoxSpriteBounds {
  bool textured, left_out, right_out, enlarged;
} SuperFxStarFoxSpriteBounds;
typedef struct SuperFxStarFoxSpriteDown {
  uint16_t left_skipped, right_kept;
  uint8_t bank;
  bool left_all, right_crop, right_exhausted;
} SuperFxStarFoxSpriteDown;
typedef struct SuperFxStarFoxSpriteUp {
  uint16_t quotient;
  uint8_t bank;
  bool equal_size, right_limited, left_clip;
  bool left_high_negative, left_count_negative, empty;
} SuperFxStarFoxSpriteUp;
typedef struct SuperFxStarFoxSpritePixelRun {
  uint16_t plots;
  uint8_t colour;
} SuperFxStarFoxSpritePixelRun;

bool superfx_starfox_aux_timing_sprite_start(SuperFxSemanticTiming *timing,
    const SuperFxStarFoxSpriteStart *source);
bool superfx_starfox_aux_timing_sprite_bounds(SuperFxSemanticTiming *timing,
    const SuperFxStarFoxSpriteBounds *source);
bool superfx_starfox_aux_timing_sprite_down(SuperFxSemanticTiming *timing,
    const SuperFxStarFoxSpriteDown *source);
bool superfx_starfox_aux_timing_sprite_down_row(SuperFxSemanticTiming *timing,
    uint16_t y, uint16_t x, const uint8_t *colours, uint16_t count, bool last);
bool superfx_starfox_aux_timing_sprite_up(SuperFxSemanticTiming *timing,
    const SuperFxStarFoxSpriteUp *source);
bool superfx_starfox_aux_timing_sprite_up_row(SuperFxSemanticTiming *timing,
    int16_t y, uint16_t x, const SuperFxStarFoxSpritePixelRun *pixels,
    uint16_t count, bool clipped_last, bool advance_source, bool last);

#ifdef __cplusplus
}
#endif
#endif
