#include "superfx_starfox_hud.h"

#include <string.h>

static int32_t signed_word(uint16_t value) {
  return value < 0x8000u ? (int32_t)value : (int32_t)value - 0x10000;
}

static uint16_t half_signed_word(uint16_t value) {
  const int32_t v = signed_word(value);
  return (uint16_t)(v >= 0 ? v / 2 : -((-v + 1) / 2));
}

static uint8_t hud_byte(const SuperFx *f, uint16_t address) {
  return f->ram[(((uint32_t)f->rambr << 16) | address) & f->ram_mask];
}

static uint16_t hud_word(const SuperFx *f, uint16_t address) {
  return (uint16_t)(hud_byte(f, address) |
                   ((uint16_t)hud_byte(f, address ^ 1u) << 8));
}

static void hud_store(SuperFxSemanticOutput *out, uint16_t address,
                       uint16_t value) {
  const uint32_t bank = (uint32_t)out->core->rambr << 16;
  superfx_semantic_store8(out, bank | address, (uint8_t)value);
  superfx_semantic_store8(out, bank | (address ^ 1u), (uint8_t)(value >> 8));
}

static bool hud_valid(const SuperFxSemanticOutput *out) {
  return out && out->core && out->core->ram && out->core->ram_size >= 0x8000u &&
      out->core->rom && out->core->rom_size;
}

static void hud_push(SuperFxSemanticOutput *out, uint16_t return_address) {
  SuperFx *f = out->core;
  f->r[11].data = return_address;
  hud_store(out, f->r[10].data, return_address);
  f->r[10].data = (uint16_t)(f->r[10].data + 2u);
}

static bool hud_pop(SuperFxSemanticOutput *out, uint16_t expected_return) {
  SuperFx *f = out->core;
  f->r[10].data = (uint16_t)(f->r[10].data - 2u);
  /* A target overlapping live stack/data is admitted separately by the whole
   * provider. A changed private return cannot silently become a normal return. */
  return hud_word(f, f->r[10].data) == expected_return;
}

static void hud_plot(SuperFxSemanticOutput *out, uint8_t colour,
                      uint16_t x, uint16_t y) {
  superfx_semantic_plot(out, colour, (uint8_t)x, (uint8_t)y);
}

/* Whole original B06C border producer: top, paired sides, bottom. Corner
 * writes and order are retained; there is no bounding-box fill substitute. */
static void hud_border(SuperFxSemanticOutput *out, uint16_t x, uint16_t y,
                        uint16_t width, uint16_t height, uint8_t colour) {
  out->core->colr = colour;
  for (uint32_t i = 0; i < width; ++i)
    hud_plot(out, colour, (uint16_t)(x + i), y);
  for (uint32_t row = 1; row + 1u < height; ++row) {
    hud_plot(out, colour, x, (uint16_t)(y + row));
    hud_plot(out, colour, (uint16_t)(x + width - 1u), (uint16_t)(y + row));
  }
  for (uint32_t i = 0; i < width; ++i)
    hud_plot(out, colour, (uint16_t)(x + i), (uint16_t)(y + height - 1u));
}

/* B053's width-test delay slot sets COLOR even on a zero-width box. */
static void hud_solid(SuperFxSemanticOutput *out, uint16_t x, uint16_t y,
                       uint16_t width, uint16_t height, uint8_t colour) {
  out->core->colr = colour;
  for (uint32_t row = 0; row < height; ++row)
    for (uint32_t column = 0; column < width; ++column)
      hud_plot(out, colour, (uint16_t)(x + column), (uint16_t)(y + row));
}

bool superfx_starfox_boost_meter(SuperFxSemanticOutput *out,
                                SuperFxStarFoxMeterInputs *inputs) {
  if (!hud_valid(out) || !inputs) return false;
  hud_push(out, 0xac76);
  hud_border(out, 176, 176, 40, 8, 13);
  const uint8_t value = hud_byte(out->core, 0x01bc);
  inputs->boost = value;
  hud_solid(out, 178, 178, value > 36u ? 36u : value, 4, 7);
  out->core->r[11].data = 0xafb3;
  return hud_pop(out, 0xac76);
}

bool superfx_starfox_damage_meter(SuperFxSemanticOutput *out,
                                 SuperFxStarFoxMeterInputs *inputs) {
  if (!hud_valid(out) || !inputs) return false;
  hud_push(out, 0xac7b);
  hud_border(out, 8, 176, 40, 8, 13);
  const uint8_t value = hud_byte(out->core, 0x01b8);
  inputs->damage = value;
  hud_solid(out, 10, 178, value > 36u ? 36u : value, 4, 4);
  out->core->r[11].data = 0xafe8;
  return hud_pop(out, 0xac7b);
}

bool superfx_starfox_boss_meter(SuperFxSemanticOutput *out,
                               SuperFxStarFoxMeterInputs *inputs) {
  if (!hud_valid(out) || !inputs) return false;
  SuperFx *f = out->core;
  hud_push(out, 0xac80);
  const uint16_t maximum_word = hud_word(f, 0x019a);
  const uint8_t maximum = (uint8_t)maximum_word;
  uint8_t current = hud_byte(f, 0x019c);
  inputs->boss_max = maximum;
  inputs->boss_current = current;
  /* Retail compares against the LOW BYTE of max+10, including its wrap. */
  inputs->boss_clamped = current >= (uint8_t)(maximum_word + 10u);
  if (inputs->boss_clamped) {
    current = 0;
    hud_store(out, 0x019c, 0);
  }
  if (maximum) {
    const uint16_t width = (uint16_t)((maximum >= 128u ? maximum >> 1 : maximum) + 4u);
    const uint16_t x = (uint16_t)(222u - width);
    hud_border(out, x, 2, width, 6, 14);
    hud_solid(out, (uint16_t)(x + 2u), 4,
              maximum >= 128u ? current >> 1 : current, 2, 2);
    f->r[11].data = 0xb04a;
  }
  /* This is a real output, including the no-boss path and unchanged zero. */
  hud_store(out, 0x019c, 0);
  return hud_pop(out, 0xac80);
}

bool superfx_starfox_hud_line_points(const SuperFxStarFoxHudLine *line,
                                     SuperFxStarFoxHudPoint *point,
                                     void *context) {
  if (!line || !point) return false;
  uint16_t x = line->x0, y = line->y0;
  uint16_t dx = (uint16_t)(line->x1 - x), dy = (uint16_t)(line->y1 - y);
  const uint16_t sx = signed_word(dx) < 0 ? 0xffffu : 1u;
  const uint16_t sy = signed_word(dy) < 0 ? 0xffffu : 1u;
  if (sx == 0xffffu) dx = (uint16_t)(0u - dx);
  if (sy == 0xffffu) dy = (uint16_t)(0u - dy);
  const uint16_t difference = (uint16_t)(dx - dy);
  const bool x_major = signed_word(difference) >= 0;
  const uint16_t major = x_major ? dx : dy;
  const uint16_t minor = x_major ? dy : dx;
  uint16_t error = (uint16_t)((x_major ? difference : (uint16_t)(0u - difference)) >> 1);
  bool carry = error >= minor;
  error = (uint16_t)(error - minor);
  /* LOOP decrements a16-bit count; an initial zero means65536 iterations. */
  const uint16_t encoded_count = (uint16_t)(major + 1u);
  const uint32_t count = encoded_count ? encoded_count : 65536u;
  for (uint32_t i = 0; i < count; ++i) {
    const bool minor_step = !carry;
    if (!point(context, (uint8_t)x, (uint8_t)y, minor_step)) return false;
    if (minor_step) error = (uint16_t)(error + major);
    if (x_major) {
      x = (uint16_t)(x + sx);
      if (minor_step) y = (uint16_t)(y + sy);
    } else {
      y = (uint16_t)(y + sy);
      if (minor_step) x = (uint16_t)(x + sx);
    }
    carry = error >= minor;
    error = (uint16_t)(error - minor);
  }
  return true;
}

/* Exact word-composed retail962A rotation. The four fixed-point products
 * and low-word carry/borrow are preserved; no host floating rotation or
 * presentation matrix is substituted. Tables are read from the live image. */
static void hud_rotate(SuperFx *f, uint16_t x, uint16_t z, uint8_t angle,
                        uint16_t *rotated_x, uint16_t *rotated_z) {
  const uint16_t sin_at = (uint16_t)(0x98e5u + angle);
  const uint16_t cos_at = (uint16_t)(0x98a5u + angle);
  /* GSU ROMBR0 uses the LoROM half-bank mapping, not a linear98xx offset. */
  const uint16_t sine = (uint16_t)f->rom[(sin_at & 0x7fffu) & f->rom_mask] << 8;
  const uint8_t cos_byte = f->rom[(cos_at & 0x7fffu) & f->rom_mask];
  const uint16_t cosine = (uint16_t)cos_byte << 8;
  const uint32_t xc = (uint32_t)(signed_word(x) * signed_word(cosine));
  const uint32_t zs = (uint32_t)(signed_word(z) * signed_word(sine));
  const uint32_t zc = (uint32_t)(signed_word(z) * signed_word(cosine));
  const uint32_t xs = (uint32_t)(signed_word(x) * signed_word(sine));
  const bool carry = (uint32_t)(uint16_t)xc + (uint16_t)zs > 0xffffu;
  const uint16_t sum_high = (uint16_t)((xc >> 16) + (zs >> 16) + carry);
  const bool no_borrow = (uint16_t)zc >= (uint16_t)xs;
  const uint16_t difference_high = (uint16_t)((xs >> 16) - (zc >> 16) - !no_borrow);
  *rotated_x = half_signed_word(sum_high);
  *rotated_z = half_signed_word(difference_high);
  f->r[14].data = cos_at;
  f->romdr = cos_byte;
  f->romcl = 0;
  f->sfr &= (uint16_t)~(1u << 6); /* actual R buffer is retired */
}

typedef struct HudPlotContext {
  SuperFxSemanticOutput *out;
  uint8_t colour;
} HudPlotContext;

static bool hud_line_point(void *context, uint8_t x, uint8_t y, bool minor_step) {
  HudPlotContext *plot = context;
  (void)minor_step;
  superfx_semantic_plot(plot->out, plot->colour, x, y);
  return true;
}

static bool hud_line_pair(SuperFxSemanticOutput *out,
                           SuperFxStarFoxHudInputs *inputs, unsigned pair,
                           uint16_t x0, uint16_t z0, uint16_t x1, uint16_t z1,
                           uint16_t return_address) {
  SuperFx *f = out->core;
  hud_store(out, 0x0132, x0); hud_store(out, 0x0136, z0);
  hud_store(out, 0x013c, x1); hud_store(out, 0x013e, z1);
  hud_push(out, return_address);
  /* Both rotation callees temporarily save their own return one word deeper. */
  hud_push(out, 0xd842);
  hud_rotate(f, x0, z0, (uint8_t)inputs->angle_word, &x0, &z0);
  if (!hud_pop(out, 0xd842)) return false;
  hud_store(out, 0x0132, x0); hud_store(out, 0x0136, z0);
  hud_push(out, 0xd859);
  hud_rotate(f, x1, z1, (uint8_t)inputs->angle_word, &x1, &z1);
  if (!hud_pop(out, 0xd859)) return false;
  hud_store(out, 0x013c, x1); hud_store(out, 0x013e, z1);
  SuperFxStarFoxHudLine *line = &inputs->lines[pair * 2u];
  *line = (SuperFxStarFoxHudLine){(uint16_t)(112u + x0), (uint16_t)(96u + z0),
      (uint16_t)(112u + x1), (uint16_t)(96u + z1),
      (uint8_t)hud_word(f, 0x2b28)};
  hud_push(out, 0xd87e);
  HudPlotContext context = {out, line->colour};
  f->colr = line->colour;
  if (!superfx_starfox_hud_line_points(line, hud_line_point, &context) ||
      !hud_pop(out, 0xd87e)) return false;
  ++line;
  *line = (SuperFxStarFoxHudLine){(uint16_t)(112u - x0), (uint16_t)(96u - z0),
      (uint16_t)(112u - x1), (uint16_t)(96u - z1),
      (uint8_t)hud_word(f, 0x2b2a)};
  hud_push(out, 0xd8ae);
  context.colour = line->colour;
  f->colr = line->colour;
  if (!superfx_starfox_hud_line_points(line, hud_line_point, &context) ||
      !hud_pop(out, 0xd8ae)) return false;
  f->r[11].data = 0xd8ae;
  return hud_pop(out, return_address);
}

bool superfx_starfox_hud(SuperFxSemanticOutput *out,
                        SuperFxStarFoxHudInputs *inputs) {
  if (!hud_valid(out) || !inputs) return false;
  SuperFx *f = out->core;
  memset(inputs, 0, sizeof(*inputs));
  hud_push(out, 0xac85);
  inputs->angle_word = hud_word(f, 0x2b22);
  inputs->active = (inputs->angle_word & 0x8000u) != 0;
  if (inputs->active) {
    f->rombr = 0;
    f->por = 0;
    inputs->colour_word = hud_word(f, 0x2b24);
    hud_store(out, 0x2b28, inputs->colour_word);
    hud_store(out, 0x2b2a, inputs->colour_word);
    if (!hud_line_pair(out, inputs, 0, 200, 0, 265, 0, 0xd7ac)) return false;
    inputs->flags_word = hud_word(f, 0x2b26);
    if (inputs->flags_word & 1u) hud_store(out, 0x2b2a, 2);
    if (inputs->flags_word & 2u) hud_store(out, 0x2b28, 2);
    if (!hud_line_pair(out, inputs, 1, 0, 250, (uint16_t)-32, 315, 0xd7e9) ||
        !hud_line_pair(out, inputs, 2, (uint16_t)-32, 315, 32, 315, 0xd806) ||
        !hud_line_pair(out, inputs, 3, 0, 250, 32, 315, 0xd823)) return false;
  }
  return hud_pop(out, 0xac85);
}
