#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Structural tile patterns are title data. The matcher knows only equality,
 * flip bits and masked inequality, not doors, rooms or ROM addresses. */
typedef struct SnesTileEquality { uint8_t left, right; uint16_t xor_bits; } SnesTileEquality;
typedef struct SnesTileDifference { uint8_t left, right; uint16_t mask; } SnesTileDifference;
typedef struct SnesTilePattern {
  uint8_t columns, rows, equal_count, different_count;
  const SnesTileEquality *equal;
  const SnesTileDifference *different;
} SnesTilePattern;
static inline bool SnesTilePatternMatch(const SnesTilePattern *pattern,
                                       const uint16_t *words) {
  if (!pattern || !words || !pattern->columns || !pattern->rows) return false;
  unsigned count = pattern->columns * pattern->rows;
  for (unsigned i = 0; i < pattern->equal_count; ++i) {
    const SnesTileEquality *rule = &pattern->equal[i];
    if (rule->left >= count || rule->right >= count ||
        words[rule->left] != (uint16_t)(words[rule->right] ^ rule->xor_bits)) return false;
  }
  for (unsigned i = 0; i < pattern->different_count; ++i) {
    const SnesTileDifference *rule = &pattern->different[i];
    if (rule->left >= count || rule->right >= count ||
        (words[rule->left] & rule->mask) == (words[rule->right] & rule->mask)) return false;
  }
  return true;
}
