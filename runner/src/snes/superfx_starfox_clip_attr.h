#ifndef SNESRECOMP_SUPERFX_STARFOX_CLIP_ATTR_H
#define SNESRECOMP_SUPERFX_STARFOX_CLIP_ATTR_H

#include "superfx.h"

typedef struct SuperFxStarFoxAttrClipVertex { uint16_t x,y,u,v; }
    SuperFxStarFoxAttrClipVertex;
typedef struct SuperFxStarFoxAttrClipEdge {
  uint8_t plane; /* left,right,top,bottom */
  bool first_inside,second_inside,emits_first,intersects;
  SuperFxStarFoxAttrClipVertex first,second,intersection;
  /* Actual operands at their read phases, AFTER preceding publications.
   * An aliased UV read may therefore differ from the preclip snapshots. */
  int32_t numerator[3];
  int16_t divisor[3];
  uint16_t quotient[3];
} SuperFxStarFoxAttrClipEdge;
typedef struct SuperFxStarFoxAttrClipPhase {
  uint16_t input_count,output_count;
  uint32_t first_edge,edge_count;
} SuperFxStarFoxAttrClipPhase;
typedef struct SuperFxStarFoxAttrClipSummary {
  uint16_t source_count,returned_count;
  uint8_t phase_count;
  SuperFxStarFoxAttrClipPhase phases[4];
} SuperFxStarFoxAttrClipSummary;
typedef bool SuperFxStarFoxAttrClipRecord(void *context,
    const SuperFxStarFoxAttrClipEdge *edge);

/* Whole original988B..9D39 output, caller8E9C. Source face count<=63;
 * intermediate counts remain fullword. Uses live overlapping0982/0A02,
 * source signed-byte closing-record offset, register-prefix store order and
 * original fixed-point interpolation. Originalimage is readonly. */
bool superfx_starfox_clip_attr(SuperFxSemanticOutput *out,uint16_t count,
    SuperFxStarFoxAttrClipRecord *record,void *context,
    SuperFxStarFoxAttrClipSummary *summary);

#endif
