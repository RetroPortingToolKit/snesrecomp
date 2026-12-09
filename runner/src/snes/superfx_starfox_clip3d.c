#include "superfx_starfox_clip3d.h"

#include <string.h>

static uint16_t clip_word(const SuperFx *f, uint16_t address) {
  const uint32_t bank = (uint32_t)f->rambr << 16;
  return (uint16_t)(f->ram[(bank | address) & f->ram_mask] |
      ((uint16_t)f->ram[(bank | (address ^ 1u)) & f->ram_mask] << 8));
}

static void clip_store(SuperFxSemanticOutput *out, uint16_t address,
                        uint16_t value) {
  const uint32_t bank = (uint32_t)out->core->rambr << 16;
  superfx_semantic_store8(out, bank | address, (uint8_t)value);
  superfx_semantic_store8(out, bank | (address ^ 1u), (uint8_t)(value >> 8));
}

static int16_t clip_signed(uint16_t value) {
  return value < 0x8000u ? (int16_t)value : (int16_t)((int32_t)value - 65536);
}

static uint8_t clip_image(const SuperFx *f, uint16_t address) {
  const uint32_t offset = f->rombr < 0x40u
      ? ((uint32_t)f->rombr << 15) | (address & 0x7fffu)
      : ((uint32_t)f->rombr << 16) | address;
  return f->rom[offset & f->rom_mask];
}

static SuperFxStarFoxPoint clip_read_point(const SuperFx *f, uint16_t address) {
  SuperFxStarFoxPoint p = {
    clip_signed(clip_word(f, address)),
    clip_signed(clip_word(f, (uint16_t)(address + 2u))),
    clip_signed(clip_word(f, (uint16_t)(address + 4u)))
  };
  return p;
}

static void clip_write_point(SuperFxSemanticOutput *out, uint16_t *address,
                              SuperFxStarFoxPoint point) {
  clip_store(out, *address, (uint16_t)point.x);
  clip_store(out, (uint16_t)(*address + 2u), (uint16_t)point.y);
  clip_store(out, (uint16_t)(*address + 4u), (uint16_t)point.z);
  *address = (uint16_t)(*address + 6u);
}

static bool clip_emit(SuperFxSemanticOutput *out, uint16_t *address,
                       SuperFxStarFoxPoint point) {
  const uint16_t count = clip_word(out->core, 0x0040);
  if (count >= kSuperFxClip3dMaxOutputPoints) return false;
  clip_write_point(out, address, point);
  clip_store(out, 0x0040, (uint16_t)(count + 1u));
  return true;
}

static bool clip_edge(SuperFxSemanticOutput *out, SuperFxStarFoxClip3dEdge *e,
                       SuperFxStarFoxPoint points[2], uint16_t return_pc) {
  SuperFx *f = out->core;
  e->called = true;
  /* Original966B saves the FRONT endpoint before its register bisection.
   * There are no further scratch writes before the same words are restored. */
  if ((points[0].z < 0) != (points[1].z < 0)) {
    const SuperFxStarFoxPoint front = points[points[0].z < 0 ? 1 : 0];
    clip_store(out, 0x0088, (uint16_t)front.x);
    clip_store(out, 0x008a, (uint16_t)front.y);
    clip_store(out, 0x008c, (uint16_t)front.z);
  }
  f->r[11].data = return_pc;
  return superfx_starfox_clip_line3d(points, &e->line);
}

bool superfx_starfox_clip3d(SuperFxSemanticOutput *out, uint16_t count,
                           SuperFxStarFoxClip3d *trace) {
  if (!out || !out->core || !trace || !out->core->ram ||
      out->core->ram_size < 0x8000u || !out->core->rom ||
      !out->core->rom_size || count < 2u ||
      count > kSuperFxClip3dMaxSourcePoints ||
      out->core->r[11].data != 0x8e6b) return false;
  SuperFx *f = out->core;
  memset(trace, 0, sizeof(*trace));
  trace->source_count = count;
  trace->line = count == 2u;
  const uint16_t return_pc = f->r[11].data;
  clip_store(out, f->r[10].data, return_pc);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  const uint16_t translation[3] = {
    clip_word(f, 0x0026), clip_word(f, 0x0028), clip_word(f, 0x002a)
  };
  uint16_t shape = f->r[14].data, destination = 0x0982;
  for (uint16_t i = 0; i < count; ++i) {
    const uint8_t index = clip_image(f, shape);
    shape = (uint16_t)(shape + 1u);
    const uint16_t source = (uint16_t)(0x05c2u + 6u * index);
    for (unsigned axis = 0; axis < 3; ++axis) {
      /* Read each axis immediately before its original word publication;
       * even another axis of this same input point can alias the output. */
      const uint16_t value = (uint16_t)(clip_word(f,
          (uint16_t)(source + 2u * axis)) + translation[axis]);
      clip_store(out, destination, value);
      destination = (uint16_t)(destination + 2u);
    }
  }
  trace->shape_pointer = shape;
  f->r[14].data = shape;
  f->romdr = clip_image(f, shape);
  f->romcl = 0;
  clip_store(out, 0x0040, 0);
  destination = 0x0a02;
  if (trace->line) {
    SuperFxStarFoxPoint points[2] = {
      clip_read_point(f, 0x0982), clip_read_point(f, 0x0988)
    };
    SuperFxStarFoxClip3dEdge *edge = &trace->edges[trace->edge_count++];
    if (!clip_edge(out, edge, points, 0x9788)) return false;
    clip_write_point(out, &destination, points[0]);
    clip_write_point(out, &destination, points[1]);
    clip_store(out, 0x0040, 2);
  } else {
    uint16_t source = 0x0982;
    for (uint16_t remaining = count; remaining; --remaining) {
      SuperFxStarFoxPoint points[2];
      points[0] = clip_read_point(f, source);
      source = (uint16_t)(source + 6u);
      SuperFxStarFoxClip3dEdge *edge = &trace->edges[trace->edge_count++];
      edge->wrapped = remaining == 1u;
      if (edge->wrapped) source = 0x0982;
      points[1] = clip_read_point(f, source);
      edge->line.before[0] = edge->line.after[0] = points[0];
      edge->line.before[1] = edge->line.after[1] = points[1];
      edge->line.first_behind = points[0].z < 0;
      edge->line.second_behind = points[1].z < 0;
      if (points[0].z < 0 && points[1].z < 0) continue;
      if (points[0].z >= 0) {
        if (!clip_emit(out, &destination, points[0])) return false;
        if (points[1].z >= 0) continue;
        if (!clip_edge(out, edge, points, 0x97fc) ||
            !clip_emit(out, &destination, points[1])) return false;
      } else {
        if (!clip_edge(out, edge, points, 0x9816) ||
            !clip_emit(out, &destination, points[0])) return false;
      }
    }
  }
  trace->clipped_count = clip_word(f, 0x0040);
  if (!trace->line && trace->clipped_count < 3u) goto finish;
  if (trace->clipped_count > kSuperFxClip3dMaxOutputPoints) return false;
  clip_store(out, 0x0138, 0);
  uint16_t source = 0x0a02;
  destination = 0x0982;
  for (uint16_t i = 0; i < trace->clipped_count; ++i) {
    SuperFxStarFoxClip3dProjection *p = &trace->projections[trace->project_count++];
    p->camera = clip_read_point(f, source);
    source = (uint16_t)(source + 6u);
    p->vanish_x = clip_signed(clip_word(f, 0x0034));
    p->vanish_y = clip_signed(clip_word(f, 0x0036));
    p->bounds.left = clip_signed(clip_word(f, 0x0038));
    p->bounds.right = clip_signed(clip_word(f, 0x003a));
    p->bounds.top = clip_signed(clip_word(f, 0x003c));
    p->bounds.bottom = clip_signed(clip_word(f, 0x003e));
    if (!superfx_starfox_project_point(p->camera, p->vanish_x, p->vanish_y,
                                      &p->bounds, &p->projected)) return false;
    f->r[11].data = 0x985b;
    clip_store(out, destination, (uint16_t)p->projected.x);
    clip_store(out, (uint16_t)(destination + 2u), (uint16_t)p->projected.y);
    destination = (uint16_t)(destination + 4u);
    clip_store(out, 0x0138,
        (uint16_t)(clip_word(f, 0x0138) | p->projected.packed_outcode));
  }
  trace->aggregate_outcode = clip_word(f, 0x0138);
  if ((trace->aggregate_outcode & 0x0f00u) == 0x0f00u)
    trace->returned_count = trace->clipped_count;
finish:
  trace->aggregate_outcode = clip_word(f, 0x0138);
  f->r[10].data = (uint16_t)(f->r[10].data - 2u);
  if (clip_word(f, f->r[10].data) != return_pc) return false;
  f->r[0].data = trace->returned_count;
  return true;
}
