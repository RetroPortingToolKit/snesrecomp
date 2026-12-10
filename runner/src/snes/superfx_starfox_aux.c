#include "superfx_starfox_aux.h"
#include "superfx_starfox_material.h"
#include "superfx_starfox_geometry.h"
#include "superfx_starfox_hud.h"

#include <stdlib.h>
#include <string.h>

static int32_t sprite_signed(uint16_t v) {
  return v < 0x8000u ? v : (int32_t)v - 65536;
}
static uint16_t sprite_word(const SuperFx *f, uint16_t at) {
  const uint32_t bank = (uint32_t)f->rambr << 16;
  return (uint16_t)(f->ram[(bank | at) & f->ram_mask] |
      ((uint16_t)f->ram[(bank | (at ^ 1u)) & f->ram_mask] << 8));
}
static void sprite_store(SuperFxSemanticOutput *out, uint16_t at, uint16_t v) {
  const uint32_t bank = (uint32_t)out->core->rambr << 16;
  superfx_semantic_store8(out, bank | at, (uint8_t)v);
  superfx_semantic_store8(out, bank | (at ^ 1u), (uint8_t)(v >> 8));
}
static uint8_t sprite_image(const SuperFx *f, uint8_t bank, uint16_t at) {
  return superfx_semantic_read8(f, ((uint32_t)bank << 16) | at);
}
static uint8_t sprite_request(SuperFx *f, uint16_t at) {
  /* The complete sprite kernels issue no RAM store between a texel request
   * and its GETC. Only PLOT can publish RAM meanwhile. Core flush_pixel first
   * advances d clocks BEFORE its first physical write, retiring any ROM-bus
   * residual<=d. Thus a request-time snapshot is also the exact completion
   * value for RAM-backed texels, including ones aliased by that PLOT flush.
   * The pre-row LMS6 at CD66 synchronizes the last CD64 word publication;
   * neither downscale nor enlargement setup publishes another RAM store.
   * Projection's first request also follows enough setup fetches to retire
   * the entry push. All of these costs remain in the independent model. */
  f->r[14].data = at;
  f->romdr = sprite_image(f, f->rombr, at);
  f->romcl = 0;
  f->sfr &= (uint16_t)~(1u << 6);
  return f->romdr;
}
static uint16_t sprite_table(SuperFx *f, uint16_t at) {
  const uint8_t low = sprite_request(f, at);
  return (uint16_t)(low | ((uint16_t)sprite_request(f, (uint16_t)(at + 1u)) << 8));
}
static uint16_t sprite_product(uint16_t a, uint16_t b) {
  return (uint16_t)((uint32_t)(sprite_signed(a) * sprite_signed(b)) >> 15);
}
static uint8_t sprite_colour(SuperFx *f, uint8_t source) {
  f->colr = (f->por & 4u) ? (uint8_t)((f->colr & 0xf0u) | (source >> 4))
      : (f->por & 8u) ? (uint8_t)((f->colr & 0xf0u) | (source & 15u)) : source;
  return f->colr;
}
static void sprite_plots(SuperFxSemanticOutput *out, uint16_t x, uint16_t y,
                          uint16_t count, uint8_t colour) {
  for (uint16_t i = 0; i < count; ++i)
    superfx_semantic_plot(out, colour, (uint8_t)(x + i), (uint8_t)y);
}
static bool sprite_pop(SuperFxSemanticOutput *out) {
  SuperFx *f = out->core;
  f->r[10].data = (uint16_t)(f->r[10].data - 2u);
  return sprite_word(f, f->r[10].data) == 0xaef1u;
}

typedef struct SpriteMaterials {
  SuperFxStarFoxMaterialStep *steps;
  uint32_t count, capacity;
} SpriteMaterials;
static bool sprite_material_record(void *context,
    const SuperFxStarFoxMaterialStep *step) {
  SpriteMaterials *m = context;
  if (m->count == m->capacity) {
    const uint32_t capacity = m->capacity ? m->capacity * 2u : 8u;
    if (capacity > 32768u) return false;
    void *allocation = realloc(m->steps, capacity * sizeof(*m->steps));
    if (!allocation) return false;
    m->steps = allocation;
    m->capacity = capacity;
  }
  m->steps[m->count++] = *step;
  return true;
}

/* CDD7 whole downscale rows. The two 8.8 fractions are original semantic
 * texture coordinates; each source PLOT uses the texel requested BEFORE its
 * own fraction increment. The final increment still issues a ROM request. */
static bool sprite_down_rows(SuperFxSemanticOutput *out,
    SuperFxSemanticTiming *timing, uint16_t base, uint16_t increment,
    uint16_t x, uint16_t y, uint16_t columns, uint16_t rows) {
  SuperFx *f = out->core;
  uint16_t fy = 0;
  uint8_t colours[240];
  for (uint16_t row = 0; row < rows; ++row) {
    if (y <= 192u) {
      uint16_t fx = 0;
      uint16_t address = (uint16_t)(base + (fy & 0xff00u));
      uint8_t texel = sprite_request(f, address);
      for (uint16_t col = 0; col < columns; ++col) {
        colours[col] = sprite_colour(f, texel);
        fx = (uint16_t)(fx + increment);
        address = (uint16_t)(base + (fy & 0xff00u) + (fx >> 8));
        texel = sprite_request(f, address);
        sprite_plots(out, (uint16_t)(x + col), y, 1, colours[col]);
      }
    }
    if (!superfx_starfox_aux_timing_sprite_down_row(timing, y, x, colours,
                                                   columns, row + 1u == rows))
      return false;
    fy = (uint16_t)(fy + increment);
    ++y;
  }
  return sprite_pop(out);
}

/* CEAB whole enlargement rows. Quotient is source/target in0.16, not a host
 * sampling ratio: source pixels and lines repeat until the actual fraction
 * carries. The separately clipped final pixel retains its source edge test. */
static bool sprite_up_rows(SuperFxSemanticOutput *out,
    SuperFxSemanticTiming *timing, uint16_t base, uint16_t increment,
    uint16_t initial_fraction, uint16_t x, uint16_t y, uint16_t columns) {
  SuperFx *f = out->core;
  uint16_t fy = 0, source_y = 0;
  SuperFxStarFoxSpritePixelRun pixels[256];
  /* The admitted target is2C00..7FFF, so native PLOT cannot overwrite these
   * live source parameters below0100. Source size is lowbyte(mask)+1<=256;
   * increment>=272 for a positive target<=240. This is a finite source-data
   * contract, with no startup/no-progress/elapsed-time termination. */
  for (;;) {
    const int16_t signed_y = (int16_t)sprite_signed(y);
    if (signed_y > 191) {
      if (!superfx_starfox_aux_timing_sprite_up_row(timing, signed_y, x, NULL,
                                                    0, false, false, true))
        return false;
      return sprite_pop(out);
    }
    bool clipped_last = false;
    if (signed_y >= 0) {
      uint16_t fraction = initial_fraction, at_x = x;
      uint16_t address = (uint16_t)(base + (source_y << 8));
      uint8_t texel = sprite_request(f, address);
      for (uint16_t col = 0; col < columns; ++col) {
        SuperFxStarFoxSpritePixelRun *p = &pixels[col];
        p->colour = sprite_colour(f, texel);
        uint32_t repetitions = (65536u - fraction + increment - 1u) / increment;
        const uint16_t available = at_x <= 223u ? (uint16_t)(224u - at_x) : 0;
        if (col + 1u == columns && repetitions > available) {
          repetitions = available;
          clipped_last = true;
        }
        if ((!repetitions && !clipped_last) || repetitions > 240u) return false;
        p->plots = (uint16_t)repetitions;
        if (col + 1u < columns) {
          ++address;
          texel = sprite_request(f, address); /* Original INC14 precedes PLOT. */
        }
        sprite_plots(out, at_x, y, p->plots, p->colour);
        at_x = (uint16_t)(at_x + p->plots);
        fraction = (uint16_t)(fraction + repetitions * increment);
      }
    }
    const bool advance_source = fy < increment;
    fy = (uint16_t)(fy - increment);
    const bool last = advance_source &&
        (uint16_t)(source_y + 1u) == sprite_word(f, 0x00b6);
    if (!superfx_starfox_aux_timing_sprite_up_row(timing, signed_y, x, pixels,
                             columns, clipped_last, advance_source, last))
      return false;
    ++y;
    if (advance_source) ++source_y;
    if (last) return sprite_pop(out);
  }
}

static bool sprite_scaled(SuperFxSemanticOutput *out,
    SuperFxSemanticTiming *timing) {
  SuperFx *f = out->core;
  SuperFxStarFoxSpriteStart start = {0};
  sprite_store(out, f->r[10].data, 0xaef1);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  uint16_t z = sprite_word(f, 0x002a);
  start.depth_rejected = sprite_signed((uint16_t)(128u - z)) >= 0;
  start.shift = sprite_word(f, 0x0032);
  if (start.depth_rejected) {
    return superfx_starfox_aux_timing_sprite_start(timing, &start) && sprite_pop(out);
  }
  uint16_t size = sprite_word(f, 0x00bc);
  size = start.shift < 16u ? (uint16_t)(size << start.shift) : 0;
  size = (uint16_t)(size + 2u * sprite_word(f, 0x0098));
  start.initial_zero = size == 0;
  if (!size) size = 1;
  uint16_t x = sprite_word(f, 0x0026), y = sprite_word(f, 0x0028);
  f->rombr = 0x14;
  start.far_clamped = sprite_signed((uint16_t)(0x3000u - z)) < 0;
  if (start.far_clamped) z = 0x2fff;
  /* The accepted entry depth129..32896, followed by the original far clamp,
   * proves at most one near doubling; zero-depth infinite data is declined. */
  if (sprite_signed((uint16_t)(256u - z)) >= 0) {
    x = (uint16_t)(x + x); y = (uint16_t)(y + y);
    z = (uint16_t)(z + z); size = (uint16_t)(size + size);
    start.doublings = 1;
  }
  const uint16_t reciprocal = sprite_table(f, (uint16_t)(0x896cu + (z & 0xfffeu)));
  x = (uint16_t)(sprite_product(x, reciprocal) + sprite_word(f, 0x0034));
  y = (uint16_t)(sprite_product(y, reciprocal) + sprite_word(f, 0x0036));
  size = sprite_product(size, reciprocal);
  sprite_store(out, 0x00a8, x); sprite_store(out, 0x00aa, y);
  start.projected_zero = size == 0;
  if (!size) {
    return superfx_starfox_aux_timing_sprite_start(timing, &start) && sprite_pop(out);
  }
  start.width_clamped = sprite_signed((uint16_t)(240u - size)) < 0;
  if (start.width_clamped) size = 240;
  /* Negative/wrapped target LOOP counts are a distinct unsupported source
   * data case, never silently converted into an ordinary host rectangle. */
  if (!size || size > 240u) return false;
  sprite_store(out, 0x00bc, size);
  f->r[2].data = y; /* Actual R2 from CDFA, consumed by9076's common footer. */
  if (!superfx_starfox_aux_timing_sprite_start(timing, &start)) return false;
  SpriteMaterials steps = {0};
  SuperFxStarFoxMaterial material;
  bool ok = superfx_starfox_material_colour(out, sprite_word(f, 0x00c4),
                                            sprite_material_record, &steps, &material);
  if (ok) ok = superfx_semantic_timing_material(timing, steps.steps, steps.count,
                                                &material, 0xcd06);
  free(steps.steps);
  if (!ok) return false;
  SuperFxStarFoxSpriteBounds bounds = {0};
  bounds.textured = sprite_word(f, 0x0042) != 0;
  if (!bounds.textured)
    return superfx_starfox_aux_timing_sprite_bounds(timing, &bounds) && sprite_pop(out);
  size = sprite_word(f, 0x00bc);
  const uint16_t source_size = (uint16_t)((sprite_word(f, 0x00c2) & 0xffu) + 1u);
  sprite_store(out, 0x00b6, source_size);
  const uint16_t mode_colour = sprite_word(f, 0x0058);
  sprite_colour(f, (uint8_t)mode_colour);
  f->por = (uint8_t)(mode_colour >> 8) & 0x1fu;
  timing->colr = f->colr; timing->por = f->por;
  const uint16_t half = (uint16_t)((size >> 1) + (size & 1u));
  sprite_store(out, 0x00a0, (uint16_t)(0u - size));
  sprite_store(out, 0x00a2, (uint16_t)(223u - size));
  x = (uint16_t)(sprite_word(f, 0x00a8) - half);
  sprite_store(out, 0x00a8, x);
  bounds.left_out = sprite_signed((uint16_t)(x - (uint16_t)(1u - size))) < 0;
  bounds.right_out = !bounds.left_out && sprite_signed((uint16_t)(x - 223u)) >= 0;
  if (bounds.left_out || bounds.right_out)
    return superfx_starfox_aux_timing_sprite_bounds(timing, &bounds) && sprite_pop(out);
  y = (uint16_t)(sprite_word(f, 0x00aa) - half);
  sprite_store(out, 0x00aa, y);
  bounds.enlarged = size >= source_size;
  if (!superfx_starfox_aux_timing_sprite_bounds(timing, &bounds)) return false;
  uint16_t base = sprite_word(f, 0x0096);
  const uint8_t bank = (uint8_t)sprite_word(f, 0x0094) & 0x7fu;
  if (!bounds.enlarged) {
    SuperFxStarFoxSpriteDown down = {0};
    f->rombr = 0;
    const uint16_t recip = sprite_table(f, (uint16_t)(0x9647u + size * 2u));
    const uint16_t increment = sprite_product((uint16_t)((source_size << 8) |
                                                          (source_size >> 8)), recip);
    f->rombr = bank; down.bank = bank;
    uint16_t columns = size, fraction = 0;
    if (sprite_signed(x) < 0) {
      const uint16_t distance = (uint16_t)(0u - x);
      down.left_skipped = distance < columns ? distance : columns;
      down.left_all = distance >= columns;
      fraction = (uint16_t)((uint32_t)down.left_skipped * increment);
      x = (uint16_t)(x + down.left_skipped);
      columns = (uint16_t)(columns - down.left_skipped);
      base = (uint16_t)(base + (fraction >> 8));
    }
    down.right_crop = !down.left_all &&
        sprite_signed((uint16_t)(sprite_word(f, 0x00a2) - x)) < 0;
    if (down.right_crop) {
      const uint16_t available = (uint16_t)(224u - x);
      down.right_kept = available < columns ? available : columns;
      down.right_exhausted = available >= columns;
      columns = down.right_kept;
    }
    if (!superfx_starfox_aux_timing_sprite_down(timing, &down)) return false;
    if (down.left_all) return sprite_pop(out);
    if (!columns || columns > 240u) return false;
    return sprite_down_rows(out, timing, base, increment, x, y, columns, size);
  }
  SuperFxStarFoxSpriteUp up = {0};
  up.equal_size = size == source_size;
  up.quotient = up.equal_size ? 0xffffu
      : (uint16_t)(((uint32_t)source_size << 16) / size);
  const uint16_t increment = up.quotient & 0xfffeu;
  if (increment < 272u) return false;
  up.bank = bank;
  f->rombr = bank;
  const uint16_t right = sprite_product(increment >> 1, (uint16_t)(223u - x));
  up.right_limited = sprite_signed((uint16_t)(source_size - right - 1u)) >= 0;
  uint16_t columns = up.right_limited ? right : source_size;
  uint16_t fraction = 0;
  up.left_clip = sprite_signed(x) < 0;
  if (up.left_clip) {
    const int32_t product = sprite_signed(increment >> 1) *
                            sprite_signed((uint16_t)(0u - x));
    const uint16_t skipped = (uint16_t)((uint32_t)product >> 15);
    fraction = (uint16_t)((uint32_t)product << 1);
    up.left_high_negative = sprite_signed(skipped) < 0;
    base = (uint16_t)(base + skipped);
    columns = (uint16_t)(columns - skipped);
    up.left_count_negative = sprite_signed(columns) < 0;
    x = 0;
  }
  up.empty = columns == 0;
  if (!superfx_starfox_aux_timing_sprite_up(timing, &up)) return false;
  if (up.left_high_negative || up.left_count_negative || up.empty)
    return sprite_pop(out);
  if (columns > 256u) return false;
  return sprite_up_rows(out, timing, base, increment, fraction, x, y, columns);
}

static bool text_pop(SuperFxSemanticOutput *out) {
  SuperFx *f = out->core;
  f->r[10].data = (uint16_t)(f->r[10].data - 2u);
  return sprite_word(f, f->r[10].data) == 0xadd1u;
}

static bool text_project(SuperFxSemanticOutput *out,
    SuperFxSemanticTiming *timing, uint16_t x, uint16_t y, uint16_t z,
    uint16_t caller, uint16_t *px, uint16_t *py) {
  SuperFx *f = out->core;
  const SuperFxStarFoxProjectionBounds bounds = {
    (int16_t)sprite_signed(sprite_word(f, 0x0038)),
    (int16_t)sprite_signed(sprite_word(f, 0x003a)),
    (int16_t)sprite_signed(sprite_word(f, 0x003c)),
    (int16_t)sprite_signed(sprite_word(f, 0x003e)),
  };
  const SuperFxProjectPointTimingInput input = {
    (int16_t)sprite_signed(x), (int16_t)sprite_signed(y), (int16_t)sprite_signed(z),
    (int16_t)sprite_signed(sprite_word(f, 0x0034)),
    (int16_t)sprite_signed(sprite_word(f, 0x0036)),
    bounds.left, bounds.right, bounds.top, bounds.bottom, caller
  };
  sprite_store(out, f->r[10].data, caller);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  SuperFxStarFoxProjectedPoint p;
  if (!superfx_starfox_project_point((SuperFxStarFoxPoint){input.x,input.y,input.z},
        input.vanish_x, input.vanish_y, &bounds, &p) ||
      !superfx_semantic_timing_project_point(timing, &input)) return false;
  f->r[10].data = (uint16_t)(f->r[10].data - 2u);
  if (sprite_word(f, f->r[10].data) != caller) return false;
  *px = (uint16_t)p.x; *py = (uint16_t)p.y;
  return true;
}

static bool text_glyph(SuperFxSemanticOutput *out, SuperFxSemanticTiming *timing,
    bool large, uint16_t y, uint16_t row, uint16_t character,
    uint16_t *x, uint16_t *fraction, uint16_t scale, bool *end_row) {
  SuperFx *f = out->core;
  SuperFxStarFoxTextGlyph trace = {0};
  *end_row = false;
  if (!character) {
    trace.kind = kSuperFxTextEnd; *end_row = true;
    return superfx_starfox_aux_timing_text_glyph(timing, large, (uint8_t)y, &trace);
  }
  /* ADD R0 then unsigned8 MULT16 deliberately aliases characters modulo128.
   * Font bytes remain live image data, with no compiled glyph table. */
  const uint16_t glyph = (uint16_t)(0xbebau +
                                  32u * (character & 127u) + 2u * row);
  f->rombr = 0x14;
  sprite_request(f, glyph);
  if (sprite_signed((uint16_t)(sprite_word(f, 0x00a0) - *x)) >= 0) {
    trace.kind = kSuperFxTextAbsoluteLeft;
    *x = (uint16_t)(*x + sprite_word(f, 0x00b6));
    if (large) {
      trace.absolute_extra = *fraction >= scale;
      *fraction = (uint16_t)(*fraction - scale);
      if (trace.absolute_extra) ++*x;
    }
    return superfx_starfox_aux_timing_text_glyph(timing, large, (uint8_t)y, &trace);
  }
  if (!large && sprite_signed((uint16_t)(sprite_word(f, 0x00a2) - 2u - *x)) < 0) {
    trace.kind = kSuperFxTextRightExit; *end_row = true;
    return superfx_starfox_aux_timing_text_glyph(timing, false, (uint8_t)y, &trace);
  }
  uint16_t word = sprite_table(f, glyph);
  uint8_t mode = !large ? 1 : sprite_signed(*x) < 0 ? 0 :
      sprite_signed((uint16_t)(sprite_word(f, 0x00a2) - 1u - *x)) < 0 ? 2 : 1;
  trace.kind = !large ? kSuperFxTextDownGlyph : mode == 0 ? kSuperFxTextUpLeft :
      mode == 2 ? kSuperFxTextUpRight : kSuperFxTextUpNormal;
  for (unsigned bit = 0; bit < 16; ++bit) {
    SuperFxStarFoxTextBit *b = &trace.bits[trace.bit_count++];
    b->x = *x; b->set = (word & 0x8000u) != 0; b->mode = mode;
    word = (uint16_t)(word << 1);
    if (!large) {
      b->emitted = *fraction < scale;
      *fraction = (uint16_t)(*fraction - scale);
      if (b->emitted) {
        if (b->set) sprite_plots(out, *x, y, 1, f->colr);
        ++*x;
      }
      continue;
    }
    if (!scale) return false; /* Original enlargement would never borrow. */
    b->repetitions = (uint32_t)*fraction / scale + 1u;
    if (mode == 2 && b->set) {
      const uint32_t available = sprite_signed((uint16_t)(*x - 223u)) >= 0
          ? 0 : (uint16_t)(223u - *x);
      if (b->repetitions > available) {
        b->repetitions = available; b->edge = true;
      }
    }
    *fraction = (uint16_t)(*fraction - b->repetitions * scale);
    if (b->set && mode != 0)
      for (uint32_t n = 0; n < b->repetitions; ++n)
        sprite_plots(out, (uint16_t)(*x + n), y, 1, f->colr);
    *x = (uint16_t)(*x + b->repetitions);
    if (mode == 0 && b->set && sprite_signed(*x) >= 0) {
      b->switch_normal = true; mode = 1;
    }
    if (b->mode == 2 && !b->set)
      b->edge = sprite_signed((uint16_t)(*x - 223u)) >= 0;
    if (b->edge) { trace.edge = true; *end_row = true; break; }
  }
  if (trace.kind == kSuperFxTextUpRight) *end_row = true;
  return superfx_starfox_aux_timing_text_glyph(timing, large, (uint8_t)y, &trace);
}

static bool text_rows(SuperFxSemanticOutput *out, SuperFxSemanticTiming *timing,
    bool large, uint16_t scale) {
  SuperFx *f = out->core;
  uint16_t source_y = 0, y = sprite_word(f, 0x0028), fy = 0;
  for (;;) {
    const int16_t signed_y = (int16_t)sprite_signed(y);
    if (!superfx_starfox_aux_timing_text_row(timing, large, signed_y)) return false;
    if (signed_y >= 0 && signed_y <= 191) {
      uint16_t x = sprite_word(f, 0x0026), fx = 0;
      uint16_t pointer = sprite_word(f, 0x001a);
      bool end_row = false;
      do {
        f->rombr = 0x14;
        const uint8_t character = sprite_request(f, pointer++);
        if (!text_glyph(out, timing, large, y, source_y, character,
                                                       &x, &fx, scale, &end_row))
          return false;
      } while (!end_row);
    }
    for (;;) {
      const bool borrow = fy < scale;
      fy = (uint16_t)(fy - scale);
      if (large || borrow) ++y;
      if (!large || borrow) ++source_y;
      const bool last = source_y == 16u;
      if (!superfx_starfox_aux_timing_text_next_row(timing, large, borrow, last))
        return false;
      if (last) return text_pop(out);
      if (large || borrow) break;
    }
  }
}

static bool text_scaled(SuperFxSemanticOutput *out,
    SuperFxSemanticTiming *timing, const SuperFxStarFoxObject *object) {
  SuperFx *f = out->core;
  sprite_store(out, 0x001a, object->colour_pointer);
  sprite_store(out, 0x001c, 0x14);
  sprite_store(out, 0x00b6, (uint16_t)(int16_t)object->texture_x);
  uint16_t colour = object->depth_offset;
  const bool depth_colour = colour == 15u;
  const uint16_t depth = (uint16_t)object->z;
  const uint16_t cue = depth >> 10;
  if (depth_colour) colour = (uint16_t)(14u - (cue < 5u ? cue : 5u));
  if (!superfx_starfox_aux_timing_text_wrapper(timing, depth_colour,
                                                   depth_colour && cue >= 5u))
    return false;
  sprite_store(out, f->r[10].data, 0xadd1);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  sprite_colour(f, (uint8_t)colour);
  timing->colr = f->colr;
  f->rambr = 0; f->por = 0;
  const bool rejected = sprite_signed((uint16_t)(128u - depth)) >= 0;
  if (!superfx_starfox_aux_timing_text_start(timing, rejected)) return false;
  if (rejected) return text_pop(out);
  uint16_t x, y;
  if (!text_project(out, timing, sprite_word(f, 0x0026), sprite_word(f, 0x0028),
                    depth, 0xcf15, &x, &y)) return false;
  sprite_store(out, 0x0026, x); sprite_store(out, 0x0028, y);
  f->rombr = 0x14;
  uint16_t pointer = sprite_word(f, 0x001a);
  uint32_t characters = 0;
  uint8_t character = sprite_request(f, pointer);
  for (;;) {
    ++pointer;
    const uint8_t next = sprite_request(f, pointer);
    if (!character) break;
    if (++characters == 65536u) return false; /* Actual address/data cycle. */
    character = next;
  }
  /* The source MULT uses signed8(length). Larger wrapped string lengths are
   * an unimplemented data contract, never treated as a short host string. */
  if (characters > 127u) return false;
  const uint16_t unscaled = (uint16_t)(characters * 16u);
  sprite_store(out, f->r[10].data, unscaled);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  const uint16_t char_input = (uint16_t)(127u + sprite_word(f, 0x00b6));
  const uint16_t length_input = (uint16_t)((uint8_t)char_input * (uint8_t)characters);
  if (!superfx_starfox_aux_timing_text_count(timing, characters) ||
      !text_project(out, timing, char_input, length_input, depth, 0xcf46, &x, &y))
    return false;
  const uint16_t char_size = (uint16_t)((x - 112u) & 0xffu);
  const uint16_t length = (uint16_t)(y - 96u);
  sprite_store(out, 0x00b6, char_size);
  sprite_store(out, 0x0026, (uint16_t)(sprite_word(f, 0x0026) -
                                            ((length >> 1) + (length & 1u))));
  sprite_store(out, 0x0028, (uint16_t)(sprite_word(f, 0x0028) -
                                      ((char_size >> 1) + (char_size & 1u))));
  sprite_store(out, 0x00a0, (uint16_t)(0u - char_size));
  sprite_store(out, 0x00a2, (uint16_t)(224u - char_size));
  f->r[10].data = (uint16_t)(f->r[10].data - 2u);
  if (sprite_word(f, f->r[10].data) != unscaled) return false;
  const bool large = length >= unscaled, equal = length == unscaled;
  uint32_t numerator = (uint32_t)(large ? unscaled : length) << 16;
  uint16_t divisor = large ? length : unscaled;
  const bool normalized = (divisor & 0x8000u) != 0;
  if (normalized) { numerator >>= 1; divisor >>= 1; }
  if (!equal && (!divisor || (numerator >> 16) >= divisor)) return false;
  const uint16_t scale = equal ? 0xffffu : (uint16_t)(numerator / divisor);
  if (large && !scale) return false; /* Original repeating subtraction cycle. */
  if (!large) sprite_store(out, 0x00a0, 0);
  if (!superfx_starfox_aux_timing_text_layout(timing, large, equal, normalized, scale))
    return false;
  return text_rows(out, timing, large, scale);
}

static uint8_t particle_byte(const SuperFx *f, uint16_t at) {
  return superfx_semantic_read8(f, 0x700000u | ((uint32_t)f->rambr << 16) | at);
}
static void particle_store(SuperFxSemanticOutput *out, uint16_t at, uint8_t value) {
  superfx_semantic_store8(out, ((uint32_t)out->core->rambr << 16) | at, value);
}
static int16_t particle_signed_byte(uint8_t value) {
  return value < 128u ? value : (int16_t)((int16_t)value - 256);
}
static uint16_t particle_random(uint16_t state) {
  /* Source mparticlerand, expressed as one16-bit generator recurrence.
   * Every call follows an in-pool address ADD (or an abs-sum<=16), proving
   * incoming carry0. ROR(SWAP(state)) therefore has a zero high bit. The
   * first addition's carry is included in the final state addition. */
  const uint32_t folded = (uint16_t)((state << 8) | (state >> 8)) >> 1;
  const uint32_t intermediate = state + folded;
  return (uint16_t)(intermediate + state + (intermediate >> 16));
}
static bool particle_pop(SuperFxSemanticOutput *out, uint16_t expected) {
  SuperFx *f = out->core;
  f->r[10].data = (uint16_t)(f->r[10].data - 2u);
  return sprite_word(f, f->r[10].data) == expected;
}

static bool particle_create(SuperFxSemanticOutput *out,
    SuperFxSemanticTiming *timing, const SuperFxStarFoxObject *object) {
  SuperFx *f = out->core;
  const uint8_t kind = object->particle_kind;
  if (!kind || kind > 7u) return false;
  sprite_store(out, f->r[10].data, 0xad88);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  f->rombr = 0x14;
  uint16_t random = sprite_word(f, 0x01fe);
  uint16_t amount = object->particle_amount;
  SuperFxStarFoxParticleSpawn slots[300] = {{0}};
  uint16_t scanned = 0;
  for (unsigned i = 0; i < 300; ++i) {
    const uint16_t at = (uint16_t)(0x1aacu + i * 14u);
    SuperFxStarFoxParticleSpawn *event = &slots[scanned++];
    event->occupied = particle_byte(f, at) != 0;
    event->odd_slot = ((300u - i) & 1u) != 0;
    if (event->occupied) continue;
    sprite_store(out, (uint16_t)(at + 6u), 0);
    sprite_store(out, (uint16_t)(at + 8u), 0);
    sprite_store(out, (uint16_t)(at + 10u), 0);
    sprite_store(out, (uint16_t)(at + 12u), object->particle_unique);
    particle_store(out, at, object->particle_life);
    if (kind == 2u || kind == 3u) {
      particle_store(out, (uint16_t)(at + 1u), kind == 2u ? 2u : 0u);
      random = particle_random(random);
      const int16_t vx = (int16_t)((int32_t)(random & 15u) - 7);
      event->x_negative = vx < 0;
      particle_store(out, (uint16_t)(at + 3u), (uint8_t)vx);
      random = particle_random(random);
      const int16_t vy = (int16_t)((int32_t)(random & 7u) + (kind == 2u ? -40 : 50));
      particle_store(out, (uint16_t)(at + 4u), (uint8_t)vy);
      random = particle_random(random);
      const int16_t vz = (int16_t)((int32_t)(random & 15u) - 7);
      event->z_negative = vz < 0;
      particle_store(out, (uint16_t)(at + 5u), (uint8_t)vz);
      random = particle_random(random);
      uint8_t colour = random & 3u;
      event->colour_zero = colour == 0;
      if (!colour) colour = 1;
      particle_store(out, (uint16_t)(at + 2u), (uint8_t)(colour + 1u));
    } else if (kind == 4u || kind == 6u || kind == 7u) {
      particle_store(out, at, (uint8_t)(object->particle_life + (amount & 15u) - 7u));
      particle_store(out, (uint16_t)(at + 1u), 16);
      const uint16_t circle = (uint16_t)(0xbcdcu + 2u * (uint16_t)(amount - 1u));
      int16_t vx = particle_signed_byte(sprite_request(f, circle));
      int16_t vy = particle_signed_byte(sprite_request(f, (uint16_t)(circle + 1u)));
      if (kind == 6u) {
        vx = vx == -1 ? 0 : (int16_t)(vx >= 0 ? vx / 2 : -((-vx + 1) / 2));
        vy = vy == -1 ? 0 : (int16_t)(vy >= 0 ? vy / 2 : -((-vy + 1) / 2));
      }
      particle_store(out, (uint16_t)(at + 3u), (uint8_t)vx);
      sprite_store(out, (uint16_t)(at + 6u), (uint16_t)vx);
      particle_store(out, (uint16_t)(at + 4u), (uint8_t)vy);
      sprite_store(out, (uint16_t)(at + 8u), (uint16_t)vy);
      random = particle_random(random);
      const int16_t vz = (int16_t)((int32_t)(random & (kind == 6u ? 31u : 63u)) -
                                                          (kind == 6u ? 15 : 31));
      particle_store(out, (uint16_t)(at + 5u), (uint8_t)vz);
      sprite_store(out, (uint16_t)(at + 10u), (uint16_t)vz);
      particle_store(out, (uint16_t)(at + 2u), event->odd_slot ? 14u : 4u);
    }
    /* Retail type1/5 have compiled-out generator bodies; their existing
     * flags/colour/velocity bytes survive the common reset, exactly. */
    amount = (uint16_t)(amount - 1u);
    event->count_done = amount == 0;
    if (event->count_done) break;
  }
  sprite_store(out, 0x01fe, random);
  return superfx_starfox_aux_timing_particle_create(timing, kind, slots, scanned) &&
      particle_pop(out, 0xad88);
}

static bool particle_project(SuperFx *f, uint16_t x, uint16_t y, uint16_t z,
    SuperFxStarFoxParticleProjection *result) {
  memset(result, 0, sizeof(*result));
  result->far_clamped = sprite_signed((uint16_t)(0x3000u - z)) < 0;
  if (result->far_clamped) z = 0x2fff;
  result->depth_equal = z == 256u;
  if (sprite_signed((uint16_t)(256u - z)) > 0) return true;
  const uint16_t reciprocal = sprite_table(f, (uint16_t)(0x896cu + (z & 0xfffeu)));
  result->x = (uint16_t)(sprite_product(x, reciprocal) + 112u);
  result->exit = 1;
  if (result->x >= 222u) return true;
  result->y = (uint16_t)(sprite_product(y, reciprocal) + 96u);
  result->exit = 2;
  if (result->y >= 190u) return true;
  result->exit = 3;
  return true;
}
typedef struct ParticleLinePlot {
  SuperFxSemanticOutput *out;
  uint8_t colour;
} ParticleLinePlot;
static bool particle_line_plot(void *context, uint8_t x, uint8_t y, bool minor) {
  ParticleLinePlot *p = context;
  (void)minor;
  superfx_semantic_plot(p->out, p->colour, x, y);
  return true;
}

static bool particle_show(SuperFxSemanticOutput *out,
    SuperFxSemanticTiming *timing, uint16_t unique) {
  SuperFx *f = out->core;
  sprite_store(out, f->r[10].data, 0xad90);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
  f->por = 0; f->rombr = 0x14;
  if (!superfx_starfox_aux_timing_particle_show(timing)) return false;
  for (unsigned i = 0; i < 300; ++i) {
    const uint16_t at = (uint16_t)(0x1aacu + 14u * i);
    SuperFxStarFoxParticleDraw draw = {0};
    draw.match = sprite_word(f, (uint16_t)(at + 12u)) == unique;
    if (draw.match) {
      uint16_t old[3], camera[3];
      for (unsigned axis = 0; axis < 3; ++axis) {
        const uint16_t offset = (uint16_t)(at + 6u + axis * 2u);
        const int16_t velocity = particle_signed_byte(particle_byte(f,
                                                (uint16_t)(at + 3u + axis)));
        old[axis] = sprite_word(f, offset);
        const uint16_t position = (uint16_t)(old[axis] + velocity);
        sprite_store(out, offset, position);
        camera[axis] = (uint16_t)(position + sprite_word(f,
                                                (uint16_t)(0x0026u + axis * 2u)));
      }
      const uint8_t flags = particle_byte(f, (uint16_t)(at + 1u));
      particle_store(out, (uint16_t)(at + 1u), flags | 1u);
      draw.gravity = (flags & 2u) != 0;
      if (draw.gravity) particle_store(out, (uint16_t)(at + 4u),
                          (uint8_t)(particle_byte(f, (uint16_t)(at + 4u)) + 2u));
      draw.behind = sprite_signed(camera[2]) < 0;
      if (!draw.behind) {
        particle_project(f, camera[0], camera[1], camera[2], &draw.first);
        if (draw.first.exit == 3u) {
          draw.colour = sprite_colour(f, particle_byte(f, (uint16_t)(at + 2u)));
          draw.line = (particle_byte(f, (uint16_t)(at + 1u)) & 4u) != 0;
          if (!draw.line) {
            sprite_plots(out, draw.first.x, draw.first.y, 2, draw.colour);
            sprite_plots(out, draw.first.x, (uint16_t)(draw.first.y + 1u), 2, draw.colour);
          } else {
            for (unsigned axis = 0; axis < 3; ++axis)
              old[axis] = (uint16_t)(old[axis] + sprite_word(f,
                                              (uint16_t)(0x0026u + axis * 2u)));
            /* Original BPL skips a nonnegative OLD endpoint; its negative
             * path still uses wrapped far/near tests in the projection macro. */
            draw.old_nonnegative = sprite_signed(old[2]) >= 0;
            if (!draw.old_nonnegative) {
              particle_project(f, old[0], old[1], old[2], &draw.second);
              if (draw.second.exit == 3u) {
                sprite_store(out, 0x0040, (uint16_t)(300u - i));
                const SuperFxStarFoxHudLine line = {draw.first.x, draw.first.y,
                    draw.second.x, draw.second.y, draw.colour};
                ParticleLinePlot plot = {out, draw.colour};
                if (!superfx_starfox_hud_line_points(&line, particle_line_plot, &plot))
                  return false;
              }
            }
          }
        }
      }
    }
    if (!superfx_starfox_aux_timing_particle_slot(timing, &draw, i == 299u)) return false;
  }
  return particle_pop(out, 0xad90);
}

static bool particle_object(SuperFxSemanticOutput *out,
    SuperFxSemanticTiming *timing, const SuperFxStarFoxObject *object) {
  SuperFx *f = out->core;
  sprite_store(out, 0x0136, object->particle_unique);
  sprite_store(out, 0x013c, object->particle_amount);
  sprite_store(out, 0x013e, object->particle_life);
  sprite_store(out, 0x0132, object->particle_kind ? object->particle_kind : 0xffffu);
  const bool enabled = sprite_word(f, 0x1a28) != 0;
  if (!superfx_starfox_aux_timing_particle_wrapper(timing, enabled,
                                                      object->particle_kind))
    return false;
  if (!enabled) return true;
  if (object->particle_kind && !particle_create(out, timing, object)) return false;
  return particle_show(out, timing, object->particle_unique);
}

bool superfx_starfox_aux_object(SuperFxStarFoxRaster *raster,
    SuperFxSemanticOutput *out, SuperFxSemanticTiming *timing,
    SuperFxViewSemanticStage stage, const SuperFxStarFoxObject *object) {
  if (!raster || !out || !out->core || !timing || !object) return false;
  raster->last_decline = kSuperFxRasterUnsupportedService;
  const bool text = stage == kSuperFxViewText && object->service_pc == 0xad9bu;
  const bool particle = stage == kSuperFxViewParticleObject && object->service_pc == 0xad40u;
  if (!text && !particle && (stage != kSuperFxViewScaledSprite || object->service_pc != 0xcca8u))
    return false; /* Other whole auxiliary services remain unavailable. */
  SuperFx *f = out->core;
  if (!f->rom_size || !f->ram || f->ram_size < 0x8000u || f->rambr != 0 ||
      f->scbr != 11 || (f->scmr & 0x27u) != 0x21u ||
      sprite_word(f, 0x0038) != 0 || sprite_word(f, 0x003a) != 223 ||
      sprite_word(f, 0x003c) != 0 || sprite_word(f, 0x003e) != 191) {
    raster->last_decline = kSuperFxRasterTargetLayout; return false;
  }
  raster->last_decline = kSuperFxRasterObjectTiming;
  if (!(text ? text_scaled(out, timing, object) : particle ? particle_object(out, timing, object)
                                                        : sprite_scaled(out, timing))) return false;
  raster->last_decline = kSuperFxRasterReady;
  return true;
}
