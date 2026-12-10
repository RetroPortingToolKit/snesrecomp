extern "C" {
#include "superfx_starfox_raster.h"
#include "superfx_starfox_geometry.h"
#include "superfx_starfox_material.h"
#include "superfx_starfox_clip3d.h"
#include "superfx_starfox_clip_attr.h"
#include "superfx_starfox_aux.h"
}

#include "starfox/assets/rom.hpp"
#include "starfox/assets/shape.hpp"
#include "starfox/render/face_material.hpp"
#include "starfox/render/framebuffer.hpp"
#include "starfox/render/software_renderer.hpp"
#include "starfox/render/source_polygon_spans.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <vector>

namespace {
namespace a = starfox::assets;
namespace r = starfox::render;

static uint16_t word(const SuperFx *f, uint16_t at) {
  const uint32_t bank = uint32_t(f->rambr) << 16;
  return uint16_t(f->ram[(bank | at) & f->ram_mask] |
      uint16_t(f->ram[(bank | uint16_t(at + 1)) & f->ram_mask]) << 8);
}
static void store(SuperFxSemanticOutput *out, uint16_t at, uint16_t value) {
  const uint32_t bank = uint32_t(out->core->rambr) << 16;
  superfx_semantic_store8(out, bank | at, uint8_t(value));
  superfx_semantic_store8(out, bank | uint16_t(at + 1), uint8_t(value >> 8));
}
static int16_t signed_word(uint16_t x) {
  return x < 0x8000 ? int16_t(x) : int16_t(int32_t(x) - 65536);
}
struct CopiedVertex {
  uint8_t index;
  int16_t x,y;
  uint16_t outcode,u,v;
};
struct ObjectJob {
  SuperFxSemanticOutput *out;
  const SuperFxStarFoxObject *object;
  const a::Shape *shape;
  const a::RomImage *rom;
  const a::ShapeFrame *frame{};
  SuperFxStarFoxTransform transform{};
  SuperFxObjectTimingInput input{};
  SuperFxStarFoxFastBatchResult batch{};
  std::vector<SuperFxStarFoxPoint> rotated;
  std::vector<SuperFxStarFoxFastProjectedPoint> projected;
  r::FaceMaterial raster_material{};
  r::Framebuffer framebuffer{224,192};
  std::vector<SuperFxRasterPointTiming> raster_points;
  std::vector<SuperFxSolidRowTiming> rows;
  const a::Face *active_face{};
  std::vector<CopiedVertex> copied;
  std::vector<SuperFxStarFoxMaterialStep> material_steps;
  SuperFxStarFoxMaterial source_material{};
  std::unique_ptr<SuperFxStarFoxClip3d> clip3d;
  SuperFxStarFoxAttrClipSummary attr_summary{};
  std::vector<SuperFxStarFoxAttrClipEdge> attr_edges;
  bool valid{true};
  SuperFxStarFoxRasterDecline failure{kSuperFxRasterObjectTiming};
};

static bool decline(SuperFxStarFoxRaster *raster,SuperFxStarFoxRasterDecline reason,
                    const SuperFx *core=nullptr) {
  if (!raster) return false;
  static const char* reasons[]={"ready","selected whole service unsupported",
    "unsupported bitmap/clip layout","decoded live-image data unavailable",
    "unsupported selected point/data alias contract","unsupported visibility producer order",
    "selected face output incomplete","whole face/primitive timing incomplete",
    "selected texture raster unsupported","selected smooth raster unsupported",
    "selected expanded face unsupported","whole object timing incomplete","private allocation failed"};
  raster->last_decline=reason;
  if (reason>kSuperFxRasterReady && reason<kSuperFxRasterDeclineCount &&
      ++raster->declined[reason]==1) {
    if (reason==kSuperFxRasterTargetLayout && core)
      std::fprintf(stderr,"[superfx-native] whole object declined: %s "
          "rambr=%u scbr=%02x scmr=%02x bounds=%u,%u,%u,%u\n",
          reasons[reason],unsigned(core->rambr),unsigned(core->scbr),unsigned(core->scmr),
          unsigned(word(core,0x0038)),unsigned(word(core,0x003a)),
          unsigned(word(core,0x003c)),unsigned(word(core,0x003e)));
    else
      std::fprintf(stderr,"[superfx-native] whole object declined: %s\n",reasons[reason]);
  }
  return false;
}

static SuperFxStarFoxPointEncoding encoding(a::PointEncoding e) {
  switch (e) {
    case a::PointEncoding::signed8: return kSuperFxStarFoxPoints8;
    case a::PointEncoding::signed16: return kSuperFxStarFoxPoints16;
    case a::PointEncoding::mirrored_x_signed8: return kSuperFxStarFoxPoints8Mirrored;
    case a::PointEncoding::mirrored_x_signed16: return kSuperFxStarFoxPoints16Mirrored;
  }
  return kSuperFxStarFoxPoints8;
}

static bool prepare_points(ObjectJob& j) {
  if (!j.frame || j.frame->commands.empty()) return false;
  const auto& commands=j.frame->commands;
  if (commands.back().opcode != 12) return false; // ENDPOINTS; QUIT is another body.
  const auto& blocks=j.frame->point_blocks;
  std::size_t count=0;
  for (const auto& block:blocks) {
    // Decoder raw0 must never become an empty original LOOP. Supporting its
    // 65536 records requires the actual source volume, not a count rewrite.
    if (!block.source_count || block.source_points.size()!=block.source_count)
      return false;
    const auto mirror=block.encoding==a::PointEncoding::mirrored_x_signed8 ||
        block.encoding==a::PointEncoding::mirrored_x_signed16;
    count += block.source_points.size()*(mirror?2:1);
  }
  /* Canonical bitmap starts2C00. Keep source/projected records below it:
   * otherwise later PLOTs can change endpoints still used by faces. Such a
   * selected alias contract needs live face reads; it is not a ban on mods.
   * Fast07A2 output CAN alias future05C2 input (>80points) and the actual
   * sequential helper below intentionally preserves that behavior. */
  if (!count || count > (0x2c00u-0x07a2u)/6u) return false;
  j.rotated.reserve(count);
  for (const auto& block:blocks) {
    std::vector<SuperFxStarFoxPoint> source;
    source.reserve(block.source_points.size());
    for (const auto& point:block.source_points) {
      if (point.x < -32768 || point.x > 32767 || point.y < -32768 ||
          point.y > 32767 || point.z < -32768 || point.z > 32767) return false;
      source.push_back({int16_t(point.x),int16_t(point.y),int16_t(point.z)});
    }
    std::vector<SuperFxStarFoxPoint> result(source.size()*2u);
    uint32_t written=0;
    if (!superfx_starfox_transform_block(&j.transform,encoding(block.encoding),
          source.data(),uint32_t(source.size()),result.data(),uint32_t(result.size()),
          &written)) return false;
    j.rotated.insert(j.rotated.end(),result.begin(),result.begin()+written);
  }
  if (j.rotated.size()!=count || j.frame->vertices.size()!=count) return false;
  uint16_t at=0x05c2;
  for (const auto& p:j.rotated) {
    store(j.out,at,uint16_t(p.x));store(j.out,uint16_t(at+2),uint16_t(p.y));
    store(j.out,uint16_t(at+4),uint16_t(p.z));at=uint16_t(at+6);
  }
  j.projected.resize(count);
  return superfx_starfox_project_fast_batch(j.out,uint32_t(count),
      uint16_t(commands.back().target),j.projected.data(),uint32_t(count),&j.batch);
}

static bool prepare_visibility(ObjectJob& j) {
  const a::FaceCommand *command=nullptr;
  bool body_seen=false;
  for (const auto& candidate:j.shape->face_commands) {
    if (candidate.opcode!=0x30) {body_seen=true;continue;}
    if (body_seen) return false;
    // Another visibility producer overwrites the same real cache; its
    // interleaving must be represented before this selected stream is used.
    if (command) return false;
    command=&candidate;
  }
  if (!command) return j.shape->visibilities.empty();
  if (!command->source_count || command->source_count!=j.shape->visibilities.size())
    return false;
  const auto *f=j.out->core;
  const bool onscreen=(word(f,0x0054)&0x4000u)!=0;
  for (unsigned i=0;i<j.shape->visibilities.size();++i) {
    const auto& v=j.shape->visibilities[i];
    // Full-word source uses signed8 MULT#6; its onscreen fast form uses
    // unsigned UMULT6. Read the actual working RAM in either case, including
    // source indices that deliberately address pre-existing scratch words.
    const auto at=[onscreen](uint8_t index) {
      const int32_t value=onscreen?int32_t(index):index<128?int32_t(index):int32_t(index)-256;
      return uint16_t(0x07a2+6*value);
    };
    const uint16_t p1=at(v.a),p2=at(v.b),p3=at(v.c);
    uint8_t cache;
    if (onscreen) {
      const auto half=[](int32_t n) {return n>=0?n/2:-((-n+1)/2);};
      const int32_t x1=word(f,p1)&255u,y1=word(f,uint16_t(p1+2))&255u;
      const int32_t bx=half(int32_t(word(f,p2)&255u)-x1);
      const int32_t by=half(int32_t(word(f,uint16_t(p2+2))&255u)-y1);
      const int32_t cx=half(int32_t(word(f,p3)&255u)-x1);
      const int32_t cy=half(int32_t(word(f,uint16_t(p3+2))&255u)-y1);
      cache=uint8_t(uint16_t(bx*cy-by*cx)>>8);
    } else {
      const int32_t bx=signed_word(uint16_t(word(f,p2)-word(f,p1)));
      const int32_t by=signed_word(uint16_t(word(f,uint16_t(p2+2))-word(f,uint16_t(p1+2))));
      const int32_t cx=signed_word(uint16_t(word(f,p3)-word(f,p1)));
      const int32_t cy=signed_word(uint16_t(word(f,uint16_t(p3+2))-word(f,uint16_t(p1+2))));
      const uint32_t cross=uint32_t(int64_t(bx)*cy-int64_t(by)*cx);
      const uint16_t codes=word(f,uint16_t(p1+4))^word(f,uint16_t(p2+4))^
          word(f,uint16_t(p3+4));
      cache=uint8_t(cross>>24)^uint8_t(codes<<3);
    }
    superfx_semantic_store8(j.out,0x0e72u+i,cache);
  }
  return true;
}
static void observe_row(void *context,const r::SourcePolygonRow& row) {
  auto& j=*static_cast<ObjectJob*>(context);
  const uint32_t pixels=row.right>=row.left?uint32_t(row.right-row.left+1):0u;
  if (pixels>65535u) {j.valid=false;return;}
  j.rows.push_back({uint16_t(pixels),uint8_t(row.left),uint8_t(row.y),
      row.left_negative,row.left_clamped,row.right_negative,row.right_clamped});
}
static void write_pixel(void *context,int32_t x,int32_t y,uint8_t index) {
  auto& j=*static_cast<ObjectJob*>(context);
  if (!j.valid || x<0 || x>=224 || y<0 || y>=192) {
    j.valid=false;return;
  }
  const auto& m=j.raster_material;
  uint8_t colr;
  if (m.texture) {
    // The existing texture raster has resolved a live4bpp source texel.
    // It is NOT a packed dither byte, so do not apply dither a second time.
    if (index>15) {j.valid=false;return;}
    j.out->core->por=0;colr=index;
  } else {
    const uint8_t even=m.colour.even,odd=m.colour.dither?m.colour.odd:even;
    if (even>15 || odd>15 || index!=(((x^y)&1)?odd:even)) {
      j.valid=false;return;
    }
    j.out->core->por=2;colr=uint8_t(even|(odd<<4));
  }
  superfx_semantic_plot(j.out,colr,uint8_t(x),uint8_t(y));
}

static bool draw_projected(ObjectJob& j,const SuperFxFaceBodyTimingInput& input) {
  auto *f=j.out->core;
  j.raster_material={};
  const auto& source=j.source_material;
  const bool line=input.result_count==2u;
  if (!line && source.kind==kSuperFxMaterialSmooth) {
    j.failure=kSuperFxRasterFaceOutput;return false;
  }
  if (!line && source.kind==kSuperFxMaterialTexture) {
    const auto found=std::find_if(j.shape->textures.begin(),j.shape->textures.end(),
        [&](const auto& texture){return texture.descriptor==source.descriptor;});
    if (found==j.shape->textures.end()) {j.failure=kSuperFxRasterFaceOutput;return false;}
    j.raster_material.texture=&*found;j.raster_material.colour={15,15,false};
  } else {
    const uint8_t even=f->colr&15u,odd=(f->por&2u)?f->colr>>4:even;
    j.raster_material.colour={even,odd,even!=odd};
  }
  std::vector<r::ProjectedRasterVertex> vertices;
  vertices.reserve(input.result_count);j.raster_points.clear();j.rows.clear();
  /* A3B2's two-point branch jumps to the shared line drawer, which reads
   * its four original words consecutively even when mode0042 is nonzero. */
  const unsigned stride=input.attributes && !line?8u:4u;
  for (unsigned i=0;i<input.result_count;++i) {
    const uint16_t at=uint16_t(0x0982u+i*stride);
    const int16_t x=signed_word(word(f,at)),y=signed_word(word(f,uint16_t(at+2)));
    // The existing source raster expresses the normal clipped viewport.
    // Out-of-contract aliased data must use the original whole job rather
    // than be silently clamped into a new picture by a host raster.
    if (x<0 || x>224 || y<0 || y>192) {j.failure=kSuperFxRasterFaceOutput;return false;}
    vertices.push_back({x,y,input.attributes?word(f,uint16_t(at+4)):uint16_t(0),
        input.attributes?word(f,uint16_t(at+6)):uint16_t(0)});
    j.raster_points.push_back({x,y});
  }
  if (input.result_count==1u) return true; // original flat min/max exit, no ink.
  if (!input.attributes && input.result_count>=3u) {
    // ActualA66B min/max duplicates LOW bytes only. Preserve high bytes and
    // source ordering: this can change later BSP list reads at0B02.
    if (uint32_t(0x0982u)+8u*input.result_count>65536u) return false;
    for (unsigned i=0;i<input.result_count;++i) {
      const uint16_t from=uint16_t(0x0982u+4u*i);
      const uint16_t to=uint16_t(0x0982u+4u*input.result_count+4u*i);
      superfx_semantic_store8(j.out,to,f->ram[from&f->ram_mask]);
      superfx_semantic_store8(j.out,uint16_t(to+2u),f->ram[uint16_t(from+2u)&f->ram_mask]);
    }
  }
  const r::SoftwareRenderer renderer;
  j.framebuffer.observe_writes(write_pixel,&j);
  r::RenderPose pose;pose.texture_scroll_x=j.object->texture_x;
  pose.texture_scroll_y=j.object->texture_y;
  return renderer.draw_projected_primitive(vertices,j.raster_material,pose,j.framebuffer,
      observe_row,&j) && j.valid;
}
static uint8_t image_byte(ObjectJob& j,uint8_t bank,uint16_t at) {
  const auto *f=j.out->core;
  return f->rom[((uint32_t(bank&0x3fu)<<15)|(at&0x7fffu))&f->rom_mask];
}
static bool record_material(void *context,const SuperFxStarFoxMaterialStep *step) {
  static_cast<ObjectJob*>(context)->material_steps.push_back(*step);return true;
}

static bool face_sprite(ObjectJob& j,SuperFxSemanticTiming *timing,
                        const a::FaceCommand& command,uint16_t& consume) {
  auto *f=j.out->core;
  const uint8_t bank=uint8_t(word(f,0x001c)&0x7fu);
  if (command.opcode!=0x50 || (command.address>>16)!=bank) return false;
  uint16_t cursor=uint16_t(command.address+1u);
  const uint8_t index=superfx_semantic_read8(f,uint32_t(bank)<<16|cursor++);
  const uint16_t projected=uint16_t(0x07a2u+6u*index);
  store(j.out,0x00a8,word(f,projected));
  store(j.out,0x00aa,word(f,uint16_t(projected+2u)));
  const uint16_t depth=uint16_t(word(f,uint16_t(0x05c6u+6u*index))+word(f,0x002a));
  store(j.out,0x00ac,depth);
  const bool rejected=signed_word(uint16_t(depth-0x20u))<0;
  if (!superfx_semantic_timing_face_sprite_begin(timing,rejected)) return false;
  if (rejected) {
    /* Original skip advances over colour and the authored size byte. */
    f->r[14].data=uint16_t(cursor+2u);
    consume=0x8d04;
    return true;
  }
  j.material_steps.clear();
  if (!superfx_starfox_material(j.out,cursor,record_material,&j,&j.source_material) ||
      !superfx_semantic_timing_material(timing,j.material_steps.data(),
          uint32_t(j.material_steps.size()),&j.source_material,0x8cd3)) return false;
  cursor=uint16_t(cursor+2u);
  /* Retail reads but never uses the asset's size byte. It derives these
   * scratch values from the live texture mask, then calls the A787 stub.
   * That actual JMP11/NOP performs no pixel work; adding a host sprite
   * drawer here would add behavior absent from the guarded original. */
  const uint16_t source_size=uint16_t((word(f,0x00c2)&255u)+1u);
  store(j.out,0x00b6,source_size);
  /* IWT R1,#0100 selects the metadata value; ADD R0 doubles R0 itself
   * before SWAP tests its low-byte sign, independently of R1. */
  const uint16_t test=uint16_t(source_size+source_size);
  const bool halve=(test&0x80u)!=0;
  store(j.out,0x00bc,halve?0x80u:0x100u);
  store(j.out,0x001a,cursor);store(j.out,0x00c0,0);
  if (!superfx_semantic_timing_face_sprite_end(timing,halve,bank)) return false;
  f->r[11].data=0x8cf7;f->rombr=bank;f->r[14].data=cursor;
  consume=0x8cff;
  return true;
}
static bool copy_face_vertices(ObjectJob& j,SuperFxFaceBodyTimingInput& input) {
  if (!j.active_face || j.active_face->vertex_indices.size()!=input.count) return false;
  auto *f=j.out->core;
  j.copied.clear();j.copied.reserve(input.count);
  uint16_t destination=0x0982;
  uint16_t cursor=uint16_t(j.active_face->command_address+6u);
  input.aggregate_outcode=0;
  for (unsigned i=0;i<input.count;++i) {
    const uint8_t index=image_byte(j,uint8_t(word(f,0x001c)),cursor++);
    if (index!=j.active_face->vertex_indices[i]) return false;
    const uint16_t source=uint16_t(0x07a2u+6u*index);
    CopiedVertex value{};value.index=index;
    value.x=signed_word(word(f,source));store(j.out,destination,uint16_t(value.x));
    destination=uint16_t(destination+2u);
    value.y=signed_word(word(f,uint16_t(source+2u)));store(j.out,destination,uint16_t(value.y));
    destination=uint16_t(destination+2u);
    // Read AFTER publishing X/Y:0982 can alias a later07A2 source record.
    value.outcode=word(f,uint16_t(source+4u));input.aggregate_outcode|=value.outcode;
    if (input.attributes) {
      if (input.attributes==0xffffu) {
        uint16_t uv=word(f,0x0082);
        store(j.out,0x001a,cursor);
        value.u=image_byte(j,3,uv++);store(j.out,destination,value.u);
        destination=uint16_t(destination+2u);
        value.v=image_byte(j,3,uv++);store(j.out,destination,value.v);
        destination=uint16_t(destination+2u);store(j.out,0x0082,uv);
      } else {
        value.u=value.v=f->ram[(0x0e22u+index)&f->ram_mask];
        store(j.out,destination,value.u);destination=uint16_t(destination+2u);
        store(j.out,destination,value.v);destination=uint16_t(destination+2u);
      }
    }
    j.copied.push_back(value);
  }
  store(j.out,0x001a,cursor);f->r[14].data=cursor;
  return true;
}
static bool bsp_read(void *context,uint16_t address,uint16_t *value);
static bool bsp_store(void *context,uint16_t address,uint16_t value);
static bool record_attr(void *context,const SuperFxStarFoxAttrClipEdge *edge) {
  static_cast<ObjectJob*>(context)->attr_edges.push_back(*edge);return true;
}
static bool face_body_operation(void *context,SuperFxSemanticTiming *timing,
    SuperFxFaceBodySemanticStage stage,SuperFxFaceBodyTimingInput *input);

static int16_t byte_signed(uint16_t value) {
  const uint8_t b=uint8_t(value);
  return b<128u?int16_t(b):int16_t(int(b)-256);
}

static bool expanded_face(ObjectJob& j,SuperFxSemanticTiming *timing,
                          SuperFxFaceBodyTimingInput& input,bool back) {
  auto *f=j.out->core;
  if (!j.active_face || !input.count || input.count>63u ||
      j.active_face->vertex_indices.size()!=input.count) return false;
  if (back) {
    j.material_steps.clear();
    if (!superfx_starfox_material(j.out,uint16_t(j.active_face->command_address+2u),
          record_material,&j,&j.source_material)) return false;
  }
  /* Original8FBD projects each face along its transformed signed normal.
   * Each FMULT/ROL rounds its term to Q15 BEFORE the wrapped sum; the final
   * expansion MULT uses the signed LOW bytes, followed by two source ASRs.
   * Y is forced downward before that product. Geometry is read live so a
   * prior face's writes remain visible; no presentation interpolation. */
  const uint16_t colour=uint16_t(j.active_face->command_address+2u);
  int16_t normal[3];
  for (unsigned axis=0;axis<3;++axis)
    normal[axis]=byte_signed(image_byte(j,uint8_t(word(f,0x001c)),
                                        uint16_t(colour+1u+axis)));
  normal[0]=signed_word(uint16_t(0u-uint16_t(normal[0])));
  normal[2]=signed_word(uint16_t(0u-uint16_t(normal[2])));
  int16_t dots[3];
  for (unsigned axis=0;axis<3;++axis) {
    uint16_t sum=0;
    for (unsigned term=0;term<3;++term) {
      const int32_t product=int32_t(normal[term])*
          signed_word(word(f,uint16_t(0x0120u+6u*term+2u*axis)));
      sum=uint16_t(sum+uint16_t(uint32_t(product)>>15));
    }
    dots[axis]=signed_word(sum);
  }
  const bool y_negative=dots[1]<0;
  if (!y_negative) dots[1]=signed_word(uint16_t(0u-uint16_t(dots[1])));
  const int16_t expansion=byte_signed(word(f,0x0048));
  int16_t translation[3];
  for (unsigned axis=0;axis<3;++axis) {
    const int32_t product=byte_signed(uint16_t(dots[axis]))*expansion;
    const int32_t quarter=product>=0?product/4:-((-product+3)/4);
    translation[axis]=signed_word(uint16_t(word(f,uint16_t(0x0026u+2u*axis))+quarter));
  }
  if (!superfx_semantic_timing_expand_prepare(timing,back,y_negative,
        j.material_steps.data(),uint32_t(j.material_steps.size()),&j.source_material))
    return false;
  store(j.out,0x0042,0);
  store(j.out,0x0062,uint16_t(translation[0]));
  store(j.out,0x002c,uint16_t(translation[1]));
  store(j.out,0x002e,uint16_t(translation[2]));
  store(j.out,0x0138,0);store(j.out,0x0040,input.count);
  j.source_material.kind=kSuperFxMaterialFlat;
  j.source_material.colr=f->colr;j.source_material.por=f->por;
  input.attributes=0;input.result_count=input.count;input.aggregate_outcode=0;
  const uint16_t first=uint16_t(j.active_face->command_address+6u);
  uint16_t destination=0x0982;
  for (unsigned i=0;i<input.count;++i) {
    const unsigned selected=back?input.count-1u-i:i;
    const uint8_t index=image_byte(j,uint8_t(word(f,0x001c)),uint16_t(first+selected));
    if (index!=j.active_face->vertex_indices[selected]) return false;
    const uint16_t source=uint16_t(0x05c2u+6u*index);
    SuperFxProjectPointTimingInput point{};
    point.x=signed_word(uint16_t(word(f,source)+translation[0]));
    point.y=signed_word(uint16_t(word(f,uint16_t(source+2u))+translation[1]));
    point.z=signed_word(uint16_t(word(f,uint16_t(source+4u))+translation[2]));
    point.vanish_x=signed_word(word(f,0x0034));point.vanish_y=signed_word(word(f,0x0036));
    point.left=signed_word(word(f,0x0038));point.right=signed_word(word(f,0x003a));
    point.top=signed_word(word(f,0x003c));point.bottom=signed_word(word(f,0x003e));
    point.return_address=back?0x8f76:0x8ef9;
    SuperFxStarFoxProjectedPoint projected;
    const SuperFxStarFoxProjectionBounds bounds={point.left,point.right,point.top,point.bottom};
    if (!superfx_starfox_project_point({point.x,point.y,point.z},point.vanish_x,
          point.vanish_y,&bounds,&projected) ||
        !superfx_semantic_timing_expand_point(timing,back,&point,i+1u==input.count))
      return false;
    /* The original projection pushes and pops its link at this exact live
     * stack address; keeping that observable write does not retain ISA. */
    store(j.out,f->r[10].data,point.return_address);
    f->r[11].data=point.return_address;
    store(j.out,destination,uint16_t(projected.x));
    store(j.out,uint16_t(destination+2u),uint16_t(projected.y));
    destination=uint16_t(destination+4u);
    input.aggregate_outcode=uint16_t(word(f,0x0138)|projected.packed_outcode);
    store(j.out,0x0138,input.aggregate_outcode);
    store(j.out,0x0040,uint16_t(input.count-i-1u));
  }
  f->r[14].data=uint16_t(first+input.count);
  store(j.out,0x001a,f->r[14].data);
  return superfx_semantic_timing_face_finish(timing,&input,face_body_operation,&j);
}
static bool face_body_operation(void *context,SuperFxSemanticTiming *timing,
    SuperFxFaceBodySemanticStage stage,SuperFxFaceBodyTimingInput *input) {
  auto& j=*static_cast<ObjectJob*>(context);
  if (stage==kSuperFxFaceMaterial904F) {
    j.material_steps.clear();
    if (!superfx_starfox_material(j.out,uint16_t(j.active_face->command_address+2u),
          record_material,&j,&j.source_material)) return false;
    input->attributes=word(j.out->core,0x0042);
    if (!input->expansion && !copy_face_vertices(j,*input)) return false;
    return superfx_semantic_timing_material(timing,j.material_steps.data(),
        uint32_t(j.material_steps.size()),&j.source_material,0x8d59);
  }
  if (stage==kSuperFxFaceRasterA66B) {
    store(j.out,0x008e,j.out->core->r[10].data);j.out->core->rombr=0;
    bool ok=false;
    if (input->attributes && input->result_count!=2u) {
      ok=superfx_semantic_raster_attributes(j.out,timing,input->result_count);
    } else if (!draw_projected(j,*input)) return false;
    else if (input->result_count!=2u)
      ok=superfx_semantic_timing_raster_solid_polygon(timing,j.raster_points.data(),
          uint32_t(j.raster_points.size()),j.rows.data(),uint32_t(j.rows.size()));
    else if (input->result_count==2u)
      ok=superfx_semantic_timing_raster_solid_line(timing,j.raster_points.data(),input->attributes!=0);
    // Attribute kernels are separate whole operations, never assigned
    // the polygon cost or inferred from final visible-pixel counts.
    if (!ok) {
      static bool reported=false;
      if (!reported) {
        std::fprintf(stderr,"[superfx-native] face raster incomplete: shape=%04x "
            "face=%06x count=%u attributes=%04x points=%u rows=%u\n",
            unsigned(j.object->selected_shape),unsigned(j.active_face->command_address),
            unsigned(input->result_count),unsigned(input->attributes),
            unsigned(j.raster_points.size()),unsigned(j.rows.size()));
        reported=true;
      }
      j.failure=kSuperFxRasterFaceTiming;return false;
    }
    j.out->core->rombr=input->shape_bank;
    j.out->core->r[10].data=word(j.out->core,0x008e);
    j.out->core->r[14].data=word(j.out->core,0x001a);
    return true;
  }
  if (stage==kSuperFxFaceClip3D9728) {
    auto *f=j.out->core;
    f->r[14].data=uint16_t(word(f,0x001a)-input->count);
    f->r[11].data=0x8e6b;
    if (!j.clip3d) j.clip3d=std::make_unique<SuperFxStarFoxClip3d>();
    if (!superfx_starfox_clip3d(j.out,input->count,j.clip3d.get()) ||
        !superfx_semantic_timing_clip3d(timing,j.clip3d.get())) return false;
    input->result_count=j.clip3d->returned_count;return true;
  }
  if (stage==kSuperFxFaceClipSolidA010) {
    const SuperFxClipSolidMemory memory={bsp_read,bsp_store};
    auto *f=j.out->core;f->r[11].data=0x8e8b;
    return superfx_semantic_timing_clip_solid(timing,input->result_count,0x8e8b,
        &f->r[10].data,&memory,&j,&input->result_count);
  }
  if (stage==kSuperFxFaceClipAttributes988B) {
    auto *f=j.out->core;f->r[11].data=0x8e9c;j.attr_edges.clear();
    if (!superfx_starfox_clip_attr(j.out,input->result_count,record_attr,&j,&j.attr_summary) ||
        !superfx_semantic_timing_clip_attr(timing,&j.attr_summary,j.attr_edges.data(),
                                           uint32_t(j.attr_edges.size()))) return false;
    input->result_count=j.attr_summary.returned_count;return true;
  }
  if (stage==kSuperFxFaceExpanded8ECE) return expanded_face(j,timing,*input,false);
  j.failure=kSuperFxRasterFaceTiming;
  return false;
}
struct FaceGroup {
  ObjectJob *job;
  std::span<const a::Face* const> faces;
};
static bool face_operation(void *context,SuperFxSemanticTiming *timing,
    SuperFxFaceSemanticStage stage,uint32_t index,SuperFxFaceTimingInput *input) {
  auto& group=*static_cast<FaceGroup*>(context);auto& j=*group.job;
  if (index>=group.faces.size()) return false;
  j.active_face=group.faces[index];
  auto *f=j.out->core;
  if (stage==kSuperFxFaceBegin) {
    input->visibility=f->ram[(0x0e72u+uint8_t(j.active_face->visibility_index))&f->ram_mask];
    input->expansion=word(f,0x0048);return true;
  }
  // Real source COLOR70 precedes CMODE2 at each face header.
  f->colr=(f->por&4u)?uint8_t((f->colr&0xf0u)|7u):
      (f->por&8u)?uint8_t(f->colr&0xf0u):uint8_t(0x70);
  f->por=2;store(j.out,0x0134,input->count&63u);
  SuperFxFaceBodyTimingInput body{};
  body.count=input->count&63u;body.expansion=input->expansion;
  body.shape_bank=uint8_t(word(f,0x001c));
  if (stage==kSuperFxFaceBackExpansion) return expanded_face(j,timing,body,true);
  return superfx_semantic_timing_face_body(timing,stage==kSuperFxFaceLine,
      &body,face_body_operation,&j);
}
static bool run_face_group(ObjectJob& j,SuperFxSemanticTiming *timing,
    std::span<const a::Face* const> faces,uint8_t terminal,uint16_t return_address,
    SuperFxFaceGroupTimingEnd& end) {
  std::vector<SuperFxFaceTimingInput> inputs;inputs.reserve(faces.size());
  for (const auto *face:faces) {
    const uint8_t visibility=j.out->core->ram[
        (0x0e72u+uint8_t(face->visibility_index))&j.out->core->ram_mask];
    inputs.push_back({face->source_opcode,visibility,word(j.out->core,0x0048)});
  }
  FaceGroup context{&j,faces};
  if (!superfx_semantic_timing_face_group(timing,inputs.data(),uint32_t(inputs.size()),
        terminal,return_address,face_operation,&context,&end)) return false;
  if (!faces.empty()) store(j.out,0x0134,faces.back()->source_opcode&63u);
  j.out->core->colr=timing->colr;j.out->core->por=timing->por;
  if (end.returned) {
    auto *f=j.out->core;f->r[10].data=uint16_t(f->r[10].data-2u);
    if (word(f,f->r[10].data)!=return_address) return false;
  }
  return true;
}
static bool bsp_read(void *context,uint16_t address,uint16_t *value) {
  auto& j=*static_cast<ObjectJob*>(context);const auto *f=j.out->core;
  const uint32_t bank=uint32_t(f->rambr)<<16;
  *value=uint16_t(f->ram[(bank|address)&f->ram_mask]|
      uint16_t(f->ram[(bank|(address^1u))&f->ram_mask])<<8);return true;
}
static bool bsp_store(void *context,uint16_t address,uint16_t value) {
  auto& j=*static_cast<ObjectJob*>(context);const uint32_t bank=uint32_t(j.out->core->rambr)<<16;
  superfx_semantic_store8(j.out,bank|address,uint8_t(value));
  superfx_semantic_store8(j.out,bank|(address^1u),uint8_t(value>>8));return true;
}
static bool bsp_pixels(void *context) {
  auto& j=*static_cast<ObjectJob*>(context);
  j.out->core->r[0].data=superfx_semantic_rpix(j.out,0,0);return true;
}
static bool bsp_command(void *context,uint16_t address,SuperFxBspTimingCommand *command) {
  auto& j=*static_cast<ObjectJob*>(context);*command={};
  for (const auto& node:j.shape->bsp_nodes) if (uint16_t(node.address)==address) {
    command->opcode=0x28;
    command->visible=(j.out->core->ram[(0x0e72u+node.visibility_index)&j.out->core->ram_mask]&128u)!=0;
    command->has_alternate=node.alternate_address!=0;
    command->face_batch=uint16_t(node.face_batch_address);
    command->fallthrough=uint16_t(node.fallthrough_address);
    command->alternate=uint16_t(node.alternate_address);return true;
  }
  for (const auto& leaf:j.shape->bsp_leaves) if (uint16_t(leaf.address)==address) {
    command->opcode=leaf.opcode;command->face_batch=uint16_t(leaf.face_batch_address);return true;
  }
  return false;
}
static bool bsp_face_batch(void *context,SuperFxSemanticTiming *timing,
    uint16_t address,uint16_t *stack) {
  auto& j=*static_cast<ObjectJob*>(context);
  const a::FaceBatch *batch=nullptr;
  for (const auto& candidate:j.shape->face_batches)
    if (uint16_t(candidate.address)==address) {batch=&candidate;break;}
  if (!batch || batch->end_opcode!=0xff ||
      !superfx_semantic_timing_shape_command(timing,0x8c27,0x14)) return false;
  std::vector<const a::Face*> faces;faces.reserve(batch->faces.size());
  for (const auto& face:batch->faces) faces.push_back(&face);
  j.out->core->r[10].data=*stack;
  SuperFxFaceGroupTimingEnd end{};
  if (!run_face_group(j,timing,faces,batch->end_opcode,0x8c29,end) || !end.returned)
    return false;
  *stack=j.out->core->r[10].data;return true;
}
static bool pop_stream_marker(ObjectJob& j) {
  auto *f=j.out->core;
  f->r[10].data=uint16_t(f->r[10].data-2);
  return word(f,f->r[10].data)==0x8ebc;
}
static bool point_face_streams(void *context,SuperFxSemanticTiming *timing,
    SuperFxObjectSemanticStage stage) {
  auto& j=*static_cast<ObjectJob*>(context);
  if (stage!=kSuperFxObjectPointFaceStreams || !prepare_points(j)) {
    j.failure=kSuperFxRasterPointData;return false;
  }
  std::vector<SuperFxPointCommandTimingInput> point_commands;
  point_commands.reserve(j.frame->commands.size());
  for (const auto& source:j.frame->commands)
    point_commands.push_back({source.address,source.target,source.table_entry,
        source.relative,source.opcode,source.source_count});
  bool rejected=false;
  if (!superfx_semantic_timing_point_commands(timing,point_commands.data(),
        uint32_t(point_commands.size()),j.input.shift,j.object->animation) ||
      !superfx_semantic_timing_project_fast_batch(timing,j.projected.data(),
        uint32_t(j.projected.size()),&j.batch) ||
      !superfx_semantic_timing_face_handoff(timing,j.batch.aggregate_outcode,&rejected))
    return false;
  if (rejected) {
    // The rejected source path returns to its own8EBC marker once. The
    // enclosing object controller accounts for the second real completion.
    j.out->core->r[0].data=superfx_semantic_rpix(j.out,0,0);
    return pop_stream_marker(j);
  }
  if (!(j.batch.aggregate_outcode&31u))
    store(j.out,0x0054,uint16_t(word(j.out->core,0x0054)|0x4000u));
  store(j.out,0x001a,j.object->faces);
  j.out->core->r[14].data=j.object->faces;
  uint16_t consume=0x8b7e;
  const auto& commands=j.shape->face_commands;
  for (std::size_t i=0;i<commands.size();++i) {
    const auto& command=commands[i];
    if (!superfx_semantic_timing_shape_command(timing,consume,command.opcode)) return false;
    if (command.opcode==0x30) {
      if (!prepare_visibility(j)) {j.failure=kSuperFxRasterVisibilityData;return false;}
      const bool onscreen=(word(j.out->core,0x0054)&0x4000u)!=0;
      const uint32_t count=command.source_count?command.source_count:65536u;
      if (!superfx_semantic_timing_visibilities(timing,onscreen,count)) return false;
      consume=onscreen?0x9253:0x9208;continue;
    }
    if (command.opcode==0x3c) {
      const SuperFxBspTimingCallbacks callbacks={bsp_command,bsp_read,bsp_store,bsp_pixels,bsp_face_batch};
      return superfx_semantic_timing_bsp(timing,uint16_t(j.shape->bsp_root_address),
          &j.out->core->r[10].data,65536,&callbacks,&j);
    }
    if (command.opcode==0x50) {
      if (!face_sprite(j,timing,command,consume)) return false;
      continue;
    }
    if (command.opcode==0x14) {
      std::vector<const a::Face*> faces;
      while (++i<commands.size() && !(commands[i].opcode&128u)) {
        const a::Face *found=nullptr;
        for (const auto& face:j.shape->faces)
          if (face.command_address==commands[i].address) {found=&face;break;}
        if (!found) return false;
        faces.push_back(found);
      }
      if (i==commands.size()) return false;
      SuperFxFaceGroupTimingEnd end{};
      if (!run_face_group(j,timing,faces,commands[i].opcode,0x8ebc,end)) return false;
      if (end.returned) return true;
      consume=end.consume_address;continue;
    }
    if (command.opcode==0x00) {
      if (!superfx_semantic_timing_finish_object(timing,0x8ebc)) return false;
      j.out->core->r[0].data=superfx_semantic_rpix(j.out,0,0);
      return pop_stream_marker(j);
    }
    if (command.opcode==0x48) {
      if (!superfx_semantic_timing_shape_return(timing,0x8ebc)) return false;
      return pop_stream_marker(j); // plain pop, deliberately no RPIX.
    }
    static bool reported_command=false;
    if (!reported_command) {
      std::fprintf(stderr,"[superfx-native] selected face command incomplete: "
          "shape=%04x address=%06x opcode=%02x\n",
          unsigned(j.object->selected_shape),unsigned(command.address),unsigned(command.opcode));
      reported_command=true;
    }
    j.failure=kSuperFxRasterFaceTiming;return false;
  }
  return false;
}
} // namespace

extern "C" bool superfx_starfox_raster_object(void *raster_data,
    SuperFxSemanticOutput *out,SuperFxSemanticTiming *timing,
    SuperFxViewSemanticStage stage,const SuperFxStarFoxObject *object) {
  auto *raster=static_cast<SuperFxStarFoxRaster*>(raster_data);
  if (!raster || !raster->lookup || !out || !out->core || !timing || !object)
    return decline(raster,kSuperFxRasterUnsupportedService);
  if (stage!=kSuperFxViewShape || object->service_pc!=0x8456) {
    raster->last_decline=kSuperFxRasterUnsupportedService;
    if (superfx_starfox_aux_object(raster,out,timing,stage,object)) {
      raster->last_decline=kSuperFxRasterReady;return true;
    }
    static bool reported_service=false;
    if (!reported_service) {
      std::fprintf(stderr,"[superfx-native] selected service stage=%u pc=%04x "
          "record=%04x shape=%04x flags=%02x\n",unsigned(stage),
          unsigned(object->service_pc),unsigned(object->address),
          unsigned(object->shape),unsigned(object->flags));
      reported_service=true;
    }
    return decline(raster,raster->last_decline);
  }
  auto *f=out->core;
  /* This supported output contract is the original4bpp224x192 column bitmap
   * at2C00, with inclusive clip maxima223/191 rather than dimensions224/192.
   * Its SCMR uses MD1 (4bpp) and HT2 (192-line column layout).
   * A different format/layout is a specific unimplemented observer
   * contract; ordinary RAM and loaded-image data modifications remain valid. */
  if (f->rambr!=0 || f->scbr!=11 || (f->scmr&0x27u)!=0x21u ||
      word(f,0x0038)!=0 || word(f,0x003a)!=223 || word(f,0x003c)!=0 ||
      word(f,0x003e)!=191) return decline(raster,kSuperFxRasterTargetLayout,f);
  try {
    SuperFxStarFoxRasterAssets assets{};
    if (!raster->lookup(raster->context,f,object,&assets) ||
        !assets.shape || !assets.rom) return decline(raster,kSuperFxRasterAssets);
    ObjectJob j{out,object,static_cast<const a::Shape*>(assets.shape),
        static_cast<const a::RomImage*>(assets.rom)};
    if (j.shape->header.points_address!=(uint32_t(object->data_bank)<<16|object->points) ||
        uint16_t(j.shape->header.faces_address)!=object->faces ||
        j.shape->header.shift!=object->shift || j.shape->frames.empty() ||
        !j.shape->declared_frame_count) return decline(raster,kSuperFxRasterAssets);
    const unsigned frame=(object->animation&63u)%j.shape->declared_frame_count;
    if (frame>=j.shape->frames.size()) return decline(raster,kSuperFxRasterAssets);
    j.frame=&j.shape->frames[frame];
    j.input.shadow=(word(f,0x01a2)&255u)!=0;
    j.input.depth_offset=uint8_t(word(f,0x01a4));j.input.shape_bank=uint8_t(word(f,0x001c));
    j.input.shift=word(f,0x0032);
    for (unsigned i=0;i<3;++i) j.input.angles[i]=word(f,uint16_t(0x0020+i*2));
    const uint16_t stack=f->r[10].data;
    store(out,stack,0xaf6c);
    f->r[10].data=uint16_t(stack+2);
    if (j.input.shadow) {
      store(out,f->r[10].data,0x8466);
      f->r[10].data=uint16_t(f->r[10].data+2);
    }
    if (!superfx_starfox_init_material(out,&j.input.depth_group) ||
        !superfx_starfox_build_transform(out,&j.transform))
      return decline(raster,kSuperFxRasterPointData);
    store(out,f->r[10].data,0x8ebc);
    f->r[10].data=uint16_t(f->r[10].data+2);
    if (!superfx_semantic_timing_object8456(timing,&j.input,point_face_streams,&j))
      return decline(raster,j.failure);
    f->r[0].data=superfx_semantic_rpix(out,0,0);
    f->r[10].data=uint16_t(f->r[10].data-2);
    const uint16_t returning=word(f,f->r[10].data);
    if (returning!=(j.input.shadow?0x8466:0xaf6c))
      return decline(raster,kSuperFxRasterObjectTiming);
    if (j.input.shadow) {
      f->r[10].data=uint16_t(f->r[10].data-2);
      if (word(f,f->r[10].data)!=0xaf6c)
        return decline(raster,kSuperFxRasterObjectTiming);
    }
    f->r[11].data=0xaf6c;
    if (f->r[10].data!=stack) return decline(raster,kSuperFxRasterObjectTiming);
    raster->last_decline=kSuperFxRasterReady;
    return true;
  } catch (...) {
    return decline(raster,kSuperFxRasterAllocation);
  }
}
