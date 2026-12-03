#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct SnesDesktopPresentSurface {
  const uint32_t *pixels;
  size_t pitch;
  int width, height;
} SnesDesktopPresentSurface;
typedef struct SnesViewRect { int x, y, width, height; } SnesViewRect;
typedef struct SnesSurfaceView {
  SnesDesktopPresentSurface surface;
  SnesViewRect source, destination;
} SnesSurfaceView;
/* Ordered opaque views, with black outside their rectangles. No guest state. */
const uint32_t *SnesFrameViewsCompose(int width, int height,
    const SnesSurfaceView *views, unsigned count);
void SnesFrameViewsReset(void);

typedef struct SnesSecondaryView {
  const char *title;
  int initial_width, initial_height;
  SnesSurfaceView view;
} SnesSecondaryView;
/* Called first with drawable size 0 to query whether a window is wanted, then
 * with its real drawable size. A zero result removes that view. */
typedef int SnesSecondaryViewCallback(const uint8_t *field, int width, int height,
    unsigned index, int drawable_width, int drawable_height, SnesSecondaryView *out);
