#pragma once

#include <stdbool.h>

/* A destination rectangle in drawable pixels. */
typedef struct SnesDisplayViewport {
  int x;
  int y;
  int width;
  int height;
} SnesDisplayViewport;

#ifdef __cplusplus
extern "C" {
#endif
/* Output geometry from recomp-presentation-core (display_layout.cpp): place a
 * logical_width x logical_height picture, centred, in a drawable. Adaptive fit
 * keeps the exact logical aspect, rounded to physical pixels; integer fit
 * snaps to whole multiples and falls back to a proportional downscale when
 * the drawable is smaller than one multiple. Zero-sized on invalid input. */
SnesDisplayViewport SnesDisplayLayout_Place(int drawable_width,
    int drawable_height, int logical_width, int logical_height,
    bool integer_scale);
#ifdef __cplusplus
}
#endif
