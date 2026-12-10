#ifndef SNESRECOMP_SUPERFX_STARFOX_RASTER_H
#define SNESRECOMP_SUPERFX_STARFOX_RASTER_H

#include "superfx_starfox_render.h"

/* Borrowed data from the title's existing decoded-image cache. The shared
 * implementation consumes assets::Shape/RomImage; this C boundary keeps
 * library types and cache ownership out of a game's C hook bodies. */
typedef struct SuperFxStarFoxRasterAssets {
  const void *shape;
  const void *rom;
} SuperFxStarFoxRasterAssets;

typedef bool SuperFxStarFoxRasterLookup(
    void *context, const SuperFx *core, const SuperFxStarFoxObject *object,
    SuperFxStarFoxRasterAssets *assets);

typedef enum SuperFxStarFoxRasterDecline {
  kSuperFxRasterReady,
  kSuperFxRasterUnsupportedService,
  kSuperFxRasterTargetLayout,
  kSuperFxRasterAssets,
  kSuperFxRasterPointData,
  kSuperFxRasterVisibilityData,
  kSuperFxRasterFaceOutput,
  kSuperFxRasterFaceTiming,
  kSuperFxRasterTexture,
  kSuperFxRasterSmooth,
  kSuperFxRasterExpanded,
  kSuperFxRasterObjectTiming,
  kSuperFxRasterAllocation,
  kSuperFxRasterDeclineCount
} SuperFxStarFoxRasterDecline;

typedef struct SuperFxStarFoxRaster {
  SuperFxStarFoxRasterLookup *lookup;
  void *context;
  SuperFxStarFoxRasterDecline last_decline;
  uint64_t declined[kSuperFxRasterDeclineCount];
} SuperFxStarFoxRaster;

/* Whole selected object service. This is shared engine mechanism, built with
 * the existing indexed renderer dependency. Unsupported selected services or
 * an incomplete original-operation model decline the WHOLE preparation. */
bool superfx_starfox_raster_object(
    void *raster, SuperFxSemanticOutput *out, SuperFxSemanticTiming *timing,
    SuperFxViewSemanticStage stage, const SuperFxStarFoxObject *object);

#endif
