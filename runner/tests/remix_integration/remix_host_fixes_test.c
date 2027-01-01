/* SPDX-License-Identifier: MIT
 * Unit tests verifying every Part 3 host-side defect fix in snes_remix.c:
 *   1. Sprite Y has no +1 offset (OAM Y == framebuffer row Y)
 *   2. 512-wide hi-res frames horizontally double 256-wide layers & sprites
 *   3. hash64 is pixel-only (identical tile art in two slots/palettes -> identical hash64)
 *   4. Shutdown destroys the remix context BEFORE freeing host layer/sprite buffers
 *   5. Run-ahead capture snapshots OAM sprites & scroll values BEFORE rewind
 *   8. kDefaultZ never hardcodes BG3 as HUD; 16x32 vertical flip flips each 16x16 half
 * and the post-merge follow-ups:
 *  10. Widescreen sprite X uses the renderer's own decode (wsOamFullX,
 *      wsOamRightHint), not a second nine-bit decode
 *  11. GPU device loss shuts the remix down, logs one line, and (built with
 *      mods, RRMX_HOST_FIXES_MODS=1) publishes its Mods notice at once
 */
#include "snes_remix.h"

#include "snes/ppu.h"
#include "snes/snes.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <process.h>
#define RRMX_DUP _dup
#define RRMX_DUP2 _dup2
#define RRMX_CLOSE _close
#define RRMX_FILENO _fileno
#define RRMX_GETPID _getpid
#else
#include <unistd.h>
#define RRMX_DUP dup
#define RRMX_DUP2 dup2
#define RRMX_CLOSE close
#define RRMX_FILENO fileno
#define RRMX_GETPID getpid
#endif

#ifndef RRMX_HOST_FIXES_MODS
#define RRMX_HOST_FIXES_MODS 0
#endif
#if RRMX_HOST_FIXES_MODS
#include "mod_runtime.h" /* the spies below must match these declarations */
#endif

Snes *g_snes = NULL;
int snes_frame_counter = 0;
unsigned char g_snesrecomp_last_hdmaen = 0;

uint16_t WsShadowTile(int l, int sx, uint32_t wy, uint16_t hs, uint16_t ma, uint16_t rt) {
  (void)l; (void)sx; (void)wy; (void)hs; (void)ma; return rt;
}
bool WsShadowLayerActive(int l) { (void)l; return false; }
bool WsShadowWorldPixel(int l, int sx, uint32_t y, uint16_t s, int32_t *wx, int32_t *wy) {
  (void)l; (void)sx; (void)y; (void)s; (void)wx; (void)wy; return false;
}
uint32_t WsShadowWorldX(int l) { (void)l; return 0; }
uint32_t WsShadowWorldY(int l) { (void)l; return 0; }
uint32_t WsShadowPresentWorldY(int l, int sx) { (void)l; (void)sx; return 0; }
uint32_t WsShadowScrollX(int l) { (void)l; return 0; }
uint32_t WsShadowScrollY(int l) { (void)l; return 0; }
void WsShadowOnVramWrite(uint16_t wa, uint16_t v) { (void)wa; (void)v; }

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      return 1;                                                                \
    }                                                                          \
  } while (0)

/* ---- In-process spy implementation of recomp_remix_api.h ---- */

struct RrmxContext {
  int dummy;
};

static RrmxContext s_spy_ctx;
static RrmxSprite2D s_last_sprites[RECOMP_REMIX_MAX_SPRITES];
static uint32_t s_last_sprite_pixels[RECOMP_REMIX_MAX_SPRITES][64 * 64];
static size_t s_last_sprite_count = 0;

static RrmxLayer2D s_last_layers[RECOMP_REMIX_MAX_LAYERS];
static uint32_t s_last_layer0_row0[512];
static size_t s_last_layer_count = 0;
static bool s_destroy_saw_tap_bound = false;
static uint32_t s_spy_out_px[4];
static int s_spy_out_w = 0;
static int s_spy_out_h = 0;
static bool s_spy_device_lost = false;
static int s_spy_destroy_calls = 0;

uint32_t rrmx_api_version(void) { return RECOMP_REMIX_API_VERSION; }
void rrmx_api_get_build_info(RrmxBuildInfo *out) {
  memset(out, 0, sizeof(*out));
  out->api_version = RECOMP_REMIX_API_VERSION;
  out->core_present = true;
  out->platform_supported = true;
  out->core_version = "spy-1.0.0";
  out->version_tag = "remix-spy-1.0.0";
  out->default_backend = "spy";
}
bool rrmx_api_core_present(void) { return true; }
bool rrmx_api_platform_supported(char *buf, size_t cap) {
  if (buf && cap) buf[0] = '\0';
  return true;
}
RrmxStatus rrmx_api_create(const RrmxCreateDesc *desc, RrmxContext **out_ctx,
                           char *err, size_t cap) {
  (void)desc; (void)err; (void)cap;
  *out_ctx = &s_spy_ctx;
  return RRMX_STATUS_OK;
}
void rrmx_api_destroy(RrmxContext *ctx) {
  (void)ctx;
  s_spy_destroy_calls++;
  /* Defect #4 check: when destroy runs, PPU tap surfaces must still be bound
   * (destroy called BEFORE snes_free_tap_surfaces / buffer free!). */
  s_destroy_saw_tap_bound =
      (g_snes && g_snes->ppu && g_snes->ppu->tapRenderBuffer[0] != NULL);
}
void rrmx_api_submit_layers_2d(RrmxContext *ctx, const RrmxLayer2D *layers, size_t count) {
  (void)ctx;
  s_last_layer_count = count < RECOMP_REMIX_MAX_LAYERS ? count : RECOMP_REMIX_MAX_LAYERS;
  for (size_t i = 0; i < s_last_layer_count; ++i) {
    s_last_layers[i] = layers[i];
    if (layers[i].layer_id == 0 && layers[i].pixels_argb && layers[i].width <= 512) {
      memcpy(s_last_layer0_row0, layers[i].pixels_argb,
             (size_t)layers[i].width * sizeof(uint32_t));
    }
  }
}
void rrmx_api_submit_sprites_2d(RrmxContext *ctx, const RrmxSprite2D *sprites, size_t count) {
  (void)ctx;
  s_last_sprite_count = count < RECOMP_REMIX_MAX_SPRITES ? count : RECOMP_REMIX_MAX_SPRITES;
  for (size_t i = 0; i < s_last_sprite_count; ++i) {
    s_last_sprites[i] = sprites[i];
    if (sprites[i].pixels_argb) {
      size_t n = (size_t)sprites[i].w * (size_t)sprites[i].h;
      if (n <= 64u * 64u) {
        memcpy(s_last_sprite_pixels[i], sprites[i].pixels_argb, n * sizeof(uint32_t));
      }
    }
  }
}
void rrmx_api_submit_frame_3d(RrmxContext *ctx, const RrmxFrame3D *frame) {
  (void)ctx; (void)frame;
}
bool rrmx_api_on_frame_argb(RrmxContext *ctx, uint32_t *pixels, size_t stride, int w, int h) {
  (void)ctx; (void)pixels; (void)stride; (void)w; (void)h;
  return false;
}
bool rrmx_api_get_output_frame_argb(const RrmxContext *ctx, const uint32_t **out_px,
                                    int *out_w, int *out_h, int *out_sc) {
  (void)ctx;
  if (s_spy_out_w <= 0 || s_spy_out_h <= 0) return false;
  if (out_px) *out_px = s_spy_out_px;
  if (out_w) *out_w = s_spy_out_w;
  if (out_h) *out_h = s_spy_out_h;
  if (out_sc) *out_sc = 2;
  return true;
}
bool rrmx_api_has_active_overrides(const RrmxContext *ctx) { (void)ctx; return false; }
/* A real core reports "none" once its GPU device is gone. */
const char *rrmx_api_active_backend_name(const RrmxContext *ctx) {
  (void)ctx;
  return s_spy_device_lost ? "none" : "spy";
}
const char *rrmx_api_status_message(RrmxStatus st) { (void)st; return "ok"; }

static uint32_t s_fb512[512 * 224];

#define RRMX_LOSS_NOTICE "Visual Remix disabled after GPU device loss."
#define RRMX_LOSS_LOG "[snes_remix] " RRMX_LOSS_NOTICE " Running normally.\n"

#if RRMX_HOST_FIXES_MODS
/* ---- Spy mod runtime: just the calls snes_remix.c makes ---- */
#define RRMX_SPY_PKG "example.visual-remix"
void snes_text_xlate_on_vram_write_c(uint16_t wa, uint16_t v) { (void)wa; (void)v; }
static void (*s_mod_reset_cb)(void) = NULL;
static void (*s_mod_activate_cb)(void) = NULL;
static int (*s_mod_notice_cb)(const char *, const char *, char *, uint32_t) = NULL;
static int s_mod_refresh_calls = 0;
static int s_mod_refresh_had_notice = 0;
static char s_mod_refresh_notice[256];

int snes_mod_register_reset_callback(void (*callback)(void)) {
  s_mod_reset_cb = callback;
  return 1;
}
int snes_mod_register_data_presentation_plugin(const char *id, void (*callback)(void)) {
  if (!id || strcmp(id, SNES_REMIX_MOD_PLUGIN_ID) != 0) return 0;
  s_mod_activate_cb = callback;
  return 1;
}
int snes_mod_register_plugin_notice(
    const char *id, int (*callback)(const char *, const char *, char *, uint32_t)) {
  if (!id || strcmp(id, SNES_REMIX_MOD_PLUGIN_ID) != 0) return 0;
  s_mod_notice_cb = callback;
  return 1;
}
int snes_mod_runtime_active_plugin_package_c(const char *plugin_id, char *package_id,
                                             uint32_t package_cap, char *feature_id,
                                             uint32_t feature_cap) {
  (void)feature_id; (void)feature_cap;
  if (!plugin_id || strcmp(plugin_id, SNES_REMIX_MOD_PLUGIN_ID) != 0) return 0;
  if (package_id && package_cap) snprintf(package_id, package_cap, "%s", RRMX_SPY_PKG);
  return 1;
}
int snes_mod_runtime_package_root_c(const char *package_id, const char *version,
                                    char *out, uint32_t cap) {
  (void)package_id; (void)version;
  if (out && cap) snprintf(out, cap, "%s", "rrmx_host_fixes_no_such_root");
  return 1;
}
/* What the real runtime does on a refresh: ask the notice callback again. The
 * answer is recorded here, so the test sees what the Mods tab would show at
 * the moment of the refresh, not later. */
void snes_mod_runtime_refresh_notices_c(void) {
  s_mod_refresh_calls++;
  s_mod_refresh_notice[0] = '\0';
  s_mod_refresh_had_notice =
      s_mod_notice_cb ? s_mod_notice_cb(RRMX_SPY_PKG, "", s_mod_refresh_notice,
                                        (uint32_t)sizeof(s_mod_refresh_notice))
                      : 0;
}
#endif

/* Runs one frame through the lost-device path with stderr captured.
 * Returns 0 when the remix shut down and logged exactly the one line. */
static int run_device_loss_frame(bool external) {
  char err_path[96];
  char got[512];
  snprintf(err_path, sizeof(err_path), "rrmx_host_fixes_stderr_%d_%lu.tmp",
           RRMX_HOST_FIXES_MODS, (unsigned long)RRMX_GETPID());
  const int destroys_before = s_spy_destroy_calls;
  fflush(stderr);
  int saved = RRMX_DUP(RRMX_FILENO(stderr));
  FILE *err_file = fopen(err_path, "wb+");
  if (saved < 0 || !err_file ||
      RRMX_DUP2(RRMX_FILENO(err_file), RRMX_FILENO(stderr)) < 0) {
    if (saved >= 0) RRMX_CLOSE(saved);
    if (err_file) fclose(err_file);
    (void)remove(err_path);
    return 1;
  }

  s_spy_device_lost = true;
  if (external) {
    snes_remix_on_external_frame((uint8_t *)s_fb512, 256u * sizeof(uint32_t), 256, 224);
  } else {
    snes_remix_on_frame((uint8_t *)s_fb512, 256u * sizeof(uint32_t), 256, 224);
  }
  const bool active_after = snes_remix_is_active();
  /* Already shut down: further frames must stay silent. */
  snes_remix_on_frame((uint8_t *)s_fb512, 256u * sizeof(uint32_t), 256, 224);
  snes_remix_on_external_frame((uint8_t *)s_fb512, 256u * sizeof(uint32_t), 256, 224);
  s_spy_device_lost = false;

  fflush(stderr);
  (void)RRMX_DUP2(saved, RRMX_FILENO(stderr));
  RRMX_CLOSE(saved);
  size_t n = 0u;
  if (fseek(err_file, 0, SEEK_SET) == 0) n = fread(got, 1u, sizeof(got) - 1u, err_file);
  got[n] = '\0';
  fclose(err_file);
  (void)remove(err_path);

  if (active_after) return 2;
  if (s_spy_destroy_calls != destroys_before + 1) return 3;
  if (strcmp(got, RRMX_LOSS_LOG) != 0) {
    fprintf(stderr, "FAIL: device-loss log was \"%s\"\n", got);
    return 4;
  }
  return 0;
}

int main(void) {
  Snes snes;
  memset(&snes, 0, sizeof(snes));
  snes.ppu = ppu_init();
  CHECK(snes.ppu != NULL);
  g_snes = &snes;

  CHECK(snes_remix_activate_package("test-game", "Test Game", "dummy_root", "remix.json",
                                    NULL, 0u) == RRMX_STATUS_OK);
  CHECK(snes_remix_is_active());

  /* Set up PPU with two identical 8x8 sprites at different tiles (1 and 42) and
   * different palettes (0 and 5), placed at Y=20 and Y=40, plus BG1 color at x=0. */
  Ppu *ppu = snes.ppu;
  ppu_reset(ppu);
  memset(ppu->vram, 0, sizeof(ppu->vram));
  memset(ppu->cgram, 0, sizeof(ppu->cgram));
  for (int i = 0; i < 128; ++i) ppu->oam[i * 2] = 0xE000u; /* Y=224: offscreen even for 32px height */
  memset(ppu->highOam, 0, sizeof(ppu->highOam));

  ppu->inidisp = 0x0Fu;
  ppu->bgmode = 1;
  ppu->bgXsc[0] = 0x30;
  ppu->bgTileAdr = 0x0001;
  ppu->screenEnabled[0] = 0x11;
  ppu->cgram[1] = 0x001Fu;    /* BG1 red */
  ppu->cgram[129] = 0x03E0u;  /* OBJ pal 0 color 1 = green */
  ppu->cgram[128 + 5 * 16 + 1] = 0x7C00u; /* OBJ pal 5 color 1 = blue */

  /* BG1 tile 1 at VRAM 0x1000: solid color 1. Place it at the tile scrolled
   * onto screen (x=0, y=0) when hScroll=123, vScroll=45, leaving x=128 empty. */
  for (int r = 0; r < 8; ++r) ppu->vram[0x1000 + 16 + r] = 0x00FFu;
  for (int ty = 5; ty <= 7; ++ty) {
    ppu->vram[0x3000 + ty * 32 + 15] = 0x0001u;
    ppu->vram[0x3000 + ty * 32 + 16] = 0x0001u;
  }

  /* Identical OBJ tile pixels at tile 1 and tile 42 (VRAM 0x0000 base) */
  for (int r = 0; r < 8; ++r) {
    ppu->vram[1 * 16 + r] = 0x00AAu;
    ppu->vram[42 * 16 + r] = 0x00AAu;
  }

  /* Slot 0: x=10, y=20, tile=1, pal=0 */
  ppu->oam[0] = (uint16_t)((20 << 8) | 10);
  ppu->oam[1] = 0x0001u;
  /* Slot 1: x=50, y=40, tile=42, pal=5 (bits 9..11 = 5 -> 0x0A00) */
  ppu->oam[2] = (uint16_t)((40 << 8) | 50);
  ppu->oam[3] = (uint16_t)(0x0A00u | 42u);

  ppu->hScroll[0] = 123;
  ppu->vScroll[0] = 45;

  snes_remix_prepare_frame();
  PpuBeginDrawing(ppu, (uint8_t *)s_fb512, 256u * sizeof(uint32_t), kPpuRenderFlags_NewRenderer);
  ppu_runLine(ppu, 0);
  for (int line = 1; line <= 224; ++line) ppu_runLine(ppu, line);

  /* Capture pre-rewind state (as CaptureSimulationFrame does before run-ahead rewind). */
  snes_remix_capture_ppu_state();

  /* Defect #5: Now simulate run-ahead REWIND clobbering OAM and scroll registers! */
  ppu->oam[0] = (uint16_t)((99 << 8) | 99);
  ppu->hScroll[0] = 999;
  ppu->vScroll[0] = 888;

  /* Submit on a 256-wide frame first. */
  snes_remix_on_frame((uint8_t *)s_fb512, 256u * sizeof(uint32_t), 256, 224);

  CHECK(s_last_sprite_count == 2u);
  /* Defect #1 & #5: Sprite Y == 20 (NOT 21, and NOT rewound 99!), X == 10. */
  CHECK(s_last_sprites[0].x == 10 && s_last_sprites[0].y == 20);
  CHECK(s_last_sprites[1].x == 50 && s_last_sprites[1].y == 40);
  /* Defect #3: Pixel-only hash64 identical across different tile slot & palette! */
  CHECK(s_last_sprites[0].hash64 == s_last_sprites[1].hash64);
  CHECK(s_last_sprites[0].tile_id == 1 && s_last_sprites[1].tile_id == 42);
  CHECK(s_last_sprites[0].palette_id == 0 && s_last_sprites[1].palette_id == 5);
  /* Defect #5: Pre-rewind scroll preserved! */
  CHECK(s_last_layer_count == 5u);
  CHECK(s_last_layers[0].scroll_x == 123 && s_last_layers[0].scroll_y == 45);
  /* Defect #8: BG3 z_plane is NOT hardcoded as HUD (4)! */
  CHECK(s_last_layers[2].layer_id == 2 && s_last_layers[2].z_plane != 4u);

  /* Defect #2: On 512-wide hi-res frame, 256-wide tapped BG1 is doubled 2x
   * (column 0 and 1 both red, NOT centered at column 128!), and sprite X/W doubled 2x! */
  uint32_t expected_bg1_col0 = s_last_layer0_row0[0];
  CHECK((expected_bg1_col0 >> 24) != 0u);
  snes_remix_on_frame((uint8_t *)s_fb512, 512u * sizeof(uint32_t), 512, 224);
  CHECK(s_last_layers[0].width == 512);
  CHECK(s_last_layer0_row0[0] == expected_bg1_col0 &&
        s_last_layer0_row0[1] == expected_bg1_col0);
  CHECK(s_last_layer0_row0[128] == 0u); /* NOT centered at 128! */
  CHECK(s_last_sprites[0].x == 20 && s_last_sprites[0].w == 16);

  /* Defect #8b: 16x32 vertical flip flips each 16x16 half in place (ppu_objFlipRow). */
  ppu_reset(ppu);
  memset(ppu->vram, 0, sizeof(ppu->vram));
  memset(ppu->cgram, 0, sizeof(ppu->cgram));
  for (int i = 0; i < 128; ++i) ppu->oam[i * 2] = 0xE000u; /* Y=224: offscreen even for 32px height */
  memset(ppu->highOam, 0, sizeof(ppu->highOam));
  ppu->obsel = (uint8_t)(6u << 5); /* size_sel 6: small=16x32, large=32x64 */
  ppu->cgram[129] = 0x001Fu; /* color 1 = red */
  ppu->cgram[130] = 0x03E0u; /* color 2 = green */
  /* Top half row 0 (tile 0, row 0): color 1 (red).
   * Bottom half row 0 (tile 0x20, row 0, i.e. src_y=16): color 2 (green). */
  ppu->vram[0 * 16 + 0] = 0x00FFu;       /* tile 0, row 0 -> ci=1 */
  ppu->vram[0x20 * 16 + 0] = 0xFF00u;    /* tile 0x20, row 0 -> ci=2 */
  ppu->oam[0] = (uint16_t)((16 << 8) | 16);
  ppu->oam[1] = 0x8000u; /* tile 0, vflip=1 */

  snes_remix_capture_ppu_state();
  snes_remix_on_frame((uint8_t *)s_fb512, 256u * sizeof(uint32_t), 256, 224);
  CHECK(s_last_sprite_count == 1u);
  CHECK(s_last_sprites[0].w == 16 && s_last_sprites[0].h == 32 && s_last_sprites[0].vflip);
  /* Under per-half flip: src_y=0 (red) -> dst_y=15; src_y=16 (green) -> dst_y=31!
   * (Wrong whole-height flip would have put red at dst_y=31 and green at dst_y=15!) */
  uint32_t px_row15 = s_last_sprite_pixels[0][15 * 16 + 0];
  uint32_t px_row31 = s_last_sprite_pixels[0][31 * 16 + 0];
  CHECK(((px_row15 >> 16) & 0xFFu) > 200u && ((px_row15 >> 8) & 0xFFu) == 0u); /* red at row 15 */
  CHECK(((px_row31 >> 8) & 0xFFu) > 200u && ((px_row31 >> 16) & 0xFFu) == 0u); /* green at row 31 */

  /* Defect #9a: Widescreen HUD OAM adjustment matches PpuAdjustWidescreenHudOamX
   * across left, middle, right zones and wrapped raw_y >= 224 for both full_budget
   * and live-margin modes. */
  for (int full_budget = 0; full_budget <= 1; ++full_budget) {
    ppu_reset(ppu);
    memset(ppu->vram, 0, sizeof(ppu->vram));
    memset(ppu->cgram, 0, sizeof(ppu->cgram));
    for (int i = 0; i < 128; ++i) ppu->oam[i * 2] = 0xE000u;
    memset(ppu->highOam, 0, sizeof(ppu->highOam));
    ppu->obsel = 0x00; /* 8x8 */
    ppu->cgram[129] = 0x001Fu;
    for (int r = 0; r < 8; ++r) ppu->vram[1 * 16 + r] = 0x00FFu;

    ppu->extraLeftRight = 43;
    ppu->extraFrameLeft = 20;
    ppu->extraFrameRight = 66;
    ppu->extraLeftCur = 12;
    ppu->extraRightCur = 30;
    ppu->wsHudOamHeight = 58;
    ppu->wsHudSplitHeight = (uint8_t)((full_budget ? 0x80u : 0x00u) | 58u);
    ppu->wsHudLeftEnd = 80;
    ppu->wsHudRightStart = 176;
    ppu->wsHudOamFirstSlot = 0;
    ppu->wsHudOamSlots = 4;

    /* Slot 0: left zone (x=10, y=12) */
    ppu->oam[0] = (uint16_t)((12u << 8) | 10u);
    ppu->oam[1] = 0x0001u;
    /* Slot 1: middle zone (x=120, y=12) */
    ppu->oam[2] = (uint16_t)((12u << 8) | 120u);
    ppu->oam[3] = 0x0001u;
    /* Slot 2: right zone (x=200, y=12) */
    ppu->oam[4] = (uint16_t)((12u << 8) | 200u);
    ppu->oam[5] = 0x0001u;
    /* Slot 3: wrapped bottom/top HUD row (raw_y=252 -> sy=-4, x=120) */
    ppu->oam[6] = (uint16_t)((252u << 8) | 120u);
    ppu->oam[7] = 0x0001u;

    snes_remix_capture_ppu_state();
    snes_remix_on_frame((uint8_t *)s_fb512, 342u * sizeof(uint32_t), 342, 224);
    CHECK(s_last_sprite_count == 4u);
    const int left_extra = full_budget ? 20 : 12;
    const int right_extra = full_budget ? 66 : 30;
    CHECK(s_last_sprites[0].is_hud && s_last_sprites[0].x == (10 + 20 - left_extra));
    CHECK(s_last_sprites[1].is_hud && s_last_sprites[1].x == (120 + 20 + (43 - 20)));
    CHECK(s_last_sprites[2].is_hud && s_last_sprites[2].x == (200 + 20 + right_extra));
    CHECK(s_last_sprites[3].is_hud && s_last_sprites[3].y == -4 &&
          s_last_sprites[3].x == (120 + 20 + (43 - 20)));
  }

  /* Defect #9b: Tall sprite (64px) at raw_y=210 wraps past 255 -> emits BOTH
   * primary (y=210) and wrapped (y=-46) entries. */
  ppu_reset(ppu);
  memset(ppu->vram, 0, sizeof(ppu->vram));
  memset(ppu->cgram, 0, sizeof(ppu->cgram));
  for (int i = 0; i < 128; ++i) ppu->oam[i * 2] = 0xE000u;
  memset(ppu->highOam, 0, sizeof(ppu->highOam));
  ppu->obsel = (uint8_t)(2u << 5); /* size_sel 2: small=8x8, large=64x64 */
  ppu->highOam[0] = 0x02u;         /* slot 0 large */
  ppu->cgram[129] = 0x001Fu;
  for (int r = 0; r < 8; ++r) ppu->vram[0 * 16 + r] = 0x00FFu;
  ppu->oam[0] = (uint16_t)((210u << 8) | 16u);
  ppu->oam[1] = 0x0000u;
  snes_remix_capture_ppu_state();
  snes_remix_on_frame((uint8_t *)s_fb512, 256u * sizeof(uint32_t), 256, 224);
  CHECK(s_last_sprite_count == 2u);
  CHECK(s_last_sprites[0].y == 210 && s_last_sprites[1].y == -46);

  /* Defect #9c: OBJ interlace halves submitted height (16x16 -> 16x8) and
   * samples even rows on evenFrame=true, odd rows on evenFrame=false. */
  ppu_reset(ppu);
  memset(ppu->vram, 0, sizeof(ppu->vram));
  memset(ppu->cgram, 0, sizeof(ppu->cgram));
  for (int i = 0; i < 128; ++i) ppu->oam[i * 2] = 0xE000u;
  memset(ppu->highOam, 0, sizeof(ppu->highOam));
  ppu->setini = 0x02u;             /* OBJ interlace ON */
  ppu->obsel = (uint8_t)(3u << 5); /* size_sel 3: small=16x16 */
  ppu->cgram[129] = 0x001Fu;       /* row 0: red */
  ppu->cgram[130] = 0x03E0u;       /* row 1: green */
  ppu->vram[0 * 16 + 0] = 0x00FFu; /* VRAM row 0 -> ci=1 (red) */
  ppu->vram[0 * 16 + 1] = 0xFF00u; /* VRAM row 1 -> ci=2 (green) */
  ppu->oam[0] = (uint16_t)((16u << 8) | 16u);
  ppu->oam[1] = 0x0000u;
  ppu->evenFrame = true;
  snes_remix_capture_ppu_state();
  snes_remix_on_frame((uint8_t *)s_fb512, 256u * sizeof(uint32_t), 256, 224);
  CHECK(s_last_sprite_count == 1u);
  CHECK(s_last_sprites[0].w == 16 && s_last_sprites[0].h == 8);
  CHECK(((s_last_sprite_pixels[0][0] >> 16) & 0xFFu) > 200u &&
        ((s_last_sprite_pixels[0][0] >> 8) & 0xFFu) == 0u);
  ppu->evenFrame = false;
  snes_remix_capture_ppu_state();
  snes_remix_on_frame((uint8_t *)s_fb512, 256u * sizeof(uint32_t), 256, 224);
  CHECK(s_last_sprite_count == 1u);
  CHECK(s_last_sprites[0].w == 16 && s_last_sprites[0].h == 8);
  CHECK(((s_last_sprite_pixels[0][0] >> 8) & 0xFFu) > 200u &&
        ((s_last_sprite_pixels[0][0] >> 16) & 0xFFu) == 0u);

  /* Defect #9d: 16384 output dimension clamp rejects 16385x448 and accepts 512x448. */
  {
    const uint32_t *out_px = NULL;
    int out_w = 0, out_h = 0;
    s_spy_out_w = RECOMP_REMIX_MAX_OUTPUT_DIM + 1;
    s_spy_out_h = 448;
    CHECK(!snes_remix_get_hd_frame(&out_px, &out_w, &out_h));
    s_spy_out_w = 512;
    s_spy_out_h = 448;
    CHECK(snes_remix_get_hd_frame(&out_px, &out_w, &out_h));
    CHECK(out_px == s_spy_out_px && out_w == 512 && out_h == 448);
    s_spy_out_w = 0;
    s_spy_out_h = 0;
  }

  /* Follow-up #10: widescreen sprite X is the renderer's decode. Raw X is nine
   * bits; PpuDecodeOamX resolves it with the producer's full coordinate
   * (wsOamFullX) and the right-margin hints (wsOamRightHint). */
  ppu_reset(ppu);
  memset(ppu->vram, 0, sizeof(ppu->vram));
  memset(ppu->cgram, 0, sizeof(ppu->cgram));
  for (int i = 0; i < 128; ++i) ppu->oam[i * 2] = 0xE000u;
  memset(ppu->highOam, 0, sizeof(ppu->highOam));
  ppu->obsel = 0x00; /* 8x8 */
  ppu->cgram[129] = 0x001Fu;
  for (int r = 0; r < 8; ++r) ppu->vram[1 * 16 + r] = 0x00FFu;
  ppu->extraLeftRight = 43;
  ppu->extraFrameLeft = 20;
  ppu->extraFrameRight = 66;
  ppu->extraLeftCur = 12;
  ppu->extraRightCur = 30;
  /* Slot 0: raw X 300 (>= 256 + 30 wraps to -212 on a plain decode), but the
   * producer retained the full coordinate 300. */
  ppu->oam[0] = (uint16_t)((30u << 8) | (300u & 0xFFu));
  ppu->oam[1] = 0x0001u;
  ppu->highOam[0] |= 0x01u;
  PpuWsEnableOamFullX(ppu, true);
  PpuWsSetOamFullX(ppu, 0, 300);
  /* Slots 1 and 2: raw X 270 sits inside the live right margin. With strict
   * hints only the marked slot (2) stays there; slot 1 wraps to -242. */
  ppu->oam[2] = (uint16_t)((50u << 8) | (270u & 0xFFu));
  ppu->oam[3] = 0x0001u;
  ppu->highOam[0] |= 0x04u;
  ppu->oam[4] = (uint16_t)((70u << 8) | (270u & 0xFFu));
  ppu->oam[5] = 0x0001u;
  ppu->highOam[0] |= 0x10u;
  ppu->wsOamRightHintStrict = 1;
  memset(ppu->wsOamRightHint, 0, sizeof(ppu->wsOamRightHint));
  ppu->wsOamRightHint[0] = (uint8_t)(1u << 2);
  CHECK(PpuDecodeOamX(ppu, 0) == 300);
  CHECK(PpuDecodeOamX(ppu, 2) == 270 - 512);
  CHECK(PpuDecodeOamX(ppu, 4) == 270);
  snes_remix_capture_ppu_state();
  snes_remix_on_frame((uint8_t *)s_fb512, 342u * sizeof(uint32_t), 342, 224);
  /* Slot 1 is off the left of the frame and is not listed. */
  CHECK(s_last_sprite_count == 2u);
  CHECK(s_last_sprites[0].x == 300 + 20 && s_last_sprites[0].y == 30);
  CHECK(s_last_sprites[1].x == 270 + 20 && s_last_sprites[1].y == 70);
  /* A stale full coordinate (guest moved the sprite since) is ignored. */
  PpuWsSetOamFullX(ppu, 0, 301);
  CHECK(PpuDecodeOamX(ppu, 0) == 300 - 512);
  ppu_reset(ppu);

  /* Defect #4: Shutdown calls rrmx_api_destroy() BEFORE freeing tap surfaces. */
  CHECK(snes_remix_is_active());
  snes_remix_prepare_frame();
  CHECK(ppu->tapRenderBuffer[0] != NULL);
  s_destroy_saw_tap_bound = false;
  snes_remix_shutdown();
  CHECK(s_destroy_saw_tap_bound);
  CHECK(ppu->tapRenderBuffer[0] == NULL);

  /* Follow-up #11: GPU device loss, on a PPU frame and on an external frame. */
#if RRMX_HOST_FIXES_MODS
  snes_remix_register_mod_plugin();
  CHECK(s_mod_reset_cb && s_mod_activate_cb && s_mod_notice_cb);
  snes_remix_init("test-game", "Test Game");
#endif
  for (int external = 0; external <= 1; ++external) {
#if RRMX_HOST_FIXES_MODS
    /* Activated the way the mod runtime does it, so the notice is tied to the
     * enabled package. */
    s_mod_activate_cb();
    char before[256] = {0};
    CHECK(snes_remix_is_active());
    CHECK(s_mod_notice_cb(RRMX_SPY_PKG, "", before, (uint32_t)sizeof(before)) == 0);
    s_mod_refresh_calls = 0;
    s_mod_refresh_had_notice = 0;
#else
    CHECK(snes_remix_activate_package("test-game", "Test Game", "dummy_root", "remix.json",
                                      NULL, 0u) == RRMX_STATUS_OK);
#endif
    int loss_rc = run_device_loss_frame(external != 0);
    if (loss_rc != 0) {
      fprintf(stderr, "FAIL: device loss (external=%d) check %d\n", external, loss_rc);
      return 1;
    }
#if RRMX_HOST_FIXES_MODS
    /* Published by the loss itself: one refresh, and the notice was already
     * there when it ran. */
    CHECK(s_mod_refresh_calls == 1);
    CHECK(s_mod_refresh_had_notice == 1);
    CHECK(strcmp(s_mod_refresh_notice, RRMX_LOSS_NOTICE) == 0);
    /* Another package gets no such notice. */
    char other[256] = {0};
    CHECK(s_mod_notice_cb("example.other", "", other, (uint32_t)sizeof(other)) == 0);
    /* Disabling the package clears it. */
    s_mod_reset_cb();
    char after[256] = {0};
    CHECK(s_mod_notice_cb(RRMX_SPY_PKG, "", after, (uint32_t)sizeof(after)) == 0);
#endif
  }

  ppu_free(snes.ppu);
  g_snes = NULL;
  printf("PASS: snes_remix_host_fixes_test (mods=%d, Part 3 host defects, widescreen "
         "sprite X, device loss)\n", RRMX_HOST_FIXES_MODS);
  return 0;
}
