#ifndef SNESRECOMP_SUPERFX_STARFOX_CLIP3D_H
#define SNESRECOMP_SUPERFX_STARFOX_CLIP3D_H

#include "superfx_starfox_geometry.h"

enum { kSuperFxClip3dMaxSourcePoints = 63, kSuperFxClip3dMaxOutputPoints = 126 };

typedef struct SuperFxStarFoxClip3dEdge {
  SuperFxStarFoxLineClip3d line;
  bool wrapped, called;
} SuperFxStarFoxClip3dEdge;

typedef struct SuperFxStarFoxClip3dProjection {
  SuperFxStarFoxPoint camera;
  int16_t vanish_x, vanish_y;
  SuperFxStarFoxProjectionBounds bounds;
  SuperFxStarFoxProjectedPoint projected;
} SuperFxStarFoxClip3dProjection;

typedef struct SuperFxStarFoxClip3d {
  uint16_t source_count, edge_count, clipped_count, project_count;
  uint16_t returned_count, aggregate_outcode, shape_pointer;
  bool line;
  SuperFxStarFoxClip3dEdge edges[kSuperFxClip3dMaxSourcePoints];
  SuperFxStarFoxClip3dProjection projections[kSuperFxClip3dMaxOutputPoints];
} SuperFxStarFoxClip3d;

/* Whole original9728..988A geometry/output, caller8E6B. Actual index stream
 * is current R14/ROMBR; count is original R0 (2..63 selected face protocol).
 * Copies sequential live05C2 points to0982 with original late translation,
 * clips into real0A02, then projects sequentially back to0982. The buffers
 * may overlap: no immutable host array substitutes for original RAM reads.
 * Unsupported input declines the WHOLE private job. Timing consumes this
 * exact semantic trace separately; no original instructions are executed. */
bool superfx_starfox_clip3d(SuperFxSemanticOutput *out, uint16_t count,
                           SuperFxStarFoxClip3d *trace);

#endif
