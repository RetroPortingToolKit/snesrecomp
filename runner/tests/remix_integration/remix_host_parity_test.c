/* SPDX-License-Identifier: MIT
 * Real desktop host off-path parity test (compiles runner/src/desktop/host_main.c).
 *
 * Verifies with NO remix package active (against stub, public sample core, and
 * private recomp-remix-core when RECOMP_REMIX_CORE_DIR is set):
 *   1. All 10 standard RtlDrawPpuFrame() presented frames and all 10 external
 *      g_game->present_frame() presented frames match hardcoded 64-bit FNV-1a
 *      golden hashes computed from pure `main` (commit eab7bcb4).
 *   2. snes_remix_is_active() stays false and PPU tapRenderBuffer[0..4] remain
 *      NULL after every frame.
 *   3. snesrecomp_opengl_set_bypass_hd() is never called off-path.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "desktop/host_main.c"

Config g_config;
Ppu *g_ppu = NULL;
Snes *g_snes = NULL;
const RtlGameInfo *g_rtl_game_info = NULL;
int snes_frame_counter = 0;

static uint32_t s_presented[256 * 224];
static uint32_t s_ext_buf[256 * 224];
static int s_ext_frame = 0;
static int s_bypass_hd_calls = 0;

static void stub_get_output_size(int *w, int *h) {
  if (w) *w = 256;
  if (h) *h = 224;
}
static void stub_begin_draw(int w, int h, uint8 **pixels, int *pitch) {
  (void)w;
  (void)h;
  *pixels = (uint8 *)s_presented;
  *pitch = w * 4;
}
static void stub_end_draw(void) {}

void RtlWidescreenPresent(uint8 *dst, size_t dst_pitch, const uint8 *src, int width, int height) {
  for (int y = 0; y < height; ++y) {
    memcpy(dst + (size_t)y * dst_pitch, src + (size_t)y * 256u * 4u, (size_t)width * 4u);
  }
}
uint32_t crc32_update(uint32_t c, const uint8_t *b, size_t n) { (void)b; (void)n; return c; }
void FrameDump_Present(uint32_t frame, const uint8_t *bgra, uint32_t pitch,
                       uint32_t width, uint32_t height) {
  (void)frame; (void)bgra; (void)pitch; (void)width; (void)height;
}
void FrameDump_Ppu(uint32_t frame, const struct Ppu *ppu) { (void)frame; (void)ppu; }
bool HeadlessCapture_Enabled(void) { return true; }
bool HeadlessCapture_FrameWanted(uint32_t frame) { (void)frame; return false; }
void HeadlessCapture_Present(const uint8_t *bgra, int pitch, int w, int h,
                             int vx, int vy, int vw, int vh, uint32_t frame) {
  (void)bgra; (void)pitch; (void)w; (void)h;
  (void)vx; (void)vy; (void)vw; (void)vh; (void)frame;
}
void SnesPresentationHistoryRecord(const uint8_t *pixels, size_t pitch, int width, int height) {
  (void)pixels; (void)pitch; (void)width; (void)height;
}
bool SnesSecondaryViewsPresent(SDL_Window *primary, const uint8_t *field,
                               int width, int height, SnesSecondaryViewCallback *describe) {
  (void)primary; (void)field; (void)width; (void)height; (void)describe;
  return true;
}
void host_report_breadcrumb(const char *fmt, ...) { (void)fmt; }
void host_report_fatal(const char *msg) { (void)msg; abort(); }
int snesrecomp_notice_fatal(const char *title, const char *text) {
  (void)title; (void)text; abort(); return 0;
}
int snes_osd_image(const uint32_t **pixels, int *w, int *h) {
  if (pixels) *pixels = NULL;
  if (w) *w = 0;
  if (h) *h = 0;
  return 0;
}
void snes_osd_present_done(void) {}
int snes_osd_volume_image(const uint32_t **pixels, int *w, int *h) {
  if (pixels) *pixels = NULL;
  if (w) *w = 0;
  if (h) *h = 0;
  return 0;
}
void snes_ovl_blit_panel_rect(uint8_t *dst, int pitch, int dst_w, int dst_h,
                              const uint32_t *panel, int panel_w, int panel_h,
                              int rx, int ry, int rw, int rh) {
  (void)dst; (void)pitch; (void)dst_w; (void)dst_h;
  (void)panel; (void)panel_w; (void)panel_h;
  (void)rx; (void)ry; (void)rw; (void)rh;
}
int snesrecomp_opengl_hd_stats(struct SnesHdGpuStats *stats) { (void)stats; return 0; }
void snesrecomp_opengl_set_bypass_hd(int bypass) { (void)bypass; s_bypass_hd_calls++; }
void snesrecomp_opengl_set_hd(const SnesHdFrame *hd, const uint32_t *osd, size_t pitch) {
  (void)hd; (void)osd; (void)pitch;
}
void snesrecomp_opengl_set_horizontal_scale(int scale) { (void)scale; }
int snesrecomp_opengl_shader_loaded(void) { return 0; }
void snesrecomp_opengl_video_info(const char **gpu, const char **vendor,
                                  const char **driver, int *vsync) {
  (void)gpu; (void)vendor; (void)driver; (void)vsync;
}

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

/* Hardcoded golden hashes computed independently from pure `main` (eab7bcb4). */
static const uint64_t kMainStdHashes[10] = {
    0xeddd6683c25b38a5ULL,
    0xb9e8dc40ae2230e5ULL,
    0xae83ea5d23e10f65ULL,
    0x47f323bdb8112025ULL,
    0xa2cc66db99177f65ULL,
    0xbb79f120fd8af425ULL,
    0x009b372483355425ULL,
    0x343ae948aba91565ULL,
    0xd398d8378a8df765ULL,
    0x621635b3da078025ULL,
};

static const uint64_t kMainExtHashes[10] = {
    0x566d021b70f1fb25ULL,
    0x280ab23214a12d25ULL,
    0xdcee51fc16a0d725ULL,
    0x9d6bacf5ae355b25ULL,
    0x2429cf81f7bf1725ULL,
    0x7794f3b663060525ULL,
    0xdeec1bc863574125ULL,
    0x6bb99d422016b725ULL,
    0x0bf0a0def7c39d25ULL,
    0x87ae10b5a8730925ULL,
};

static void setup_scene(Ppu *ppu, int frame) {
  ppu_reset(ppu);
  memset(ppu->vram, 0, sizeof(ppu->vram));
  memset(ppu->cgram, 0, sizeof(ppu->cgram));
  for (int i = 0; i < 128; ++i) ppu->oam[i * 2] = 0xF000u;
  memset(ppu->highOam, 0, sizeof(ppu->highOam));
  ppu->cgram[0] = (uint16_t)((frame * 3) & 0x1Fu);
  ppu->cgram[1] = 0x001Fu;
  ppu->cgram[17] = 0x03E0u;
  ppu->cgram[2] = 0x7C00u;
  ppu->cgram[0x81] = 0x03FFu;
  for (int row = 0; row < 8; ++row) {
    ppu->vram[0x1000 + 16 + row] = (uint16_t)(0x00AAu ^ (frame << 2));
    ppu->vram[0x2000 + 16 + row] = 0xFF00u;
    ppu->vram[16 + row] = 0x00FFu;
  }
  for (int i = 0; i < 0x400; ++i) {
    ppu->vram[0x3000 + i] = 0x0001u;
    ppu->vram[0x3400 + i] = 0x0401u;
    ppu->vram[0x3800 + i] = 0x0002u;
  }
  ppu->inidisp = 0x0Fu;
  ppu->bgmode = 1;
  ppu->bgXsc[0] = 0x30;
  ppu->bgXsc[1] = 0x34;
  ppu->bgXsc[2] = 0x38;
  ppu->bgTileAdr = 0x0211;
  ppu->obsel = 0x00;
  ppu->screenEnabled[0] = 0x15;
  ppu->screenEnabled[1] = 0x02;
  ppu->hScroll[0] = (uint16_t)(frame * 7);
  ppu->vScroll[0] = (uint16_t)(frame * 3);
  ppu->oam[0] = (uint16_t)(((24 + frame * 4) << 8) | (32 + frame * 5));
  ppu->oam[1] = 0x3001u;
}

static void fake_draw_ppu_frame(void) {
  ppu_runLine(g_ppu, 0);
  for (int line = 1; line <= 224; ++line) ppu_runLine(g_ppu, line);
}

static int fake_present_frame(const uint8_t *src, int sw, int sh, int dw, int dh,
                              SnesDesktopPresentSurface *out) {
  (void)src; (void)sw; (void)sh; (void)dw; (void)dh;
  for (int y = 0; y < 224; ++y) {
    for (int x = 0; x < 256; ++x) {
      s_ext_buf[y * 256 + x] =
          0xFF000000u |
          (uint32_t)(((x + s_ext_frame * 13) & 0xFF) << 16) |
          (uint32_t)(((y + s_ext_frame * 7) & 0xFF) << 8) |
          (uint32_t)((x ^ y ^ s_ext_frame) & 0xFF);
    }
  }
  out->pixels = s_ext_buf;
  out->pitch = 256u * 4u;
  out->width = 256;
  out->height = 224;
  return 1;
}

static uint64_t fnv1a(const uint32_t *px, size_t n) {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < n; ++i) {
    uint32_t v = px[i];
    h ^= (uint64_t)(v & 0xFFu); h *= 1099511628211ULL;
    h ^= (uint64_t)((v >> 8) & 0xFFu); h *= 1099511628211ULL;
    h ^= (uint64_t)((v >> 16) & 0xFFu); h *= 1099511628211ULL;
    h ^= (uint64_t)((v >> 24) & 0xFFu); h *= 1099511628211ULL;
  }
  return h;
}

int main(void) {
  Snes snes;
  memset(&snes, 0, sizeof(snes));
  g_ppu = ppu_init();
  CHECK(g_ppu != NULL);
  snes.ppu = g_ppu;
  g_snes = &snes;

  g_config.new_renderer = true;
  g_config.output_method = kOutputMethod_SDL;
  g_ppu_render_flags = kPpuRenderFlags_NewRenderer;
  g_renderer_funcs.GetOutputSize = stub_get_output_size;
  g_renderer_funcs.BeginDraw = stub_begin_draw;
  g_renderer_funcs.EndDraw = stub_end_draw;

  static SnesDesktopHostGame game;
  memset(&game, 0, sizeof(game));
  game.frame_width = 256;
  game.frame_height = 224;
  static RtlGameInfo info;
  memset(&info, 0, sizeof(info));
  info.draw_ppu_frame = fake_draw_ppu_frame;
  g_game = &game;
  g_rtl_game_info = &info;

  snes_remix_init("example-game-us", "Example Game");
  CHECK(!snes_remix_is_active());

  for (int f = 0; f < 10; ++f) {
    g_present_frame = (unsigned)f;
    snes_frame_counter = f + 1;
    setup_scene(g_ppu, f);
    memset(s_presented, 0, sizeof(s_presented));
    CaptureSimulationFrame((unsigned)f);
    DrawPpuFrameWithPerfImpl();
    CHECK(fnv1a(s_presented, 256u * 224u) == kMainStdHashes[f]);
    CHECK(!snes_remix_is_active());
    for (int t = 0; t < kPpuOverlaySource_Count; ++t) {
      CHECK(g_ppu->tapRenderBuffer[t] == NULL);
    }
  }

  game.present_frame = fake_present_frame;
  for (int f = 0; f < 10; ++f) {
    s_ext_frame = f;
    g_present_frame = (unsigned)f;
    snes_frame_counter = f + 1;
    memset(s_presented, 0, sizeof(s_presented));
    DrawPpuFrameWithPerfImpl();
    CHECK(fnv1a(s_presented, 256u * 224u) == kMainExtHashes[f]);
    CHECK(!snes_remix_is_active());
    for (int t = 0; t < kPpuOverlaySource_Count; ++t) {
      CHECK(g_ppu->tapRenderBuffer[t] == NULL);
    }
  }

  CHECK(s_bypass_hd_calls == 0);
  snes_remix_shutdown();
  ppu_free(g_ppu);
  g_ppu = NULL;
  g_snes = NULL;
  printf("PASS: snes_remix_host_parity_test (mode=%d, 10/10 std + 10/10 ext match pure main)\n",
         RRMX_TEST_MODE);
  return 0;
}
