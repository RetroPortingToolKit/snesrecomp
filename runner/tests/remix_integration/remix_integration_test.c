/* SPDX-License-Identifier: MIT
 * Integration tests for snes_remix.c compiled against:
 *   RRMX_TEST_MODE == 0: public stub (no private core)
 *   RRMX_TEST_MODE == 1: public MIT sample core (no private core)
 *   RRMX_TEST_MODE == 2: private recomp-remix-core (private official workflow)
 *
 * Verifies:
 *   1. Build version text reports whether a remix core is compiled in.
 *   2. With no package installed, a scripted 10-frame PPU run produces
 *      bit-for-bit identical per-frame hashes compared to pure main rendering
 *      (for stub, sample core, AND private core compiled in).
 *   3. Malformed sample packages (unknown schema_version, '..' path traversal,
 *      bad JSON, wrong game_id) fail closed with a clear message and the game
 *      continues rendering frames identical to main.
 *   4. Valid sample package activates cleanly when a supported core is present,
 *      or reports the unsupported/absent notice cleanly when stub/disabled.
 */
#include "snes_remix.h"

#include "snes/ppu.h"
#include "snes/snes.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Snes *g_snes = NULL;
int snes_frame_counter = 0;
unsigned char g_snesrecomp_last_hdmaen = 0;

uint16_t WsShadowTile(int layer, int screen_x, uint32_t wrapped_y,
                      uint16_t h_scroll, uint16_t map_word_adr,
                      uint16_t real_tile) {
  (void)layer;
  (void)screen_x;
  (void)wrapped_y;
  (void)h_scroll;
  (void)map_word_adr;
  return real_tile;
}
bool WsShadowLayerActive(int layer) { (void)layer; return false; }
bool WsShadowWorldPixel(int layer, int screen_x, uint32_t y, uint16_t scroll,
                        int32_t *world_x, int32_t *world_y) {
  (void)layer; (void)screen_x; (void)y; (void)scroll; (void)world_x; (void)world_y;
  return false;
}
uint32_t WsShadowWorldX(int layer) { (void)layer; return 0; }
uint32_t WsShadowWorldY(int layer) { (void)layer; return 0; }
uint32_t WsShadowPresentWorldY(int layer, int screen_x) { (void)layer; (void)screen_x; return 0; }
uint32_t WsShadowScrollX(int layer) { (void)layer; return 0; }
uint32_t WsShadowScrollY(int layer) { (void)layer; return 0; }
void WsShadowOnVramWrite(uint16_t word_adr, uint16_t value) { (void)word_adr; (void)value; }

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      return 1;                                                                \
    }                                                                          \
  } while (0)

enum {
  kW = 256,
  kH = 224,
  kFrames = 10,
};

static uint32_t s_fb[kW * kH];

static uint64_t fnv1a_frame(const uint32_t *px, size_t count) {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < count; ++i) {
    uint32_t v = px[i];
    h ^= (uint64_t)(v & 0xFFu); h *= 1099511628211ULL;
    h ^= (uint64_t)((v >> 8) & 0xFFu); h *= 1099511628211ULL;
    h ^= (uint64_t)((v >> 16) & 0xFFu); h *= 1099511628211ULL;
    h ^= (uint64_t)((v >> 24) & 0xFFu); h *= 1099511628211ULL;
  }
  return h;
}

static void setup_scripted_scene(Ppu *ppu, int frame) {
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

static uint64_t render_one_frame(Ppu *ppu, int frame, bool with_remix_hooks) {
  setup_scripted_scene(ppu, frame);
  memset(s_fb, 0, sizeof(s_fb));
  if (with_remix_hooks) snes_remix_prepare_frame();
  PpuBeginDrawing(ppu, (uint8_t *)s_fb, kW * sizeof(uint32_t), kPpuRenderFlags_NewRenderer);
  ppu_runLine(ppu, 0);
  for (int line = 1; line <= kH; ++line) ppu_runLine(ppu, line);
  if (with_remix_hooks) {
    snes_remix_capture_ppu_state();
    snes_remix_on_frame((uint8_t *)s_fb, kW * sizeof(uint32_t), kW, kH);
  }
  return fnv1a_frame(s_fb, kW * kH);
}

int main(void) {
  Snes snes;
  memset(&snes, 0, sizeof(snes));
  snes.ppu = ppu_init();
  CHECK(snes.ppu != NULL);
  g_snes = &snes;

  /* 1. Build version text reports core presence cleanly. */
  char ver_buf[128] = {0};
  static const char kBaseVersion[] = "1.0.0";
  const char *ver = snes_remix_format_build_version(kBaseVersion, ver_buf, sizeof(ver_buf));
  CHECK(ver != NULL);
#if RRMX_TEST_MODE == 0
  CHECK(!rrmx_api_core_present());
  /* No core: the caller's own string comes back untouched. Not a copy, not
   * "dev" for an empty version, and not cut at the buffer size. */
  CHECK(ver == kBaseVersion && ver_buf[0] == '\0');
  {
    static const char kEmpty[] = "";
    char long_version[300];
    char small[8] = {'x', 0};
    memset(long_version, 'v', sizeof(long_version) - 1u);
    long_version[sizeof(long_version) - 1u] = '\0';
    CHECK(snes_remix_format_build_version(kEmpty, small, sizeof(small)) == kEmpty);
    CHECK(snes_remix_format_build_version(long_version, small, sizeof(small)) == long_version);
    CHECK(strlen(long_version) == sizeof(long_version) - 1u);
    CHECK(snes_remix_format_build_version(NULL, small, sizeof(small)) == NULL);
    CHECK(snes_remix_format_build_version(kBaseVersion, NULL, 0u) == kBaseVersion);
    CHECK(small[0] == 'x' && small[1] == '\0');
  }
#elif RRMX_TEST_MODE == 1
  CHECK(rrmx_api_core_present());
  CHECK(strstr(ver, "remix-sample-") != NULL);
#elif RRMX_TEST_MODE == 2
  CHECK(rrmx_api_core_present());
  CHECK(strstr(ver, "remix-core-") != NULL);
#endif

  /* 2. Scripted 10-frame baseline ("main") vs no-package remix adapter path.
   *    Must match bit-for-bit whether stub, sample core, or private core is linked! */
  uint64_t main_hashes[kFrames];
  for (int f = 0; f < kFrames; ++f) {
    main_hashes[f] = render_one_frame(snes.ppu, f, false);
  }

  snes_remix_init("example-game-us", "Example Game");
  CHECK(!snes_remix_is_active());
  for (int f = 0; f < kFrames; ++f) {
    uint64_t h = render_one_frame(snes.ppu, f, true);
    CHECK(h == main_hashes[f]);
    for (int t = 0; t < kPpuOverlaySource_Count; ++t) {
      CHECK(snes.ppu->tapRenderBuffer[t] == NULL);
    }
  }

  char err[256] = {0};

#if RRMX_TEST_MODE == 0
  /* Stub build: enabling a package fails cleanly with RRMX_STATUS_CORE_ABSENT
   * and frame rendering remains identical to main. */
  {
    RrmxStatus st = snes_remix_activate_package(
        "example-game-us", "Example Game",
        RRMX_TEST_EXAMPLES_DIR "/sample-remix-pack", "remix.json",
        err, sizeof(err));
    CHECK(st == RRMX_STATUS_CORE_ABSENT);
    CHECK(!snes_remix_is_active());
    CHECK(strstr(err, "not compiled in") != NULL);
    CHECK(render_one_frame(snes.ppu, 0, true) == main_hashes[0]);
    for (int t = 0; t < kPpuOverlaySource_Count; ++t) {
      CHECK(snes.ppu->tapRenderBuffer[t] == NULL);
    }
  }
  printf("PASS: snes_remix_stub_test (version=%s, 10/10 frame hashes match main)\n", ver);
#else
  /* 3. Malformed packages fail closed and game continues bit-identically. */
  bool plat_ok = rrmx_api_platform_supported(NULL, 0u);
  if (plat_ok) {
    RrmxStatus st;
    st = snes_remix_activate_package("example-game-us", "Example Game",
                                     RRMX_TEST_EXAMPLES_DIR "/malformed-remix-pack/bad_version",
                                     "remix.json", err, sizeof(err));
    CHECK(st == RRMX_STATUS_PACKAGE_UNSUPPORTED_VERSION);
    CHECK(!snes_remix_is_active());
    CHECK(strstr(err, "schema_version") != NULL);
    CHECK(render_one_frame(snes.ppu, 1, true) == main_hashes[1]);

    st = snes_remix_activate_package("example-game-us", "Example Game",
                                     RRMX_TEST_EXAMPLES_DIR "/malformed-remix-pack/bad_path",
                                     "remix.json", err, sizeof(err));
    CHECK(st == RRMX_STATUS_PACKAGE_PATH_UNSAFE);
    CHECK(!snes_remix_is_active());
    CHECK(err[0] != '\0');
    CHECK(render_one_frame(snes.ppu, 2, true) == main_hashes[2]);

    st = snes_remix_activate_package("example-game-us", "Example Game",
                                     RRMX_TEST_EXAMPLES_DIR "/malformed-remix-pack/bad_json",
                                     "remix.json", err, sizeof(err));
    CHECK(st == RRMX_STATUS_PACKAGE_INVALID);
    CHECK(!snes_remix_is_active());
    CHECK(err[0] != '\0');
    CHECK(render_one_frame(snes.ppu, 3, true) == main_hashes[3]);

    st = snes_remix_activate_package("wrong-game-id", "Wrong Game",
                                     RRMX_TEST_EXAMPLES_DIR "/sample-remix-pack",
                                     "remix.json", err, sizeof(err));
    CHECK(st == RRMX_STATUS_GAME_MISMATCH);
    CHECK(!snes_remix_is_active());
    CHECK(err[0] != '\0');
    CHECK(render_one_frame(snes.ppu, 4, true) == main_hashes[4]);

    /* 4. Valid sample package activates cleanly and produces clamped HD output. */
    st = snes_remix_activate_package("example-game-us", "Example Game",
                                     RRMX_TEST_EXAMPLES_DIR "/sample-remix-pack",
                                     "remix.json", err, sizeof(err));
    CHECK(st == RRMX_STATUS_OK);
    CHECK(snes_remix_is_active());
    (void)render_one_frame(snes.ppu, 0, true);
    const uint32_t *hd_px = NULL;
    int hdw = 0, hdh = 0;
    CHECK(snes_remix_get_hd_frame(&hd_px, &hdw, &hdh));
    CHECK(hd_px != NULL && hdw == 512 && hdh == 448);
    CHECK(hdw <= RECOMP_REMIX_MAX_OUTPUT_DIM && hdh <= RECOMP_REMIX_MAX_OUTPUT_DIM);

    /* Shutdown restores exact parity with main and leaves no taps bound. */
    snes_remix_shutdown();
    CHECK(!snes_remix_is_active());
    CHECK(render_one_frame(snes.ppu, 0, true) == main_hashes[0]);
    for (int t = 0; t < kPpuOverlaySource_Count; ++t) {
      CHECK(snes.ppu->tapRenderBuffer[t] == NULL);
    }
  } else {
    RrmxStatus st = snes_remix_activate_package(
        "example-game-us", "Example Game",
        RRMX_TEST_EXAMPLES_DIR "/sample-remix-pack", "remix.json",
        err, sizeof(err));
    CHECK(st == RRMX_STATUS_PLATFORM_UNSUPPORTED);
    CHECK(!snes_remix_is_active());
    CHECK(strstr(err, "not supported on this platform yet") != NULL);
    CHECK(render_one_frame(snes.ppu, 0, true) == main_hashes[0]);
  }
  printf("PASS: snes_remix_integration_test (mode=%d, version=%s, plat_ok=%d, 10/10 parity)\n",
         RRMX_TEST_MODE, ver, plat_ok ? 1 : 0);
#endif

  snes_remix_shutdown();
  ppu_free(snes.ppu);
  g_snes = NULL;
  return 0;
}
