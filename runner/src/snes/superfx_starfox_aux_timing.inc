/* Included once by superfx_semantic_timing.c. Retail CCA8..CEEF, the complete
 * selected mssprite operation; entry/return bytes follow run_one's forward
 * prefetch. Semantic source counts, cache-line fills and device buffers only.
 * No original opcode/data decoder is used by these cost summaries. */
#include "superfx_starfox_aux.h"

static bool sprite_pop(SuperFxSemanticTiming *t, uint16_t at) {
  return fetch_span(t, (uint16_t)(at + 1u), 4) &&
      advance(t, t->ram_wait) && fetch_span(t, 0xaef1, 1);
}
static bool sprite_long_product(SuperFxSemanticTiming *t) {
  return advance(t, ((t->cfgr & 0x20u) ? 3u : 7u) * cache_cost(t));
}
static bool sprite_rom_read(SuperFxSemanticTiming *t) {
  return advance(t, t->rom_wait);
}

bool superfx_starfox_aux_timing_sprite_start(SuperFxSemanticTiming *t,
    const SuperFxStarFoxSpriteStart *s) {
  if (!t || !t->valid || t->pbr != 1 || !s || s->doublings > 1u) return false;
  if (!fetch_span(t, 0xcca9, 2) || !publish_word(t) ||
      !fetch_span(t, 0xccab, 8) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xccb3, 3) ||
      !fetch_span(t, s->depth_rejected ? 0xcced : 0xccb6, 1)) return false;
  if (s->depth_rejected) return sprite_pop(t, 0xcced);
  if (!fetch_span(t, 0xccb7, 1)) return false;
  rebase_cache(t, 0xccb0);
  if (!fetch_span(t, 0xccb8, 10) || !advance(t, t->ram_wait)) return false;
  if (s->shift) {
    if (!fetch_span(t, 0xccc2, 5) ||
        !fetch_line_count(t, 0xccc0, 2u * s->shift) ||
        !fetch_span(t, 0xccc9, 2)) return false;
  } else if (!fetch_span(t, 0xccca, 1)) return false;
  if (!fetch_span(t, 0xcccb, 8) ||
      (s->initial_zero && !fetch_span(t, 0xccd3, 2)) ||
      !fetch_span(t, 0xccd5, 13) || !fetch_span(t, 0xcdfa, 1)) return false;
  /* CDFA whole sprite projection. R14 requests the reciprocal low/high;
   * its table stays live. The near path doubles all four source quantities. */
  if (!fetch_span(t, 0xcdfb, 4) || !sprite_rom_read(t)) return false;
  t->rombr = 0x14;
  if (!fetch_span(t, 0xcdff, 6) ||
      (s->far_clamped && !fetch_span(t, 0xce05, 3)) ||
      !fetch_span(t, 0xce08, 7)) return false;
  if (s->doublings && (!fetch_span(t, 0xce0f, 12) ||
                       !fetch_span(t, 0xce08, 7))) return false;
  if (!fetch_span(t, 0xce1b, 9)) return false;
  t->rom_wait = bus_cost(t); /* ADD R3 publishes the original table address. */
  if (!fetch_span(t, 0xce24, 2) || !sprite_rom_read(t) ||
      !fetch_span(t, 0xce26, 1)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, 0xce27, 3) || !sprite_rom_read(t) ||
      !fetch_span(t, 0xce2a, 2) || !sprite_long_product(t) ||
      !fetch_span(t, 0xce2c, 8) || !sprite_long_product(t) ||
      !fetch_span(t, 0xce34, 8) || !sprite_long_product(t) ||
      !fetch_span(t, 0xce3c, 3) || !fetch_span(t, 0xcce2, 1)) return false;
  if (!fetch_span(t, 0xcce3, 3) || !publish_word(t) ||
      !fetch_span(t, 0xcce6, 3) || !publish_word(t) ||
      !fetch_span(t, 0xcce9, 4) ||
      !fetch_span(t, s->projected_zero ? 0xcced : 0xccf2, 1)) return false;
  if (s->projected_zero) return sprite_pop(t, 0xcced);
  if (!fetch_span(t, 0xccf3, 6) ||
      (s->width_clamped && !fetch_span(t, 0xccf9, 2)) ||
      !fetch_span(t, 0xccfb, 4) || !publish_word(t) ||
      !fetch_span(t, 0xccff, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xcd02, 4) ||
      !fetch_span(t, 0x9076, 1)) return false;
  return true;
}

bool superfx_starfox_aux_timing_sprite_bounds(SuperFxSemanticTiming *t,
    const SuperFxStarFoxSpriteBounds *s) {
  if (!t || !t->valid || !s || !fetch_span(t, 0xcd07, 7) ||
      !advance(t, t->ram_wait) ||
      !fetch_span(t, s->textured ? 0xcd0e : 0xcced, 1)) return false;
  if (!s->textured) return sprite_pop(t, 0xcced);
  if (!fetch_span(t, 0xcd0f, 11) || !publish_word(t) ||
      !fetch_span(t, 0xcd1a, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xcd1d, 6) || !fetch_span(t, 0xcd28, 1) ||
      !fetch_span(t, 0xcd29, 7) || !publish_word(t) ||
      !fetch_span(t, 0xcd30, 8) || !publish_word(t) ||
      !fetch_span(t, 0xcd38, 12) || !publish_word(t) ||
      !fetch_span(t, 0xcd44, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xcd47, 5) ||
      !fetch_span(t, s->left_out ? 0xcd4c : 0xcd51, 1)) return false;
  if (s->left_out) return sprite_pop(t, 0xcd4c);
  if (!fetch_span(t, 0xcd52, 7) ||
      !fetch_span(t, s->right_out ? 0xcd4c : 0xcd59, 1)) return false;
  if (s->right_out) return sprite_pop(t, 0xcd4c);
  if (!fetch_span(t, 0xcd5a, 12) || !publish_word(t) ||
      !fetch_span(t, 0xcd66, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xcd69, 4)) return false;
  return s->enlarged ? fetch_span(t, 0xcd6d, 4) && fetch_span(t, 0xce3f, 1)
                     : fetch_span(t, 0xcd71, 1);
}

bool superfx_starfox_aux_timing_sprite_down(SuperFxSemanticTiming *t,
    const SuperFxStarFoxSpriteDown *s) {
  if (!t || !t->valid || !s || !fetch_span(t, 0xcd72, 6) ||
      !sprite_rom_read(t)) return false;
  t->rombr = 0;
  if (!fetch_span(t, 0xcd78, 6)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, 0xcd7e, 2) || !sprite_rom_read(t) ||
      !fetch_span(t, 0xcd80, 1)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, 0xcd81, 3) || !sprite_rom_read(t) ||
      !fetch_span(t, 0xcd84, 3) || !sprite_long_product(t) ||
      !fetch_span(t, 0xcd87, 19) || !sprite_rom_read(t)) return false;
  t->rombr = s->bank;
  if (!fetch_span(t, 0xcd9a, 10) ||
      !fetch_span(t, s->left_skipped ? 0xcda4 : 0xcdb9, 1)) return false;
  if (s->left_skipped) {
    if (!fetch_span(t, 0xcda5, 4)) return false;
    for (uint16_t i = 0; i < s->left_skipped; ++i) {
      if (!fetch_span(t, 0xcda9, 6) ||
          !fetch_span(t, s->left_all && i + 1u == s->left_skipped
                            ? 0xcdaf : 0xcda8, 1)) return false;
    }
    if (s->left_all) return sprite_pop(t, 0xcdaf);
    if (!fetch_span(t, 0xcda9, 2) || !fetch_span(t, 0xcdb4, 6)) return false;
  }
  if (!fetch_span(t, 0xcdba, 8) ||
      !fetch_span(t, s->right_crop ? 0xcdc2 : 0xcdd4, 1)) return false;
  if (s->right_crop) {
    if (!fetch_span(t, 0xcdc3, 7)) return false;
    for (uint16_t i = 0; i < s->right_kept; ++i) {
      if (!fetch_span(t, 0xcdca, 8) ||
          !fetch_span(t, s->right_exhausted && i + 1u == s->right_kept
                            ? 0xcdd2 : 0xcdc9, 1)) return false;
    }
    if (!s->right_exhausted &&
        (!fetch_span(t, 0xcdca, 4) || !fetch_span(t, 0xcdd2, 1))) return false;
    if (!fetch_span(t, 0xcdd3, 2)) return false;
  }
  return fetch_span(t, 0xcdd5, 3); /* First row CDD7 is prefetched. */
}

bool superfx_starfox_aux_timing_sprite_down_row(SuperFxSemanticTiming *t,
    uint16_t y, uint16_t x, const uint8_t *colours, uint16_t count, bool last) {
  const bool draw = y <= 192u; /* Retail admits equality, unlike enlargement. */
  if (!t || !t->valid || (draw && (!count || !colours)) ||
      !fetch_span(t, 0xcdd8, 6) ||
      !fetch_span(t, draw ? 0xcdde : 0xcdef, 1)) return false;
  if (draw) {
    if (!fetch_span(t, 0xcddf, 5)) return false;
    t->rom_wait = bus_cost(t);
    if (!fetch_span(t, 0xcde4, 4)) return false;
    for (uint16_t i = 0; i < count; ++i) {
      if (!fetch_span(t, 0xcde8, 4) || !sprite_rom_read(t)) return false;
      t->colr = colours[i];
      if (!fetch_span(t, 0xcdec, 2)) return false;
      t->rom_wait = bus_cost(t);
      if (!fetch_span(t, 0xcdee, 1) ||
          !fetch_span(t, i + 1u == count ? 0xcdef : 0xcde7, 1) ||
          !plot_span(t, (uint16_t)(x + i), (uint8_t)y, 1)) return false;
    }
  }
  if (!fetch_span(t, 0xcdf0, 5) ||
      !fetch_span(t, last ? 0xcdf5 : 0xcdd7, 1)) return false;
  return !last || sprite_pop(t, 0xcdf5);
}

/* Whole8183 unsigned32/16 division for this service's positive operands:
 * numerator high=source size<=256 < target size<=240; equality bypasses it.
 * Each quotient one bit takes8 source fetches; a zero bit takes9. No CACHE,
 * data request or store occurs. Both operands are nonnegative, so the source
 * normalization prefix is its fixed17-byte path, without a new ISA loop. */
static bool sprite_division(SuperFxSemanticTiming *t, uint16_t quotient) {
  if (!matrix_code_uncached(t, 0x8183, 0x81a9)) return false;
  return advance(t, t->rom_wait) &&
      advance(t, (146u + 16u - popcount32(quotient)) * bus_cost(t)) &&
      fetch_span(t, 0xce55, 1);
}

bool superfx_starfox_aux_timing_sprite_up(SuperFxSemanticTiming *t,
    const SuperFxStarFoxSpriteUp *s) {
  if (!t || !t->valid || !s || !fetch_span(t, 0xce40, 8) ||
      !fetch_span(t, s->equal_size ? 0xce48 : 0xce4e, 1)) return false;
  if (s->equal_size) {
    if (!fetch_span(t, 0xce49, 5) || !fetch_span(t, 0xce55, 1)) return false;
  } else if (!fetch_span(t, 0xce4f, 6) || !fetch_span(t, 0x8183, 1) ||
             !sprite_division(t, s->quotient)) return false;
  if (!fetch_span(t, 0xce56, 3)) return false;
  rebase_cache(t, 0xce50);
  if (!fetch_span(t, 0xce59, 18) || !sprite_rom_read(t)) return false;
  t->rombr = s->bank;
  if (!fetch_span(t, 0xce6b, 16) || !sprite_long_product(t) ||
      !fetch_span(t, 0xce7b, 7) ||
      !fetch_span(t, s->right_limited ? 0xce82 : 0xce84, 1) ||
      (s->right_limited && !fetch_span(t, 0xce83, 2)) ||
      !fetch_span(t, 0xce85, 6) ||
      !fetch_span(t, s->left_clip ? 0xce8b : 0xcea4, 1)) return false;
  if (s->left_clip) {
    if (!fetch_span(t, 0xce8c, 8) || !sprite_long_product(t) ||
        !fetch_span(t, 0xce94, 6) ||
        !fetch_span(t, s->left_high_negative ? 0xceeb : 0xce9a, 1)) return false;
    if (s->left_high_negative) return sprite_pop(t, 0xceeb);
    if (!fetch_span(t, 0xce9b, 7) ||
        !fetch_span(t, s->left_count_negative ? 0xceeb : 0xcea2, 1)) return false;
    if (s->left_count_negative) return sprite_pop(t, 0xceeb);
    if (!fetch_span(t, 0xcea3, 2)) return false;
  }
  if (!fetch_span(t, 0xcea5, 4) ||
      !fetch_span(t, s->empty ? 0xceeb : 0xcea9, 1)) return false;
  return s->empty ? sprite_pop(t, 0xceeb) : fetch_span(t, 0xceaa, 2);
}

bool superfx_starfox_aux_timing_sprite_up_row(SuperFxSemanticTiming *t,
    int16_t y, uint16_t x, const SuperFxStarFoxSpritePixelRun *pixels,
    uint16_t count, bool clipped_last, bool advance_source, bool last) {
  if (!t || !t->valid || !fetch_span(t, 0xceac, 4) ||
      !fetch_span(t, y < 0 ? 0xcedd : 0xceb0, 1)) return false;
  if (y >= 0) {
    if (!fetch_span(t, 0xceb1, 6) ||
        !fetch_span(t, y > 191 ? 0xceeb : 0xceb7, 1)) return false;
    if (y > 191) return last && sprite_pop(t, 0xceeb);
    if (!pixels || !count || !fetch_span(t, 0xceb8, 4)) return false;
    t->rom_wait = bus_cost(t);
    if (!fetch_span(t, 0xcebc, 5) || !sprite_rom_read(t) ||
        !fetch_span(t, 0xcec1, 5) ||
        !fetch_span(t, count == 1u ? 0xcecf : 0xcec6, 1)) return false;
    if (count > 1u && !fetch_span(t, 0xcec7, 2)) return false;
    for (uint16_t i = 0; i + 1u < count; ++i) {
      if (!pixels[i].plots || !fetch_span(t, 0xcec9, 1)) return false;
      t->rom_wait = bus_cost(t); /* INC R14 prefetches the NEXT source texel. */
      t->colr = pixels[i].colour;
      for (uint16_t p = 0; p < pixels[i].plots; ++p) {
        if (!fetch_span(t, 0xceca, 3) ||
            !fetch_span(t, p + 1u == pixels[i].plots ? 0xcecd : 0xcec9, 1) ||
            !plot_span(t, x++, (uint8_t)y, 1)) return false;
      }
      if (!fetch_span(t, 0xcece, 1) ||
          !fetch_span(t, i + 2u == count ? 0xcecf : 0xcec8, 1) ||
          !sprite_rom_read(t)) return false;
    }
    if (!fetch_span(t, 0xced0, 5)) return false;
    t->colr = pixels[count - 1u].colour;
    for (uint16_t p = 0; p < pixels[count - 1u].plots; ++p) {
      if (!fetch_span(t, 0xced5, 8) ||
          !fetch_span(t, !clipped_last && p + 1u == pixels[count - 1u].plots
                            ? 0xcedd : 0xced4, 1) ||
          !plot_span(t, x++, (uint8_t)y, 1)) return false;
    }
    if (clipped_last &&
        (!fetch_span(t, 0xced5, 4) || !fetch_span(t, 0xcedd, 1))) return false;
  }
  if (!fetch_span(t, 0xcede, 5) ||
      !fetch_span(t, advance_source ? 0xcee3 : 0xceab, 1)) return false;
  if (advance_source &&
      (!fetch_span(t, 0xcee4, 7) || !advance(t, t->ram_wait) ||
       !fetch_span(t, last ? 0xceeb : 0xceab, 1))) return false;
  if (last && !advance_source) return false;
  return !last || sprite_pop(t, 0xceeb);
}

static bool text_pop(SuperFxSemanticTiming *t, uint16_t at) {
  return fetch_span(t, (uint16_t)(at + 1u), 4) && advance(t, t->ram_wait) &&
      fetch_span(t, 0xadd1, 4) && fetch_span(t, 0xaf6c, 1);
}
static bool text_byte_product(SuperFxSemanticTiming *t) {
  return advance(t, (t->cfgr & 0x20u) ? 0 : cache_cost(t));
}

bool superfx_starfox_aux_timing_text_wrapper(SuperFxSemanticTiming *t,
    bool depth_colour, bool depth_clamped) {
  if (!t || !t->valid || t->pbr != 1 ||
      !fetch_span(t, 0xad9c, 1) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xad9d, 3) || !publish_word(t) ||
      !fetch_span(t, 0xada0, 5) || !publish_word(t) ||
      !fetch_span(t, 0xada5, 7) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xadac, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xadb0, 5) || !publish_word(t) ||
      !fetch_span(t, 0xadb5, 6)) return false;
  if (depth_colour &&
      (!fetch_span(t, 0xadbb, 11) ||
       (depth_clamped && !fetch_span(t, 0xadc6, 2)) ||
       !fetch_span(t, 0xadc8, 4))) return false;
  return fetch_span(t, 0xadcc, 5) && fetch_span(t, 0xcef0, 1);
}

bool superfx_starfox_aux_timing_text_start(SuperFxSemanticTiming *t,
    bool rejected) {
  if (!t || !t->valid || !fetch_span(t, 0xcef1, 2) || !publish_word(t) ||
      !fetch_span(t, 0xcef3, 6) || !advance(t, t->ram_wait)) return false;
  t->rambr = 0; t->por = 0;
  if (!fetch_span(t, 0xcef9, 18)) return false;
  if (rejected) return fetch_span(t, 0xcf0b, 1) && text_pop(t, 0xcf0b);
  return fetch_span(t, 0xcf10, 5) && fetch_span(t, 0x9263, 1);
}

bool superfx_starfox_aux_timing_text_count(SuperFxSemanticTiming *t,
    uint32_t characters) {
  if (!t || !t->valid || characters > 65535u ||
      !fetch_span(t, 0xcf16, 3) || !publish_word(t) ||
      !fetch_span(t, 0xcf19, 3) || !publish_word(t) ||
      !fetch_span(t, 0xcf1c, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xcf1f, 2) || !sprite_rom_read(t)) return false;
  t->rombr = 0x14;
  if (!fetch_span(t, 0xcf21, 1)) return false;
  rebase_cache(t, 0xcf20);
  if (!fetch_span(t, 0xcf22, 3) || !advance(t, t->ram_wait)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, 0xcf25, 2)) return false;
  for (uint32_t i = 0; i <= characters; ++i) {
    if (!fetch_span(t, 0xcf27, 1) || !sprite_rom_read(t) ||
        !fetch_span(t, 0xcf28, 1)) return false;
    t->rom_wait = bus_cost(t);
    if (!fetch_span(t, 0xcf29, 3) ||
        !fetch_span(t, i == characters ? 0xcf2c : 0xcf26, 1)) return false;
  }
  return fetch_span(t, 0xcf2d, 4) && text_byte_product(t) &&
      fetch_span(t, 0xcf31, 1) && publish_word(t) &&
      fetch_span(t, 0xcf32, 13) && text_byte_product(t) &&
      fetch_span(t, 0xcf3f, 7) && fetch_span(t, 0x9263, 1);
}

bool superfx_starfox_aux_timing_text_layout(SuperFxSemanticTiming *t,
    bool enlarged, bool equal, bool normalized, uint16_t quotient) {
  /* The second9263 call rebases CBR93F0. This complete layout prefix has
   *66 remaining uncached bytes and five serialized word publications. */
  if (!t || !t->valid || !matrix_code_uncached(t, 0xcf46, 0xcf9f) ||
      !matrix_code_uncached(t, 0x8183, 0x81a9) ||
      !advance(t, t->rom_wait) || !advance(t, 71u * bus_cost(t))) return false;
  if (enlarged) {
    if (!fetch_span(t, 0xcf89, 4) || !fetch_span(t, 0xd03e, 1) ||
        !fetch_span(t, 0xd03f, 8) ||
        !fetch_span(t, equal ? 0xd047 : 0xd04d, 1)) return false;
    if (equal) {
      if (!fetch_span(t, 0xd048, 5) || !fetch_span(t, 0xd054, 1)) return false;
    } else if (!fetch_span(t, 0xd04e, 6) || !fetch_span(t, 0x8183, 1) ||
        !advance(t, t->rom_wait) ||
        !advance(t, (162u - popcount32(quotient) + (normalized ? 5u : 0u)) *
                                                         bus_cost(t)) ||
        !fetch_span(t, 0xd054, 1)) return false;
    if (!fetch_span(t, 0xd055, 5)) return false;
    rebase_cache(t, 0xd050);
    return fetch_span(t, 0xd05a, 7);
  }
  if (!fetch_span(t, 0xcf8d, 9) || !fetch_span(t, 0x8183, 1) ||
      !advance(t, t->rom_wait) ||
      !advance(t, (162u - popcount32(quotient) + (normalized ? 5u : 0u)) *
                                                         bus_cost(t)) ||
      !fetch_span(t, 0xcf96, 1) || !fetch_span(t, 0xcf97, 9) ||
      !publish_word(t) || !fetch_span(t, 0xcfa0, 1)) return false;
  rebase_cache(t, 0xcfa0);
  return fetch_span(t, 0xcfa1, 7);
}

bool superfx_starfox_aux_timing_text_row(SuperFxSemanticTiming *t,
    bool large, int16_t y) {
  const uint16_t low = large ? 0xd061 : 0xcfa8;
  const uint16_t outside = large ? 0xd13f : 0xd01b;
  if (!t || !t->valid || !fetch_span(t, low, 4)) return false;
  if (y < 0) return fetch_span(t, (uint16_t)(low + 4u), 4) &&
                          fetch_span(t, outside, 1);
  const uint16_t test = large ? 0xd069 : 0xcfb0;
  if (!fetch_span(t, test, 8)) return false;
  if (y > 191) return fetch_span(t, (uint16_t)(test + 8u), 4) &&
                            fetch_span(t, outside, 1);
  return fetch_span(t, large ? 0xd075 : 0xcfbc, 9);
}

static bool text_glyph_prefix(SuperFxSemanticTiming *t, bool large, bool end) {
  const uint16_t at = large ? 0xd07d : 0xcfc4;
  if (!fetch_span(t, (uint16_t)(at + 1u), 5) || !sprite_rom_read(t)) return false;
  t->rombr = 0x14;
  if (!fetch_span(t, (uint16_t)(at + 6u), 2)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, (uint16_t)(at + 8u), 1) || !sprite_rom_read(t) ||
      !fetch_span(t, (uint16_t)(at + 9u), 4)) return false;
  if (end) return large ? fetch_span(t, 0xd08a, 4) && fetch_span(t, 0xd13f, 1)
                       : fetch_span(t, 0xd01b, 1);
  const uint16_t body = large ? 0xd08e : 0xcfd1;
  if (!fetch_span(t, body, 6) || !sprite_rom_read(t) ||
      !fetch_span(t, (uint16_t)(body + 6u), 4) || !text_byte_product(t) ||
      !fetch_span(t, (uint16_t)(body + 10u), 7)) return false;
  t->rom_wait = bus_cost(t);
  return fetch_span(t, (uint16_t)(body + 17u), 7);
}

bool superfx_starfox_aux_timing_text_glyph(SuperFxSemanticTiming *t,
    bool large, uint8_t y, const SuperFxStarFoxTextGlyph *g) {
  if (!t || !t->valid || !g || g->bit_count > 16u ||
      !text_glyph_prefix(t, large, g->kind == kSuperFxTextEnd)) return false;
  if (g->kind == kSuperFxTextEnd) return true;
  if (g->kind == kSuperFxTextAbsoluteLeft) {
    if (!large) return fetch_span(t, 0xcfe9, 8) && fetch_span(t, 0xcfc4, 1);
    return fetch_span(t, 0xd0a6, 4) && fetch_span(t, 0xd12f, 10) &&
        (g->absolute_extra ? fetch_span(t, 0xd139, 1) : true) &&
        fetch_span(t, 0xd13a, 4) && fetch_span(t, 0xd07d, 1);
  }
  if (!large) {
    if (!fetch_span(t, 0xcff1, 11)) return false;
    if (g->kind == kSuperFxTextRightExit) return fetch_span(t, 0xd01b, 1);
    if (!fetch_span(t, 0xcffc, 2) || !sprite_rom_read(t) ||
        !fetch_span(t, 0xcffe, 1)) return false;
    t->rom_wait = bus_cost(t);
    if (!fetch_span(t, 0xcfff, 2) || !sprite_rom_read(t) ||
        !fetch_span(t, 0xd001, 4)) return false;
    for (unsigned i = 0; i < g->bit_count; ++i) {
      const SuperFxStarFoxTextBit *b = &g->bits[i];
      const bool last = i + 1u == g->bit_count;
      if (!fetch_span(t, 0xd005, 4) ||
          !fetch_span(t, b->emitted ? 0xd00e : 0xd009, 1)) return false;
      if (b->emitted &&
          (!fetch_span(t, 0xd00f, 2) ||
           !fetch_span(t, b->set ? 0xd016 : 0xd011, 1))) return false;
      const uint16_t delay = !b->emitted ? 0xd00a : b->set ? 0xd017 : 0xd012;
      const uint16_t tail = !b->emitted ? 0xd00b : b->set ? 0xd018 : 0xd013;
      if (!fetch_span(t, delay, 1) ||
          !fetch_span(t, last ? tail : 0xd004, 1) ||
          (b->emitted && b->set && !plot_span(t, (uint8_t)b->x, y, 1))) return false;
      if (last && (!fetch_span(t, (uint16_t)(tail + 1u), 2) ||
                   !fetch_span(t, 0xcfc4, 1))) return false;
    }
    return g->bit_count == 16u;
  }
  const bool left = g->kind == kSuperFxTextUpLeft;
  if (!fetch_span(t, 0xd0aa, 5) ||
      !fetch_span(t, left ? 0xd0af : 0xd0d9, 1) || !sprite_rom_read(t) ||
      !fetch_span(t, left ? 0xd0b0 : 0xd0da, 1)) return false;
  t->rom_wait = bus_cost(t);
  if (left) {
    if (!fetch_span(t, 0xd0b1, 2) || !sprite_rom_read(t) ||
        !fetch_span(t, 0xd0b3, 4)) return false;
  } else {
    if (!fetch_span(t, 0xd0db, 9) ||
        !fetch_span(t, g->kind == kSuperFxTextUpRight ? 0xd103 : 0xd0e4, 1) ||
        !fetch_span(t, g->kind == kSuperFxTextUpRight ? 0xd104 : 0xd0e5, 2) ||
        !sprite_rom_read(t) ||
        !fetch_span(t, g->kind == kSuperFxTextUpRight ? 0xd106 : 0xd0e7,
                                         g->kind == kSuperFxTextUpRight ? 7 : 4))
      return false;
  }
  for (unsigned i = 0; i < g->bit_count; ++i) {
    const SuperFxStarFoxTextBit *b = &g->bits[i];
    const bool last = i + 1u == g->bit_count;
    if (b->mode == 0) {
      if (!fetch_span(t, 0xd0b7, 3) ||
          !fetch_span(t, b->set ? 0xd0c4 : 0xd0ba, 1) ||
          !fetch_line_count(t, b->set ? 0xd0c0 : 0xd0b0,
                                                       5u * b->repetitions)) return false;
      if (b->set) {
        if (!fetch_span(t, 0xd0ca, 2) ||
            !fetch_span(t, b->switch_normal ? 0xd0cc : 0xd0d4, 1) ||
            (b->switch_normal && !fetch_span(t, 0xd0cd, 3))) return false;
      }
      const uint16_t delay = !b->set ? 0xd0c0 : b->switch_normal ? 0xd0d0 : 0xd0d5;
      const uint16_t tail = !b->set ? 0xd0c1 : b->switch_normal ? 0xd0d1 : 0xd0d6;
      if (!fetch_span(t, delay, 1) || !fetch_span(t, last ? tail :
          b->switch_normal ? 0xd0ea : 0xd0b6, 1)) return false;
      if (last && (!fetch_span(t, (uint16_t)(tail + 1u), 2) ||
                   !fetch_span(t, 0xd07d, 1))) return false;
    } else if (b->mode == 1) {
      if (!fetch_span(t, 0xd0eb, 3) ||
          !fetch_span(t, b->set ? 0xd0f8 : 0xd0ee, 1)) return false;
      if (b->set) {
        if (!fetch_line_count(t, 0xd0f0, 5u * b->repetitions)) return false;
        for (uint32_t p = 0; p < b->repetitions; ++p)
          if (!plot_span(t, (uint8_t)(b->x + p), y, 1)) return false;
      } else if (!fetch_line_count(t, 0xd0e0, 2u * b->repetitions - 1u) ||
                 !fetch_line_count(t, 0xd0f0, 3u * b->repetitions + 1u)) return false;
      const uint16_t delay = b->set ? 0xd0fe : 0xd0f4;
      const uint16_t tail = b->set ? 0xd0ff : 0xd0f5;
      if (!fetch_span(t, delay, 1) || !fetch_span(t, last ? tail : 0xd0ea, 1)) return false;
      if (last && (!fetch_span(t, (uint16_t)(tail + 1u), b->set ? 3 : 2) ||
                   !fetch_span(t, 0xd07d, 1))) return false;
    } else {
      if (!fetch_span(t, 0xd10d, 3) ||
          !fetch_span(t, b->set ? 0xd120 : 0xd110, 1)) return false;
      if (b->set) {
        if (!fetch_line_count(t, 0xd120, 10u * b->repetitions + (b->edge ? 5u : 0u)) ||
            (b->edge && !fetch_span(t, 0xd13f, 1)))
          return false;
        for (uint32_t p = 0; p < b->repetitions; ++p)
          if (!plot_span(t, (uint8_t)(b->x + p), y, 1)) return false;
      } else if (!fetch_line_count(t, 0xd110, 5u * b->repetitions) ||
                 !fetch_span(t, 0xd116, 5) ||
                 !fetch_span(t, b->edge ? 0xd13f : 0xd11b, 1)) return false;
      if (b->edge) return true;
      const uint16_t delay = b->set ? 0xd12b : 0xd11c;
      const uint16_t tail = b->set ? 0xd12c : 0xd11d;
      if (!fetch_span(t, delay, 1) || !fetch_span(t, last ? tail : 0xd10c, 1)) return false;
      if (last && (!fetch_span(t, (uint16_t)(tail + 1u), 2) ||
                   !fetch_span(t, 0xd13f, 1))) return false;
    }
  }
  return g->bit_count == 16u;
}

bool superfx_starfox_aux_timing_text_next_row(SuperFxSemanticTiming *t,
    bool large, bool borrow, bool last) {
  if (!t || !t->valid) return false;
  if (large) {
    if (!fetch_span(t, 0xd140, 6) ||
        !fetch_span(t, borrow ? 0xd14a : 0xd146, 1)) return false;
    if (!borrow) return !last && fetch_span(t, 0xd147, 3) && fetch_span(t, 0xd060, 1);
    if (!fetch_span(t, 0xd14b, 7) ||
        !fetch_span(t, last ? 0xd156 : 0xd152, 1)) return false;
    return last ? text_pop(t, 0xd156)
                : fetch_span(t, 0xd153, 3) && fetch_span(t, 0xd060, 1);
  }
  if (!fetch_span(t, 0xd01c, 4) ||
      !fetch_span(t, borrow ? 0xd02b : 0xd020, 1)) return false;
  if (!borrow) {
    if (!fetch_span(t, 0xd021, 7) ||
        !fetch_span(t, last ? 0xd028 : 0xd01b, 1)) return false;
    return !last || (fetch_span(t, 0xd029, 2) && fetch_span(t, 0xd039, 1) &&
                     text_pop(t, 0xd039));
  }
  if (!fetch_span(t, 0xd02c, 8) ||
      !fetch_span(t, last ? 0xd038 : 0xd034, 1)) return false;
  return last ? fetch_span(t, 0xd039, 1) && text_pop(t, 0xd039)
              : fetch_span(t, 0xd035, 3) && fetch_span(t, 0xcfa7, 1);
}

#include "superfx_starfox_hud.h"

static bool particle_end(SuperFxSemanticTiming *t) {
  return fetch_span(t, 0xad91, 3) && fetch_span(t, 0xaf6c, 1);
}
static bool particle_byte_publish(SuperFxSemanticTiming *t) {
  if (!advance(t, t->ram_wait)) return false;
  t->ram_wait = bus_cost(t);
  return true;
}

bool superfx_starfox_aux_timing_particle_wrapper(SuperFxSemanticTiming *t,
    bool enabled, uint8_t kind) {
  if (!t || !t->valid || t->pbr != 1 || kind > 7u ||
      !fetch_span(t, 0xad41, 5) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xad46, 3) || !publish_word(t) ||
      !fetch_span(t, 0xad49, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xad4d, 4) || !publish_word(t) ||
      !fetch_span(t, 0xad51, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xad54, 4) || !publish_word(t) ||
      !fetch_span(t, 0xad58, 3) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xad5b, 6) || (!kind && !fetch_span(t, 0xad61, 2)) ||
      !fetch_span(t, 0xad63, 4) || !publish_word(t) ||
      !fetch_span(t, 0xad67, 4) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xad6b, 4)) return false;
  if (!enabled) return fetch_span(t, 0xad90, 1) && particle_end(t);
  /* kind0 is encoded FFFF (draw existing group only), so the second zero
   * test cannot take its skip branch. Kinds1..7 create, then show. */
  if (!fetch_span(t, 0xad6f, 11)) return false;
  return kind ? fetch_span(t, 0xad7a, 14) && fetch_span(t, 0xd198, 1)
              : fetch_span(t, 0xad88, 1);
}

bool superfx_starfox_aux_timing_particle_show(SuperFxSemanticTiming *t) {
  if (!t || !t->valid || !fetch_span(t, 0xad89, 7) ||
      !fetch_span(t, 0xd471, 1) || !fetch_span(t, 0xd472, 2) ||
      !publish_word(t) || !fetch_span(t, 0xd474, 5)) return false;
  t->por = 0;
  if (!fetch_span(t, 0xd479, 6) || !sprite_rom_read(t)) return false;
  t->rombr = 0x14;
  if (!fetch_span(t, 0xd47f, 7)) return false;
  rebase_cache(t, 0xd480);
  return true;
}

/* Whole original particle macro: first502..54F or second582..5CF. The
 * equality256 path executes its second branch and DOES project; a smaller
 * positive signed difference skips. The second call intentionally retains
 * the source's wrapped far/near decisions even for its negative old Z. */
static bool particle_projection(SuperFxSemanticTiming *t, uint16_t base,
    const SuperFxStarFoxParticleProjection *p) {
  if (p->exit > 3u || !fetch_span(t, (uint16_t)(base + 1u), 6) ||
      (p->far_clamped && !fetch_span(t, (uint16_t)(base + 7u), 3)) ||
      !fetch_span(t, (uint16_t)(base + 10u), 7)) return false;
  if ((p->depth_equal || !p->exit) &&
      !fetch_span(t, (uint16_t)(base + 17u), 3)) return false;
  if (!p->exit) return fetch_span(t, (uint16_t)(base + 20u), 4) &&
                             fetch_span(t, 0xd567, 1);
  if (!fetch_span(t, (uint16_t)(base + 24u), 9)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, (uint16_t)(base + 33u), 2) || !sprite_rom_read(t) ||
      !fetch_span(t, (uint16_t)(base + 35u), 1)) return false;
  t->rom_wait = bus_cost(t);
  if (!fetch_span(t, (uint16_t)(base + 36u), 3) || !sprite_rom_read(t) ||
      !fetch_span(t, (uint16_t)(base + 39u), 2) || !sprite_long_product(t) ||
      !fetch_span(t, (uint16_t)(base + 41u), 12)) return false;
  if (p->exit == 1u) return fetch_span(t, (uint16_t)(base + 53u), 4) &&
                                 fetch_span(t, 0xd567, 1);
  if (!fetch_span(t, (uint16_t)(base + 57u), 4) || !sprite_long_product(t) ||
      !fetch_span(t, (uint16_t)(base + 61u), 12)) return false;
  return p->exit == 2u ? fetch_span(t, (uint16_t)(base + 73u), 4) &&
                            fetch_span(t, 0xd567, 1)
                       : fetch_span(t, (uint16_t)(base + 77u), 1);
}

typedef struct ParticleLineTiming {
  SuperFxSemanticTiming *t;
  uint32_t index, count;
  bool x_major;
} ParticleLineTiming;
static bool particle_line_time(void *context, uint8_t x, uint8_t y, bool minor) {
  ParticleLineTiming *line = context;
  SuperFxSemanticTiming *t = line->t;
  const bool last = ++line->index == line->count;
  const uint16_t branch = line->x_major ? 0xd5f7 : 0xd612;
  if (!fetch_span(t, (uint16_t)(branch + 1u), 2) ||
      !fetch_span(t, (uint16_t)(branch + (minor ? 3u : 6u)), 1) ||
      !plot_span(t, x, y, 1) ||
      (minor && !fetch_span(t, (uint16_t)(branch + 4u), 3)) ||
      !fetch_span(t, (uint16_t)(branch + 7u), 4)) return false;
  return fetch_span(t, last ? (line->x_major ? 0xd602 : 0xd61d) : branch, 1);
}
static bool particle_line(SuperFxSemanticTiming *t,
    const SuperFxStarFoxParticleDraw *p) {
  const SuperFxStarFoxHudLine source = {p->first.x, p->first.y,
      p->second.x, p->second.y, p->colour};
  const bool nx = source.x1 < source.x0, ny = source.y1 < source.y0;
  const uint16_t dx = nx ? source.x0 - source.x1 : source.x1 - source.x0;
  const uint16_t dy = ny ? source.y0 - source.y1 : source.y1 - source.y0;
  ParticleLineTiming line = {t, 0, (uint32_t)(dx >= dy ? dx : dy) + 1u, dx >= dy};
  if (!fetch_span(t, 0xd5d4, 6) ||
      (nx && !fetch_span(t, 0xd5da, 5)) || !fetch_span(t, 0xd5df, 7) ||
      (ny && !fetch_span(t, 0xd5e6, 5)) || !fetch_span(t, 0xd5eb, 5) ||
      !fetch_span(t, line.x_major ? 0xd5f0 : 0xd609, 1) ||
      !fetch_span(t, line.x_major ? 0xd5f1 : 0xd60a, line.x_major ? 7 : 9) ||
      !superfx_starfox_hud_line_points(&source, particle_line_time, &line)) return false;
  return fetch_span(t, line.x_major ? 0xd603 : 0xd61e, 3) &&
      advance(t, t->ram_wait) &&
      fetch_span(t, line.x_major ? 0xd606 : 0xd621, 3) && fetch_span(t, 0xd567, 1);
}

bool superfx_starfox_aux_timing_particle_slot(SuperFxSemanticTiming *t,
    const SuperFxStarFoxParticleDraw *p, bool last) {
  if (!t || !t->valid || !p || !fetch_span(t, 0xd486, 1) ||
      !advance(t, t->ram_wait) || !fetch_span(t, 0xd487, 3) ||
      !fetch_span(t, p->match ? 0xd496 : 0xd48a, 1)) return false;
  if (p->match) {
    if (!fetch_span(t, 0xd497, 15) || !fetch_span(t, 0xd4a6, 4) ||
        !publish_word(t) || !fetch_span(t, 0xd4aa, 3) ||
        !advance(t, t->ram_wait) || !fetch_span(t, 0xd4ad, 2) ||
        !fetch_span(t, 0xd4af, 12) || !fetch_span(t, 0xd4bb, 4) ||
        !publish_word(t) || !fetch_span(t, 0xd4bf, 3) ||
        !advance(t, t->ram_wait) || !fetch_span(t, 0xd4c2, 2) ||
        !fetch_span(t, 0xd4c4, 12) || !fetch_span(t, 0xd4d0, 4) ||
        !publish_word(t) || !fetch_span(t, 0xd4d4, 3) ||
        !advance(t, t->ram_wait) || !fetch_span(t, 0xd4d7, 9) ||
        !fetch_span(t, 0xd4e0, 10) || !particle_byte_publish(t) ||
        !fetch_span(t, 0xd4ea, 5)) return false;
    if (p->gravity) {
      if (!fetch_span(t, 0xd4ef, 15) || !particle_byte_publish(t)) return false;
    } else if (!fetch_span(t, 0xd4fd, 1)) return false;
    if (!fetch_span(t, 0xd4fe, 4) ||
        !fetch_span(t, p->behind ? 0xd567 : 0xd502, 1)) return false;
    if (!p->behind) {
      if (!particle_projection(t, 0xd502, &p->first)) return false;
      if (p->first.exit == 3u) {
        if (!fetch_span(t, 0xd550, 16) ||
            !fetch_span(t, p->line ? 0xd56e : 0xd560, 1)) return false;
        t->colr = p->colour;
        if (!p->line) {
          if (!fetch_span(t, 0xd561, 1) || !plot_span(t, p->first.x, p->first.y, 1) ||
              !fetch_span(t, 0xd562, 1) || !plot_span(t, p->first.x + 1u, p->first.y, 1) ||
              !fetch_span(t, 0xd563, 3) || !fetch_span(t, 0xd566, 1) ||
              !plot_span(t, p->first.x, (uint8_t)(p->first.y + 1u), 1) ||
              !fetch_span(t, 0xd567, 1) ||
              !plot_span(t, p->first.x + 1u, (uint8_t)(p->first.y + 1u), 1)) return false;
        } else {
          if (!fetch_span(t, 0xd56f, 17) ||
              !fetch_span(t, p->old_nonnegative ? 0xd567 : 0xd580, 1)) return false;
          if (!p->old_nonnegative) {
            if (!fetch_span(t, 0xd581, 2) ||
                !particle_projection(t, 0xd582, &p->second)) return false;
            if (p->second.exit == 3u &&
                (!fetch_span(t, 0xd5d0, 4) || !publish_word(t) ||
                 !particle_line(t, p))) return false;
          }
        }
      }
    }
    if (!fetch_span(t, 0xd568, 6) || !fetch_span(t, 0xd48a, 1)) return false;
  }
  if (!fetch_span(t, 0xd48b, 6) || !fetch_span(t, last ? 0xd491 : 0xd485, 1))
    return false;
  return !last || (fetch_span(t, 0xd492, 4) && advance(t, t->ram_wait) &&
                   fetch_span(t, 0xad90, 1) && particle_end(t));
}

#include "superfx_starfox_particle_create_timing.inc"
