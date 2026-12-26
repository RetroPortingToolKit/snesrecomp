#pragma once

/* Colour math of the sub-screen dot in hi-res (modes 5/6, pseudo hi-res).
 *
 * The PPU has one colour-math unit and outputs a column's sub dot before its
 * main dot. The sub dot is therefore clipped and blended by what the PREVIOUS
 * column's main dot decided: its layer's CGADSUB bit, its colour window, and
 * whether that column's sub screen was empty. With the sub screen as operand,
 * the sub dot is blended with that previous main dot, before its own math. A
 * scene that averages the two screens thus shows the same average in both
 * dots instead of vertical stripes.
 *
 * The first column of a line has no previous one and its hardware value is
 * not known; callers pass that column's own main dot. */

#include <stdbool.h>
#include <stdint.h>

#include "ppu.h"

typedef struct PpuHiresDot {
  uint16_t color; /* main screen, BGR15, before clip and math */
  bool clip, math, blend_sub, half;
} PpuHiresDot;

/* What a column's main dot decides. sub_empty: only the backdrop is there. */
static inline PpuHiresDot PpuHiresMainDot(const Ppu *ppu, uint16_t color,
                                          bool clip, bool math,
                                          bool sub_empty) {
  const bool fell_back = PPU_addSubscreen(ppu) && sub_empty;
  PpuHiresDot dot;
  dot.color = color;
  dot.clip = clip;
  dot.math = math;
  dot.blend_sub = PPU_addSubscreen(ppu) && !sub_empty;
  dot.half = PPU_halfColor(ppu) && !clip && !fell_back;
  return dot;
}

/* The sub dot (BGR15) that follows main dot `prev`. */
static inline uint16_t PpuHiresSubDot(const Ppu *ppu, const PpuHiresDot *prev,
                                      uint16_t sub) {
  if (prev->clip) sub = 0;
  if (!prev->math) return sub & 0x7fff;
  const uint16_t other = prev->blend_sub ? prev->color : ppu->fixedColor;
  unsigned out = 0;
  for (unsigned shift = 0; shift < 15; shift += 5) {
    const int a = (sub >> shift) & 31, b = (other >> shift) & 31;
    int v = PPU_subtractColor(ppu) ? a - b : a + b;
    if (v < 0) v = 0;
    if (prev->half) v >>= 1;
    if (v > 31) v = 31;
    out |= (unsigned)v << shift;
  }
  return (uint16_t)out;
}
