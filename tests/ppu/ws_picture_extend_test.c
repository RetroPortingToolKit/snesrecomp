/* Side art made from a finite picture's own tiles (ws_picture_extend.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ppu.h"
#include "ws_picture_extend.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

enum { kCols = 32, kRows = 20, kSide = 9 };

/* A wall that falls 2 tiles every 4 columns over a floor with a 4x2 pattern:
 * tile 1..8 floor, 16.. wall by its phase, 40 sky. Defined for every column,
 * so the right answer past the edges is known. */
static int World(int col, int row) {
  const int c = col + 4096;
  const int top = (c >> 2) * 2 - 2048 + (c & 3) / 2;
  const int depth = row - top - 4;
  if (depth < 0) return 40;
  if (depth < 4) return 16 + depth * 4 + (c & 3);
  return 1 + (c & 3) + ((row - (c >> 2) * 2) & 1) * 4;
}

static void Fill(Ppu *ppu) {
  uint32_t r = 12345;
  for (int i = 1; i < 64 * 16; i++) {
    r = r * 1103515245u + 12345u;
    ppu->vram[i + 16] = (uint16_t)(r >> 13);
  }
  for (int i = 0; i < 256; i++) {
    r = r * 1103515245u + 12345u;
    ppu->cgram[i] = (uint16_t)(r >> 16 & 0x7fff);
  }
  ppu->bgXsc[0] = 0x51;           /* 64 columns wide at $5000 */
  ppu->bgmode = 1;
  for (int y = 0; y < kRows; y++)
    for (int x = 0; x < kCols; x++)
      ppu->vram[0x5400 + y * 32 + x] = (uint16_t)(World(x, y) | 0x2400);
}

/* The wide method (kWsPictureWide), on a picture of its own: a wall top that
 * climbs a row every 2 columns to the left over even brick rows. Past the left
 * edge it soon leaves the picture's height, and only bricks go on. */
enum { kWideSide = 28 };

static void Brick(uint8_t *rgb, uint16_t *entries, bool flip) {
  for (int y = 0; y < kRows; y++)
    for (int x = 0; x < kCols; x++) {
      const int at = flip ? kCols - 1 - x : x;
      const int depth = y - at / 2 - 2;            /* below 0: sky */
      const int kind = depth < 0 ? 0 : depth == 0 ? 1 + (at & 1) : 3;
      entries[y * kCols + x] = (uint16_t)kind;
      for (int py = 0; py < 8; py++)
        for (int px = 0; px < 8; px++) {
          const int tx = flip ? 7 - px : px;
          const uint8_t v = kind == 0 ? 20 : kind == 3 ? 90 : (uint8_t)(150 + 8 * tx + kind * 20);
          memset(rgb + ((size_t)(y * 8 + py) * kCols * 8 + x * 8 + px) * 3, v, 3);
        }
    }
}

static void WideMethod(void) {
  static uint8_t rgb[kRows * kCols * 192], flipped[kRows * kCols * 192];
  static uint16_t entries[kRows * kCols], flipped_entries[kRows * kCols];
  static WsPictureExtension plain, null_options, wide, mirrored;
  Brick(rgb, entries, false);
  Brick(flipped, flipped_entries, true);
  /* No options: the first method, unchanged. */
  CHECK(WsPictureExtend(entries, rgb, kCols, kRows, kWideSide, &plain));
  CHECK(WsPictureExtendWith(entries, rgb, kCols, kRows, kWideSide, NULL, &null_options));
  CHECK(!memcmp(&plain, &null_options, sizeof(plain)));
  CHECK(WsPictureExtendWith(entries, rgb, kCols, kRows, kWideSide, &kWsPictureWide, &wide));
  /* The wall top reaches the top row 4 columns out; bricks fill the rest. */
  for (int y = 0; y < kRows; y++)
    for (int x = 0; x < kWideSide - 6; x++)
      CHECK(wide.left[y * kWideSide + x] == 3);
  CHECK(wide.score[0] < 1.0f);
  /* A mirrored picture gets mirrored sides. */
  CHECK(WsPictureExtendWith(flipped_entries, flipped, kCols, kRows, kWideSide,
                            &kWsPictureWide, &mirrored));
  for (int y = 0; y < kRows; y++)
    for (int x = 0; x < kWideSide; x++) {
      CHECK(mirrored.right[y * kWideSide + x] == wide.left[y * kWideSide + kWideSide - 1 - x]);
      CHECK(mirrored.left[y * kWideSide + x] == wide.right[y * kWideSide + kWideSide - 1 - x]);
    }
}

int main(void) {
  Ppu *ppu = (Ppu *)calloc(1, sizeof(*ppu));
  static WsPictureExtension e, again;
  CHECK(ppu);
  Fill(ppu);

  /* The slanted wall and the floor carry on exactly. */
  CHECK(WsPictureExtendLayer(ppu, 0, 4, 32, 0, kCols, kRows, kSide, &e));
  CHECK(e.side == kSide && e.cols == kCols && e.rows == kRows);
  int wrong = 0;
  for (int y = 0; y < kRows; y++)
    for (int x = -kSide; x < kCols + kSide; x++) {
      uint16_t entry = 0;
      const bool got = WsPictureExtensionEntry(&e, x, y, &entry);
      CHECK(got == (x < 0 || x >= kCols));
      if (got) wrong += entry != (World(x, y) | 0x2400);
    }
  CHECK(wrong == 0);
  CHECK(e.score[0] < 0.01f && e.score[1] < 0.01f);

  /* Same input, same output; and the guest's state is untouched. */
  Ppu *copy = (Ppu *)malloc(sizeof(*copy));
  CHECK(copy);
  memcpy(copy, ppu, sizeof(*copy));
  CHECK(WsPictureExtendLayer(ppu, 0, 4, 32, 0, kCols, kRows, kSide, &again));
  CHECK(!memcmp(&e, &again, sizeof(e)) && !memcmp(copy, ppu, sizeof(*copy)));

  /* The key follows entries and tiles, not the palette. */
  const uint64_t key = WsPictureLayerKey(ppu, 0, 4, 32, 0, kCols, kRows);
  CHECK(key != 0);
  ppu->cgram[37] ^= 0x1f;
  CHECK(WsPictureLayerKey(ppu, 0, 4, 32, 0, kCols, kRows) == key);
  ppu->vram[0x5400 + 33] ^= 0x4000;
  CHECK(WsPictureLayerKey(ppu, 0, 4, 32, 0, kCols, kRows) != key);
  ppu->vram[0x5400 + 33] ^= 0x4000;
  ppu->vram[16 * 40 + 3] ^= 1;
  CHECK(WsPictureLayerKey(ppu, 0, 4, 32, 0, kCols, kRows) != key);

  /* A right side nothing in the picture continues scores worse. */
  for (int y = 0; y < kRows; y++) ppu->vram[0x5400 + y * 32 + 31] = (uint16_t)(44 + y);
  CHECK(WsPictureExtendLayer(ppu, 0, 4, 32, 0, kCols, kRows, kSide, &again));
  CHECK(again.score[1] > again.score[0] + 5);

  /* Refusals: colours not loaded, sizes out of range. */
  memset(ppu->cgram, 0, sizeof(ppu->cgram));
  CHECK(!WsPictureExtendLayer(ppu, 0, 4, 32, 0, kCols, kRows, kSide, &e) && e.side == 0);
  uint16_t entry;
  CHECK(!WsPictureExtensionEntry(&e, -1, 0, &entry));
  CHECK(!WsPictureExtendLayer(copy, 0, 4, 32, 0, kCols, kRows, kWsPictureMaxSide + 1, &e));
  CHECK(!WsPictureExtendLayer(copy, 0, 3, 32, 0, kCols, kRows, kSide, &e));
  CHECK(!WsPictureExtendLayer(copy, 0, 4, 32, 0, 1, kRows, kSide, &e));
  /* Extremes run: largest picture, and a single row. */
  CHECK(WsPictureExtendLayer(copy, 0, 4, 0, 0, 64, 32, kWsPictureMaxSide, &e));
  CHECK(kWsPictureMaxSide * 8 >= kPpuMaxFrameExtra + 16);
  CHECK(WsPictureExtendLayer(copy, 0, 4, 32, 6, kCols, 1, kSide, &e));

  /* Touch-up file: round trip, one edit, a wider side, wrong picture, damage. */
  const char *path = "ws_picture_touch_up.txt";
  CHECK(WsPictureExtendLayer(copy, 0, 4, 32, 0, kCols, kRows, kSide, &e));
  CHECK(WsPictureExtensionSave(&e, 77, path));
  again = e;
  CHECK(!WsPictureExtensionTouchUp(&again, 78, path) && !memcmp(&again, &e, sizeof(e)));
  CHECK(WsPictureExtensionTouchUp(&again, 77, path));
  CHECK(!memcmp(again.left, e.left, sizeof(e.left)) && !memcmp(again.right, e.right, sizeof(e.right)));
  FILE *f = fopen(path, "w");
  CHECK(f);
  fprintf(f, "ws-picture 1 %016x %d %d 2\n", 77, kCols, kRows);
  for (int y = 0; y < kRows; y++) fputs(y == 3 ? ".... 1234 | abcd ....\n" : ".... .... | .... ....\n", f);
  fclose(f);
  again = e;
  CHECK(WsPictureExtensionTouchUp(&again, 77, path) && again.side == kSide && again.score[0] == 0);
  CHECK(again.left[3 * kSide + kSide - 1] == 0x1234 && again.right[3 * kSide] == 0xabcd);
  again.left[3 * kSide + kSide - 1] = e.left[3 * kSide + kSide - 1];
  again.right[3 * kSide] = e.right[3 * kSide];
  CHECK(!memcmp(again.left, e.left, sizeof(e.left)) && !memcmp(again.right, e.right, sizeof(e.right)));
  f = fopen(path, "w");
  CHECK(f);
  fprintf(f, "ws-picture 1 %016x %d %d 2\n1111 2222 | 33", 77, kCols, kRows);
  fclose(f);
  again = e;
  CHECK(!WsPictureExtensionTouchUp(&again, 77, path) && !memcmp(&again, &e, sizeof(e)));
  remove(path);
  CHECK(!WsPictureExtensionTouchUp(&again, 77, path));
  free(copy);
  free(ppu);
  WideMethod();
  puts("ws_picture_extend_test: ok");
  return 0;
}
