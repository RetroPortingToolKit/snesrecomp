#include "presentation_history.h"
#include <stdlib.h>
#include <string.h>
#if SNESRECOMP_DEBUG_RINGS
enum { kHistoryFrames = 120 };
static uint8_t *s_pixels;
static size_t s_bytes;
static unsigned s_capacity, s_count, s_head, s_age;
static int s_width, s_height, s_frozen, s_step;
void SnesPresentationHistoryClear(void) {
  free(s_pixels); s_pixels = NULL; s_bytes = 0;
  s_capacity = s_count = s_head = s_age = 0;
  s_width = s_height = s_frozen = s_step = 0;
}
void SnesPresentationHistoryRecord(const uint8_t *pixels, size_t pitch, int width, int height) {
  if (!pixels || width <= 0 || height <= 0 || width > 16384 || height > 16384 || pitch < (size_t)width * 4) return;
  size_t bytes = (size_t)width * height * 4;
  unsigned capacity = (unsigned)((128u * 1024u * 1024u) / bytes);
  if (capacity > kHistoryFrames) capacity = kHistoryFrames;
  if (!capacity) return;
  if (s_bytes != bytes || s_width != width || s_height != height) {
    uint8_t *p = realloc(s_pixels, bytes * capacity);
    if (!p) return;
    s_pixels = p; s_bytes = bytes; s_capacity = capacity;
    s_width = width; s_height = height; s_count = s_head = s_age = 0;
  }
  uint8_t *out = s_pixels + s_head * bytes;
  for (int y=0; y<height; ++y) memcpy(out+(size_t)y*width*4, pixels+(size_t)y*pitch, (size_t)width*4);
  s_head = (s_head + 1) % s_capacity;
  if (s_count < s_capacity) ++s_count;
  s_age = 0;
}
void SnesPresentationHistoryToggle(void) { s_frozen = !s_frozen; s_step = 0; s_age = 0; }
void SnesPresentationHistoryBack(void) {
  s_frozen = 1;
  if (s_age + 1 < s_count) ++s_age;
}
void SnesPresentationHistoryForward(void) {
  if (!s_frozen) return;
  if (s_age) --s_age; else s_step = 1;
}
int SnesPresentationHistoryHold(void) {
  if (!s_frozen || !s_count) return 0;
  if (s_step) { s_step = 0; return 0; }
  return 1;
}
const uint8_t *SnesPresentationHistoryPicture(int *width, int *height) {
  if (!s_count) return NULL;
  *width = s_width; *height = s_height;
  return s_pixels + ((s_head + s_capacity - 1 - s_age) % s_capacity) * s_bytes;
}
#else
void SnesPresentationHistoryClear(void) {}
void SnesPresentationHistoryRecord(const uint8_t *p,size_t stride,int w,int h) { (void)p;(void)stride;(void)w;(void)h; }
void SnesPresentationHistoryToggle(void) {}
void SnesPresentationHistoryBack(void) {}
void SnesPresentationHistoryForward(void) {}
int SnesPresentationHistoryHold(void) { return 0; }
const uint8_t *SnesPresentationHistoryPicture(int *w,int *h) { (void)w;(void)h;return NULL; }
#endif
