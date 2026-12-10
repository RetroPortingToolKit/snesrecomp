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
