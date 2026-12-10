#ifndef SNESRECOMP_SUPERFX_STARFOX_MATERIAL_H
#define SNESRECOMP_SUPERFX_STARFOX_MATERIAL_H

#include "superfx.h"

typedef enum SuperFxStarFoxMaterialKind {
  kSuperFxMaterialShadow, kSuperFxMaterialFlat, kSuperFxMaterialDepth,
  kSuperFxMaterialDiffuse, kSuperFxMaterialTexture, kSuperFxMaterialSmooth
} SuperFxStarFoxMaterialKind;

typedef struct SuperFxStarFoxMaterialStep {
  uint16_t address, descriptor;
  uint8_t frames;
  uint16_t selected_frame;
} SuperFxStarFoxMaterialStep;

typedef bool SuperFxStarFoxMaterialRecord(void *context,
    const SuperFxStarFoxMaterialStep *step);

typedef struct SuperFxStarFoxMaterial {
  SuperFxStarFoxMaterialKind kind;
  uint16_t descriptor;
  uint16_t source_flags;
  uint8_t shape_bank, colr, por;
  bool light_enabled, high_texture_nibble;
  bool direct_colour; /*9076 takes R0 directly, bypassing904F shadow/GETB. */
  /* Original signed wrapped dot>>10: -1lowclamp,0kept,1highclamp. */
  int8_t light_clamp;
} SuperFxStarFoxMaterial;

/* Whole original904F..9199 material selection. The source's nested colour
 * animation uses frame & (count-1), never modulo. Code remains bounded by
 * actual data-cycle detection, not a wall cutoff or a blanket mod ban.
 * colour_address is the original live colour byte, before three normals.
 * Output uses actual private RAM/loaded-image data and records only whole
 * descriptor selections needed by the independent logical timing model. */
bool superfx_starfox_material(SuperFxSemanticOutput *out,
    uint16_t colour_address, SuperFxStarFoxMaterialRecord *record,
    void *context, SuperFxStarFoxMaterial *material);

/* Shared9076 entry used by scaled sprites. colour_number is the live R0
 * word; the caller's R2 remains the source pointer restored by the common
 * footer. This entry has no face-colour read or shadow-prefix selection. */
bool superfx_starfox_material_colour(SuperFxSemanticOutput *out,
    uint16_t colour_number, SuperFxStarFoxMaterialRecord *record,
    void *context, SuperFxStarFoxMaterial *material);

#endif
