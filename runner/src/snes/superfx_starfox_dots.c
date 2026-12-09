#include "superfx_starfox_dots.h"

#include <string.h>

static uint16_t dots_word(const SuperFx *f, uint16_t address) {
  const uint32_t bank = (uint32_t)f->rambr << 16;
  return (uint16_t)(f->ram[(bank | address) & f->ram_mask] |
      ((uint16_t)f->ram[(bank | (address ^ 1u)) & f->ram_mask] << 8));
}

static void dots_store(SuperFxSemanticOutput *out, uint16_t address,
                        uint16_t value) {
  const uint32_t bank = (uint32_t)out->core->rambr << 16;
  superfx_semantic_store8(out, bank | address, (uint8_t)value);
  superfx_semantic_store8(out, bank | (address ^ 1u), (uint8_t)(value >> 8));
}

static uint8_t dots_rom(const SuperFx *f, uint16_t address) {
  const uint32_t offset = ((uint32_t)0x14 << 15) | (address & 0x7fffu);
  return f->rom[offset & f->rom_mask];
}

static uint8_t dots_get_rom(SuperFx *f, uint16_t address) {
  const uint8_t value = dots_rom(f, address);
  f->r[14].data = address;
  f->romdr = value;
  f->romcl = 0;
  f->sfr &= (uint16_t)~(1u << 6);
  return value;
}

static uint16_t dots_reciprocal(SuperFx *f, uint16_t depth) {
  const uint16_t address = (uint16_t)(0x896cu + (depth & 0xfffeu));
  const uint8_t low = dots_get_rom(f, address);
  const uint8_t high = dots_get_rom(f, (uint16_t)(address + 1u));
  return (uint16_t)(low | ((uint16_t)high << 8));
}

static int32_t dots_signed(uint16_t value) {
  return value < 0x8000u ? (int32_t)value : (int32_t)value - 0x10000;
}

static uint16_t dots_product(uint16_t a, uint16_t b) {
  /* FMULT then ROL: highword doubled with original product bit15. */
  return (uint16_t)((uint32_t)(dots_signed(a) * dots_signed(b)) >> 15);
}

static uint16_t dots_dot3(const SuperFx *f, uint16_t x, uint16_t y, uint16_t z,
                           uint16_t a, uint16_t b, uint16_t c) {
  return (uint16_t)(dots_product(x, dots_word(f, a)) +
      dots_product(y, dots_word(f, b)) + dots_product(z, dots_word(f, c)));
}

static bool dots_valid(const SuperFxSemanticOutput *out) {
  return out && out->core && out->core->ram && out->core->ram_size >= 0x8000u &&
      out->core->rom && out->core->rom_size;
}

bool superfx_starfox_grid(SuperFxSemanticOutput *out,
                         SuperFxGridPointTiming points[225]) {
  if (!dots_valid(out) || !points) return false;
  SuperFx *f = out->core;
  memset(points, 0, 225u * sizeof(*points));
  dots_store(out, 0x019e, 0xac3c);
  f->rambr = 0;
  f->rombr = 0x14;
  f->por = 0;
  const uint16_t px = dots_word(f, 0x0142);
  const uint16_t py = dots_word(f, 0x0144);
  const uint16_t pz = dots_word(f, 0x0146);
  dots_store(out, 0x014e, 15);
  for (unsigned row = 0; row < 15; ++row) {
    uint16_t x = dots_word(f, 0x0062), y = dots_word(f, 0x002c);
    uint16_t z = (uint16_t)(dots_word(f, 0x002e) - pz);
    for (unsigned column = 0; column < 15; ++column) {
      SuperFxGridPointTiming *p = &points[row * 15u + column];
      z = (uint16_t)(z + pz);
      p->kind = kSuperFxGridBehind;
      if (!(z & 0x8000u)) {
        p->far_clamped = z > 0x3000u;
        const uint16_t depth = p->far_clamped ? 0x2fffu : z;
        p->kind = kSuperFxGridNear;
        if (depth > 256u) {
          const uint16_t reciprocal = dots_reciprocal(f, depth);
          const uint16_t screen_x = (uint16_t)(dots_product(x, reciprocal) + 112u);
          p->kind = kSuperFxGridClipX;
          if (screen_x < 224u) {
            const uint16_t screen_y = (uint16_t)(dots_product(y, reciprocal) + 96u);
            p->kind = kSuperFxGridClipY;
            if (screen_y < 192u) {
              p->kind = kSuperFxGridDraw;
              p->x = (uint8_t)screen_x;
              p->y = (uint8_t)screen_y;
              p->second_plot = z < 512u;
              superfx_semantic_plot(out, 14, p->x, p->y);
              if (p->second_plot)
                superfx_semantic_plot(out, 14, p->x, (uint8_t)(p->y + 1u));
            }
          }
        }
      }
      x = (uint16_t)(x + px);
      y = (uint16_t)(y + py);
    }
    dots_store(out, 0x0062, (uint16_t)(dots_word(f, 0x0062) + dots_word(f, 0x0148)));
    dots_store(out, 0x002c, (uint16_t)(dots_word(f, 0x002c) + dots_word(f, 0x014a)));
    dots_store(out, 0x002e, (uint16_t)(dots_word(f, 0x002e) + dots_word(f, 0x014c)));
    dots_store(out, 0x014e, (uint16_t)(14u - row));
  }
  f->r[0].data = superfx_semantic_rpix(out, 0, 0);
  f->r[1].data = f->r[2].data = 0;
  f->r[11].data = dots_word(f, 0x019e);
  return f->r[11].data == 0xac3c;
}

/* Whole original16-bit seed update. ASR instructions after the first two
 * updates establish the carry entering the next update from seed bit5. */
static uint16_t dust_random(uint16_t seed, bool carry) {
  const uint16_t swapped = (uint16_t)((seed >> 8) | (seed << 8));
  const uint16_t rotated = (uint16_t)((swapped >> 1) | (carry ? 0x8000u : 0));
  const uint32_t first = (uint32_t)rotated + seed;
  const uint32_t second = (uint32_t)(uint16_t)first + seed + (first > 0xffffu);
  return (uint16_t)(second + 1u);
}

static uint16_t dust_signed_shift6(uint16_t value) {
  const int32_t signed_value = dots_signed(value);
  return (uint16_t)(signed_value >= 0 ? signed_value / 64 : -((-signed_value + 63) / 64));
}

static void dust_regenerate_output(SuperFxSemanticOutput *out, uint16_t address) {
  SuperFx *f = out->core;
  uint16_t seed = dust_random(dots_word(f, 0x0140), true);
  const uint16_t x = dust_signed_shift6(seed);
  seed = dust_random(seed, (seed & 32u) != 0);
  const uint16_t y = dust_signed_shift6(seed);
  seed = dust_random(seed, (seed & 32u) != 0);
  const uint16_t z = (uint16_t)((seed >> 5) + 512u);
  dots_store(out, 0x0140, seed);
  dots_store(out, address, (uint16_t)(dots_dot3(f, x, y, z, 0x00d2, 0x00d4, 0x00d6) + dots_word(f, 0x00c6)));
  dots_store(out, (uint16_t)(address + 2u), (uint16_t)(dots_dot3(f, x, y, z, 0x00d8, 0x00da, 0x00dc) + dots_word(f, 0x00c8)));
  dots_store(out, (uint16_t)(address + 4u), (uint16_t)(dots_dot3(f, x, y, z, 0x00de, 0x00e0, 0x00e2) + dots_word(f, 0x00ca)));
}

bool superfx_starfox_dust(SuperFxSemanticOutput *out,
                         SuperFxDustTrialTiming *trials, uint32_t trial_capacity,
                         uint32_t *trial_count, SuperFxDustPointTiming points[120]) {
  if (!dots_valid(out) || !trials || !trial_count || !points) return false;
  SuperFx *f = out->core;
  *trial_count = 0;
  memset(points, 0, 120u * sizeof(*points));
  dots_store(out, 0x019e, 0xac44);
  f->rombr = 0x14;
  dots_store(out, 0x0040, 120);
  for (unsigned particle = 0; particle < 120;) {
    /* Capacity is caller-owned result storage. A decline discards ALL private
     * effects and is counted by the whole provider, never a mod-presence test. */
    if (*trial_count >= trial_capacity) return false;
    SuperFxDustTrialTiming *trial = &trials[(*trial_count)++];
    memset(trial, 0, sizeof(*trial));
    const uint16_t at = (uint16_t)(0x0b52u + particle * 6u);
    const uint16_t x = (uint16_t)(dots_word(f, at) - dots_word(f, 0x00c6));
    const uint16_t y = (uint16_t)(dots_word(f, (uint16_t)(at + 2u)) - dots_word(f, 0x00c8));
    const uint16_t z = (uint16_t)(dots_word(f, (uint16_t)(at + 4u)) - dots_word(f, 0x00ca));
    trial->x_first = x < 0x0800u;
    trial->y_first = y < 0x0800u;
    trial->z_first = z < 0x0a00u;
    if (!trial->x_first && x < 0xf800u) trial->kind = kSuperFxDustRejectX;
    else if (!trial->y_first && y < 0xf800u) trial->kind = kSuperFxDustRejectY;
    else if (!trial->z_first && z < 0xf600u) trial->kind = kSuperFxDustRejectZ;
    else {
      const uint16_t view_z = dots_dot3(f, x, y, z, 0x00d6, 0x00dc, 0x00e2);
      if (view_z & 0x8000u) trial->kind = kSuperFxDustRejectViewZ;
      else {
        trial->kind = kSuperFxDustAccepted;
        const uint16_t rotated = (uint16_t)(0x05c2u + particle * 6u);
        dots_store(out, rotated, view_z);
        dots_store(out, (uint16_t)(rotated + 2u), dots_dot3(f, x, y, z, 0x00d2, 0x00d8, 0x00de));
        dots_store(out, (uint16_t)(rotated + 4u), dots_dot3(f, x, y, z, 0x00d4, 0x00da, 0x00e0));
        ++particle;
        dots_store(out, 0x0040, (uint16_t)(120u - particle));
        continue;
      }
    }
    dust_regenerate_output(out, at);
  }
  f->por = 0;
  dots_store(out, 0x0040, 120);
  for (unsigned particle = 0; particle < 120; ++particle) {
    SuperFxDustPointTiming *p = &points[particle];
    const uint16_t at = (uint16_t)(0x05c2u + particle * 6u);
    const uint16_t z = dots_word(f, at);
    const uint16_t x = dots_word(f, (uint16_t)(at + 2u));
    const uint16_t y = dots_word(f, (uint16_t)(at + 4u));
    p->behind = (z & 0x8000u) != 0;
    p->far_clamped = !p->behind && z > 0x3000u;
    const uint16_t depth = p->far_clamped ? 0x2fffu : z;
    p->depth_relation = depth < 256u ? 0 : depth == 256u ? 1 : 2;
    if (!p->behind && depth >= 256u) {
      const uint16_t reciprocal = dots_reciprocal(f, depth);
      const uint16_t screen_x = (uint16_t)(dots_product(x, reciprocal) + dots_word(f, 0x0034));
      p->kind = kSuperFxDustClipX;
      if (screen_x < 224u) {
        const uint16_t screen_y = (uint16_t)(dots_product(y, reciprocal) + dots_word(f, 0x0036));
        p->kind = kSuperFxDustClipY;
        if (screen_y < 192u) {
          p->kind = kSuperFxDustDraw;
          p->x = (uint8_t)screen_x; p->y = (uint8_t)screen_y;
          p->depth_colour_reset = (z >> 8) >= 16u;
          const uint16_t shade = p->depth_colour_reset ? 0 : z >> 8;
          const uint8_t mode = (uint8_t)dots_word(f, 0x1a26);
          if (!mode) {
            p->colour_kind = kSuperFxDustStars;
            p->colour = dots_get_rom(f, (uint16_t)(0xbc6cu + shade + ((120u - particle) & 3u) * 16u));
          } else if (mode == 1) {
            p->colour_kind = kSuperFxDustSnow;
            p->colour = dots_get_rom(f, (uint16_t)(0xbcacu + shade));
          } else {
            p->colour_kind = kSuperFxDustPollen;
            p->colour = 3;
          }
          p->second_plot = z < 1024u;
          superfx_semantic_plot(out, p->colour, p->x, p->y);
          if (p->second_plot)
            superfx_semantic_plot(out, p->colour, p->x, (uint8_t)(p->y + 1u));
        }
      }
    }
    dots_store(out, 0x0040, (uint16_t)(119u - particle));
  }
  f->r[11].data = dots_word(f, 0x019e);
  return f->r[11].data == 0xac44;
}
