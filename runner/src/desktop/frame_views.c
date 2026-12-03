#include "frame_views.h"
#include <stdlib.h>
#include <string.h>

static uint32_t *s_canvas;
static size_t s_capacity;
const uint32_t *SnesFrameViewsCompose(int width, int height,
    const SnesSurfaceView *views, unsigned count) {
  if (width <= 0 || height <= 0 || width > 16384 || height > 16384 ||
      (count && !views)) return NULL;
  size_t pixels = (size_t)width * height;
  if (pixels > s_capacity) {
    uint32_t *canvas = realloc(s_canvas, pixels * sizeof(*canvas));
    if (!canvas) return NULL;
    s_canvas = canvas; s_capacity = pixels;
  }
  memset(s_canvas, 0, pixels * sizeof(*s_canvas));
  for (unsigned i = 0; i < count; ++i) {
    const SnesSurfaceView *view = &views[i];
    SnesViewRect src = view->source, dst = view->destination;
    if (!view->surface.pixels || src.width <= 0 || src.height <= 0 ||
        dst.width <= 0 || dst.height <= 0 || view->surface.width <= 0 ||
        view->surface.height <= 0 || view->surface.pitch < (size_t)view->surface.width * 4)
      return NULL;
    for (int y = 0; y < height; ++y) {
      if ((int64_t)y < dst.y || (int64_t)y >= (int64_t)dst.y + dst.height) continue;
      int64_t sy = src.y + ((int64_t)y - dst.y) * src.height / dst.height;
      if (sy < 0 || sy >= view->surface.height) continue;
      const uint32_t *row = (const uint32_t *)((const uint8_t *)view->surface.pixels +
          (size_t)sy * view->surface.pitch);
      for (int x = 0; x < width; ++x) {
        if ((int64_t)x < dst.x || (int64_t)x >= (int64_t)dst.x + dst.width) continue;
        int64_t sx = src.x + ((int64_t)x - dst.x) * src.width / dst.width;
        if (sx >= 0 && sx < view->surface.width) s_canvas[(size_t)y * width + x] = row[sx];
      }
    }
  }
  return s_canvas;
}
void SnesFrameViewsReset(void) { free(s_canvas); s_canvas = NULL; s_capacity = 0; }
