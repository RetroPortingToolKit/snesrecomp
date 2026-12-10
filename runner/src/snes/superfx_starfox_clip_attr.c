#include "superfx_starfox_clip_attr.h"

#include <string.h>

static uint16_t word(const SuperFx *f,uint16_t at) {
  const uint32_t bank=(uint32_t)f->rambr<<16;
  return (uint16_t)(f->ram[(bank|at)&f->ram_mask]|
      ((uint16_t)f->ram[(bank|(at^1u))&f->ram_mask]<<8));
}
static void store(SuperFxSemanticOutput *out,uint16_t at,uint16_t value) {
  const uint32_t bank=(uint32_t)out->core->rambr<<16;
  superfx_semantic_store8(out,bank|at,(uint8_t)value);
  superfx_semantic_store8(out,bank|(at^1u),(uint8_t)(value>>8));
}
static int16_t signed_word(uint16_t x) {
  return x<0x8000u?(int16_t)x:(int16_t)((int32_t)x-65536);
}
static int16_t signed_byte(uint8_t x) {
  return x<128u?(int16_t)x:(int16_t)((int16_t)x-256);
}
static SuperFxStarFoxAttrClipVertex vertex(const SuperFx *f,uint16_t at) {
  return (SuperFxStarFoxAttrClipVertex){word(f,at),word(f,(uint16_t)(at+2u)),
      word(f,(uint16_t)(at+4u)),word(f,(uint16_t)(at+6u))};
}
static bool inside(uint16_t coordinate,uint16_t bound,bool high) {
  /* Low plane uses signed BLT on the original subtraction. High plane's
   * SECOND SUB1 compares its wrapped first difference with1. */
  return high?signed_word((uint16_t)(coordinate-bound))<=0:
      signed_word(coordinate)>=signed_word(bound);
}
static bool divide(int32_t numerator,int16_t divisor,uint16_t *result) {
  const uint32_t n=numerator<0?0u-(uint32_t)numerator:(uint32_t)numerator;
  const uint16_t d=divisor<0?(uint16_t)(0u-(uint16_t)divisor):(uint16_t)divisor;
  if (d && (n>>16)>=d) return false;
  uint16_t q=d?(uint16_t)(n/d):0xffffu;
  if ((numerator<0)!=(divisor<0)) q=(uint16_t)(0u-q);
  *result=q;return true;
}
static bool quotient(SuperFxStarFoxAttrClipEdge *edge,unsigned component,
                     uint16_t distance,uint16_t difference,uint16_t delta) {
  edge->numerator[component]=signed_word(distance)*signed_word(difference);
  edge->divisor[component]=signed_word(delta);
  return divide(edge->numerator[component],edge->divisor[component],
                &edge->quotient[component]);
}
static void emit_first(SuperFxSemanticOutput *out,uint16_t first,
                       uint16_t *destination,
                       const SuperFxStarFoxAttrClipVertex *loaded) {
  /* XY were loaded into source registers. UV are read only AFTER those
   * publications, so a real buffer alias can change the following values. */
  store(out,*destination,loaded->x);*destination=(uint16_t)(*destination+2u);
  store(out,*destination,loaded->y);*destination=(uint16_t)(*destination+2u);
  uint16_t value=word(out->core,(uint16_t)(first+4u));
  store(out,*destination,value);*destination=(uint16_t)(*destination+2u);
  value=word(out->core,(uint16_t)(first+6u));
  store(out,*destination,value);*destination=(uint16_t)(*destination+2u);
}
static bool intersect(SuperFxSemanticOutput *out,unsigned plane,uint16_t first,
                      uint16_t second,uint16_t *destination,
                      SuperFxStarFoxAttrClipEdge *edge) {
  const bool vertical=plane<2u;
  const uint16_t bound_at=(uint16_t)(0x0038u+2u*plane);
  const uint16_t bound=word(out->core,bound_at);
  const uint16_t first_axis=vertical?edge->first.x:edge->first.y;
  const uint16_t second_axis=vertical?edge->second.x:edge->second.y;
  const uint16_t first_other=vertical?edge->first.y:edge->first.x;
  const uint16_t second_other=vertical?edge->second.y:edge->second.x;
  const uint16_t distance=(uint16_t)(bound-first_axis);
  const uint16_t delta=(uint16_t)(second_axis-first_axis);
  if (!vertical) store(out,0x0084,distance);
  if (!quotient(edge,0,distance,(uint16_t)(second_other-first_other),delta)) return false;
  const uint16_t other=(uint16_t)(first_other+edge->quotient[0]);
  if (vertical) {
    /* FROM R6 selects boundX for the FIRST store only. STW/INC reset
     * that prefix; the second store consumes default R0, calculated Y. */
    edge->intersection.x=word(out->core,bound_at);edge->intersection.y=other;
  } else {
    edge->intersection.x=other;edge->intersection.y=word(out->core,bound_at);
  }
  store(out,*destination,edge->intersection.x);*destination=(uint16_t)(*destination+2u);
  store(out,*destination,edge->intersection.y);*destination=(uint16_t)(*destination+2u);
  // Actual order is secondU,firstU,then the U publication, then firstV and
  // secondV. No immutable source-vertex copy replaces these reads.
  const uint16_t second_u=word(out->core,(uint16_t)(second+4u));
  const uint16_t first_u=word(out->core,(uint16_t)(first+4u));
  const uint16_t u_distance=vertical?(uint16_t)(word(out->core,bound_at)-first_axis):word(out->core,0x0084);
  if (!quotient(edge,1,u_distance,(uint16_t)(second_u-first_u),delta)) return false;
  edge->intersection.u=(uint16_t)(first_u+edge->quotient[1]);
  store(out,*destination,edge->intersection.u);*destination=(uint16_t)(*destination+2u);
  const uint16_t first_v=word(out->core,(uint16_t)(first+6u));
  const uint16_t second_v=word(out->core,(uint16_t)(second+6u));
  const uint16_t v_distance=vertical?(uint16_t)(word(out->core,bound_at)-first_axis):word(out->core,0x0084);
  if (!quotient(edge,2,v_distance,(uint16_t)(second_v-first_v),delta)) return false;
  edge->intersection.v=(uint16_t)(first_v+edge->quotient[2]);
  store(out,*destination,edge->intersection.v);*destination=(uint16_t)(*destination+2u);
  return true;
}

bool superfx_starfox_clip_attr(SuperFxSemanticOutput *out,uint16_t count,
    SuperFxStarFoxAttrClipRecord *record,void *context,
    SuperFxStarFoxAttrClipSummary *summary) {
  if (!out || !out->core || !summary || count>63u || !out->core->ram ||
      out->core->rambr || out->core->ram_size<0x8000u ||
      out->core->r[11].data!=0x8e9c) return false;
  SuperFx *f=out->core;
  memset(summary,0,sizeof(*summary));summary->source_count=count;
  const uint16_t stack=f->r[10].data,caller=f->r[11].data;
  store(out,stack,caller);f->r[10].data=(uint16_t)(stack+2u);
  uint16_t remaining=count;
  uint32_t total_edges=0;
  if (signed_word(count)>=3) {
    store(out,0x0086,count);
    for (unsigned plane=0;plane<4;++plane) {
      SuperFxStarFoxAttrClipPhase *phase=&summary->phases[plane];
      phase->input_count=remaining;phase->first_edge=total_edges;
      ++summary->phase_count;
      store(out,0x0040,remaining);
      const uint16_t source=(plane&1u)?0x0a02:0x0982;
      uint16_t destination=(plane&1u)?0x0982:0x0a02;
      // Actual98BA ALT2 MULT#8 consumes the SIGNED low count byte.
      const uint16_t tail=(uint16_t)(source+8*signed_byte((uint8_t)remaining));
      const SuperFxStarFoxAttrClipVertex first=vertex(f,source);
      store(out,tail,first.x);store(out,(uint16_t)(tail+2u),first.y);
      store(out,(uint16_t)(tail+4u),first.u);store(out,(uint16_t)(tail+6u),first.v);
      uint16_t cursor=source;
      while (word(f,0x0040)) {
        if (++total_edges>65536u) return false; // finite source-data contract
        SuperFxStarFoxAttrClipEdge edge;memset(&edge,0,sizeof(edge));
        edge.plane=(uint8_t)plane;
        edge.first=vertex(f,cursor);edge.second=vertex(f,(uint16_t)(cursor+8u));
        const uint16_t bound=word(f,(uint16_t)(0x0038u+2u*plane));
        edge.first_inside=inside(plane<2u?edge.first.x:edge.first.y,bound,(plane&1u)!=0);
        edge.second_inside=inside(plane<2u?edge.second.x:edge.second.y,bound,(plane&1u)!=0);
        edge.emits_first=edge.first_inside;
        edge.intersects=edge.first_inside!=edge.second_inside;
        if (!edge.first_inside && !edge.second_inside)
          store(out,0x0086,(uint16_t)(word(f,0x0086)-1u));
        else {
          if (edge.first_inside && !edge.second_inside)
            store(out,0x0086,(uint16_t)(word(f,0x0086)+1u));
          if (edge.emits_first) emit_first(out,cursor,&destination,&edge.first);
          if (edge.intersects && !intersect(out,plane,cursor,(uint16_t)(cursor+8u),
                                            &destination,&edge)) return false;
        }
        if (record && !record(context,&edge)) return false;
        ++phase->edge_count;cursor=(uint16_t)(cursor+8u);
        store(out,0x0040,(uint16_t)(word(f,0x0040)-1u));
      }
      phase->output_count=remaining=word(f,0x0086);
      if (signed_word((uint16_t)(remaining-3u))<0) {remaining=0;break;}
    }
  } else remaining=0;
  f->r[10].data=(uint16_t)(f->r[10].data-2u);
  if (word(f,f->r[10].data)!=caller) return false;
  summary->returned_count=remaining;f->r[0].data=remaining;
  return f->r[10].data==stack;
}
