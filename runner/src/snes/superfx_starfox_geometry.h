#ifndef SNESRECOMP_SUPERFX_STARFOX_GEOMETRY_H
#define SNESRECOMP_SUPERFX_STARFOX_GEOMETRY_H

#include "superfx.h"

typedef struct SuperFxStarFoxPoint {
  int16_t x, y, z;
} SuperFxStarFoxPoint;

typedef enum SuperFxStarFoxPointEncoding {
  kSuperFxStarFoxPoints8,
  kSuperFxStarFoxPoints8Mirrored,
  kSuperFxStarFoxPoints16,
  kSuperFxStarFoxPoints16Mirrored
} SuperFxStarFoxPointEncoding;

typedef struct SuperFxStarFoxTransform {
  uint16_t full[9]; /* original row-major words0120..0130 */
  uint8_t packed[10]; /* actual packed byte matrix0116..011F */
  uint16_t shift, scale;
  uint16_t translation[3]; /* original camera translation0026/28/2A */
  bool small8;
} SuperFxStarFoxTransform;

/* Set the current object's real depth/material pointers. The provider has
 * already selected its normal/shadow object flags. */
bool superfx_starfox_init_material(SuperFxSemanticOutput *out,
                                   uint8_t *depth_group);
/* Build original per-object matrix/scale from the provider's actual private
 * record scratch and live image/world matrix. No presentation interpolation. */
bool superfx_starfox_build_transform(SuperFxSemanticOutput *out,
                                     SuperFxStarFoxTransform *transform);

/* Original POINTBLOCK rotation only. The source applies translation at its
 * later endpoint/projection phase, after any semantic point modifications.
 * Mirrored encodings produce an adjacent +X/-X pair per source point.
 * Source and destination arrays must not overlap; count is the effective
 * source count, so an original encoded zero requires65536 source points. */
bool superfx_starfox_transform_block(
    const SuperFxStarFoxTransform *transform, SuperFxStarFoxPointEncoding encoding,
    const SuperFxStarFoxPoint *source, uint32_t count,
    SuperFxStarFoxPoint *rotated, uint32_t capacity, uint32_t *written);

SuperFxStarFoxPoint superfx_starfox_camera_point(
    const SuperFxStarFoxTransform *transform, SuperFxStarFoxPoint rotated);

typedef struct SuperFxStarFoxProjectionBounds {
  int16_t left, right, top, bottom;
} SuperFxStarFoxProjectionBounds;

typedef struct SuperFxStarFoxProjectedPoint {
  int16_t x, y;
  int16_t relative_x, relative_y;
  uint8_t outcode;
  uint16_t packed_outcode; /* original(31^outcode) highbyte, outcode lowbyte */
  bool behind;
} SuperFxStarFoxProjectedPoint;

/* Whole original signed projection9263..9428 as semantic math. Preserves
 * integer division normalization/saturation and the low-bound equality rule. */
bool superfx_starfox_project_point(
    SuperFxStarFoxPoint camera, int16_t vanish_x, int16_t vanish_y,
    const SuperFxStarFoxProjectionBounds *bounds,
    SuperFxStarFoxProjectedPoint *projected);

#endif
