/* Blurred borders (runner/src/desktop/blur_borders.h): the 16x12 blur of a
 * frame, and its stretched copy for the SDL presenter. Reads stay inside the
 * frame, whatever its size and pitch; the picture's colours land on their own
 * side; the result is darkened and opaque. */
#include "desktop/blur_borders.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned channel(uint32_t p, int shift) { return p >> shift & 255u; }

int main(void) {
  static const int sizes[][2] = {{256, 224}, {512, 239}, {398, 224}, {2048, 240}, {16, 12}, {7, 5}, {1, 1}};
  for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
    const int w = sizes[i][0], h = sizes[i][1], stride = w + 3;
    uint32_t *frame = malloc((size_t)stride * (size_t)h * 4u);   /* exact: a read past it is caught by a sanitizer */
    assert(frame);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < stride; ++x)
        frame[y * stride + x] = x >= w ? 0x00FFFFFFu : x < w / 2 ? 0x00C80000u : 0x000000C8u;
    uint32_t blur[kBlurH][kBlurW];
    SnesBlurBorders_Compute(frame, stride, w, h, blur);
    static uint32_t big[128 * 96];
    SnesBlurBorders_Upsample(blur, big, 128, 96);
    for (int y = 0; y < kBlurH; ++y)
      for (int x = 0; x < kBlurW; ++x) {
        assert(channel(blur[y][x], 24) == 255 && channel(blur[y][x], 8) == 0);   /* no padding pixel read */
        assert(channel(blur[y][x], 16) <= 110 && channel(blur[y][x], 0) <= 110);  /* 200 x 0.55 */
      }
    if (w >= kBlurW && h >= kBlurH) {
      assert(channel(blur[6][0], 16) >= 109 && channel(blur[6][0], 0) == 0);
      assert(channel(blur[6][15], 0) >= 109 && channel(blur[6][15], 16) == 0);
      assert(big[0] == blur[0][0] && big[128 * 96 - 1] == blur[kBlurH - 1][kBlurW - 1]);
      for (int x = 1; x < 128; ++x)   /* one smooth sweep from red to blue */
        assert(channel(big[x], 16) <= channel(big[x - 1], 16) && channel(big[x], 0) >= channel(big[x - 1], 0));
    }
    free(frame);
  }
  puts("blurred borders: colours, bounds and stretch PASS");
  return 0;
}
