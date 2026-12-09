#include "superfx_starfox_geometry.h"

#include <string.h>

static int32_t geometry_signed(uint16_t value) {
  return value < 0x8000u ? (int32_t)value : (int32_t)value - 0x10000;
}

static int32_t geometry_byte(uint8_t value) {
  return value < 128u ? value : (int32_t)value - 256;
}

static int16_t geometry_midpoint(int16_t a, int16_t b) {
  const int32_t sum = geometry_signed((uint16_t)((uint16_t)a + (uint16_t)b));
  if (sum == -1) return 0;
  return (int16_t)(sum >= 0 ? sum / 2 : -((-sum + 1) / 2));
}

bool superfx_starfox_clip_line3d(SuperFxStarFoxPoint endpoints[2],
                                SuperFxStarFoxLineClip3d *trace) {
  if (!endpoints || !trace) return false;
  memset(trace, 0, sizeof(*trace));
  trace->before[0] = trace->after[0] = endpoints[0];
  trace->before[1] = trace->after[1] = endpoints[1];
  trace->first_behind = endpoints[0].z < 0;
  trace->second_behind = endpoints[1].z < 0;
  if (trace->first_behind == trace->second_behind) {
    trace->status = trace->first_behind ? -1 : 0;
    return true;
  }
  SuperFxStarFoxPoint low = endpoints[trace->first_behind ? 0 : 1];
  SuperFxStarFoxPoint high = endpoints[trace->first_behind ? 1 : 0];
  SuperFxStarFoxPoint middle;
  /* Opposite-sign Z sums are representable. Each nonzero midpoint strictly
   * shrinks that signed16 interval; no wall-clock or artificial loop cutoff. */
  for (;;) {
    middle.x = geometry_midpoint(low.x, high.x);
    middle.y = geometry_midpoint(low.y, high.y);
    middle.z = geometry_midpoint(low.z, high.z);
    if (!middle.z) break;
    if (middle.z > 0) { high = middle; ++trace->positive_midpoints; }
    else { low = middle; ++trace->negative_midpoints; }
  }
  endpoints[trace->first_behind ? 0 : 1] = middle;
  trace->after[0] = endpoints[0];
  trace->after[1] = endpoints[1];
  trace->status = 1;
  return true;
}

static uint16_t geometry_word(const SuperFx *f, uint16_t address) {
  const uint32_t bank = (uint32_t)f->rambr << 16;
  return (uint16_t)(f->ram[(bank | address) & f->ram_mask] |
      ((uint16_t)f->ram[(bank | (address ^ 1u)) & f->ram_mask] << 8));
}

static void geometry_store(SuperFxSemanticOutput *out, uint16_t address,
                            uint16_t value) {
  const uint32_t bank = (uint32_t)out->core->rambr << 16;
  superfx_semantic_store8(out, bank | address, (uint8_t)value);
  superfx_semantic_store8(out, bank | (address ^ 1u), (uint8_t)(value >> 8));
}

static uint16_t geometry_product(uint16_t a, uint16_t b) {
  return (uint16_t)((uint32_t)(geometry_signed(a) * geometry_signed(b)) >> 15);
}

/* Object setup stores -low8(angle)<<8 before the original constructor.
 * Fractional interpolation is consequently zero. Read the actual live
 * sixteen-bit table using GETB/INC14/GETBH's original byte order. */
static uint16_t geometry_sine(const SuperFx *f, uint16_t angle) {
  const uint16_t at = (uint16_t)(0x99e5u + 2u * (angle >> 8));
  const uint8_t low = f->rom[(at & 0x7fffu) & f->rom_mask];
  const uint8_t high = f->rom[((uint16_t)(at + 1u) & 0x7fffu) & f->rom_mask];
  return (uint16_t)(low | ((uint16_t)high << 8));
}

static uint8_t geometry_depth_byte(const SuperFx *f, uint16_t address) {
  const uint32_t offset = ((uint32_t)3u << 15) | (address & 0x7fffu);
  return f->rom[offset & f->rom_mask];
}

bool superfx_starfox_init_material(SuperFxSemanticOutput *out,
                                   uint8_t *depth_group) {
  if (!out || !out->core || !depth_group || !out->core->ram ||
      out->core->ram_size < 0x8000u || out->core->rambr != 0 ||
      !out->core->rom || !out->core->rom_size) return false;
  SuperFx *f = out->core;
  f->rombr = 3;
  const uint8_t depth_override = (uint8_t)geometry_word(f, 0x01a4);
  uint16_t pointer = depth_override ? (uint16_t)(0x8f9au + 4u * (depth_override - 1u))
                              : geometry_word(f, 0x0050);
  const uint16_t z = geometry_word(f, 0x002a);
  unsigned group = 3;
  for (unsigned threshold = 0; threshold < 3; ++threshold) {
    const uint16_t distance = (uint16_t)geometry_depth_byte(f, pointer) << 8;
    pointer = (uint16_t)(pointer + 1u);
    if ((uint16_t)(distance + z) & 0x8000u) {
      group = threshold;
      break;
    }
  }
  geometry_store(out, 0x004c, (uint16_t)(0x8b2au + 0x18u * group));
  geometry_store(out, 0x0052, (uint16_t)(geometry_word(f, 0x004e) + 32u * group));
  /* Each source INC R14 requests the following threshold byte. Its buffer
   * finishes during the remaining selection/publication code, even on the
   * earliest branch; preserve the completed value and actual pointer. */
  f->r[14].data = pointer;
  f->romdr = geometry_depth_byte(f, pointer);
  f->romcl = 0;
  f->sfr &= (uint16_t)~(1u << 6);
  *depth_group = (uint8_t)group;
  return true;
}

bool superfx_starfox_build_transform(SuperFxSemanticOutput *out,
                                     SuperFxStarFoxTransform *transform) {
  if (!out || !out->core || !transform || !out->core->ram ||
      out->core->ram_size < 0x8000u || out->core->rambr != 0 ||
      !out->core->rom || !out->core->rom_size)
    return false;
  SuperFx *f = out->core;
  memset(transform, 0, sizeof(*transform));
  transform->shift = geometry_word(f, 0x0032);
  transform->scale = transform->shift < 16u
      ? (uint16_t)(1u << transform->shift) : 0;
  geometry_store(out, 0x0030, transform->scale);
  for (unsigned axis = 0; axis < 3; ++axis)
    transform->translation[axis] = geometry_word(f, (uint16_t)(0x0026u + axis * 2u));
  uint16_t original[3], angle[3], world[9];
  for (unsigned axis = 0; axis < 3; ++axis) {
    original[axis] = geometry_word(f, (uint16_t)(0x0020u + axis * 2u));
    angle[axis] = (uint16_t)(0u - ((original[axis] & 0xffu) << 8));
    geometry_store(out, (uint16_t)(0x0020u + axis * 2u), angle[axis]);
  }
  for (unsigned i = 0; i < 9; ++i)
    world[i] = geometry_word(f, (uint16_t)(0x00d2u + i * 2u));
  const bool shadow = (geometry_word(f, 0x0054) & 0x2000u) != 0;
  const bool direct = !(original[0] | original[2]) &&
      (original[1] == 0 || original[1] == 128u);
  if (direct) {
    memcpy(transform->full, world, sizeof(world));
    if (original[1] == 128u)
      for (unsigned i = 0; i < 9; ++i)
        if (i < 3 || i >= 6) transform->full[i] = (uint16_t)(0u - transform->full[i]);
    if (shadow) transform->full[3] = transform->full[4] = transform->full[5] = 0;
  } else {
    f->rambr = 0;
    f->rombr = 0;
    const uint16_t sx = geometry_sine(f, angle[0]);
    const uint16_t cx = geometry_sine(f, (uint16_t)(angle[0] + 0x4000u));
    const uint16_t sy = geometry_sine(f, angle[1]);
    const uint16_t cy = geometry_sine(f, (uint16_t)(angle[1] + 0x4000u));
    const uint16_t sz = geometry_sine(f, angle[2]);
    const uint16_t cz = geometry_sine(f, (uint16_t)(angle[2] + 0x4000u));
    const uint16_t t1 = geometry_product(cz, sy), t2 = geometry_product(cz, cy);
    const uint16_t t3 = geometry_product(sz, sy), t4 = geometry_product(sz, cy);
    uint16_t rotation[9] = {
      (uint16_t)(geometry_product(t3, sx) + t2),
      (uint16_t)(geometry_product(t1, sx) - t4), geometry_product(cx, sy),
      geometry_product(cx, sz), geometry_product(cx, cz), (uint16_t)(0u - sx),
      (uint16_t)(geometry_product(t4, sx) - t1),
      (uint16_t)(geometry_product(t2, sx) + t3), geometry_product(cx, cy)
    };
    for (unsigned i = 0; i < 9; ++i)
      geometry_store(out, (uint16_t)(0x0104u + i * 2u), rotation[i]);
    /* Actual94FE transpose, then original shadow column flattening. */
    for (unsigned row = 0; row < 3; ++row)
      for (unsigned column = row + 1u; column < 3; ++column) {
        const uint16_t value = rotation[row * 3u + column];
        rotation[row * 3u + column] = rotation[column * 3u + row];
        rotation[column * 3u + row] = value;
      }
    if (shadow) rotation[1] = rotation[4] = rotation[7] = 0;
    for (unsigned i = 0; i < 9; ++i)
      geometry_store(out, (uint16_t)(0x0104u + i * 2u), rotation[i]);
    /* Original952E multiplies each transposed object row by world columns,
     * rounding every product through FMULT/ROL before the16-bit sum. */
    for (unsigned row = 0; row < 3; ++row)
      for (unsigned column = 0; column < 3; ++column)
        transform->full[row * 3u + column] = (uint16_t)(
            geometry_product(rotation[row * 3u], world[column]) +
            geometry_product(rotation[row * 3u + 1u], world[3u + column]) +
            geometry_product(rotation[row * 3u + 2u], world[6u + column]));
  }
  for (unsigned i = 0; i < 9; ++i)
    geometry_store(out, (uint16_t)(0x0120u + i * 2u), transform->full[i]);
  /* Original lighting setup remains real job output for material consumers. */
  for (unsigned i = 0; i < 3; ++i) geometry_store(out, (uint16_t)(0x00eeu + i * 2u), 18917);
  for (unsigned row = 0; row < 3; ++row) {
    const uint16_t light = (uint16_t)(geometry_product(18917, transform->full[row * 3u]) +
        geometry_product(18917, transform->full[row * 3u + 1u]) +
        geometry_product(18917, transform->full[row * 3u + 2u]));
    geometry_store(out, (uint16_t)(0x00f4u + row * 2u),
                     (uint16_t)geometry_byte((uint8_t)(light >> 8)));
  }
  transform->small8 = ((uint16_t)(transform->shift - 3u) & 0x8000u) != 0;
  if (transform->small8) {
    for (unsigned i = 0; i < 9; ++i) transform->packed[i] = (uint8_t)(transform->full[i] >> 8);
    for (unsigned i = 0; i < 5; ++i)
      geometry_store(out, (uint16_t)(0x0116u + i * 2u),
          (uint16_t)(transform->packed[i * 2u] | ((uint16_t)transform->packed[i * 2u + 1u] << 8)));
  } else {
    for (unsigned i = 0; i < 10; ++i)
      transform->packed[i] = f->ram[(((uint32_t)f->rambr << 16) | (0x0116u + i)) & f->ram_mask];
  }
  return true;
}

static uint16_t geometry_small_result(uint16_t sum, uint8_t scale) {
  const uint8_t high = (uint8_t)((uint16_t)(sum + sum) >> 8);
  return (uint16_t)(geometry_byte(high) * geometry_byte(scale));
}

bool superfx_starfox_transform_block(
    const SuperFxStarFoxTransform *t, SuperFxStarFoxPointEncoding encoding,
    const SuperFxStarFoxPoint *source, uint32_t count,
    SuperFxStarFoxPoint *rotated, uint32_t capacity, uint32_t *written) {
  if (written) *written = 0;
  if (!t || !source || !rotated || source == rotated || !written || !count ||
      (unsigned)encoding > kSuperFxStarFoxPoints16Mirrored) return false;
  const bool bytes = encoding == kSuperFxStarFoxPoints8 || encoding == kSuperFxStarFoxPoints8Mirrored;
  const bool mirrored = encoding == kSuperFxStarFoxPoints8Mirrored || encoding == kSuperFxStarFoxPoints16Mirrored;
  if (count > capacity / (mirrored ? 2u : 1u)) return false;
  const uint32_t result_count = count * (mirrored ? 2u : 1u);
  if (count > SIZE_MAX / sizeof(*source) || result_count > SIZE_MAX / sizeof(*rotated)) return false;
  const uintptr_t source_at = (uintptr_t)source, result_at = (uintptr_t)rotated;
  if (result_at >= source_at
        ? result_at - source_at < (size_t)count * sizeof(*source)
        : source_at - result_at < (size_t)result_count * sizeof(*rotated)) return false;
  if (bytes)
    for (uint32_t i = 0; i < count; ++i)
      if (source[i].x < -128 || source[i].x > 127 || source[i].y < -128 ||
          source[i].y > 127 || source[i].z < -128 || source[i].z > 127) return false;
  const uint16_t packed33_scale = (uint16_t)(((uint16_t)t->packed[8] << 8) | t->scale);
  const uint8_t packed[3][3] = {
    {t->packed[0], t->packed[3], t->packed[6]},
    {t->packed[1], t->packed[4], t->packed[7]},
    {t->packed[2], t->packed[5], (uint8_t)(packed33_scale >> 8)}
  };
  for (uint32_t i = 0; i < count; ++i) {
    uint16_t value[3] = {(uint16_t)source[i].x, (uint16_t)source[i].y, (uint16_t)source[i].z};
    if (bytes && !t->small8)
      for (unsigned axis = 0; axis < 3; ++axis)
        value[axis] = (uint16_t)(geometry_byte((uint8_t)value[axis]) * geometry_byte((uint8_t)t->scale));
    uint16_t positive[3], negative[3];
    for (unsigned axis = 0; axis < 3; ++axis) {
      if (bytes && t->small8) {
        const uint16_t tx = (uint16_t)(geometry_byte((uint8_t)value[0]) * geometry_byte(packed[axis][0]));
        const uint16_t yz = (uint16_t)(geometry_byte((uint8_t)value[1]) * geometry_byte(packed[axis][1]) +
            geometry_byte((uint8_t)value[2]) * geometry_byte(packed[axis][2]));
        positive[axis] = geometry_small_result((uint16_t)(yz + tx), (uint8_t)packed33_scale);
        negative[axis] = geometry_small_result((uint16_t)(yz - tx), (uint8_t)packed33_scale);
      } else if (bytes && !mirrored) {
        /* Expanded normal8 sums full32-bit products before the final double;
         * normal16 and all mirrored expanded paths round each term instead. */
        uint32_t sum = 0;
        for (unsigned term = 0; term < 3; ++term)
          sum += (uint32_t)(geometry_signed(value[term]) * geometry_signed(t->full[term * 3u + axis]));
        positive[axis] = (uint16_t)(sum >> 15);
        negative[axis] = 0;
      } else {
        const uint16_t tx = geometry_product(value[0], t->full[axis]);
        const uint16_t yz = (uint16_t)(geometry_product(value[1], t->full[3u + axis]) +
            geometry_product(value[2], t->full[6u + axis]));
        positive[axis] = (uint16_t)(yz + tx);
        negative[axis] = (uint16_t)(yz - tx);
      }
    }
    rotated[(*written)++] = (SuperFxStarFoxPoint){(int16_t)geometry_signed(positive[0]),
        (int16_t)geometry_signed(positive[1]), (int16_t)geometry_signed(positive[2])};
    if (mirrored)
      rotated[(*written)++] = (SuperFxStarFoxPoint){(int16_t)geometry_signed(negative[0]),
          (int16_t)geometry_signed(negative[1]), (int16_t)geometry_signed(negative[2])};
  }
  return true;
}

SuperFxStarFoxPoint superfx_starfox_camera_point(
    const SuperFxStarFoxTransform *t, SuperFxStarFoxPoint rotated) {
  if (!t) return rotated;
  return (SuperFxStarFoxPoint){
    (int16_t)geometry_signed((uint16_t)((uint16_t)rotated.x + t->translation[0])),
    (int16_t)geometry_signed((uint16_t)((uint16_t)rotated.y + t->translation[1])),
    (int16_t)geometry_signed((uint16_t)((uint16_t)rotated.z + t->translation[2]))};
}

static uint16_t geometry_divide(uint32_t numerator, uint16_t divisor) {
  /* Original approximate divider halves BOTH operands when either has its
   * top bit set; odd-divisor truncation is observable source behavior. */
  if ((numerator & UINT32_C(0x80000000)) || (divisor & 0x8000u)) {
    numerator >>= 1;
    divisor >>= 1;
  }
  return divisor ? (uint16_t)(numerator / divisor) : 0xffffu;
}

static uint16_t geometry_magnitude(int16_t value) {
  return value < 0 ? (uint16_t)(0u - (uint16_t)value) : (uint16_t)value;
}

bool superfx_starfox_project_point(
    SuperFxStarFoxPoint camera, int16_t vanish_x, int16_t vanish_y,
    const SuperFxStarFoxProjectionBounds *bounds,
    SuperFxStarFoxProjectedPoint *projected) {
  if (!bounds || !projected) return false;
  const bool behind = camera.z < 0;
  uint16_t depth = geometry_magnitude(camera.z);
  if (!depth) depth = 1;
  const uint16_t mx = geometry_magnitude(camera.x), my = geometry_magnitude(camera.y);
  const bool swapped = my > mx;
  const uint16_t dominant = swapped ? my : mx, minor = swapped ? mx : my;
  uint16_t pd, pm;
  if ((dominant >> 8) >= depth) {
    pd = 0x3fff;
    pm = geometry_divide((uint32_t)minor * 0x3fffu, dominant);
  } else {
    const uint16_t d = geometry_divide((uint32_t)dominant << 8, depth);
    const uint16_t m = geometry_divide((uint32_t)minor << 8, depth);
    pd = d <= 0x3fffu ? d : 0x3fff;
    /* The middle source saturation rescales its two INTEGER quotients,
     * preserving both roundings rather than using a fresh floating ratio. */
    pm = d <= 0x3fffu ? m : geometry_divide((uint32_t)m * 0x3fffu, d);
  }
  const uint16_t px = swapped ? pm : pd, py = swapped ? pd : pm;
  const uint16_t rx = ((camera.x < 0) != behind) ? (uint16_t)(0u - px) : px;
  const uint16_t ry = ((camera.y < 0) != behind) ? (uint16_t)(0u - py) : py;
  projected->relative_x = (int16_t)geometry_signed(rx);
  projected->relative_y = (int16_t)geometry_signed(ry);
  projected->x = (int16_t)geometry_signed((uint16_t)(rx + (uint16_t)vanish_x));
  projected->y = (int16_t)geometry_signed((uint16_t)(ry + (uint16_t)vanish_y));
  const unsigned xcode = projected->x <= bounds->left ? 1u :
      projected->x <= bounds->right ? 0u : 2u;
  const unsigned ycode = projected->y <= bounds->top ? 1u :
      projected->y <= bounds->bottom ? 0u : 2u;
  projected->outcode = (uint8_t)((behind ? 16u : 0u) + xcode * 4u + ycode);
  projected->packed_outcode = (uint16_t)(projected->outcode |
      ((uint16_t)(31u ^ projected->outcode) << 8));
  projected->behind = behind;
  return true;
}

static uint8_t geometry_bus_byte(const SuperFx *f, uint8_t bank, uint16_t at) {
  const uint32_t address = ((uint32_t)bank << 16) | at;
  if (!(address & 0xc00000u))
    return f->rom[(((address & 0x3f0000u) >> 1) | (address & 0x7fffu)) & f->rom_mask];
  if ((address & 0xe00000u) == 0x400000u) return f->rom[address & f->rom_mask];
  if ((address & 0xfe0000u) == 0x700000u) return f->ram[address & f->ram_mask];
  return 0;
}

static uint8_t geometry_near_axis(uint16_t *coordinate) {
  const bool negative = (*coordinate & 0x8000u) != 0;
  const int32_t value = geometry_signed(*coordinate);
  const bool clamp = negative ? value <= -1024 : value > 1024;
  if (clamp) *coordinate = negative ? 0xfc00u : 0x0400u;
  *coordinate = (uint16_t)(*coordinate << 4);
  return (uint8_t)((negative ? 2u : 0u) + clamp);
}

bool superfx_starfox_project_fast_batch(
    SuperFxSemanticOutput *out, uint32_t count, uint16_t shape_pointer,
    SuperFxStarFoxFastProjectedPoint *points, uint32_t capacity,
    SuperFxStarFoxFastBatchResult *result) {
  if (!out || !out->core || !points || !result || !count || count > 65536u ||
      count > capacity || !out->core->ram || out->core->ram_size < 0x8000u ||
      out->core->rambr != 0 || !out->core->rom || !out->core->rom_size) return false;
  SuperFx *f = out->core;
  const uint16_t tx = geometry_word(f, 0x0026), ty = geometry_word(f, 0x0028);
  const uint16_t tz = geometry_word(f, 0x002a);
  f->rombr = 0x14;
  geometry_store(out, 0x0138, 0);
  geometry_store(out, 0x001a, shape_pointer);
  uint16_t read_at = 0x05c2, write_at = 0x07a2;
  for (uint32_t i = 0; i < count; ++i) {
    SuperFxStarFoxFastProjectedPoint *p = &points[i];
    memset(p, 0, sizeof(*p));
    uint16_t x = (uint16_t)(geometry_word(f, read_at) + tx);
    uint16_t y = (uint16_t)(geometry_word(f, (uint16_t)(read_at + 2u)) + ty);
    uint16_t z = (uint16_t)(geometry_word(f, (uint16_t)(read_at + 4u)) + tz);
    read_at = (uint16_t)(read_at + 6u);
    p->camera = (SuperFxStarFoxPoint){(int16_t)geometry_signed(x),
        (int16_t)geometry_signed(y), (int16_t)geometry_signed(z)};
    /* BPL/BMI here inspect the wrapped subtraction's sign, not a host
     * signed comparison. This matters for extreme valid source words. */
    p->far_clamped = ((uint16_t)(0x3000u - z) & 0x8000u) != 0;
    if (p->far_clamped) z = 0x2fff;
    p->near_path = ((uint16_t)(0x0100u - z) & 0x8000u) == 0;
    if (p->near_path) {
      p->near_behind = (z & 0x8000u) != 0;
      if (p->near_behind) {
        x = (uint16_t)(0u - x); y = (uint16_t)(0u - y); z = (uint16_t)(0u - z);
      }
      z = (uint16_t)(z << 4);
      p->near_x_case = geometry_near_axis(&x);
      p->near_y_case = geometry_near_axis(&y);
    }
    p->lookup_depth = z & 0xfffeu;
    const uint16_t reciprocal_at = (uint16_t)(0x896cu + p->lookup_depth);
    const uint16_t reciprocal = (uint16_t)(geometry_bus_byte(f, 0x14, reciprocal_at) |
        ((uint16_t)geometry_bus_byte(f, 0x14, (uint16_t)(reciprocal_at + 1u)) << 8));
    const uint16_t rx = geometry_product(x, reciprocal);
    const uint16_t screen_x = (uint16_t)(rx + geometry_word(f, 0x0034));
    geometry_store(out, write_at, screen_x);
    write_at = (uint16_t)(write_at + 2u);
    /* Original Y-origin read follows the X publication. Keep this order
     * even if a source buffer wraps into the shared working fields. */
    const uint16_t ry = geometry_product(y, reciprocal);
    const uint16_t screen_y = (uint16_t)(ry + geometry_word(f, 0x0036));
    geometry_store(out, write_at, screen_y);
    write_at = (uint16_t)(write_at + 2u);
    p->x_outcode = (screen_x & 0x8000u) ? 1u :
        ((uint16_t)(screen_x - geometry_word(f, 0x003a)) & 0x8000u) ? 0u : 2u;
    p->y_outcode = (screen_y & 0x8000u) ? 1u :
        ((uint16_t)(screen_y - geometry_word(f, 0x003e)) & 0x8000u) ? 0u : 2u;
    const uint8_t code = (uint8_t)((p->near_behind ? 16u : 0u) +
        p->x_outcode * 4u + p->y_outcode);
    const uint16_t packed = (uint16_t)(code | ((uint16_t)(31u ^ code) << 8));
    p->projected = (SuperFxStarFoxProjectedPoint){
      (int16_t)geometry_signed(screen_x), (int16_t)geometry_signed(screen_y),
      (int16_t)geometry_signed(rx), (int16_t)geometry_signed(ry), code, packed,
      p->near_behind};
    geometry_store(out, write_at, packed);
    write_at = (uint16_t)(write_at + 2u);
    geometry_store(out, 0x0138, (uint16_t)(packed | geometry_word(f, 0x0138)));
  }
  result->aggregate_outcode = geometry_word(f, 0x0138);
  result->shape_bank = (uint8_t)(geometry_word(f, 0x001c) & 0x7fu);
  result->shape_pointer = geometry_word(f, 0x001a);
  f->rombr = result->shape_bank;
  f->r[14].data = result->shape_pointer;
  /* Private semantic consumers use completed data; the separate source
   * timing model retains the actual remaining R14 request through8B57. */
  f->romdr = geometry_bus_byte(f, f->rombr, f->r[14].data);
  f->romcl = 0;
  f->sfr &= (uint16_t)~(1u << 6);
  return true;
}
