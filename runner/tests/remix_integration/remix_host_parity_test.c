/* SPDX-License-Identifier: MIT
 * Real desktop host off-path parity test (compiles runner/src/desktop/host_main.c
 * with SNESRECOMP_ENABLE_MODS=1 on Windows, Linux, and macOS).
 *
 * Verifies with NO remix package active (against stub, public sample core, and
 * private recomp-remix-core when RECOMP_REMIX_CORE_DIR is set):
 *   1. snes_remix_format_build_version(), snes_remix_register_mod_plugin(),
 *      empty-catalog mod_runtime init/commit/activate, snes_remix_init(),
 *      all frames, and snes_remix_shutdown() emit ZERO bytes to stderr.
 *   2. All 10 standard RtlDrawPpuFrame() presented frames and all 10 external
 *      g_game->present_frame() presented frames match hardcoded 64-bit FNV-1a
 *      golden hashes computed from pure `main` (commit eab7bcb4).
 *   3. Frozen overlay backdrop (g_frozen_frame and PresentFrozenWithOverlay()
 *      at 512x448, both bare and with a semi-transparent overlay panel) matches
 *      exact 2x nearest-neighbor scaling of the standard frame and stays
 *      unchanged across external off-path presents.
 *   4. snes_remix_is_active() stays false, PPU tapRenderBuffer[0..4] remain
 *      NULL after every frame, and snesrecomp_opengl_set_bypass_hd() is never
 *      called off-path.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#define RRMX_DUP _dup
#define RRMX_DUP2 _dup2
#define RRMX_CLOSE _close
#define RRMX_FILENO _fileno
#define RRMX_GETPID _getpid
#define RRMX_MKDIR(p) _mkdir(p)
#define RRMX_RMDIR(p) _rmdir(p)
#else
#include <sys/stat.h>
#include <unistd.h>
#define RRMX_DUP dup
#define RRMX_DUP2 dup2
#define RRMX_CLOSE close
#define RRMX_FILENO fileno
#define RRMX_GETPID getpid
#define RRMX_MKDIR(p) mkdir((p), 0755)
#define RRMX_RMDIR(p) rmdir(p)
#endif

#ifndef RRMX_USE_REAL_SDL2
#define RRMX_USE_REAL_SDL2 1
#endif

#if defined(_MSC_VER) || !RRMX_USE_REAL_SDL2
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-declaration"
#endif
#define snesrecomp_desktop_main static snesrecomp_desktop_main
#include "desktop/host_main.c"
#undef snesrecomp_desktop_main
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
#else
#include "desktop/host_main.c"
#endif

#include "content_variant.h"

Config g_config;
Ppu *g_ppu = NULL;
Snes *g_snes = NULL;
const RtlGameInfo *g_rtl_game_info = NULL;
int snes_frame_counter = 0;
unsigned char g_snesrecomp_last_hdmaen = 0;

static uint32_t s_presented[512 * 448];
static uint32_t s_ext_buf[256 * 224];
static uint32_t s_test_panel[512 * 448];
static bool s_show_test_panel = false;
static int s_last_draw_w = 0;
static int s_last_draw_h = 0;
static int s_ext_frame = 0;
static int s_bypass_hd_calls = 0;

static void stub_get_output_size(int *w, int *h) {
  if (w) *w = 256;
  if (h) *h = 224;
}
static void stub_begin_draw(int w, int h, uint8 **pixels, int *pitch) {
  s_last_draw_w = w;
  s_last_draw_h = h;
  if (w <= 0 || h <= 0 || (size_t)w * (size_t)h > 512u * 448u) {
    *pixels = NULL;
    *pitch = 0;
    return;
  }
  *pixels = (uint8 *)s_presented;
  *pitch = w * 4;
}
static void stub_end_draw(void) {}

void RtlWidescreenPresent(uint8 *dst, size_t dst_pitch, const uint8 *src, int width, int height) {
  for (int y = 0; y < height; ++y) {
    memcpy(dst + (size_t)y * dst_pitch, src + (size_t)y * 256u * 4u, (size_t)width * 4u);
  }
}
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
int snes_savestate_menu_overlay_image(const uint32_t **pixels, int *w, int *h) {
  if (s_show_test_panel) {
    if (pixels) *pixels = s_test_panel;
    if (w) *w = 512;
    if (h) *h = 448;
    return 1;
  }
  if (pixels) *pixels = NULL;
  if (w) *w = 0;
  if (h) *h = 0;
  return 0;
}
int snes_rewind_overlay_image(const uint32_t **pixels, int *w, int *h) {
  if (pixels) *pixels = NULL;
  if (w) *w = 0;
  if (h) *h = 0;
  return 0;
}
void snes_text_xlate_on_vram_write_c(uint16_t a, uint16_t b) { (void)a; (void)b; }
void snes_variant_clear_declared(void) {}
const SnesContentVariant *snes_variant_register_declared(const SnesVariantDecl *d) {
  (void)d; return NULL;
}

int snesrecomp_opengl_hd_stats(struct SnesHdGpuStats *stats) { (void)stats; return 0; }
void snesrecomp_opengl_set_bypass_hd(int bypass) { (void)bypass; s_bypass_hd_calls++; }
void snesrecomp_opengl_set_hd(const SnesHdFrame *hd, const uint32_t *osd, size_t pitch) {
  (void)hd; (void)osd; (void)pitch;
}
void snesrecomp_opengl_set_horizontal_scale(int scale) { (void)scale; }
void snesrecomp_opengl_set_vsync(int vsync) { (void)vsync; }
int snesrecomp_opengl_shader_loaded(void) { return 0; }
void snesrecomp_opengl_video_info(const char **gpu, const char **vendor,
                                  const char **driver, int *vsync) {
  (void)gpu; (void)vendor; (void)driver; (void)vsync;
}

void ConfigChooseFullscreen(uint8 mode) { (void)mode; }
void WriteConfigFile(const char *filename) { (void)filename; }
bool RtlSpeculativeFrame(void) { return false; }
unsigned snes_audio_report_note(int enabled, const SnesDesktopHostFrameStats *frame,
                                uint64_t generation, int final_snapshot) {
  (void)enabled; (void)frame; (void)generation; (void)final_snapshot;
  return 0u;
}
void snes_runahead_set_frames(int n) { (void)n; }
void RtlAudioWaitForConsumer(void) {}
uint64_t RtlStateGeneration(void) { return 0u; }
SnesDisplayViewport SnesDisplayLayout_Place(int drawable_width, int drawable_height,
                                            int logical_width, int logical_height,
                                            bool integer_scale) {
  (void)logical_width; (void)logical_height; (void)integer_scale;
  SnesDisplayViewport vp = {0, 0, drawable_width, drawable_height};
  return vp;
}
void audio_trace_get_stats(AudioTraceStats *out) {
  if (out) memset(out, 0, sizeof(*out));
}
void snes_audio_report_emit(const AudioTraceStats *audio,
                            const SnesAudioReportContext *context) {
  (void)audio; (void)context;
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

#if !RRMX_USE_REAL_SDL2
int SDL_GetCurrentDisplayMode(int displayIndex, SDL_DisplayMode *mode) {
  (void)displayIndex;
  if (mode) { memset(mode, 0, sizeof(*mode)); mode->refresh_rate = 60; }
  return 0;
}
int SDL_GetDisplayUsableBounds(int displayIndex, SDL_Rect *rect) {
  (void)displayIndex;
  if (rect) { rect->x = 0; rect->y = 0; rect->w = 1920; rect->h = 1080; }
  return 0;
}
const char *SDL_GetError(void) { return ""; }
Uint32 SDL_GetGlobalMouseState(int *x, int *y) {
  if (x) *x = 0;
  if (y) *y = 0;
  return 0u;
}
SDL_Window *SDL_GetKeyboardFocus(void) { return NULL; }
SDL_Window *SDL_GetMouseFocus(void) { return NULL; }
Uint64 SDL_GetPerformanceCounter(void) { return 0u; }
Uint64 SDL_GetPerformanceFrequency(void) { return 1000000u; }
int SDL_GetWindowBordersSize(SDL_Window *window, int *t, int *l, int *b, int *r) {
  (void)window;
  if (t) *t = 0;
  if (l) *l = 0;
  if (b) *b = 0;
  if (r) *r = 0;
  return 0;
}
int SDL_GetWindowDisplayIndex(SDL_Window *window) { (void)window; return 0; }
Uint32 SDL_GetWindowFlags(SDL_Window *window) { (void)window; return 0u; }
void SDL_GetWindowSize(SDL_Window *window, int *w, int *h) {
  (void)window;
  if (w) *w = 0;
  if (h) *h = 0;
}
int SDL_LockMutex(SDL_mutex *mutex) { (void)mutex; return 0; }
int SDL_PushEvent(SDL_Event *event) { (void)event; return 1; }
int SDL_SetWindowFullscreen(SDL_Window *window, Uint32 flags) {
  (void)window; (void)flags; return 0;
}
void SDL_SetWindowPosition(SDL_Window *window, int x, int y) {
  (void)window; (void)x; (void)y;
}
void SDL_SetWindowSize(SDL_Window *window, int w, int h) {
  (void)window; (void)w; (void)h;
}
int SDL_ShowCursor(int toggle) { (void)toggle; return 0; }
int SDL_UnlockMutex(SDL_mutex *mutex) { (void)mutex; return 0; }
Uint32 SDL_WasInit(Uint32 flags) { (void)flags; return 0u; }
SDL_bool SDL_SetHint(const char *name, const char *value) {
  (void)name; (void)value; return SDL_TRUE;
}
const char *SDL_GetCurrentVideoDriver(void) { return ""; }
const char *SDL_GetCurrentAudioDriver(void) { return ""; }
SDL_Renderer *SDL_CreateRenderer(SDL_Window *window, int index, Uint32 flags) {
  (void)window; (void)index; (void)flags; return NULL;
}
void SDL_DestroyRenderer(SDL_Renderer *renderer) { (void)renderer; }
int SDL_GetRendererInfo(SDL_Renderer *renderer, SDL_RendererInfo *info) {
  (void)renderer;
  if (info) memset(info, 0, sizeof(*info));
  return 0;
}
int SDL_GetRendererOutputSize(SDL_Renderer *renderer, int *w, int *h) {
  (void)renderer;
  if (w) *w = 0;
  if (h) *h = 0;
  return 0;
}
int SDL_RenderSetVSync(SDL_Renderer *renderer, int vsync) {
  (void)renderer; (void)vsync; return 0;
}
int SDL_RenderClear(SDL_Renderer *renderer) { (void)renderer; return 0; }
int SDL_RenderCopy(SDL_Renderer *renderer, SDL_Texture *texture,
                   const SDL_Rect *srcrect, const SDL_Rect *dstrect) {
  (void)renderer; (void)texture; (void)srcrect; (void)dstrect; return 0;
}
void SDL_RenderPresent(SDL_Renderer *renderer) { (void)renderer; }
int SDL_RenderReadPixels(SDL_Renderer *renderer, const SDL_Rect *rect,
                         Uint32 format, void *pixels, int pitch) {
  (void)renderer; (void)rect; (void)format; (void)pixels; (void)pitch; return 0;
}
SDL_Texture *SDL_CreateTexture(SDL_Renderer *renderer, Uint32 format,
                               int access, int w, int h) {
  (void)renderer; (void)format; (void)access; (void)w; (void)h; return NULL;
}
void SDL_DestroyTexture(SDL_Texture *texture) { (void)texture; }
int SDL_QueryTexture(SDL_Texture *texture, Uint32 *format, int *access,
                     int *w, int *h) {
  (void)texture;
  if (format) *format = 0u;
  if (access) *access = 0;
  if (w) *w = 0;
  if (h) *h = 0;
  return 0;
}
int SDL_LockTexture(SDL_Texture *texture, const SDL_Rect *rect,
                    void **pixels, int *pitch) {
  (void)texture; (void)rect;
  if (pixels) *pixels = NULL;
  if (pitch) *pitch = 0;
  return -1;
}
void SDL_UnlockTexture(SDL_Texture *texture) { (void)texture; }
int SDL_UpdateTexture(SDL_Texture *texture, const SDL_Rect *rect,
                      const void *pixels, int pitch) {
  (void)texture; (void)rect; (void)pixels; (void)pitch; return 0;
}
int SDL_SetTextureBlendMode(SDL_Texture *texture, int blendMode) {
  (void)texture; (void)blendMode; return 0;
}
#endif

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

static bool write_empty_mod_catalog(const char *dir_name) {
  (void)RRMX_MKDIR(dir_name);
  char state_path[256];
  snprintf(state_path, sizeof(state_path), "%s/state.toml", dir_name);
  FILE *f = fopen(state_path, "wb");
  if (!f) return false;
  const char *content = "format_version = 1\n";
  bool ok = (fwrite(content, 1u, strlen(content), f) == strlen(content));
  fclose(f);
  return ok;
}

static void cleanup_empty_mod_catalog(const char *dir_name) {
  char state_path[256];
  snprintf(state_path, sizeof(state_path), "%s/state.toml", dir_name);
  (void)remove(state_path);
  (void)RRMX_RMDIR(dir_name);
}

int main(void) {
  const char *kSha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  char mod_dir[128];
  char err_path[128];
  snprintf(mod_dir, sizeof(mod_dir), "rrmx_host_parity_mods_%d_%lu",
           RRMX_TEST_MODE, (unsigned long)RRMX_GETPID());
  snprintf(err_path, sizeof(err_path), "rrmx_host_parity_stderr_%d_%lu.tmp",
           RRMX_TEST_MODE, (unsigned long)RRMX_GETPID());
  int saved_stderr = -1;
  FILE *err_file = NULL;
  int rc = 1;
  uint32_t std_copy[256 * 224];

  if (!write_empty_mod_catalog(mod_dir)) {
    fprintf(stderr, "FAIL: could not create temp mod dir\n");
    return 1;
  }

  /* Prime execution_mode's one-time startup banner before capturing stderr so
   * the test strictly asserts zero stderr bytes across remix/mod/host paths. */
  (void)snesrecomp_execution_mode(SNESRECOMP_EXECUTION_MODE_AUTO);

  fflush(stderr);
  saved_stderr = RRMX_DUP(RRMX_FILENO(stderr));
  err_file = fopen(err_path, "wb+");
  if (saved_stderr < 0 || !err_file || RRMX_DUP2(RRMX_FILENO(err_file), RRMX_FILENO(stderr)) < 0) {
    if (saved_stderr >= 0) RRMX_CLOSE(saved_stderr);
    if (err_file) fclose(err_file);
    (void)remove(err_path);
    cleanup_empty_mod_catalog(mod_dir);
    fprintf(stderr, "FAIL: could not capture stderr\n");
    return 1;
  }

  do {
    char ver_buf[128] = {0};
    const char *ver = snes_remix_format_build_version("1.0.0", ver_buf, sizeof(ver_buf));
    if (!ver) { rc = 2; break; }
#if RRMX_TEST_MODE == 0
    if (strcmp(ver, "1.0.0") != 0) { rc = 3; break; }
#elif RRMX_TEST_MODE == 1
    if (!strstr(ver, "remix-sample-")) { rc = 4; break; }
#else
    if (!strstr(ver, "remix-core-")) { rc = 5; break; }
#endif

    snes_remix_register_mod_plugin();
    if (snes_mod_runtime_initialize_c(mod_dir, "example-game-us", kSha) != 1) { rc = 6; break; }
    if (snes_mod_runtime_commit_c(NULL) != 1) { rc = 7; break; }
    snes_mod_runtime_activate_plugins_c();

    Snes snes;
    memset(&snes, 0, sizeof(snes));
    g_ppu = ppu_init();
    if (!g_ppu) { rc = 8; break; }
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
    if (snes_remix_is_active()) { rc = 9; break; }

    rc = 0;
    for (int f = 0; f < 10; ++f) {
      g_present_frame = (unsigned)f;
      snes_frame_counter = f + 1;
      setup_scene(g_ppu, f);
      memset(s_presented, 0, 256u * 224u * sizeof(uint32_t));
      CaptureSimulationFrame((unsigned)f);
      DrawPpuFrameWithPerfImpl();
      if (s_last_draw_w != 256 || s_last_draw_h != 224) { rc = 10; break; }
      if (fnv1a(s_presented, 256u * 224u) != kMainStdHashes[f]) { rc = 11; break; }
      if (snes_remix_is_active()) { rc = 12; break; }
      for (int t = 0; t < kPpuOverlaySource_Count; ++t) {
        if (g_ppu->tapRenderBuffer[t] != NULL) { rc = 13; break; }
      }
      if (rc != 0) break;

      memcpy(std_copy, s_presented, sizeof(std_copy));
      if (g_frozen_w != 256 || g_frozen_h != 224 || g_frozen_from_remix ||
          g_frozen_pixels != g_frozen_frame) {
        rc = 14;
        break;
      }
      if (memcmp(g_frozen_pixels, std_copy, sizeof(std_copy)) != 0) { rc = 15; break; }

      /* Bare frozen backdrop at 512x448 must be exact 2x nearest-neighbor upscale of std_copy. */
      s_show_test_panel = false;
      memset(s_presented, 0, sizeof(s_presented));
      PresentFrozenWithOverlay();
      if (s_last_draw_w != 512 || s_last_draw_h != 448) { rc = 16; break; }
      for (int y = 0; y < 448 && rc == 0; ++y) {
        const uint32_t *dst_row = s_presented + (size_t)y * 512u;
        const uint32_t *src_row = std_copy + (size_t)(y / 2) * 256u;
        for (int x = 0; x < 512; ++x) {
          if (dst_row[x] != src_row[x / 2]) { rc = 17; break; }
        }
      }
      if (rc != 0) break;

      if (f == 9) {
        /* Deterministic semi-transparent overlay panel: transparent border, tinted center. */
        memset(s_test_panel, 0, sizeof(s_test_panel));
        for (int y = 160; y < 288; ++y) {
          for (int x = 192; x < 320; ++x) {
            s_test_panel[(size_t)y * 512u + (size_t)x] = 0x80FF4020u;
          }
        }
        s_show_test_panel = true;
        memset(s_presented, 0, sizeof(s_presented));
        PresentFrozenWithOverlay();
        s_show_test_panel = false;
        if (s_last_draw_w != 512 || s_last_draw_h != 448) { rc = 18; break; }
        if (s_presented[0] != std_copy[0]) { rc = 19; break; }
        uint32_t d = std_copy[112u * 256u + 128u];
        uint32_t a = 0x80u, na = 255u - a;
        uint32_t er = (0xFFu * a + ((d >> 16) & 0xFFu) * na) / 255u;
        uint32_t eg = (0x40u * a + ((d >> 8) & 0xFFu) * na) / 255u;
        uint32_t eb = (0x20u * a + (d & 0xFFu) * na) / 255u;
        uint32_t expected_center = 0xFF000000u | (er << 16) | (eg << 8) | eb;
        if (s_presented[224u * 512u + 256u] != expected_center) { rc = 20; break; }
      }
    }
    if (rc != 0) break;

    game.present_frame = fake_present_frame;
    for (int f = 0; f < 10; ++f) {
      s_ext_frame = f;
      g_present_frame = (unsigned)f;
      snes_frame_counter = f + 1;
      memset(s_presented, 0, 256u * 224u * sizeof(uint32_t));
      DrawPpuFrameWithPerfImpl();
      if (s_last_draw_w != 256 || s_last_draw_h != 224) { rc = 21; break; }
      if (fnv1a(s_presented, 256u * 224u) != kMainExtHashes[f]) { rc = 22; break; }
      if (snes_remix_is_active()) { rc = 23; break; }
      for (int t = 0; t < kPpuOverlaySource_Count; ++t) {
        if (g_ppu->tapRenderBuffer[t] != NULL) { rc = 24; break; }
      }
      if (rc != 0) break;
      if (g_frozen_w != 256 || g_frozen_h != 224 || g_frozen_from_remix ||
          fnv1a((const uint32_t *)g_frozen_pixels, 256u * 224u) != kMainStdHashes[9]) {
        rc = 25;
        break;
      }
    }
    if (rc != 0) break;

    if (s_bypass_hd_calls != 0) { rc = 26; break; }
    snes_remix_shutdown();
    ppu_free(g_ppu);
    g_ppu = NULL;
    g_snes = NULL;
  } while (0);

  if (g_ppu) {
    snes_remix_shutdown();
    ppu_free(g_ppu);
    g_ppu = NULL;
    g_snes = NULL;
  }

  fflush(stderr);
  (void)RRMX_DUP2(saved_stderr, RRMX_FILENO(stderr));
  RRMX_CLOSE(saved_stderr);

  long err_bytes = -1;
  if (fseek(err_file, 0, SEEK_END) == 0) {
    err_bytes = ftell(err_file);
  }
  if (err_bytes > 0) {
    fseek(err_file, 0, SEEK_SET);
    char buf[1024];
    size_t got = fread(buf, 1u, sizeof(buf) - 1u, err_file);
    buf[got] = '\0';
    fprintf(stderr, "FAIL: unexpected stderr output (%ld bytes): %s\n", err_bytes, buf);
  }
  fclose(err_file);
  (void)remove(err_path);
  cleanup_empty_mod_catalog(mod_dir);

  if (rc != 0) {
    fprintf(stderr, "FAIL: snes_remix_host_parity_test failed at check code %d (mode=%d)\n",
            rc, RRMX_TEST_MODE);
    return 1;
  }
  CHECK(err_bytes == 0);
  printf("PASS: snes_remix_host_parity_test (mode=%d, mods=1, sdl2_real=%d, 10/10 std + frozen 512x448 + 10/10 ext, 0 stderr bytes)\n",
         RRMX_TEST_MODE, RRMX_USE_REAL_SDL2);
  return 0;
}
