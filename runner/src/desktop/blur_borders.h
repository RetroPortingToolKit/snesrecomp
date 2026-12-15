/* Blurred borders, shared by the OpenGL presenter (opengl.c) and the SDL
 * renderer one (host_main.c: Direct3D, Metal, software): the bars beside
 * (or above) the picture show the frame itself, shrunk to a few pixels,
 * softened and darkened, then stretched over the whole window, so they take
 * the scene's colours the way some console re-releases do. Drawn first; the
 * picture goes on top. */
#ifndef SNESRECOMP_BLUR_BORDERS_H
#define SNESRECOMP_BLUR_BORDERS_H

#include <stddef.h>
#include <stdint.h>

enum { kBlurW = 16, kBlurH = 12 };

/* src: XRGB8888 pixels, stride_px pixels per row. */
static inline void SnesBlurBorders_Compute(const uint32_t *src, int stride_px, int w, int h,
                                           uint32_t out[kBlurH][kBlurW]) {
  float acc[kBlurH][kBlurW][3];
  for (int by = 0; by < kBlurH; by++)
    for (int bx = 0; bx < kBlurW; bx++) {
      const int x0 = bx * w / kBlurW, x1 = (bx + 1) * w / kBlurW;
      const int y0 = by * h / kBlurH, y1 = (by + 1) * h / kBlurH;
      unsigned r = 0, g = 0, b = 0, n = 0;
      for (int y = y0; y < y1; y += 2)
        for (int x = x0; x < x1; x += 2) {
          const uint32_t p = src[(size_t)y * (size_t)stride_px + (size_t)x];
          r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255; n++;
        }
      if (!n) n = 1;
      acc[by][bx][0] = (float)r / n; acc[by][bx][1] = (float)g / n; acc[by][bx][2] = (float)b / n;
    }
  for (int by = 0; by < kBlurH; by++)
    for (int bx = 0; bx < kBlurW; bx++) {
      float s[3] = {0, 0, 0}, wsum = 0;
      for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) {
          const int yy = by + dy < 0 ? 0 : by + dy >= kBlurH ? kBlurH - 1 : by + dy;
          const int xx = bx + dx < 0 ? 0 : bx + dx >= kBlurW ? kBlurW - 1 : bx + dx;
          const float k = (dx ? 1.0f : 2.0f) * (dy ? 1.0f : 2.0f);
          for (int c = 0; c < 3; c++) s[c] += acc[yy][xx][c] * k;
          wsum += k;
        }
      const float dim = 0.55f / wsum;
      out[by][bx] = 0xFF000000u | (uint32_t)(s[0] * dim) << 16 | (uint32_t)(s[1] * dim) << 8 | (uint32_t)(s[2] * dim);
    }
}

/* The 16x12 blur stretched to ow x oh on the CPU with bilinear filtering
 * (texel centres, clamped edges, like GL_LINEAR + CLAMP_TO_EDGE). SDL's
 * software renderer only scales nearest, so the SDL presenter uploads this
 * larger copy: smooth under linear filtering, and only gently stepped
 * without it. */
static inline void SnesBlurBorders_Upsample(const uint32_t in[kBlurH][kBlurW], uint32_t *out, int ow, int oh) {
  for (int y = 0; y < oh; y++) {
    float fy = ((float)y + 0.5f) * kBlurH / oh - 0.5f;
    if (fy < 0) fy = 0;
    if (fy > kBlurH - 1) fy = (float)(kBlurH - 1);
    const int y0 = (int)fy, y1 = y0 + 1 < kBlurH ? y0 + 1 : y0;
    const float ty = fy - (float)y0;
    for (int x = 0; x < ow; x++) {
      float fx = ((float)x + 0.5f) * kBlurW / ow - 0.5f;
      if (fx < 0) fx = 0;
      if (fx > kBlurW - 1) fx = (float)(kBlurW - 1);
      const int x0 = (int)fx, x1 = x0 + 1 < kBlurW ? x0 + 1 : x0;
      const float tx = fx - (float)x0;
      uint32_t px = 0xFF000000u;
      for (int sh = 0; sh <= 16; sh += 8) {
        const float a = (float)(in[y0][x0] >> sh & 255), b = (float)(in[y0][x1] >> sh & 255);
        const float c = (float)(in[y1][x0] >> sh & 255), d = (float)(in[y1][x1] >> sh & 255);
        const float top = a + (b - a) * tx, bot = c + (d - c) * tx;
        px |= (uint32_t)(top + (bot - top) * ty + 0.5f) << sh;
      }
      out[(size_t)y * (size_t)ow + (size_t)x] = px;
    }
  }
}

#endif
