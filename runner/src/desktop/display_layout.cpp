/* display_layout.cpp - the host's output geometry, from recomp-presentation-
 * core (retro_presentation/layout.hpp). Every SNES presenter (SDL renderer,
 * OpenGL, title viewport hooks, split local views) places its picture through
 * SnesDisplayLayout_Place; the engine only supplies the logical size, which
 * carries the selected pixel aspect, and chooses adaptive or integer fit. */
#include "display_layout.h"

#include <retro_presentation/layout.hpp>

extern "C" SnesDisplayViewport SnesDisplayLayout_Place(int drawable_width,
    int drawable_height, int logical_width, int logical_height,
    bool integer_scale) {
  const retro::presentation::PresentationLayout layout = integer_scale
      ? retro::presentation::compute_integer_presentation_layout(
            drawable_width, drawable_height, logical_width, logical_height)
      : retro::presentation::compute_adaptive_presentation_layout(
            drawable_width, drawable_height, logical_width, logical_height);
  return SnesDisplayViewport{layout.x, layout.y, layout.width, layout.height};
}
