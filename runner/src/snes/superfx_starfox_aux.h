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

/* AD9B/CEF0 scaled text. Glyphs retain all16 original source bits and their
 * integer fraction decisions. A blank source bit advances geometry without
 * erasing a pixel. Original left/right clipping modes remain distinct. */
typedef enum SuperFxStarFoxTextGlyphKind {
  kSuperFxTextEnd, kSuperFxTextAbsoluteLeft, kSuperFxTextRightExit,
  kSuperFxTextDownGlyph, kSuperFxTextUpLeft, kSuperFxTextUpNormal,
  kSuperFxTextUpRight
} SuperFxStarFoxTextGlyphKind;
typedef struct SuperFxStarFoxTextBit {
  uint16_t x;
  uint32_t repetitions;
  uint8_t mode; /*0left,1normal,2right*/
  bool set, emitted, switch_normal, edge;
} SuperFxStarFoxTextBit;
typedef struct SuperFxStarFoxTextGlyph {
  SuperFxStarFoxTextGlyphKind kind;
  uint8_t bit_count;
  bool absolute_extra, edge;
  SuperFxStarFoxTextBit bits[16];
} SuperFxStarFoxTextGlyph;
bool superfx_starfox_aux_timing_text_wrapper(SuperFxSemanticTiming *timing,
    bool depth_colour, bool depth_clamped);
bool superfx_starfox_aux_timing_text_start(SuperFxSemanticTiming *timing,
    bool rejected);
bool superfx_starfox_aux_timing_text_count(SuperFxSemanticTiming *timing,
    uint32_t characters);
bool superfx_starfox_aux_timing_text_layout(SuperFxSemanticTiming *timing,
    bool enlarged, bool equal, bool normalized, uint16_t quotient);
bool superfx_starfox_aux_timing_text_row(SuperFxSemanticTiming *timing,
    bool enlarged, int16_t y);
bool superfx_starfox_aux_timing_text_glyph(SuperFxSemanticTiming *timing,
    bool enlarged, uint8_t y, const SuperFxStarFoxTextGlyph *glyph);
bool superfx_starfox_aux_timing_text_next_row(SuperFxSemanticTiming *timing,
    bool enlarged, bool fractional_borrow, bool last);

typedef struct SuperFxStarFoxParticleSpawn {
  bool occupied, count_done, odd_slot;
  bool x_negative, z_negative, colour_zero;
} SuperFxStarFoxParticleSpawn;
bool superfx_starfox_aux_timing_particle_create(SuperFxSemanticTiming *timing,
    uint8_t kind, const SuperFxStarFoxParticleSpawn *slots, uint16_t count);
typedef struct SuperFxStarFoxParticleProjection {
  uint16_t x, y;
  uint8_t exit; /*0near,1X clip,2Y clip,3projected*/
  bool far_clamped, depth_equal;
} SuperFxStarFoxParticleProjection;
typedef struct SuperFxStarFoxParticleDraw {
  bool match, gravity, behind, line, old_nonnegative;
  uint8_t colour;
  SuperFxStarFoxParticleProjection first, second;
} SuperFxStarFoxParticleDraw;
bool superfx_starfox_aux_timing_particle_wrapper(SuperFxSemanticTiming *timing,
    bool enabled, uint8_t kind);
bool superfx_starfox_aux_timing_particle_show(SuperFxSemanticTiming *timing);
bool superfx_starfox_aux_timing_particle_slot(SuperFxSemanticTiming *timing,
    const SuperFxStarFoxParticleDraw *source, bool last);

#ifdef __cplusplus
}
#endif
#endif
