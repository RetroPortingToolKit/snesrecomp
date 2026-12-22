#include "ws_picture_extend.h"

#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ppu.h"

/* Each side is solved as the picture's right side; the left one looks at the
 * picture through a mirror (Cell below). "Cell" = row * cols + column. */
enum { kMaxLabels = 96, kSweeps = 6, kBothWaysSweeps = 14, kTileBytes = 192 };
static const float kNoSource = 400.0f; /* a step that leaves the picture */
static const float kUnknown = 25.0f;   /* a join the picture has no example of */

const WsPictureOptions kWsPictureWide = {
  .hold_edge_rows = true, .hold_cost = 3.0f, .touching = true,
  .touching_cost = 9.0f, .hard_cut = .08f, .lift = .6f, .both_ways = true,
};

typedef struct Solver {
  WsPictureOptions opt;
  int cols, rows, side, unique;
  bool mirror;
  uint16_t *tile_of;  /* cell -> unique tile; mirrored columns when mirror */
  float *distance;    /* unique x unique: rms colour difference */
  float *seen;        /* the same in lifted colours (== distance without) */
  float *touch[2];    /* unique x unique: touching pixels, across and down */
  int labels;
  int8_t dx[kMaxLabels], dy[kMaxLabels];
  int16_t *source;    /* [column][row][label] -> cell or -1 */
  uint8_t column[kWsPictureMaxRows * kWsPictureMaxCols]; /* of a cell */
  uint8_t label[kWsPictureMaxSide][kWsPictureMaxRows];
} Solver;

static size_t Pair(const Solver *s, int a, int b) {
  return (size_t)s->tile_of[a] * s->unique + s->tile_of[b];
}

static float Distance(const Solver *s, int a, int b) {
  return s->distance[Pair(s, a, b)];
}

static float Seen(const Solver *s, int a, int b) { return s->seen[Pair(s, a, b)]; }

/* How far the pixels differ where b touches a, beside or below it. */
static float Touching(const Solver *s, int a, int b, bool down) {
  return s->mirror && !down ? s->touch[0][Pair(s, b, a)] : s->touch[down][Pair(s, a, b)];
}

/* What putting b next to a costs: how far b is from the cell that follows a in
 * the picture, and a from the one before b. The better of the two dominates. */
static float Join(const Solver *s, int a, int b, int step, bool a_has_next,
                  bool b_has_previous) {
  if (a < 0 || b < 0) return kUnknown * 1.5f;
  if (s->opt.touching) {
    /* The best of three: as the picture goes on after a, as it comes before b,
     * or two tiles whose touching pixels match. */
    float v = s->opt.touching_cost + Touching(s, a, b, step != 1);
    if (a_has_next) v = fminf(v, Seen(s, a + step, b));
    if (b_has_previous) v = fminf(v, Seen(s, a, b - step));
    return v + v * v * s->opt.hard_cut;
  }
  const float next = a_has_next ? Seen(s, a + step, b) : kUnknown;
  const float previous = b_has_previous ? Seen(s, a, b - step) : kUnknown;
  return next < previous ? next + .5f * previous : previous + .5f * next;
}

/* What the eye sees of a join, for the score: the better comparison alone. A
 * cell at the picture's own edge has only one, and that is no fault. */
static float Visible(const Solver *s, int a, int b, int step, bool a_has_next,
                     bool b_has_previous) {
  if (a < 0 || b < 0) return kUnknown;
  if (s->opt.touching) {
    float v = Touching(s, a, b, step != 1);
    if (a_has_next) v = fminf(v, Seen(s, a + step, b));
    if (b_has_previous) v = fminf(v, Seen(s, a, b - step));
    return v;
  }
  if (!(a_has_next || b_has_previous)) return kUnknown;
  const float next = a_has_next ? Distance(s, a + step, b) : FLT_MAX;
  const float previous = b_has_previous ? Distance(s, a, b - step) : FLT_MAX;
  return next < previous ? next : previous;
}

static float JoinAcross(const Solver *s, int a, int b) {
  return Join(s, a, b, 1, a >= 0 && s->column[a] < s->cols - 1,
              b >= 0 && s->column[b] > 0);
}

static float JoinDown(const Solver *s, int a, int b) {
  return Join(s, a, b, s->cols, a >= 0 && a < (s->rows - 1) * s->cols,
              b >= s->cols);
}

static int16_t *Source(const Solver *s, int column, int row) {
  return s->source + ((size_t)column * s->rows + row) * s->labels;
}

/* Steps worth trying: those that would continue the picture's last columns
 * well over the whole height, or over some band of 1, 2 or 4 rows. */
static bool PickLabels(Solver *s) {
  const int min_overlap = s->rows < 5 ? s->rows : 5;
  const int max_dy = s->rows - min_overlap;
  const int count = (s->cols - 1) * (2 * max_dy + 1);
  float *fit = (float *)malloc((size_t)count * s->rows * sizeof(*fit));
  float *whole = (float *)malloc((size_t)count * sizeof(*whole));
  uint8_t *picked = (uint8_t *)calloc((size_t)count, 1);
  if (!fit || !whole || !picked) {
    free(fit); free(whole); free(picked);
    return false;
  }
  int c = 0;
  for (int dx = 1; dx < s->cols; dx++) {
    for (int dy = -max_dy; dy <= max_dy; dy++, c++) {
      float *row_fit = fit + (size_t)c * s->rows, sum = 0;
      const int depth = s->cols - dx < 3 ? s->cols - dx : 3;
      for (int y = 0; y < s->rows; y++) {
        const int from = y - dy;
        row_fit[y] = -1;
        if (from < 0 || from >= s->rows) { sum += 60; continue; }
        float m = 0;
        for (int j = 0; j < depth; j++)
          m += Seen(s, y * s->cols + s->cols - 1 - j,
                        from * s->cols + s->cols - 1 - j - dx);
        row_fit[y] = m / depth;
        sum += row_fit[y];
      }
      whole[c] = sum;
    }
  }
  int n = 0;
#define PICK_BEST(keep, value_expr)                                   \
  for (int k = 0; k < (keep) && n < kMaxLabels; k++) {                \
    int best = -1; float best_value = FLT_MAX;                        \
    for (int i = 0; i < count; i++) {                                 \
      if (used[i]) continue;                                          \
      const float value = (value_expr);                               \
      if (value < best_value) { best_value = value; best = i; }       \
    }                                                                 \
    if (best < 0) break;                                              \
    used[best] = 1;                                                   \
    if (!picked[best]) { picked[best] = 1; n++; }                     \
  }
  uint8_t *used = (uint8_t *)malloc((size_t)count);
  float *band = (float *)malloc((size_t)count * sizeof(*band));
  if (!used || !band) {
    free(fit); free(whole); free(picked); free(used); free(band);
    return false;
  }
  static const struct { int height, step, keep; } kBands[] = {
    {4, 2, 4}, {2, 1, 2}, {1, 1, 2},
  };
  memset(used, 0, (size_t)count);
  PICK_BEST(24, whole[i])
  for (int b = 0; b < 3; b++) {
    for (int y0 = 0; y0 + kBands[b].height <= s->rows; y0 += kBands[b].step) {
      for (int i = 0; i < count; i++) {
        band[i] = 0;
        for (int y = y0; y < y0 + kBands[b].height; y++) {
          const float f = fit[(size_t)i * s->rows + y];
          if (f < 0) { band[i] = FLT_MAX; break; }
          band[i] += f;
        }
      }
      memset(used, 0, (size_t)count);
      PICK_BEST(kBands[b].keep, band[i])
    }
  }
#undef PICK_BEST
  s->labels = 0;
  c = 0;
  for (int dx = 1; dx < s->cols; dx++)
    for (int dy = -max_dy; dy <= max_dy; dy++, c++)
      if (picked[c]) {
        s->dx[s->labels] = (int8_t)dx;
        s->dy[s->labels++] = (int8_t)dy;
      }
  free(fit); free(whole); free(picked); free(used); free(band);
  return s->labels > 0;
}

/* What a cell costs by itself: its step left the picture. */
static float Own(const Solver *s, int x, int y, int l) {
  if (Source(s, x, y)[l] < 0) return kNoSource;
  if (!s->opt.hold_edge_rows) return 0;
  const int row = y - s->dy[l] * (x / s->dx[l] + 1);
  const int beyond = row < 0 ? -row : row - s->rows + 1;
  return beyond <= 0 ? 0 : beyond > 4 ? 2 * s->opt.hold_cost : s->opt.hold_cost;
}

/* Best labels for one column, given its neighbours (exact, by row). */
static void SolveColumn(Solver *s, int x, bool use_right, float *down) {
  const int n = s->labels, rows = s->rows;
  float best[kMaxLabels], next[kMaxLabels];
  uint8_t back[kWsPictureMaxRows][kMaxLabels];
  for (int y = 0; y < rows; y++) {
    const int16_t *here = Source(s, x, y);
    const int left = x ? Source(s, x - 1, y)[s->label[x - 1][y]]
                       : y * s->cols + s->cols - 1;
    const int right = use_right && x + 1 < s->side
                          ? Source(s, x + 1, y)[s->label[x + 1][y]] : -2;
    float own[kMaxLabels];
    for (int l = 0; l < n; l++) {
      own[l] = Own(s, x, y, l) + JoinAcross(s, left, here[l]);
      if (right != -2) own[l] += JoinAcross(s, here[l], right);
    }
    if (y == 0) { memcpy(best, own, sizeof(best)); continue; }
    const float *cost = down + ((size_t)x * rows + y) * n * n;
    for (int l = 0; l < n; l++) next[l] = FLT_MAX;
    for (int from = 0; from < n; from++, cost += n) {
      for (int l = 0; l < n; l++) {
        const float v = best[from] + cost[l];
        const bool better = v < next[l];
        next[l] = better ? v : next[l];
        back[y][l] = better ? (uint8_t)from : back[y][l];
      }
    }
    for (int l = 0; l < n; l++) best[l] = next[l] + own[l];
  }
  int l = 0;
  for (int i = 1; i < n; i++) if (best[i] < best[l]) l = i;
  for (int y = rows - 1; y >= 0; y--) {
    s->label[x][y] = (uint8_t)l;
    if (y) l = back[y][l];
  }
}

/* Best labels for one row, given the rows above and below (exact). across is
 * down's counterpart: [column][row][label of the column before][label]. */
static void SolveRow(Solver *s, int y, const float *down, const float *across) {
  const int n = s->labels, rows = s->rows;
  float best[kMaxLabels], next[kMaxLabels];
  uint8_t back[kWsPictureMaxSide][kMaxLabels];
  for (int x = 0; x < s->side; x++) {
    float own[kMaxLabels];
    const float *above = y ? down + (((size_t)x * rows + y) * n + s->label[x][y - 1]) * n : NULL;
    const float *below = y + 1 < rows
        ? down + ((size_t)x * rows + y + 1) * n * n + s->label[x][y + 1] : NULL;
    for (int l = 0; l < n; l++) {
      own[l] = Own(s, x, y, l);
      if (above) own[l] += above[l];
      if (below) own[l] += below[l * n];
    }
    if (x == 0) {
      const int edge = y * s->cols + s->cols - 1;
      for (int l = 0; l < n; l++)
        best[l] = own[l] + JoinAcross(s, edge, Source(s, 0, y)[l]);
      continue;
    }
    const float *cost = across + ((size_t)x * rows + y) * n * n;
    for (int l = 0; l < n; l++) next[l] = FLT_MAX;
    for (int from = 0; from < n; from++, cost += n)
      for (int l = 0; l < n; l++) {
        const float v = best[from] + cost[l];
        const bool better = v < next[l];
        next[l] = better ? v : next[l];
        back[x][l] = better ? (uint8_t)from : back[x][l];
      }
    for (int l = 0; l < n; l++) best[l] = next[l] + own[l];
  }
  int l = 0;
  for (int i = 1; i < n; i++) if (best[i] < best[l]) l = i;
  for (int x = s->side - 1; x >= 0; x--) {
    s->label[x][y] = (uint8_t)l;
    if (x) l = back[x][l];
  }
}

static bool SolveSide(Solver *s, const uint16_t *entries, uint16_t *out,
                      float *score) {
  if (!PickLabels(s)) return false;
  const int n = s->labels, rows = s->rows;
  const size_t joins = (size_t)s->side * rows * n * n;
  s->source = (int16_t *)malloc((size_t)s->side * rows * n * sizeof(*s->source));
  float *down = (float *)malloc(joins * sizeof(*down));
  float *beside = s->opt.both_ways ? (float *)malloc(joins * sizeof(*beside)) : NULL;
  if (!s->source || !down || (s->opt.both_ways && !beside)) {
    free(s->source); free(down); free(beside);
    return false;
  }
  for (int x = 0; x < s->side; x++)
    for (int y = 0; y < rows; y++)
      for (int l = 0; l < n; l++) {
        /* Repeat the step until it lands in the picture. */
        const int k = x / s->dx[l] + 1;
        int from_row = y - s->dy[l] * k;
        if (s->opt.hold_edge_rows)
          from_row = from_row < 0 ? 0 : from_row >= rows ? rows - 1 : from_row;
        Source(s, x, y)[l] = from_row < 0 || from_row >= rows ? -1
            : (int16_t)(from_row * s->cols + s->cols + x - s->dx[l] * k);
      }
  for (int x = 0; x < s->side; x++)
    for (int y = 1; y < rows; y++) {
      const int16_t *above = Source(s, x, y - 1), *here = Source(s, x, y);
      float *cost = down + ((size_t)x * rows + y) * n * n;
      for (int from = 0; from < n; from++)
        for (int l = 0; l < n; l++) *cost++ = JoinDown(s, above[from], here[l]);
    }
  for (int x = 1; beside && x < s->side; x++)
    for (int y = 0; y < rows; y++) {
      const int16_t *before = Source(s, x - 1, y), *here = Source(s, x, y);
      float *cost = beside + ((size_t)x * rows + y) * n * n;
      for (int from = 0; from < n; from++)
        for (int l = 0; l < n; l++) *cost++ = JoinAcross(s, before[from], here[l]);
    }
  for (int x = 0; x < s->side; x++) SolveColumn(s, x, false, down);
  for (int sweep = 0; sweep < (beside ? kBothWaysSweeps : kSweeps); sweep++) {
    uint8_t before[kWsPictureMaxSide][kWsPictureMaxRows];
    memcpy(before, s->label, sizeof(before));
    for (int y = 0; beside && y < rows; y++) SolveRow(s, y, down, beside);
    for (int x = 0; x < s->side; x++) SolveColumn(s, x, true, down);
    if (!memcmp(before, s->label, sizeof(before))) break;
  }
  float across = 0, vertical = 0;
  for (int x = 0; x < s->side; x++)
    for (int y = 0; y < rows; y++) {
      const int here = Source(s, x, y)[s->label[x][y]];
      const int left = x ? Source(s, x - 1, y)[s->label[x - 1][y]]
                         : y * s->cols + s->cols - 1;
      across += Visible(s, left, here, 1,
                        left >= 0 && left % s->cols < s->cols - 1,
                        here >= 0 && here % s->cols > 0);
      if (y) {
        const int above = Source(s, x, y - 1)[s->label[x][y - 1]];
        vertical += Visible(s, above, here, s->cols,
                            above >= 0 && above < (rows - 1) * s->cols,
                            here >= s->cols);
      }
      const int column = here < 0 ? s->cols - 1 : here % s->cols;
      const int row = here < 0 ? y : here / s->cols;
      out[y * s->side + (s->mirror ? s->side - 1 - x : x)] =
          entries[row * s->cols + (s->mirror ? s->cols - 1 - column : column)];
    }
  *score = across / (s->side * rows) +
           (rows > 1 ? vertical / (s->side * (rows - 1)) : 0);
  free(s->source);
  free(down);
  free(beside);
  return true;
}

/* Dark art's cuts show more than their numbers say: compare c^lift. Then the
 * pixels two tiles would touch with, side by side and one over the other. */
static bool SeenDistances(Solver *s, const uint8_t *tiles) {
  const size_t pairs = (size_t)s->unique * s->unique;
  float level[256];
  const float lift = s->opt.lift > 0 ? s->opt.lift : 1;
  for (int i = 0; i < 256; i++) level[i] = 255 * powf((float)i / 255, lift);
  float *lifted = (float *)malloc((size_t)s->unique * kTileBytes * sizeof(*lifted));
  if (lift != 1) s->seen = (float *)malloc(pairs * sizeof(float));
  if (s->opt.touching)
    for (int i = 0; i < 2; i++) s->touch[i] = (float *)malloc(pairs * sizeof(float));
  if (!lifted || !s->seen || (s->opt.touching && (!s->touch[0] || !s->touch[1]))) {
    free(lifted);
    return false;
  }
  for (int i = 0; i < s->unique * kTileBytes; i++) lifted[i] = level[tiles[i]];
  for (int a = 0; a < s->unique; a++)
    for (int b = 0; b < s->unique; b++) {
      const float *p = lifted + (size_t)a * kTileBytes, *q = lifted + (size_t)b * kTileBytes;
      const size_t at = (size_t)a * s->unique + b;
      if (lift != 1 && b >= a) {
        float sum = 0;
        for (int i = 0; i < kTileBytes; i++) sum += (p[i] - q[i]) * (p[i] - q[i]);
        s->seen[at] = s->seen[(size_t)b * s->unique + a] = sqrtf(sum / kTileBytes);
      }
      if (!s->opt.touching) continue;
      float across = 0, down = 0;
      for (int i = 0; i < 8; i++)
        for (int c = 0; c < 3; c++) {
          const float h = p[i * 24 + 21 + c] - q[i * 24 + c];
          const float v = p[168 + i * 3 + c] - q[i * 3 + c];
          across += h * h;
          down += v * v;
        }
      s->touch[0][at] = sqrtf(across / 24);
      s->touch[1][at] = sqrtf(down / 24);
    }
  free(lifted);
  return true;
}

bool WsPictureExtend(const uint16_t *entries, const uint8_t *rgb, int cols,
                     int rows, int side, WsPictureExtension *out) {
  return WsPictureExtendWith(entries, rgb, cols, rows, side, NULL, out);
}

bool WsPictureExtendWith(const uint16_t *entries, const uint8_t *rgb, int cols,
                         int rows, int side, const WsPictureOptions *options,
                         WsPictureExtension *out) {
  out->side = 0;
  if (!entries || !rgb || cols < 2 || cols > kWsPictureMaxCols || rows < 1 ||
      rows > kWsPictureMaxRows || side < 1 || side > kWsPictureMaxSide)
    return false;
  Solver s;
  memset(&s, 0, sizeof(s));
  s.cols = cols; s.rows = rows; s.side = side;
  if (options) s.opt = *options;
  for (int cell = 0; cell < cols * rows; cell++) s.column[cell] = (uint8_t)(cell % cols);
  const int cells = cols * rows;
  uint8_t *tiles = (uint8_t *)malloc((size_t)cells * kTileBytes);
  s.tile_of = (uint16_t *)malloc((size_t)cells * sizeof(*s.tile_of));
  bool ok = tiles && s.tile_of;
  for (int cell = 0; ok && cell < cells; cell++) {
    uint8_t *t = tiles + (size_t)s.unique * kTileBytes;
    const uint8_t *from = rgb + ((size_t)(cell / cols) * 8 * cols + cell % cols) * 24;
    for (int y = 0; y < 8; y++) memcpy(t + y * 24, from + (size_t)y * cols * 24, 24);
    int u = 0;
    while (u < s.unique && memcmp(tiles + (size_t)u * kTileBytes, t, kTileBytes)) u++;
    if (u == s.unique) s.unique++;
    s.tile_of[cell] = (uint16_t)u;
  }
  if (ok) s.distance = (float *)malloc((size_t)s.unique * s.unique * sizeof(float));
  ok = ok && s.distance;
  for (int a = 0; ok && a < s.unique; a++)
    for (int b = a; b < s.unique; b++) {
      const uint8_t *p = tiles + (size_t)a * kTileBytes, *q = tiles + (size_t)b * kTileBytes;
      int32_t sum = 0;
      for (int i = 0; i < kTileBytes; i++) sum += (p[i] - q[i]) * (p[i] - q[i]);
      s.distance[(size_t)a * s.unique + b] = s.distance[(size_t)b * s.unique + a] =
          sqrtf((float)sum / kTileBytes);
    }
  s.seen = s.distance;
  if (ok && options) ok = SeenDistances(&s, tiles);
  for (int mirror = 0; ok && mirror < 2; mirror++) {
    s.mirror = mirror != 0;
    for (int cell = 0; mirror && cell < cells; cell++) {
      const int other = cell + cols - 1 - 2 * (cell % cols);
      if (other <= cell) continue;
      const uint16_t tile = s.tile_of[cell];
      s.tile_of[cell] = s.tile_of[other];
      s.tile_of[other] = tile;
    }
    ok = SolveSide(&s, entries, mirror ? out->left : out->right,
                   &out->score[mirror ? 0 : 1]);
  }
  if (s.seen != s.distance) free(s.seen);
  free(tiles); free(s.tile_of); free(s.distance); free(s.touch[0]); free(s.touch[1]);
  if (!ok) return false;
  out->cols = cols; out->rows = rows; out->side = side;
  return true;
}

bool WsPictureExtensionEntry(const WsPictureExtension *ext, int col, int row,
                             uint16_t *entry) {
  if (!ext || !ext->side || row < 0 || row >= ext->rows) return false;
  if (col < 0 && col >= -ext->side)
    *entry = ext->left[row * ext->side + col + ext->side];
  else if (col >= ext->cols && col < ext->cols + ext->side)
    *entry = ext->right[row * ext->side + col - ext->cols];
  else
    return false;
  return true;
}

static uint16_t LayerEntry(const Ppu *ppu, int layer, int col, int row) {
  uint16_t a = (uint16_t)(PPU_bgTilemapAdr(ppu, layer) + (row & 31) * 32 + (col & 31));
  const bool wide = PPU_bgTilemapWider(ppu, layer) != 0;
  if (wide && (col & 32)) a += 0x400;
  if (PPU_bgTilemapHigher(ppu, layer) && (row & 32)) a += wide ? 0x800 : 0x400;
  return ppu->vram[a & 0x7fff];
}

static bool LayerArgs(const Ppu *ppu, int layer, int bpp, int cols, int rows) {
  return ppu && layer >= 0 && layer < 4 && (bpp == 2 || bpp == 4 || bpp == 8) &&
         cols >= 2 && cols <= kWsPictureMaxCols && rows >= 1 &&
         rows <= kWsPictureMaxRows;
}

uint64_t WsPictureLayerKey(const Ppu *ppu, int layer, int bpp, int col0,
                           int row0, int cols, int rows) {
  if (!LayerArgs(ppu, layer, bpp, cols, rows)) return 0;
  uint64_t key = 14695981039346656037ull;
#define MIX(v) (key = (key ^ (v)) * 1099511628211ull, key ^= key >> 29)
  MIX((uint64_t)cols << 8 | (uint64_t)rows);
  uint8_t seen[128] = {0};
  for (int y = 0; y < rows; y++)
    for (int x = 0; x < cols; x++) {
      const uint16_t e = LayerEntry(ppu, layer, col0 + x, row0 + y);
      MIX(e);
      const int number = e & 0x3ff;
      if (seen[number >> 3] & 1 << (number & 7)) continue;
      seen[number >> 3] |= (uint8_t)(1 << (number & 7));
      const int base = PPU_bgTileAdr(ppu, layer) + number * bpp * 4;
      for (int i = 0; i < bpp * 4; i++) MIX(ppu->vram[(base + i) & 0x7fff]);
    }
#undef MIX
  return key ? key : 1;
}

bool WsPictureExtendLayer(const Ppu *ppu, int layer, int bpp, int col0,
                          int row0, int cols, int rows, int side,
                          WsPictureExtension *out) {
  return WsPictureExtendLayerWith(ppu, layer, bpp, col0, row0, cols, rows, side,
                                  NULL, out);
}

bool WsPictureExtendLayerWith(const Ppu *ppu, int layer, int bpp, int col0,
                              int row0, int cols, int rows, int side,
                              const WsPictureOptions *options,
                              WsPictureExtension *out) {
  out->side = 0;
  if (!LayerArgs(ppu, layer, bpp, cols, rows)) return false;
  uint16_t *entries = (uint16_t *)malloc((size_t)cols * rows * sizeof(*entries));
  uint8_t *rgb = (uint8_t *)malloc((size_t)cols * rows * kTileBytes);
  bool ok = entries && rgb, varied = false;
  /* Mode 0 gives each layer its own 32 colours. */
  const int palette0 = bpp == 2 && PPU_mode(ppu) == 0 ? layer * 32 : 0;
  for (int y = 0; ok && y < rows; y++)
    for (int x = 0; x < cols; x++) {
      const uint16_t e = LayerEntry(ppu, layer, col0 + x, row0 + y);
      entries[y * cols + x] = e;
      const int base = PPU_bgTileAdr(ppu, layer) + (e & 0x3ff) * bpp * 4;
      const int palette = bpp == 8 ? 0 : palette0 + ((e >> 10 & 7) << bpp);
      for (int ty = 0; ty < 8; ty++) {
        const int line = e & 0x8000 ? 7 - ty : ty;
        uint8_t *p = rgb + ((size_t)(y * 8 + ty) * cols + x) * 24;
        for (int tx = 0; tx < 8; tx++, p += 3) {
          const int bit = e & 0x4000 ? tx : 7 - tx;
          int index = 0;
          for (int plane = 0; plane < bpp; plane += 2) {
            const uint16_t w = ppu->vram[(base + plane * 4 + line) & 0x7fff];
            index |= (w >> bit & 1) << plane | (w >> (bit + 8) & 1) << (plane + 1);
          }
          const uint16_t c = ppu->cgram[index ? (palette + index) & 255 : 0];
          for (int channel = 0; channel < 3; channel++)
            p[channel] = (uint8_t)((c >> channel * 5 & 31) * 255 / 31);
          varied |= memcmp(p, rgb, 3) != 0;
        }
      }
    }
  ok = ok && varied &&
       WsPictureExtendWith(entries, rgb, cols, rows, side, options, out);
  free(entries);
  free(rgb);
  return ok;
}

/* Four hex digits per tile, "...." for one the file leaves alone, rows from
 * the top, left side | right side. */
bool WsPictureExtensionSave(const WsPictureExtension *ext, uint64_t key,
                            const char *path) {
  if (!ext || !ext->side) return false;
  FILE *f = fopen(path, "w");
  if (!f) return false;
  fprintf(f, "ws-picture 1 %016" PRIx64 " %d %d %d\n", key, ext->cols, ext->rows, ext->side);
  for (int y = 0; y < ext->rows; y++) {
    for (int x = 0; x < ext->side; x++) fprintf(f, "%04x ", ext->left[y * ext->side + x]);
    fputc('|', f);
    for (int x = 0; x < ext->side; x++) fprintf(f, " %04x", ext->right[y * ext->side + x]);
    fputc('\n', f);
  }
  const bool wrote = !ferror(f);
  return fclose(f) == 0 && wrote;
}

static bool ReadTiles(FILE *f, uint16_t *tiles, int count) {
  char word[8];
  for (int i = 0; i < count; i++) {
    if (fscanf(f, " %4[0-9a-fA-F.]", word) != 1 || strlen(word) != 4) return false;
    if (!strcmp(word, "....")) continue;
    if (strchr(word, '.')) return false;
    tiles[i] = (uint16_t)strtoul(word, NULL, 16);
  }
  return true;
}

bool WsPictureExtensionTouchUp(WsPictureExtension *ext, uint64_t key,
                               const char *path) {
  FILE *f = ext && ext->side ? fopen(path, "r") : NULL;
  if (!f) return false;
  uint64_t file_key;
  int cols, rows, side;
  bool ok = fscanf(f, "ws-picture 1 %" SCNx64 " %d %d %d", &file_key, &cols, &rows, &side) == 4 &&
            file_key == key && cols == ext->cols && rows == ext->rows &&
            side >= 1 && side <= kWsPictureMaxSide;
  /* The tiles nearest the picture line up when the file's sides are wider or
   * narrower than these. */
  WsPictureExtension next = *ext;
  const int shared = side < ext->side ? side : ext->side;
  for (int y = 0; ok && y < rows; y++) {
    uint16_t row[2][kWsPictureMaxSide];
    for (int x = 0; x < side; x++) {
      const int nearest_left = side - 1 - x;
      row[0][x] = nearest_left < shared ? ext->left[y * ext->side + ext->side - 1 - nearest_left] : 0;
      row[1][x] = x < shared ? ext->right[y * ext->side + x] : 0;
    }
    char bar = 0;
    ok = ReadTiles(f, row[0], side) && fscanf(f, " %c", &bar) == 1 && bar == '|' &&
         ReadTiles(f, row[1], side);
    for (int x = 0; ok && x < shared; x++) {
      next.left[y * ext->side + ext->side - 1 - x] = row[0][side - 1 - x];
      next.right[y * ext->side + x] = row[1][x];
    }
  }
  fclose(f);
  if (!ok) return false;
  next.score[0] = next.score[1] = 0; /* someone looked at it */
  *ext = next;
  return true;
}
