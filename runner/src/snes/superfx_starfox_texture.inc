/* Whole retail attribute scan conversion, included by semantic_timing.c so
 * the original bus/cache/pixel composition has one implementation. This is
 * an edge/row/texel algorithm, not a guest instruction executor. All source
 * addresses below delimit proved code-fetch phases; no opcode is read. */
typedef struct StarFoxTextureEdge {
  uint16_t x, dx, remaining;
} StarFoxTextureEdge;

static uint16_t texture_word(const SuperFxSemanticOutput *out, uint16_t at) {
  const SuperFx *f = out->core;
  const uint32_t bank = (uint32_t)f->rambr << 16;
  return (uint16_t)(f->ram[(bank | at) & f->ram_mask] |
      (uint16_t)f->ram[(bank | (at ^ 1u)) & f->ram_mask] << 8);
}
static void texture_word_store(SuperFxSemanticOutput *out, uint16_t at, uint16_t v) {
  const uint32_t bank = (uint32_t)out->core->rambr << 16;
  superfx_semantic_store8(out, bank | at, (uint8_t)v);
  superfx_semantic_store8(out, bank | (at ^ 1u), (uint8_t)(v >> 8));
}
static uint8_t texture_byte(const SuperFxSemanticOutput *out, uint16_t at) {
  return out->core->ram[(((uint32_t)out->core->rambr << 16) | at) & out->core->ram_mask];
}
static uint8_t texture_image(const SuperFxSemanticOutput *out, uint8_t bank, uint16_t at) {
  return superfx_semantic_read8(out->core, ((uint32_t)bank << 16) | at);
}
static uint16_t texture_q15(uint16_t a, uint16_t b) {
  return (uint16_t)((uint32_t)(signed_word(a) * signed_word(b)) >> 15);
}
static bool texture_read_phase(SuperFxSemanticTiming *t, uint16_t code, unsigned bytes) {
  return fetch_span(t, code, bytes) && advance(t, t->ram_wait);
}
static bool texture_store_phase(SuperFxSemanticOutput *out, SuperFxSemanticTiming *t,
    uint16_t code, unsigned bytes, uint16_t at, uint16_t value) {
  if (!fetch_span(t, code, bytes) || !publish_word(t)) return false;
  texture_word_store(out, at, value);
  return true;
}
static bool texture_exit(SuperFxSemanticTiming *t) {
  return fetch_span(t, 0xa668, 3) && fetch_span(t, 0x8ead, 1);
}

/* Original reciprocal-address operation. The caller supplies its first
 * IWT-prefetched address; the two table bytes remain live loaded-image data. */
static bool texture_reciprocal(SuperFxSemanticOutput *out, SuperFxSemanticTiming *t,
    uint16_t code, uint16_t count, uint16_t *value) {
  if (!fetch_span(t, (uint16_t)(code + 1u), 6)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, (uint16_t)(code + 7u), 2) || !advance(t, t->rom_wait)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, (uint16_t)(code + 9u), 4) || !advance(t, t->rom_wait)) return false;
  const uint16_t at = (uint16_t)(0x9647u + 2u * count);
  *value = (uint16_t)(texture_image(out, 0, at) |
      (uint16_t)texture_image(out, 0, (uint16_t)(at + 1u)) << 8);
  return true;
}

/* New left/right edge. XYUV byte packets are consumed in the original
 * forward/backward order, with the same integer truncation at each corner.
 * Fetch phases follow RAM observations/publications, preserving overlap of
 * cached code and the shared pending RAM/ROM buses. */
static bool texture_new_edge(SuperFxSemanticOutput *out, SuperFxSemanticTiming *t,
    bool left, uint8_t y, StarFoxTextureEdge *edge, uint32_t *budget, bool *active) {
  const uint16_t u_at = left ? 0x006a : 0x006c;
  const uint16_t v_at = left ? 0x0076 : 0x0078;
  const uint16_t old_u = left ? 0x006e : 0x0070;
  const uint16_t old_v = left ? 0x007a : 0x007c;
  const uint16_t du_at = left ? 0x0072 : 0x0074;
  const uint16_t dv_at = left ? 0x007e : 0x0080;
  const uint16_t ptr_at = left ? 0x005a : 0x005c;
  const uint16_t begin = left ? 0xa541 : 0xa5d8;
  if (!texture_read_phase(t, begin, 8)) return false;
  edge->x = (uint16_t)((uint16_t)(edge->x + 127u) >> 8);
  if (!texture_store_phase(out, t, (uint16_t)(begin + 8u), 2, u_at,
                           (uint16_t)(texture_word(out, u_at) >> 8)) ||
      !texture_read_phase(t, (uint16_t)(begin + 10u), 3) ||
      !texture_store_phase(out, t, (uint16_t)(begin + 13u), 2, v_at,
                           (uint16_t)(texture_word(out, v_at) >> 8)) ||
      !texture_read_phase(t, (uint16_t)(begin + 15u), 3)) return false;
  uint16_t cursor = texture_word(out, ptr_at);
  for (;;) {
    if (!*budget) return false;
    --*budget;
    const uint16_t start_x = edge->x;
    uint8_t next_x, next_y;
    if (left) {
      if (!texture_read_phase(t, 0xa553, 5) ||
          !texture_store_phase(out, t, 0xa558, 3, old_u, texture_word(out, u_at)) ||
          !texture_read_phase(t, 0xa55b, 3) ||
          !texture_store_phase(out, t, 0xa55e, 3, old_v, texture_word(out, v_at)) ||
          !texture_read_phase(t, 0xa561, 3)) return false;
      next_x = texture_byte(out, cursor); cursor = (uint16_t)(cursor + 2u);
      if (!texture_read_phase(t, 0xa564, 5)) return false;
      next_y = texture_byte(out, cursor); cursor = (uint16_t)(cursor + 2u);
      if (!texture_read_phase(t, 0xa569, 4) ||
          !texture_store_phase(out, t, 0xa56d, 3, u_at, texture_byte(out, cursor))) return false;
      cursor = (uint16_t)(cursor + 2u);
      if (!texture_read_phase(t, 0xa570, 4) ||
          !texture_store_phase(out, t, 0xa574, 3, v_at, texture_byte(out, cursor))) return false;
      cursor = (uint16_t)(cursor + 2u);
      if (!fetch_span(t, 0xa577, 7)) return false;
    } else {
      if (!texture_read_phase(t, 0xa5ea, 5) ||
          !texture_store_phase(out, t, 0xa5ef, 3, old_u, texture_word(out, u_at)) ||
          !texture_read_phase(t, 0xa5f2, 3) ||
          !texture_store_phase(out, t, 0xa5f5, 3, old_v, texture_word(out, v_at)) ||
          !texture_read_phase(t, 0xa5f8, 4)) return false;
      cursor = (uint16_t)(cursor - 2u);
      if (!texture_store_phase(out, t, 0xa5fc, 3, v_at, texture_byte(out, cursor))) return false;
      cursor = (uint16_t)(cursor - 2u);
      if (!texture_read_phase(t, 0xa5ff, 4) ||
          !texture_store_phase(out, t, 0xa603, 3, u_at, texture_byte(out, cursor))) return false;
      cursor = (uint16_t)(cursor - 2u);
      if (!texture_read_phase(t, 0xa606, 4)) return false;
      next_y = texture_byte(out, cursor); cursor = (uint16_t)(cursor - 2u);
      if (!texture_read_phase(t, 0xa60a, 5)) return false;
      next_x = texture_byte(out, cursor);
      if (!fetch_span(t, 0xa60f, 4)) return false;
    }
    edge->x = next_x;
    const int32_t dy = (int32_t)next_y - y;
    if (!fetch_span(t, dy ? (left ? 0xa57e : 0xa613) : (left ? 0xa552 : 0xa5e9), 1))
      return false;
    if (!dy) continue;
    if (!fetch_span(t, left ? 0xa57f : 0xa614, 2) ||
        !fetch_span(t, dy < 0 ? (left ? 0xa581 : 0xa616)
                             : (left ? 0xa585 : 0xa61a), 1)) return false;
    if (dy < 0) {
      *active = false;
      return fetch_span(t, left ? 0xa582 : 0xa617, 3) &&
          fetch_span(t, 0xa667, 1);
    }
    edge->remaining = (uint16_t)dy;
    const uint16_t offset = left ? 0 : 0x95;
    if (!texture_store_phase(out, t, (uint16_t)(0xa586 + offset), 3, ptr_at, cursor)) return false;
    uint16_t reciprocal;
    if (!texture_reciprocal(out, t, (uint16_t)(0xa588 + offset), (uint16_t)dy, &reciprocal) ||
        !fetch_span(t, (uint16_t)(0xa595 + offset), 7)) return false;
    const uint64_t product_cost = ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t);
    if (!advance(t, product_cost) ||
        !texture_read_phase(t, (uint16_t)(0xa59c + offset), 12)) return false;
    edge->dx = (uint16_t)((uint32_t)(signed_word((uint16_t)(next_x - start_x)) *
                                     signed_word(reciprocal)) >> 7);
    edge->x = (uint16_t)(start_x << 8);
    if (!texture_read_phase(t, (uint16_t)(0xa5a8 + offset), 3)) return false;
    const uint16_t du = texture_q15((uint16_t)((uint8_t)(texture_word(out, u_at) -
                                texture_word(out, old_u)) << 8), reciprocal);
    if (!fetch_span(t, (uint16_t)(0xa5ab + offset), 5) || !advance(t, product_cost) ||
        !texture_store_phase(out, t, (uint16_t)(0xa5b0 + offset), 3, du_at, du) ||
        !texture_read_phase(t, (uint16_t)(0xa5b3 + offset), 3) ||
        !texture_store_phase(out, t, (uint16_t)(0xa5b6 + offset), 4, u_at,
                              (uint16_t)(texture_word(out, old_u) << 8)) ||
        !texture_read_phase(t, (uint16_t)(0xa5ba + offset), 3) ||
        !texture_read_phase(t, (uint16_t)(0xa5bd + offset), 3)) return false;
    const uint16_t dv = texture_q15((uint16_t)((uint8_t)(texture_word(out, v_at) -
                                texture_word(out, old_v)) << 8), reciprocal);
    if (!fetch_span(t, (uint16_t)(0xa5bf + offset), 6) || !advance(t, product_cost) ||
        !texture_store_phase(out, t, (uint16_t)(0xa5c5 + offset), 3, dv_at, dv) ||
        !texture_read_phase(t, (uint16_t)(0xa5c8 + offset), 3) ||
        !texture_store_phase(out, t, (uint16_t)(0xa5cb + offset), 4, v_at,
                              (uint16_t)(texture_word(out, old_v) << 8))) return false;
    *active = true;
    return left || (fetch_span(t, 0xa664, 3) && fetch_span(t, 0xa448, 1));
  }
}

static bool texture_advance_edge(SuperFxSemanticTiming *t, uint16_t base,
    StarFoxTextureEdge *edge) {
  edge->x = (uint16_t)(edge->x + edge->dx);
  const bool negative = (edge->x & 0x8000u) != 0;
  const bool clamp = negative && !((uint16_t)(edge->x + 0x0800u) & 0x8000u);
  if (!fetch_span(t, (uint16_t)(base + 1u), 4) ||
      (negative && !fetch_span(t, (uint16_t)(base + 5u), 7)) ||
      (clamp && !fetch_span(t, (uint16_t)(base + 12u), 2)) ||
      !fetch_span(t, (uint16_t)(base + 14u), 1)) return false;
  if (clamp) edge->x = 0;
  return true;
}

static uint8_t texture_colour(uint8_t old, uint8_t mode, uint8_t source) {
  return (mode & 4u) ? (uint8_t)((old & 0xf0u) | (source >> 4))
       : (mode & 8u) ? (uint8_t)((old & 0xf0u) | (source & 15u)) : source;
}

bool superfx_semantic_raster_attributes(SuperFxSemanticOutput *out,
    SuperFxSemanticTiming *t, uint16_t count) {
  if (!out || !out->core || !t || !t->valid || t->pbr != 1 || t->rombr != 0 ||
      !count || count > 63u || count == 2u) return false;
  SuperFx *f = out->core;
  const uint32_t d = bus_cost(t), h = cache_cost(t);
  if (!fetch_span(t, 0xa66c, 1)) return false;
  rebase_cache(t, 0xa660);
  if (!fetch_span(t, 0xa66d, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xa670, 8) || !fetch_span(t, 0xa3b2, 1) ||
      !fetch_span(t, 0xa3b3, 4) || !fetch_span(t, 0xa3bb, 1) ||
      !fetch_span(t, 0xa3bc, 22) ||
      !matrix_code_uncached(t, 0xa3d1, 0xa402)) return false;
  uint16_t minimum = 1023, maximum = 0, min_pointer = 0;
  for (uint16_t i = 0; i < count; ++i) {
    const uint16_t source = (uint16_t)(0x0982u + 8u * i);
    const uint16_t target = (uint16_t)(source + 8u * count);
    const uint8_t y = texture_byte(out, (uint16_t)(source + 2u));
    const bool new_min = y < minimum, new_max = y >= maximum;
    /* Four BYTE copies, with original branch-dependent min/max work.
     * Two byte-store-to-next-read separations are four cached clocks; this
     * uncached phase already retires them at each bus-cost code fetch. */
    if (!advance(t, (43u + 4u * new_min + 2u * new_max) * d)) return false;
    for (unsigned axis = 0; axis < 4; ++axis)
      superfx_semantic_store8(out, target + 2u * axis, texture_byte(out, (uint16_t)(source + 2u * axis)));
    if (new_min) {minimum = y; min_pointer = (uint16_t)(source + 2u);}
    if (new_max) maximum = y;
  }
  t->ram_wait = 0;
  if (!fetch_span(t, 0xa403, 4) ||
      !fetch_span(t, minimum == maximum ? 0xa407 : 0xa40b, 1)) return false;
  if (minimum == maximum)
    return fetch_span(t, 0xa408, 3) && fetch_span(t, 0xa667, 1) && texture_exit(t);
  const uint16_t first = (uint16_t)(min_pointer - 2u);
  StarFoxTextureEdge left = {(uint16_t)(texture_byte(out, first) << 8), 0, 0};
  StarFoxTextureEdge right = left;
  /* Initial XYUV and cursor publication precedes CACHEA443. Every one of
   * the six word serializations has uncached fetches on either side. */
  if (!advance(t, 6u * d) || !fetch_span(t, 0xa40c, 57)) return false;
  const uint16_t u = (uint16_t)(texture_byte(out, (uint16_t)(first + 4u)) << 8);
  const uint16_t v = (uint16_t)(texture_byte(out, (uint16_t)(first + 6u)) << 8);
  texture_word_store(out, 0x006a, u); texture_word_store(out, 0x006c, u);
  texture_word_store(out, 0x0076, v); texture_word_store(out, 0x0078, v);
  texture_word_store(out, 0x005a, (uint16_t)(first + 8u));
  texture_word_store(out, 0x005c, (uint16_t)(first + 8u * count));
  const uint16_t mode_colour = texture_word(out, 0x0058);
  f->colr = texture_colour(f->colr, f->por, (uint8_t)mode_colour);
  f->por = (uint8_t)(mode_colour >> 8) & 31u;
  t->colr = f->colr; t->por = f->por;
  rebase_cache(t, 0xa440);
  if (!fetch_span(t, 0xa445, 3) || !fetch_span(t, 0xa537, 1)) return false;
  uint8_t y = (uint8_t)minimum;
  uint32_t left_budget = count + 1u, right_budget = count + 1u;
  for (;;) {
    bool active;
    if (!fetch_span(t, 0xa538, 4) ||
        !fetch_span(t, left.remaining ? 0xa53c : 0xa540, 1)) return false;
    if (!left.remaining) {
      if (!texture_new_edge(out, t, true, y, &left, &left_budget, &active)) return false;
      if (!active) return texture_exit(t);
    } else if (!fetch_span(t, 0xa53d, 3) || !fetch_span(t, 0xa5ce, 1)) return false;
    if (!fetch_span(t, 0xa5cf, 4) ||
        !fetch_span(t, right.remaining ? 0xa5d3 : 0xa5d7, 1)) return false;
    if (!right.remaining) {
      if (!texture_new_edge(out, t, false, y, &right, &right_budget, &active)) return false;
      if (!active) return texture_exit(t);
    } else if (!fetch_span(t, 0xa5d4, 3) || !fetch_span(t, 0xa448, 1)) return false;
    if (!texture_store_phase(out, t, 0xa449, 3, 0x0066, left.dx) ||
        !texture_store_phase(out, t, 0xa44c, 3, 0x0068, right.dx) ||
        !fetch_span(t, 0xa44f, 4)) return false;
    const uint16_t run = left.remaining < right.remaining ? left.remaining : right.remaining;
    if (left.remaining >= right.remaining) {
      if (!fetch_span(t, 0xa453, 1) ||
          !texture_store_phase(out, t, 0xa454, 3, 0x005e, (uint16_t)(left.remaining - run)) ||
          !texture_store_phase(out, t, 0xa457, 8, 0x0060, 0) ||
          !fetch_span(t, 0xa45f, 2) || !fetch_span(t, 0xa46e, 1)) return false;
    } else {
      if (!fetch_span(t, 0xa461, 1) ||
          !texture_store_phase(out, t, 0xa462, 5, 0x0060, (uint16_t)(right.remaining - run)) ||
          !texture_store_phase(out, t, 0xa467, 8, 0x005e, 0)) return false;
    }
    for (uint16_t row = 0; row < run; ++row) {
      const uint8_t x = (uint8_t)(left.x >> 8), end = (uint8_t)(right.x >> 8);
      const uint16_t pixels = end >= x ? (uint16_t)(end - x + 1u) : 1u;
      if (!fetch_span(t, 0xa46f, 9) ||
          (end < x && !fetch_span(t, 0xa478, 2)) || !fetch_span(t, 0xa47a, 1)) return false;
      uint16_t reciprocal;
      if (!texture_reciprocal(out, t, 0xa47a, pixels, &reciprocal) ||
          !texture_read_phase(t, 0xa487, 3) || !texture_read_phase(t, 0xa48a, 3)) return false;
      const uint16_t old_right_u = texture_word(out, 0x006c);
      const uint16_t next_right_u = (uint16_t)(old_right_u + texture_word(out, 0x0074));
      if (!texture_store_phase(out, t, 0xa48d, 2, 0x006c, next_right_u) ||
          !texture_read_phase(t, 0xa48f, 3)) return false;
      const uint16_t old_left_u = texture_word(out, 0x006a);
      const uint16_t du = texture_q15((uint16_t)(next_right_u - old_left_u), reciprocal);
      const uint64_t product_cost = ((t->cfgr & 0x20u) ? 3u : 7u) * h;
      if (!fetch_span(t, 0xa492, 4) || !advance(t, product_cost) ||
          !texture_read_phase(t, 0xa496, 4) ||
          !texture_store_phase(out, t, 0xa49a, 4, 0x006a,
              (uint16_t)(old_left_u + texture_word(out, 0x0072))) ||
          !texture_read_phase(t, 0xa49e, 3) || !texture_read_phase(t, 0xa4a1, 3)) return false;
      const uint16_t old_right_v = texture_word(out, 0x0078);
      const uint16_t next_right_v = (uint16_t)(old_right_v + texture_word(out, 0x0080));
      if (!texture_store_phase(out, t, 0xa4a4, 2, 0x0078, next_right_v) ||
          !texture_read_phase(t, 0xa4a6, 3)) return false;
      const uint16_t old_left_v = texture_word(out, 0x0076);
      const uint16_t dv = texture_q15((uint16_t)(next_right_v - old_left_v), reciprocal);
      if (!fetch_span(t, 0xa4a9, 4) || !advance(t, product_cost) ||
          !texture_read_phase(t, 0xa4ad, 4) ||
          !texture_store_phase(out, t, 0xa4b1, 4, 0x0076,
              (uint16_t)(old_left_v + texture_word(out, 0x007e))) ||
          !texture_read_phase(t, 0xa4b5, 3) || !texture_read_phase(t, 0xa4b8, 5) ||
          !texture_read_phase(t, 0xa4bd, 5) || !fetch_span(t, 0xa4c2, 5) ||
          !advance(t, t->ram_wait)) return false;
      const uint8_t bank = (uint8_t)texture_word(out, 0x0094) & 0x7fu;
      t->rombr = f->rombr = bank;
      if (!texture_read_phase(t, 0xa4c7, 3) || !texture_read_phase(t, 0xa4ca, 6)) return false;
      uint16_t sample_u = (uint16_t)(old_left_u + texture_word(out, 0x00ae));
      uint16_t sample_v = (uint16_t)(old_left_v + texture_word(out, 0x00b0));
      const bool textured = texture_word(out, 0x0042) == 0xffffu;
      uint16_t random_pointer = (uint16_t)(0x8e49u + (uint8_t)(27u * y + x));
      if (textured) {
        if (!fetch_span(t, 0xa4d0, 3)) return false;
      } else {
        if (!fetch_span(t, 0xa4e1, 1) || !fetch_span(t, 0xa4e2, 4)) return false;
        t->rombr = f->rombr = 0;
        if (!fetch_span(t, 0xa4e6, 11) ||
            !advance(t, (t->cfgr & 0x20u) ? 0u : h)) return false;
        t->rom_wait = d;
        if (!fetch_span(t, 0xa4f1, 2) || !advance(t, t->rom_wait)) return false;
        t->rom_wait = d;
        if (!fetch_span(t, 0xa4f3, 2)) return false;
      }
      for (uint16_t pixel = 0; pixel < pixels; ++pixel) {
        uint8_t source;
        if (textured) {
          if (!fetch_span(t, 0xa4d3, 4)) return false;
          t->rom_wait = d;
          if (!fetch_span(t, 0xa4d7, 5) || !advance(t, t->rom_wait)) return false;
          const uint16_t address = (uint16_t)(texture_word(out, 0x0096) +
              (((sample_v & 0xff00u) | (sample_u >> 8)) & texture_word(out, 0x00c2)));
          source = texture_image(out, bank, address);
          if (!fetch_span(t, 0xa4dc, 1) ||
              !fetch_span(t, pixel + 1u == pixels ? 0xa4dd : 0xa4d2, 1)) return false;
        } else {
          if (!fetch_span(t, 0xa4f5, 1) || !advance(t, t->rom_wait)) return false;
          source = (uint8_t)((uint16_t)(texture_image(out, 0, random_pointer++) + sample_u) >> 8);
          if (!fetch_span(t, 0xa4f6, 1)) return false;
          t->rom_wait = d;
          if (!fetch_span(t, 0xa4f7, 6) ||
              !fetch_span(t, pixel + 1u == pixels ? 0xa4fd : 0xa4f4, 1)) return false;
        }
        t->colr = texture_colour(t->colr, t->por, source);
        f->colr = t->colr;
        if (!plot_span(t, (uint8_t)(x + pixel), y, 1)) return false;
        superfx_semantic_plot(out, f->colr, (uint8_t)(x + pixel), y);
        sample_u = (uint16_t)(sample_u + du); sample_v = (uint16_t)(sample_v + dv);
      }
      if ((textured && (!fetch_span(t, 0xa4de, 3) || !fetch_span(t, 0xa4fd, 1))) ||
          !fetch_span(t, 0xa4fe, 3)) return false;
      t->rombr = f->rombr = 0;
      if (!texture_read_phase(t, 0xa501, 3) || !texture_read_phase(t, 0xa504, 3) ||
          !texture_advance_edge(t, 0xa506, &left) ||
          !texture_advance_edge(t, 0xa514, &right) || !fetch_span(t, 0xa523, 10)) return false;
      ++y;
      if (row + 1u < run) {
        if (!fetch_span(t, 0xa52d, 4) || !fetch_span(t, 0xa46e, 1)) return false;
      } else if (!fetch_span(t, 0xa531, 1) || !texture_read_phase(t, 0xa532, 6)) return false;
    }
    left.remaining = texture_word(out, 0x005e);
    right.remaining = texture_word(out, 0x0060);
  }
}
