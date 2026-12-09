#ifndef SNESRECOMP_SUPERFX_STARFOX_GEOMETRY_H
#define SNESRECOMP_SUPERFX_STARFOX_GEOMETRY_H

#include "superfx.h"

typedef struct SuperFxStarFoxPoint {
  int16_t x, y, z;
} SuperFxStarFoxPoint;

typedef struct SuperFxStarFoxLineClip3d {
  SuperFxStarFoxPoint before[2], after[2];
  uint32_t positive_midpoints, negative_midpoints;
  int8_t status; /*0unchanged,-1bothbehind,1crossing*/
  bool first_behind, second_behind;
} SuperFxStarFoxLineClip3d;

/* Whole near-plane line geometry966B. Wrapped16-bit coordinate sums and
 * source DIV2(-1)=0 are shared by output and logical timing. No RAM effects;
 * the caller owns original saved-front scratch0088/008A/008C publications. */
bool superfx_starfox_clip_line3d(SuperFxStarFoxPoint endpoints[2],
                                SuperFxStarFoxLineClip3d *trace);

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

typedef struct SuperFxStarFoxFastProjectedPoint {
  SuperFxStarFoxPoint camera; /* original late translated words, before normalization */
  SuperFxStarFoxProjectedPoint projected;
  uint16_t lookup_depth;
  bool far_clamped, near_path, near_behind;
  /* Original near-axis branch:0nonnegative kept,1nonnegative clamped,
   * 2negative kept,3negative clamped. Negative equality takes clamp. */
  uint8_t near_x_case, near_y_case;
  uint8_t x_outcode, y_outcode; /* actual fast-path0inside/1low/2high */
} SuperFxStarFoxFastProjectedPoint;

typedef struct SuperFxStarFoxFastBatchResult {
  uint16_t aggregate_outcode;
  uint16_t shape_pointer;
  uint8_t shape_bank;
} SuperFxStarFoxFastBatchResult;

/* Whole fast endpoint batch8A4B, ending8B57 before object-outcode/face handoff.
 * Caller has materialized actual rotated point words at05C2 (including
 * source point modifications). Sequential07A2 output writes may alias later
 * input points; reads follow actual RAM order, not an immutable host copy.
 * shape_pointer is actual R14 after ENDPOINTS dispatch. count is effective,
 * including65536 for an encoded0. Results are caller-owned transient data. */
bool superfx_starfox_project_fast_batch(
    SuperFxSemanticOutput *out, uint32_t count, uint16_t shape_pointer,
    SuperFxStarFoxFastProjectedPoint *points, uint32_t capacity,
    SuperFxStarFoxFastBatchResult *result);

#endif
