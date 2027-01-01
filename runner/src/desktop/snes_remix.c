/* SPDX-License-Identifier: MIT
 * snesrecomp desktop host adapter for the compile-time recomp-remix-api
 * interface (recomp_remix_api.h).
 *
 * Hard rules enforced here:
 *   - No dlopen / LoadLibrary, no plugin search paths, no environment variables.
 *   - Activated strictly by an enabled data-only .snesmod package via
 *     snes_mod_runtime_package_root_c().
 *   - Presentation only, read-only inputs: zero RAM pointers, zero Lua/sockets,
 *     zero checkpoints/pause/input/clipboard hooks.
 *   - With no remix package enabled: zero startup probes, zero log lines, zero
 *     Mods-tab notices, and every per-frame hook returns immediately on a
 *     single null-pointer check.
 */
#include "snes_remix.h"

#include "snes/ppu.h"
#include "snes/snes.h"

#if defined(SNESRECOMP_ENABLE_MODS) && SNESRECOMP_ENABLE_MODS
#include "mod_runtime.h"
#endif

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

_Static_assert(RECOMP_REMIX_API_VERSION_MAJOR == 1u &&
                   RECOMP_REMIX_API_VERSION_MINOR == 0u,
               "snes_remix.c requires recomp-remix-api v1.0.x");

extern Snes *g_snes;

#define SNES_REMIX_MAX_SPRITE_DIM 64u
#define SNES_REMIX_TAP_HEIGHT 240u

static RrmxContext *g_remix_ctx = NULL;
static char g_remix_game_id[128];
static char g_remix_display_name[128];
static bool g_remix_identity_set = false;

static char g_pending_pkg_id[128];
static char g_pending_pkg_root[1024];
static bool g_pending_mod_activation = false;

static char g_notice_pkg_id[128];
static char g_notice_text[256];

static uint32_t *g_tap_surfaces[kPpuOverlaySource_Count] = {NULL};
static int g_tap_width = 0;
static bool g_taps_armed = false;

static uint32_t *g_padded_layers[kPpuOverlaySource_Count] = {NULL};
static int g_padded_width = 0;

static uint32_t *g_sprite_pix_pool = NULL;

/* Pre-rewind PPU snapshot captured inside CaptureSimulationFrame() so
 * run-ahead frames submit the sprites and scroll matching the captured picture. */
typedef struct SnesRemixCapturedSprite {
  uint16_t tile_id;
  uint8_t palette_id;
  uint8_t priority;
  int16_t x; /* native PPU coordinate (before frame offset/scaling) */
  int16_t y;
  uint8_t w;
  uint8_t h;
  bool hflip;
  bool vflip;
  bool is_hud;
  bool hud_adjust_ws;
  bool hud_full_budget;
  uint8_t hud_left_end;
  uint8_t hud_right_start;
  uint64_t hash64;
  size_t pool_index;
} SnesRemixCapturedSprite;

static SnesRemixCapturedSprite g_cap_sprites[RECOMP_REMIX_MAX_SPRITES];
static size_t g_cap_sprite_count = 0u;
static int16_t g_cap_scroll_x[4];
static int16_t g_cap_scroll_y[4];
static int g_cap_extra_lr = 0;
static int g_cap_extra_frame_left = 0;
static int g_cap_extra_frame_right = 0;
static int g_cap_extra_left_cur = 0;
static int g_cap_extra_right_cur = 0;
static bool g_cap_valid = false;

/* Asked for by snes_inspect.c. The last finished frame before any remix, so that a point can be
 * matched with the layer whose color is really seen there. */
static bool g_keep_frame = false;
static uint32_t *g_seen = NULL;
static int g_seen_w = 0;
static int g_seen_h = 0;

static void snes_free_tap_surfaces(void) {
  if (g_snes && g_snes->ppu) {
    PpuClearTapBindings(g_snes->ppu);
  }
  for (int i = 0; i < kPpuOverlaySource_Count; ++i) {
    free(g_tap_surfaces[i]);
    g_tap_surfaces[i] = NULL;
  }
  g_tap_width = 0;
  g_taps_armed = false;
}

static void snes_free_padded_layers(void) {
  for (int i = 0; i < kPpuOverlaySource_Count; ++i) {
    free(g_padded_layers[i]);
    g_padded_layers[i] = NULL;
  }
  g_padded_width = 0;
}

static bool snes_ensure_tap_surfaces(Ppu *ppu) {
  if (!ppu) return false;
  int want_w = kPpuXPixels + (int)ppu->extraFrameLeft + (int)ppu->extraFrameRight;
  int extra_w = kPpuXPixels + (int)ppu->extraLeftRight * 2;
  if (extra_w > want_w) want_w = extra_w;
  if (want_w < kPpuXPixels) want_w = kPpuXPixels;
  if (want_w > kPpuMaxFrameWidth) want_w = kPpuMaxFrameWidth;

  if (g_tap_width != want_w || !g_tap_surfaces[0]) {
    for (int i = 0; i < kPpuOverlaySource_Count; ++i) {
      free(g_tap_surfaces[i]);
      g_tap_surfaces[i] =
          (uint32_t *)calloc((size_t)want_w * (size_t)SNES_REMIX_TAP_HEIGHT, sizeof(uint32_t));
      if (!g_tap_surfaces[i]) {
        snes_free_tap_surfaces();
        return false;
      }
    }
    g_tap_width = want_w;
  }
  const uint32_t pitch = (uint32_t)((size_t)want_w * sizeof(uint32_t));
  for (int i = 0; i < kPpuOverlaySource_Count; ++i) {
    if (!PpuBindTapSurface(ppu, (PpuOverlaySource)i, g_tap_surfaces[i], pitch,
                           SNES_REMIX_TAP_HEIGHT)) {
      snes_free_tap_surfaces();
      return false;
    }
  }
  g_taps_armed = true;
  return true;
}

static uint32_t snes_bgr555_to_argb(uint16_t bgr) {
  uint32_t r = (uint32_t)(bgr & 0x1Fu);
  uint32_t g = (uint32_t)((bgr >> 5) & 0x1Fu);
  uint32_t b = (uint32_t)((bgr >> 10) & 0x1Fu);
  r = (r << 3) | (r >> 2);
  g = (g << 3) | (g >> 2);
  b = (b << 3) | (b >> 2);
  return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void snes_obj_dims(uint8_t size_sel, bool large, uint8_t *out_w, uint8_t *out_h) {
  static const uint8_t kW[8][2] = {
      {8, 16}, {8, 32}, {8, 64}, {16, 32}, {16, 64}, {32, 64}, {16, 32}, {16, 32},
  };
  static const uint8_t kH[8][2] = {
      {8, 16}, {8, 32}, {8, 64}, {16, 32}, {16, 64}, {32, 64}, {32, 64}, {32, 32},
  };
  *out_w = kW[size_sel & 7u][large ? 1 : 0];
  *out_h = kH[size_sel & 7u][large ? 1 : 0];
}

/* Matches PPU's ppu_objFlipRow(): rectangular sprites (16x32, 32x64 where
 * h = 2 * w) vertically flip each square half in place rather than the whole
 * height. */
static int snes_remix_flip_row(int w, int h, int row) {
  if (w == h) return h - 1 - row;
  return row < w ? (w - 1 - row) : (3 * w - 1 - row);
}

static bool snes_frame_matches_ppu_taps(int fb_w, int fb_h) {
  if (!g_taps_armed || g_tap_width <= 0 || fb_h <= 0 || fb_h > 239) return false;
  return (fb_w == g_tap_width) || (fb_w == g_tap_width * 2);
}

/* Snapshot live OAM sprites + scroll state from `ppu` right after scanout and
 * before run-ahead rewinds the machine. */
static void snes_capture_from_ppu(const Ppu *ppu) {
  g_cap_valid = false;
  g_cap_sprite_count = 0u;
  if (!ppu) return;

  for (int i = 0; i < 4; ++i) {
    g_cap_scroll_x[i] = (int16_t)ppu->hScroll[i];
    g_cap_scroll_y[i] = (int16_t)ppu->vScroll[i];
  }
  g_cap_extra_lr = (int)ppu->extraLeftRight;
  g_cap_extra_frame_left = (int)ppu->extraFrameLeft;
  g_cap_extra_frame_right = (int)ppu->extraFrameRight;
  g_cap_extra_left_cur = (int)ppu->extraLeftCur;
  g_cap_extra_right_cur = (int)ppu->extraRightCur;

  const uint16_t *vram = PpuRenderVram(ppu);
  const uint16_t *cgram = ppu->cgram;
  const size_t sprite_stride = (size_t)SNES_REMIX_MAX_SPRITE_DIM * SNES_REMIX_MAX_SPRITE_DIM;
  if (!g_sprite_pix_pool) {
    /* Allocate 2x slots to support hi-res horizontal doubling when needed. */
    g_sprite_pix_pool =
        (uint32_t *)calloc((size_t)RECOMP_REMIX_MAX_SPRITES * 2u * sprite_stride, sizeof(uint32_t));
    if (!g_sprite_pix_pool) return;
  }

  uint8_t obsel = ppu->obsel;
  uint32_t base_word = (uint32_t)(obsel & 7u) << 13;
  uint32_t name_gap = (uint32_t)(((obsel >> 3) & 3u) + 1u) << 12;
  uint8_t size_sel = (obsel >> 5) & 7u;
  bool ws_hud_full_budget = (ppu->wsHudSplitHeight & 0x80) != 0;
  uint8_t ws_hud_left_end = ppu->wsHudLeftEnd;
  uint8_t ws_hud_right_start = ppu->wsHudRightStart;
  bool obj_interlace = PPU_objInterlace(ppu);
  bool even_frame = ppu->evenFrame;
  size_t pool_cursor = 0u;

  for (int slot = 0; slot < 128 && g_cap_sprite_count < RECOMP_REMIX_MAX_SPRITES; ++slot) {
    uint16_t w0 = ppu->oam[slot * 2];
    uint16_t w1 = ppu->oam[slot * 2 + 1];
    uint8_t hi = (uint8_t)((ppu->highOam[slot >> 2] >> ((slot & 3) * 2)) & 3u);

    int sx = (int)(w0 & 0xFFu) | ((hi & 1u) ? 256 : 0);
    if (sx >= 256 + (int)ppu->extraRightCur) sx -= 512;
    /* PPU places OAM row Y directly at framebuffer row Y (no +1 offset). */
    uint8_t raw_y = (uint8_t)((w0 >> 8) & 0xFFu);
    int sy = (raw_y >= 240u) ? ((int)raw_y - 256) : (int)raw_y;

    uint8_t sw = 8, sh = 8;
    snes_obj_dims(size_sel, (hi & 2u) != 0, &sw, &sh);

    bool is_hud = false;
    bool hud_adjust_ws = false;
    if (ppu->wsHudOamHeight > 0 && (raw_y >= 224u || raw_y < ppu->wsHudOamHeight)) {
      bool in_hud1 = ppu->wsHudOamSlots > 0 && slot >= (int)ppu->wsHudOamFirstSlot &&
                     slot < (int)ppu->wsHudOamFirstSlot + (int)ppu->wsHudOamSlots;
      bool in_hud2 = ppu->wsHudOamSlots2 > 0 && slot >= (int)ppu->wsHudOamFirstSlot2 &&
                     slot < (int)ppu->wsHudOamFirstSlot2 + (int)ppu->wsHudOamSlots2;
      if (in_hud1 || in_hud2) {
        is_hud = true;
        hud_adjust_ws = (ppu->extraLeftRight > 0);
      }
    }

    uint8_t attr = (uint8_t)((w1 >> 8) & 0xFFu);
    uint16_t tile_base = (uint16_t)(w1 & 0xFFu) | ((uint16_t)(attr & 1u) << 8);
    uint8_t pal = (uint8_t)((attr >> 1) & 7u);
    uint8_t prio = (uint8_t)((attr >> 4) & 3u);
    bool hflip = (attr & 0x40u) != 0;
    bool vflip = (attr & 0x80u) != 0;

    uint8_t disp_h = obj_interlace ? (uint8_t)(sh >> 1) : sh;
    uint8_t cap_w = sw > SNES_REMIX_MAX_SPRITE_DIM ? (uint8_t)SNES_REMIX_MAX_SPRITE_DIM : sw;
    uint8_t cap_h = disp_h > SNES_REMIX_MAX_SPRITE_DIM ? (uint8_t)SNES_REMIX_MAX_SPRITE_DIM : disp_h;
    uint32_t *dst_px = g_sprite_pix_pool + pool_cursor * sprite_stride;

    /* Pixel-only canonical unflipped FNV-1a hash: hashes (w, h) and unflipped
     * tile pixel color indices ONLY (no tile_base or palette mixed in), matching
     * the contract documented in recomp_remix_api.h. */
    uint64_t hash = 14695981039346656037ULL;
    hash ^= (uint64_t)cap_w;
    hash *= 1099511628211ULL;
    hash ^= (uint64_t)cap_h;
    hash *= 1099511628211ULL;

    int opaque_count = 0;
    for (int dy = 0; dy < (int)cap_h; ++dy) {
      int vram_y;
      int dst_y;
      if (obj_interlace) {
        int sample_y = dy * 2 + (even_frame ? 0 : 1);
        vram_y = vflip ? snes_remix_flip_row((int)cap_w, (int)sh, sample_y) : sample_y;
        dst_y = dy;
      } else {
        vram_y = dy;
        dst_y = vflip ? snes_remix_flip_row((int)cap_w, (int)cap_h, dy) : dy;
      }
      int ty = vram_y >> 3;
      int row = vram_y & 7;
      for (int src_x = 0; src_x < (int)cap_w; ++src_x) {
        int dst_x = hflip ? ((int)cap_w - 1 - src_x) : src_x;
        int tx = src_x >> 3;
        int col = 7 - (src_x & 7);

        uint8_t tile_lo = (uint8_t)(((tile_base & 0x0Fu) + (uint16_t)tx) & 0x0Fu);
        uint8_t tile_hi = (uint8_t)((((tile_base >> 4) & 0x0Fu) + (uint16_t)ty) & 0x0Fu);
        uint16_t tnum = (uint16_t)((tile_base & 0x100u) | ((uint16_t)tile_hi << 4) | tile_lo);
        uint32_t addr = (base_word + (uint32_t)(tnum & 0xFFu) * 16u +
                         ((tnum & 0x100u) ? name_gap : 0u)) & 0x7FFFu;

        uint16_t p01 = vram[(addr + (uint32_t)row) & 0x7FFFu];
        uint16_t p23 = vram[(addr + 8u + (uint32_t)row) & 0x7FFFu];
        uint8_t ci = (uint8_t)(((p01 >> col) & 1u) |
                               (((p01 >> (8 + col)) & 1u) << 1) |
                               (((p23 >> col) & 1u) << 2) |
                               (((p23 >> (8 + col)) & 1u) << 3));
        uint32_t argb = 0u;
        if (ci != 0u) {
          argb = snes_bgr555_to_argb(cgram[128u + (uint32_t)pal * 16u + (uint32_t)ci]);
          opaque_count++;
        }
        dst_px[(size_t)dst_y * (size_t)cap_w + (size_t)dst_x] = argb;
        hash ^= (uint64_t)(ci + 1u);
        hash *= 1099511628211ULL;
      }
    }
    if (opaque_count == 0) continue;

    SnesRemixCapturedSprite *cs = &g_cap_sprites[g_cap_sprite_count];
    cs->tile_id = tile_base;
    cs->palette_id = pal;
    cs->priority = prio;
    cs->x = (int16_t)sx;
    cs->y = (int16_t)sy;
    cs->w = cap_w;
    cs->h = cap_h;
    cs->hflip = hflip;
    cs->vflip = vflip;
    cs->is_hud = is_hud;
    cs->hud_adjust_ws = hud_adjust_ws;
    cs->hud_full_budget = ws_hud_full_budget;
    cs->hud_left_end = ws_hud_left_end;
    cs->hud_right_start = ws_hud_right_start;
    cs->hash64 = hash;
    cs->pool_index = pool_cursor++;
    g_cap_sprite_count++;

    if (raw_y < 240u && (int)raw_y + (int)cap_h > 256 &&
        g_cap_sprite_count < RECOMP_REMIX_MAX_SPRITES) {
      SnesRemixCapturedSprite *wrap = &g_cap_sprites[g_cap_sprite_count++];
      *wrap = *cs;
      wrap->y = (int16_t)((int)raw_y - 256);
    }
  }
  g_cap_valid = true;
}

static int snes_sprite_offset(int base_w) {
  return (g_cap_extra_lr > 0) ? g_cap_extra_frame_left : (base_w > 256 ? (base_w - 256) / 2 : 0);
}

static int snes_sprite_x(const SnesRemixCapturedSprite *cs, int x_offset) {
  int draw_x = (int)cs->x + x_offset;
  if (cs->hud_adjust_ws) {
    const int left_extra =
        cs->hud_full_budget ? g_cap_extra_frame_left : g_cap_extra_left_cur;
    const int right_extra =
        cs->hud_full_budget ? g_cap_extra_frame_right : g_cap_extra_right_cur;
    if (cs->x >= 0 && cs->x < (int)cs->hud_left_end) draw_x -= left_extra;
    else if (cs->x >= (int)cs->hud_right_start && cs->x < 256) draw_x += right_extra;
    else if (cs->x >= 0 && cs->x < 256) draw_x += g_cap_extra_lr - g_cap_extra_frame_left;
  }
  return draw_x;
}

static void snes_submit_oam_sprites(int fb_w, int fb_h) {
  if (!g_remix_ctx) return;
  if (!g_cap_valid && g_snes && g_snes->ppu) {
    snes_capture_from_ppu(g_snes->ppu);
  }
  if (!g_cap_valid || !g_sprite_pix_pool) {
    rrmx_api_submit_sprites_2d(g_remix_ctx, NULL, 0u);
    return;
  }

  const size_t sprite_stride = (size_t)SNES_REMIX_MAX_SPRITE_DIM * SNES_REMIX_MAX_SPRITE_DIM;
  const bool hires_doubled = (g_tap_width > 0 && fb_w == g_tap_width * 2);
  const int base_w = hires_doubled ? g_tap_width : fb_w;
  const int x_offset = snes_sprite_offset(base_w);

  RrmxSprite2D out_sprites[RECOMP_REMIX_MAX_SPRITES];
  size_t out_count = 0u;

  for (size_t i = 0u; i < g_cap_sprite_count && out_count < RECOMP_REMIX_MAX_SPRITES; ++i) {
    const SnesRemixCapturedSprite *cs = &g_cap_sprites[i];
    const int draw_x = snes_sprite_x(cs, x_offset);
    int draw_y = (int)cs->y;
    const uint32_t *src_px = g_sprite_pix_pool + cs->pool_index * sprite_stride;

    if (!hires_doubled) {
      if (draw_x + (int)cs->w <= 0 || draw_x >= fb_w ||
          draw_y + (int)cs->h <= 0 || draw_y >= fb_h) {
        continue;
      }
      RrmxSprite2D *sp = &out_sprites[out_count++];
      memset(sp, 0, sizeof(*sp));
      sp->tile_id = cs->tile_id;
      sp->palette_id = cs->palette_id;
      sp->priority = cs->priority;
      sp->x = (int16_t)draw_x;
      sp->y = (int16_t)draw_y;
      sp->w = cs->w;
      sp->h = cs->h;
      sp->hflip = cs->hflip;
      sp->vflip = cs->vflip;
      sp->is_hud = cs->is_hud;
      sp->hash64 = cs->hash64;
      sp->pixels_argb = src_px;
    } else {
      /* On 512-wide hi-res frames, horizontal dots are doubled 2x. */
      int hi_x = draw_x * 2;
      int hi_w = (int)cs->w * 2;
      if (hi_x + hi_w <= 0 || hi_x >= fb_w || draw_y + (int)cs->h <= 0 || draw_y >= fb_h) {
        continue;
      }
      if (hi_w <= (int)SNES_REMIX_MAX_SPRITE_DIM) {
        uint32_t *hi_px =
            g_sprite_pix_pool + ((size_t)RECOMP_REMIX_MAX_SPRITES + out_count) * sprite_stride;
        for (int y = 0; y < (int)cs->h; ++y) {
          const uint32_t *srow = src_px + (size_t)y * (size_t)cs->w;
          uint32_t *drow = hi_px + (size_t)y * (size_t)hi_w;
          for (int x = 0; x < (int)cs->w; ++x) {
            drow[x * 2] = srow[x];
            drow[x * 2 + 1] = srow[x];
          }
        }
        RrmxSprite2D *sp = &out_sprites[out_count++];
        memset(sp, 0, sizeof(*sp));
        sp->tile_id = cs->tile_id;
        sp->palette_id = cs->palette_id;
        sp->priority = cs->priority;
        sp->x = (int16_t)hi_x;
        sp->y = (int16_t)draw_y;
        sp->w = (uint8_t)hi_w;
        sp->h = cs->h;
        sp->hflip = cs->hflip;
        sp->vflip = cs->vflip;
        sp->is_hud = cs->is_hud;
        sp->hash64 = cs->hash64;
        sp->pixels_argb = hi_px;
      } else {
        /* 64-wide sprite -> two 64-wide doubled halves covering [hi_x, hi_x+128). */
        for (int half = 0; half < 2 && out_count < RECOMP_REMIX_MAX_SPRITES; ++half) {
          int hx = hi_x + half * 64;
          if (hx + 64 <= 0 || hx >= fb_w) continue;
          uint32_t *hi_px =
              g_sprite_pix_pool + ((size_t)RECOMP_REMIX_MAX_SPRITES + out_count) * sprite_stride;
          int src_x0 = half * 32;
          for (int y = 0; y < (int)cs->h; ++y) {
            const uint32_t *srow = src_px + (size_t)y * (size_t)cs->w + (size_t)src_x0;
            uint32_t *drow = hi_px + (size_t)y * 64u;
            for (int x = 0; x < 32; ++x) {
              drow[x * 2] = srow[x];
              drow[x * 2 + 1] = srow[x];
            }
          }
          RrmxSprite2D *sp = &out_sprites[out_count++];
          memset(sp, 0, sizeof(*sp));
          sp->tile_id = cs->tile_id;
          sp->palette_id = cs->palette_id;
          sp->priority = cs->priority;
          sp->x = (int16_t)hx;
          sp->y = (int16_t)draw_y;
          sp->w = 64u;
          sp->h = cs->h;
          sp->hflip = cs->hflip;
          sp->vflip = cs->vflip;
          sp->is_hud = cs->is_hud;
          sp->hash64 = cs->hash64;
          sp->pixels_argb = hi_px;
        }
      }
    }
  }

  rrmx_api_submit_sprites_2d(g_remix_ctx, out_sprites, out_count);
}

static void snes_submit_ppu_layers(int fb_w, int fb_h) {
  if (!g_remix_ctx || !g_taps_armed || g_tap_width <= 0) return;
  if (!g_cap_valid && g_snes && g_snes->ppu) {
    snes_capture_from_ppu(g_snes->ppu);
  }
  int h = fb_h > (int)SNES_REMIX_TAP_HEIGHT ? (int)SNES_REMIX_TAP_HEIGHT : fb_h;
  if (fb_w <= 0 || h <= 0) return;

  const bool hires_doubled = (fb_w == g_tap_width * 2);
  int tap_origin = g_cap_extra_frame_left;
  int fb_origin = (g_cap_extra_lr > 0 && fb_w == g_tap_width)
                      ? g_cap_extra_frame_left
                      : (fb_w > kPpuXPixels ? (fb_w - kPpuXPixels) / 2 : 0);
  int shift_x = hires_doubled ? 0 : (fb_origin - tap_origin);
  bool need_pad = hires_doubled || (fb_w != g_tap_width) || (shift_x != 0);

  if (need_pad && (g_padded_width != fb_w || !g_padded_layers[0])) {
    snes_free_padded_layers();
    for (int i = 0; i < kPpuOverlaySource_Count; ++i) {
      g_padded_layers[i] =
          (uint32_t *)calloc((size_t)fb_w * (size_t)SNES_REMIX_TAP_HEIGHT, sizeof(uint32_t));
      if (!g_padded_layers[i]) {
        snes_free_padded_layers();
        return;
      }
    }
    g_padded_width = fb_w;
  }

  /* Generic depth ordering: BG1=near(2), BG2=mid(1), BG3/BG4=far(0), OBJ=3.
   * Never hardcodes BG3 as HUD; HUD layer membership is defined by package data. */
  static const uint8_t kDefaultZ[5] = {2u, 1u, 0u, 0u, 3u};
  RrmxLayer2D layers[RECOMP_REMIX_MAX_LAYERS];
  size_t count = 0u;
  int src_x0 = shift_x < 0 ? -shift_x : 0;
  int dst_x0 = shift_x > 0 ? shift_x : 0;
  int copy_w = g_tap_width - src_x0;
  if (dst_x0 + copy_w > fb_w) copy_w = fb_w - dst_x0;
  if (copy_w < 0) copy_w = 0;

  for (int i = 0; i < kPpuOverlaySource_Count && count < RECOMP_REMIX_MAX_LAYERS; ++i) {
    if (!g_tap_surfaces[i]) continue;
    const uint32_t *src_ptr = g_tap_surfaces[i];
    size_t src_stride = (size_t)g_tap_width;
    if (hires_doubled) {
      /* On 512-wide hi-res frames, double each 256-wide tapped column 2x. */
      uint32_t *dst = g_padded_layers[i];
      for (int y = 0; y < h; ++y) {
        const uint32_t *srow = g_tap_surfaces[i] + (size_t)y * (size_t)g_tap_width;
        uint32_t *drow = dst + (size_t)y * (size_t)fb_w;
        for (int x = 0; x < g_tap_width; ++x) {
          drow[x * 2] = srow[x];
          drow[x * 2 + 1] = srow[x];
        }
      }
      src_ptr = dst;
      src_stride = (size_t)fb_w;
    } else if (need_pad) {
      uint32_t *dst = g_padded_layers[i];
      memset(dst, 0, (size_t)fb_w * (size_t)h * sizeof(uint32_t));
      for (int y = 0; y < h; ++y) {
        memcpy(dst + (size_t)y * (size_t)fb_w + (size_t)dst_x0,
               g_tap_surfaces[i] + (size_t)y * (size_t)g_tap_width + (size_t)src_x0,
               (size_t)copy_w * sizeof(uint32_t));
      }
      src_ptr = dst;
      src_stride = (size_t)fb_w;
    }

    RrmxLayer2D *li = &layers[count++];
    memset(li, 0, sizeof(*li));
    li->layer_id = (uint8_t)i;
    li->z_plane = kDefaultZ[i];
    if (i < 4) {
      li->scroll_x = g_cap_scroll_x[i];
      li->scroll_y = g_cap_scroll_y[i];
    }
    li->width = fb_w;
    li->height = h;
    li->stride_pixels = src_stride;
    li->pixels_argb = src_ptr;
  }
  rrmx_api_submit_layers_2d(g_remix_ctx, layers, count);
}

static void snes_remix_set_notice(const char *pkg_id, const char *msg) {
  snprintf(g_notice_pkg_id, sizeof(g_notice_pkg_id), "%s", pkg_id ? pkg_id : "");
  snprintf(g_notice_text, sizeof(g_notice_text), "%s", msg ? msg : "");
}

static RrmxStatus snes_remix_create(const char *game_id, const char *display_name, const char *package_root,
                                    const char *entry_file, RrmxContext **out, char *err_buf, size_t err_cap) {
  RrmxCreateDesc desc;
  memset(&desc, 0, sizeof(desc));
  desc.api_version = RECOMP_REMIX_API_VERSION;
  desc.mode = RECOMP_REMIX_MODE_2D;
  desc.preferred_backend = RRMX_BACKEND_AUTO;
  desc.engine = "snesrecomp";
  desc.platform = "snes";
  desc.game_id = (game_id && game_id[0]) ? game_id : g_remix_game_id;
  desc.display_name = (display_name && display_name[0]) ? display_name : g_remix_display_name;
  desc.package_root = package_root;
  desc.entry_file = (entry_file && entry_file[0]) ? entry_file : "remix.json";

  char local_err[256] = {0};
  const RrmxStatus st = rrmx_api_create(&desc, out, local_err, sizeof(local_err));
  const bool made = st == RRMX_STATUS_OK && *out;
  if (!made && err_buf && err_cap > 0u)
    snprintf(err_buf, err_cap, "%s", local_err[0] ? local_err : rrmx_api_status_message(st));
  return st == RRMX_STATUS_OK && !made ? RRMX_STATUS_OUT_OF_MEMORY : st;
}

RrmxStatus snes_remix_activate_package(const char *game_id, const char *display_name,
                                       const char *package_root, const char *entry_file,
                                       char *err_buf, size_t err_cap) {
  snes_remix_shutdown();
  if (err_buf && err_cap > 0u) err_buf[0] = '\0';
  if (!package_root || !package_root[0]) {
    if (err_buf && err_cap > 0u) snprintf(err_buf, err_cap, "missing remix package root");
    return RRMX_STATUS_INVALID_ARGUMENT;
  }

  char local_err[256] = {0};
  RrmxContext *ctx = NULL;
  const RrmxStatus st = snes_remix_create(game_id, display_name, package_root, entry_file, &ctx, local_err,
                                          sizeof(local_err));
  if (st != RRMX_STATUS_OK || !ctx) {
    const char *msg = local_err[0] ? local_err : rrmx_api_status_message(st);
    if (err_buf && err_cap > 0u) snprintf(err_buf, err_cap, "%s", msg);
    snes_remix_set_notice(g_pending_pkg_id, msg);
    /* Emit log notice ONLY when a remix package was explicitly enabled. */
    if (st == RRMX_STATUS_PLATFORM_UNSUPPORTED || st == RRMX_STATUS_CORE_ABSENT) {
      fprintf(stderr, "[snes_remix] %s Running normally.\n", msg);
    } else {
      fprintf(stderr, "[snes_remix] package disabled: %s\n", msg);
    }
    return st;
  }

  snes_remix_set_notice("", "");
  g_remix_ctx = ctx;
  return RRMX_STATUS_OK;
}

#if defined(SNESRECOMP_ENABLE_MODS) && SNESRECOMP_ENABLE_MODS
static FILE *snes_remix_fopen_utf8(const char *path, const char *mode) {
#ifdef _WIN32
  wchar_t wpath[MAX_PATH * 4];
  wchar_t wmode[16];
  if (!path || !mode) return NULL;
  if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, (int)(sizeof(wpath) / sizeof(wpath[0]))) <= 0)
    return NULL;
  if (MultiByteToWideChar(CP_UTF8, 0, mode, -1, wmode, (int)(sizeof(wmode) / sizeof(wmode[0]))) <= 0)
    return NULL;
  return _wfopen(wpath, wmode);
#else
  return fopen(path, mode);
#endif
}

static void snes_remix_skip_ws(const char **p) {
  while (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n') (*p)++;
}

static bool snes_remix_parse_json_string(const char **p, char *out, size_t cap) {
  if (**p != '"') return false;
  (*p)++;
  size_t len = 0u;
  while (**p) {
    unsigned char ch = (unsigned char)**p;
    if (ch < 0x20u) return false;
    if (ch == '"') {
      (*p)++;
      if (out && cap > 0u) out[len < cap ? len : cap - 1u] = '\0';
      return true;
    }
    if (ch == '\\') {
      (*p)++;
      char esc = **p;
      if (!esc) return false;
      if (esc == 'u') {
        for (int i = 0; i < 4; ++i) {
          char h = (*p)[1 + i];
          bool ok = (h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') || (h >= 'A' && h <= 'F');
          if (!ok) return false;
        }
        *p += 5;
        if (out && cap > 0u && len + 1u < cap) out[len++] = '?';
        continue;
      }
      if (esc != '"' && esc != '\\' && esc != '/' && esc != 'b' &&
          esc != 'f' && esc != 'n' && esc != 'r' && esc != 't') {
        return false;
      }
      ch = (unsigned char)esc;
    }
    (*p)++;
    if (out && cap > 0u && len + 1u < cap) out[len++] = (char)ch;
  }
  return false;
}

static bool snes_remix_skip_json_value(const char **p, int depth);

static bool snes_remix_skip_json_number(const char **p) {
  if (**p == '-') (*p)++;
  if (**p == '0') {
    (*p)++;
  } else if (**p >= '1' && **p <= '9') {
    while (**p >= '0' && **p <= '9') (*p)++;
  } else {
    return false;
  }
  if (**p == '.') {
    (*p)++;
    if (!(**p >= '0' && **p <= '9')) return false;
    while (**p >= '0' && **p <= '9') (*p)++;
  }
  if (**p == 'e' || **p == 'E') {
    (*p)++;
    if (**p == '+' || **p == '-') (*p)++;
    if (!(**p >= '0' && **p <= '9')) return false;
    while (**p >= '0' && **p <= '9') (*p)++;
  }
  return true;
}

static bool snes_remix_skip_json_container(const char **p, char open_ch, char close_ch, int depth) {
  if (depth > 32 || **p != open_ch) return false;
  (*p)++;
  snes_remix_skip_ws(p);
  if (**p == close_ch) {
    (*p)++;
    return true;
  }
  for (;;) {
    snes_remix_skip_ws(p);
    if (open_ch == '{') {
      if (!snes_remix_parse_json_string(p, NULL, 0u)) return false;
      snes_remix_skip_ws(p);
      if (**p != ':') return false;
      (*p)++;
      snes_remix_skip_ws(p);
    }
    if (!snes_remix_skip_json_value(p, depth + 1)) return false;
    snes_remix_skip_ws(p);
    if (**p == ',') {
      (*p)++;
      continue;
    }
    if (**p == close_ch) {
      (*p)++;
      return true;
    }
    return false;
  }
}

static bool snes_remix_skip_json_value(const char **p, int depth) {
  snes_remix_skip_ws(p);
  if (**p == '"') return snes_remix_parse_json_string(p, NULL, 0u);
  if (**p == '{') return snes_remix_skip_json_container(p, '{', '}', depth);
  if (**p == '[') return snes_remix_skip_json_container(p, '[', ']', depth);
  if (**p == '-' || (**p >= '0' && **p <= '9')) return snes_remix_skip_json_number(p);
  if (strncmp(*p, "true", 4) == 0) { *p += 4; return true; }
  if (strncmp(*p, "false", 5) == 0) { *p += 5; return true; }
  if (strncmp(*p, "null", 4) == 0) { *p += 4; return true; }
  return false;
}

static bool snes_remix_prevalidate_package(const char *package_root, char *out, uint32_t cap) {
  if (!package_root || !package_root[0]) return false;
  char path[1200];
  int n = snprintf(path, sizeof(path), "%s/remix.json", package_root);
  if (n <= 0 || (size_t)n >= sizeof(path)) {
    snprintf(out, cap, "Missing remix.json in Visual Remix package.");
    return true;
  }
  FILE *f = snes_remix_fopen_utf8(path, "rb");
  if (!f) {
    snprintf(out, cap, "Missing remix.json in Visual Remix package.");
    return true;
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    snprintf(out, cap, "Missing remix.json in Visual Remix package.");
    return true;
  }
  long fsize = ftell(f);
  if (fsize <= 0 || fsize > 1024L * 1024L || fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    snprintf(out, cap, fsize <= 0 ? "Missing remix.json in Visual Remix package."
                                  : "Malformed remix.json in Visual Remix package.");
    return true;
  }
  char *buf = (char *)malloc((size_t)fsize + 1u);
  if (!buf) {
    fclose(f);
    return false;
  }
  size_t got = fread(buf, 1u, (size_t)fsize, f);
  fclose(f);
  if (got != (size_t)fsize || memchr(buf, '\0', got) != NULL) {
    free(buf);
    snprintf(out, cap, "Malformed remix.json in Visual Remix package.");
    return true;
  }
  buf[got] = '\0';

  const char *scan = buf;
  snes_remix_skip_ws(&scan);
  bool valid_obj = snes_remix_skip_json_container(&scan, '{', '}', 0);
  if (valid_obj) {
    snes_remix_skip_ws(&scan);
    if (*scan != '\0') valid_obj = false;
  }
  if (!valid_obj) {
    free(buf);
    snprintf(out, cap, "Malformed remix.json in Visual Remix package.");
    return true;
  }

  /* Scan top-level keys only for schema_version and game_id. */
  bool has_schema = false;
  long long schema_val = -1;
  bool has_game_id = false;
  char game_id[128] = {0};
  const char *p = buf;
  snes_remix_skip_ws(&p);
  if (*p == '{') {
    p++;
    snes_remix_skip_ws(&p);
    while (*p && *p != '}') {
      char key[64] = {0};
      if (!snes_remix_parse_json_string(&p, key, sizeof(key))) break;
      snes_remix_skip_ws(&p);
      if (*p != ':') break;
      p++;
      snes_remix_skip_ws(&p);
      if (strcmp(key, "schema_version") == 0) {
        char *endp = NULL;
        errno = 0;
        long long v = strtoll(p, &endp, 10);
        bool int_ok = (endp != p && errno == 0 && v >= INT_MIN && v <= INT_MAX &&
                       *endp != '.' && *endp != 'e' && *endp != 'E');
        if (!int_ok) {
          free(buf);
          snprintf(out, cap, "Unsupported remix.json schema_version (expected 1).");
          return true;
        }
        has_schema = true;
        schema_val = v;
        p = endp;
      } else if (strcmp(key, "game_id") == 0) {
        if (!snes_remix_parse_json_string(&p, game_id, sizeof(game_id))) {
          free(buf);
          snprintf(out, cap, "remix.json game_id does not match this game.");
          return true;
        }
        has_game_id = true;
      } else {
        if (!snes_remix_skip_json_value(&p, 1)) break;
      }
      snes_remix_skip_ws(&p);
      if (*p == ',') p++;
      snes_remix_skip_ws(&p);
    }
  }
  free(buf);

  if (!has_schema || schema_val != (long long)RECOMP_REMIX_PACKAGE_SCHEMA_VERSION) {
    snprintf(out, cap, "Unsupported remix.json schema_version (expected 1).");
    return true;
  }
  if (!has_game_id || !game_id[0] ||
      (g_remix_identity_set && g_remix_game_id[0] && strcmp(game_id, g_remix_game_id) != 0)) {
    snprintf(out, cap, "remix.json game_id does not match this game.");
    return true;
  }
  return false;
}

static void snes_remix_mod_reset(void) {
  g_pending_mod_activation = false;
  g_pending_pkg_id[0] = '\0';
  g_pending_pkg_root[0] = '\0';
  g_notice_pkg_id[0] = '\0';
  g_notice_text[0] = '\0';
  snes_remix_shutdown();
}

static void snes_remix_mod_activate(void) {
  char pkg_id[128] = {0};
  char pkg_root[1024] = {0};
  if (!snes_mod_runtime_active_plugin_package_c(SNES_REMIX_MOD_PLUGIN_ID, pkg_id,
                                                (uint32_t)sizeof(pkg_id), NULL, 0u)) {
    return;
  }
  if (!snes_mod_runtime_package_root_c(pkg_id, NULL, pkg_root, (uint32_t)sizeof(pkg_root))) {
    return;
  }
  snprintf(g_pending_pkg_id, sizeof(g_pending_pkg_id), "%s", pkg_id);
  snprintf(g_pending_pkg_root, sizeof(g_pending_pkg_root), "%s", pkg_root);
  g_pending_mod_activation = true;
  if (g_remix_identity_set) {
    (void)snes_remix_activate_package(g_remix_game_id, g_remix_display_name,
                                      g_pending_pkg_root, NULL, NULL, 0u);
  }
}

/* Invoked by mod_runtime ONLY when an enabled feature claims SNES_REMIX_MOD_PLUGIN_ID.
 * With no remix package enabled, this is never called and emits zero notice. */
static int snes_remix_mod_notice(const char *package_id, const char *package_root,
                                 char *out, uint32_t cap) {
  if (!out || cap == 0u) return 0;
  char notice[256] = {0};
  if (!rrmx_api_platform_supported(notice, sizeof(notice))) {
    snprintf(out, cap, "%s",
             notice[0] ? notice : "Visual Remix is not supported on this platform yet.");
    return 1;
  }
  if (package_id && g_notice_pkg_id[0] && g_notice_text[0] &&
      strcmp(package_id, g_notice_pkg_id) == 0) {
    snprintf(out, cap, "%s", g_notice_text);
    return 1;
  }
  if (package_root && package_root[0] && snes_remix_prevalidate_package(package_root, out, cap)) {
    return 1;
  }
  return 0;
}
#endif

void snes_remix_register_mod_plugin(void) {
#if defined(SNESRECOMP_ENABLE_MODS) && SNESRECOMP_ENABLE_MODS
  static bool registered = false;
  if (registered) return;
  registered = true;
  (void)snes_mod_register_reset_callback(snes_remix_mod_reset);
  (void)snes_mod_register_presentation_plugin(SNES_REMIX_MOD_PLUGIN_ID, snes_remix_mod_activate);
  (void)snes_mod_register_plugin_notice(SNES_REMIX_MOD_PLUGIN_ID, snes_remix_mod_notice);
#endif
}

const char *snes_remix_format_build_version(const char *base_version,
                                            char *out_buf, size_t out_cap) {
  const char *base = (base_version && base_version[0]) ? base_version : "dev";
  if (!out_buf || out_cap == 0u) return base;
  RrmxBuildInfo info;
  memset(&info, 0, sizeof(info));
  rrmx_api_get_build_info(&info);
  if (info.core_present && info.version_tag && info.version_tag[0]) {
    snprintf(out_buf, out_cap, "%s+%s", base, info.version_tag);
  } else {
    snprintf(out_buf, out_cap, "%s", base);
  }
  return out_buf;
}

void snes_remix_init(const char *game_id, const char *display_name) {
  snprintf(g_remix_game_id, sizeof(g_remix_game_id), "%s", game_id ? game_id : "");
  snprintf(g_remix_display_name, sizeof(g_remix_display_name), "%s",
           display_name ? display_name : "");
  g_remix_identity_set = true;
  if (g_pending_mod_activation && g_pending_pkg_root[0] && !g_remix_ctx) {
    (void)snes_remix_activate_package(g_remix_game_id, g_remix_display_name,
                                      g_pending_pkg_root, NULL, NULL, 0u);
  }
}

bool snes_remix_is_active(void) { return g_remix_ctx != NULL; }

void snes_remix_prepare_frame(void) {
  if ((!g_remix_ctx && !g_keep_frame) || !g_snes || !g_snes->ppu) return;
  (void)snes_ensure_tap_surfaces(g_snes->ppu);
}

void snes_remix_capture_ppu_state(void) {
  if ((!g_remix_ctx && !g_keep_frame) || !g_snes || !g_snes->ppu) return;
  snes_capture_from_ppu(g_snes->ppu);
}

static void snes_remember_frame(const uint8_t *pixels, size_t pitch_bytes, int width, int height) {
  if (!g_keep_frame || !pixels || width <= 0 || height <= 0) return;
  if (width != g_seen_w || height != g_seen_h || !g_seen) {
    free(g_seen);
    g_seen = (uint32_t *)malloc((size_t)width * (size_t)height * sizeof(uint32_t));
    g_seen_w = g_seen ? width : 0;
    g_seen_h = g_seen ? height : 0;
    if (!g_seen) return;
  }
  for (int y = 0; y < height; ++y)
    memcpy(g_seen + (size_t)y * (size_t)width, pixels + (size_t)y * pitch_bytes, (size_t)width * 4u);
}

void snes_remix_on_frame(uint8_t *pixel_buffer, size_t pitch_bytes, int width, int height) {
  snes_remember_frame(pixel_buffer, pitch_bytes, width, height);
  if (!g_remix_ctx || !pixel_buffer) return;
  snes_submit_oam_sprites(width, height);
  snes_submit_ppu_layers(width, height);
  bool ok = rrmx_api_on_frame_argb(g_remix_ctx, (uint32_t *)pixel_buffer, pitch_bytes / 4u,
                                   width, height);
  if (!ok && strcmp(rrmx_api_active_backend_name(g_remix_ctx), "none") == 0) {
    char pkg_copy[sizeof(g_pending_pkg_id)];
    snprintf(pkg_copy, sizeof(pkg_copy), "%s", g_pending_pkg_id);
    snes_remix_shutdown();
    snes_remix_set_notice(pkg_copy, "Visual Remix disabled after GPU device loss.");
  }
}

void snes_remix_on_external_frame(uint8_t *pixel_buffer, size_t pitch_bytes,
                                  int width, int height) {
  snes_remember_frame(pixel_buffer, pitch_bytes, width, height);
  if (!g_remix_ctx || !pixel_buffer) return;
  if (snes_frame_matches_ppu_taps(width, height)) {
    snes_submit_oam_sprites(width, height);
    snes_submit_ppu_layers(width, height);
  } else {
    rrmx_api_submit_sprites_2d(g_remix_ctx, NULL, 0u);
    rrmx_api_submit_layers_2d(g_remix_ctx, NULL, 0u);
  }
  bool ok = rrmx_api_on_frame_argb(g_remix_ctx, (uint32_t *)pixel_buffer, pitch_bytes / 4u,
                                   width, height);
  if (!ok && strcmp(rrmx_api_active_backend_name(g_remix_ctx), "none") == 0) {
    char pkg_copy[sizeof(g_pending_pkg_id)];
    snprintf(pkg_copy, sizeof(pkg_copy), "%s", g_pending_pkg_id);
    snes_remix_shutdown();
    snes_remix_set_notice(pkg_copy, "Visual Remix disabled after GPU device loss.");
  }
}

bool snes_remix_get_hd_frame(const uint32_t **out_pixels, int *out_width, int *out_height) {
  if (!g_remix_ctx) return false;
  int w = 0, h = 0;
  const uint32_t *px = NULL;
  if (!rrmx_api_get_output_frame_argb(g_remix_ctx, &px, &w, &h, NULL) ||
      !px || w <= 0 || h <= 0 ||
      w > RECOMP_REMIX_MAX_OUTPUT_DIM || h > RECOMP_REMIX_MAX_OUTPUT_DIM) {
    return false;
  }
  if (out_pixels) *out_pixels = px;
  if (out_width) *out_width = w;
  if (out_height) *out_height = h;
  return true;
}

void snes_remix_keep_frame(bool on) {
  if (g_keep_frame == on) return;
  g_keep_frame = on;
  if (on) return;
  free(g_seen);
  g_seen = NULL;
  g_seen_w = g_seen_h = 0;
  if (!g_remix_ctx) snes_remix_shutdown();
}

static int snes_color_distance(uint32_t a, uint32_t b) {
  int most = 0;
  for (int shift = 0; shift < 24; shift += 8) {
    const int d = abs((int)((a >> shift) & 0xFFu) - (int)((b >> shift) & 0xFFu));
    if (d > most) most = d;
  }
  return most;
}

/* A figure is often several sprites: grow the box over those of its palette that touch it. */
static void snes_whole_figure(SnesRemixThing *t, int scale, int x_offset) {
  int x0 = t->x / scale, y0 = t->y, x1 = (t->x + t->w) / scale, y1 = t->y + t->h;
  bool in[RECOMP_REMIX_MAX_SPRITES] = {false};
  for (bool grew = true; grew;) {
    grew = false;
    for (size_t i = 0u; i < g_cap_sprite_count; ++i) {
      const SnesRemixCapturedSprite *cs = &g_cap_sprites[i];
      const int x = snes_sprite_x(cs, x_offset), y = (int)cs->y, r = x + (int)cs->w, b = y + (int)cs->h;
      if (in[i] || cs->palette_id != t->palette || x > x1 || r < x0 || y > y1 || b < y0) continue;
      in[i] = grew = true;
      if (x < x0) x0 = x;
      if (y < y0) y0 = y;
      if (r > x1) x1 = r;
      if (b > y1) y1 = b;
    }
  }
  t->whole[0] = x0 * scale;
  t->whole[1] = y0;
  t->whole[2] = (x1 - x0) * scale;
  t->whole[3] = y1 - y0;
}

/* Priorities, windows and color math decide what is seen, so the pixel itself is asked: the thing
 * that has its color there. Where fading or blending changed it, the nearest thing counts. */
bool snes_remix_thing_at(float nx, float ny, SnesRemixThing *out) {
  if (!out || !g_keep_frame || !g_seen || !g_cap_valid || !g_taps_armed || g_tap_width <= 0) return false;
  if (!(nx >= 0.0f && nx <= 1.0f && ny >= 0.0f && ny <= 1.0f)) return false;
  int px = (int)(nx * (float)g_seen_w), py = (int)(ny * (float)g_seen_h);
  if (px >= g_seen_w) px = g_seen_w - 1;
  if (py >= g_seen_h) py = g_seen_h - 1;
  /* A frame wider than the layers has them in its middle, as in snes_submit_ppu_layers(). */
  if (g_seen_w < g_tap_width || py >= (int)SNES_REMIX_TAP_HEIGHT) return false;

  const uint32_t seen = g_seen[(size_t)py * (size_t)g_seen_w + (size_t)px];
  const int scale = g_seen_w == g_tap_width * 2 ? 2 : 1;
  const int base_w = g_seen_w / scale, bx = px / scale;
  const int x_offset = snes_sprite_offset(base_w);
  const size_t sprite_stride = (size_t)SNES_REMIX_MAX_SPRITE_DIM * SNES_REMIX_MAX_SPRITE_DIM;
  SnesRemixThing best;
  memset(&best, 0, sizeof(best));
  int best_distance = 256;

  /* A lower slot lies on top, and sprites come before the layers. */
  for (size_t i = 0u; i < g_cap_sprite_count; ++i) {
    const SnesRemixCapturedSprite *cs = &g_cap_sprites[i];
    const int x = snes_sprite_x(cs, x_offset), y = (int)cs->y;
    if (bx < x || bx >= x + (int)cs->w || py < y || py >= y + (int)cs->h) continue;
    const uint32_t c = g_sprite_pix_pool[cs->pool_index * sprite_stride +
                                         (size_t)(py - y) * (size_t)cs->w + (size_t)(bx - x)];
    if (!(c >> 24)) continue;
    const int d = snes_color_distance(c, seen);
    if (d >= best_distance) continue;
    best_distance = d;
    best.sprite = true;
    best.hash64 = cs->hash64;
    best.palette = cs->palette_id;
    best.x = x * scale;
    best.y = y;
    best.w = (int)cs->w * scale;
    best.h = (int)cs->h;
  }
  const int fb_origin = (g_cap_extra_lr > 0 && base_w == g_tap_width)
                            ? g_cap_extra_frame_left
                            : (base_w > kPpuXPixels ? (base_w - kPpuXPixels) / 2 : 0);
  const int tx = scale == 2 ? bx : bx - (fb_origin - g_cap_extra_frame_left);
  for (int i = 0; i < 4 && tx >= 0 && tx < g_tap_width; ++i) {
    const uint32_t c = g_tap_surfaces[i][(size_t)py * (size_t)g_tap_width + (size_t)tx];
    if (!(c >> 24)) continue;
    const int d = snes_color_distance(c, seen);
    if (d >= best_distance) continue;
    best_distance = d;
    best.sprite = false;
    best.layer = i;
  }
  if (best_distance > 255) return false;
  if (best.sprite) snes_whole_figure(&best, scale, x_offset);
  best.argb = seen;
  best.frame_w = g_seen_w;
  best.frame_h = g_seen_h;
  *out = best;
  return true;
}

bool snes_remix_try_look(const char *folder, char *err, size_t err_cap) {
  RrmxContext *ctx = NULL;
  if (err && err_cap > 0u) err[0] = '\0';
  const RrmxStatus st = snes_remix_create(g_remix_game_id, g_remix_display_name, folder, NULL, &ctx, err, err_cap);
  if (st != RRMX_STATUS_OK) return false;
  if (g_remix_ctx) rrmx_api_destroy(g_remix_ctx);
  g_remix_ctx = ctx;
  return true;
}

void snes_remix_drop_look(void) {
  if (g_remix_ctx) rrmx_api_destroy(g_remix_ctx);
  g_remix_ctx = NULL;
}

void snes_remix_shutdown(void) {
  /* Destroy the remix context FIRST before releasing any host-owned tap,
   * padded-layer, or sprite pixel buffers. */
  if (g_remix_ctx) {
    rrmx_api_destroy(g_remix_ctx);
    g_remix_ctx = NULL;
  }
  snes_free_tap_surfaces();
  snes_free_padded_layers();
  free(g_sprite_pix_pool);
  g_sprite_pix_pool = NULL;
  g_cap_sprite_count = 0u;
  g_cap_valid = false;
}
