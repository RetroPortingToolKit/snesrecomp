#include "ws_region.h"

#include <stdlib.h>
#include <string.h>

struct WsRegion {
  int width, height;
  bool built;
  uint32_t scene;
  uint64_t seeds; /* hash of the filled cells on screen */
  uint8_t *in;
  int *stack;
};

WsRegion *WsRegionCreate(int width, int height) {
  if (width <= 0 || height <= 0 || width > 0x4000000 / height) return NULL;
  WsRegion *r = (WsRegion *)calloc(1, sizeof(*r));
  if (!r) return NULL;
  const size_t cells = (size_t)width * (size_t)height;
  r->width = width;
  r->height = height;
  r->in = (uint8_t *)malloc(cells);
  r->stack = (int *)malloc(cells * sizeof(int)); /* a cell is pushed once */
  if (!r->in || !r->stack) {
    WsRegionDestroy(r);
    return NULL;
  }
  return r;
}

void WsRegionDestroy(WsRegion *r) {
  if (!r) return;
  free(r->in);
  free(r->stack);
  free(r);
}

bool WsRegionUpdate(WsRegion *r, uint32_t scene, int x0, int y0, int x1,
                    int y1, WsRegionFilled filled, void *context) {
  if (!r || !filled) return false;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= r->width) x1 = r->width - 1;
  if (y1 >= r->height) y1 = r->height - 1;
  uint64_t seeds = UINT64_C(0xcbf29ce484222325);
  for (int y = y0; y <= y1; y++)
    for (int x = x0; x <= x1; x++)
      if (filled(context, x, y))
        seeds = (seeds ^ (uint64_t)(y * r->width + x)) * UINT64_C(0x100000001b3);
  if (r->built && r->scene == scene && r->seeds == seeds) return false;
  r->built = true;
  r->scene = scene;
  r->seeds = seeds;
  memset(r->in, 0, (size_t)r->width * (size_t)r->height);
  int n = 0;
  for (int y = y0; y <= y1; y++)
    for (int x = x0; x <= x1; x++)
      if (filled(context, x, y)) {
        r->in[y * r->width + x] = 1;
        r->stack[n++] = y * r->width + x;
      }
  while (n) {
    const int at = r->stack[--n], cx = at % r->width, cy = at / r->width;
    for (int y = cy - 1; y <= cy + 1; y++)
      for (int x = cx - 1; x <= cx + 1; x++) {
        if (x < 0 || y < 0 || x >= r->width || y >= r->height) continue;
        const int i = y * r->width + x;
        if (r->in[i] || !filled(context, x, y)) continue;
        r->in[i] = 1;
        r->stack[n++] = i;
      }
  }
  return true;
}

bool WsRegionHas(const WsRegion *r, int x, int y) {
  return r && r->built && x >= 0 && y >= 0 && x < r->width && y < r->height &&
         r->in[y * r->width + x];
}
