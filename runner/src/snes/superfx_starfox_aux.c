#include "superfx_starfox_aux.h"
#include "superfx_starfox_material.h"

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

bool superfx_starfox_aux_object(SuperFxStarFoxRaster *raster,
    SuperFxSemanticOutput *out, SuperFxSemanticTiming *timing,
    SuperFxViewSemanticStage stage, const SuperFxStarFoxObject *object) {
  if (!raster || !out || !out->core || !timing || !object) return false;
  raster->last_decline = kSuperFxRasterUnsupportedService;
  if (stage != kSuperFxViewScaledSprite || object->service_pc != 0xcca8u)
    return false; /* Other whole auxiliary services remain unavailable. */
  SuperFx *f = out->core;
  if (!f->rom_size || !f->ram || f->ram_size < 0x8000u || f->rambr != 0 ||
      f->scbr != 11 || (f->scmr & 0x27u) != 0x21u ||
      sprite_word(f, 0x0038) != 0 || sprite_word(f, 0x003a) != 223 ||
      sprite_word(f, 0x003c) != 0 || sprite_word(f, 0x003e) != 191) {
    raster->last_decline = kSuperFxRasterTargetLayout; return false;
  }
  raster->last_decline = kSuperFxRasterObjectTiming;
  if (!sprite_scaled(out, timing)) return false;
  raster->last_decline = kSuperFxRasterReady;
  return true;
}
