/* SPDX-License-Identifier: MIT
 * --inspect: what is at a point, without a package; the lines; and a game that
 * is never left held when the program on the other side goes away.
 */
#include "snes_inspect.h"
#include "snes_remix.h"

#include "snes/ppu.h"
#include "snes/snes.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#define MAKE_DIR(p) _mkdir(p)
#define dup2 _dup2
#define fileno _fileno
#define pipe(p) _pipe(p, 4096, _O_BINARY)
#define write(f, b, n) _write(f, b, (unsigned)(n))
#define close _close
#else
#include <sys/stat.h>
#include <unistd.h>
#define MAKE_DIR(p) mkdir(p, 0700)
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

static uint32_t s_fb[256 * 224];

/* A core of our own: a folder that holds "good" is a look, any other is refused. */
struct RrmxContext { int alive; };
static RrmxContext s_contexts[4];
static int s_created, s_destroyed;
uint32_t rrmx_api_version(void) { return RECOMP_REMIX_API_VERSION; }
void rrmx_api_get_build_info(RrmxBuildInfo *out) { memset(out, 0, sizeof(*out)); }
bool rrmx_api_core_present(void) { return true; }
bool rrmx_api_platform_supported(char *buf, size_t cap) { if (cap) buf[0] = '\0'; return true; }
RrmxStatus rrmx_api_create(const RrmxCreateDesc *d, RrmxContext **out, char *err, size_t cap) {
  if (!strstr(d->package_root, "good") || s_created == 4) {
    snprintf(err, cap, "bad \"field\"");
    *out = NULL;
    return RRMX_STATUS_INVALID_ARGUMENT;
  }
  *out = &s_contexts[s_created++];
  (*out)->alive = 1;
  return RRMX_STATUS_OK;
}
void rrmx_api_destroy(RrmxContext *c) { if (c && c->alive) { c->alive = 0; ++s_destroyed; } }
void rrmx_api_submit_layers_2d(RrmxContext *c, const RrmxLayer2D *l, size_t n) { (void)c; (void)l; (void)n; }
void rrmx_api_submit_sprites_2d(RrmxContext *c, const RrmxSprite2D *s, size_t n) { (void)c; (void)s; (void)n; }
void rrmx_api_submit_frame_3d(RrmxContext *c, const RrmxFrame3D *f) { (void)c; (void)f; }
/* The look paints everything, so that a point must not be looked up in its picture. */
bool rrmx_api_on_frame_argb(RrmxContext *c, uint32_t *px, size_t stride, int w, int h) {
  for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) px[(size_t)y * stride + (size_t)x] = 0xFF123456u;
  return c->alive != 0;
}
bool rrmx_api_get_output_frame_argb(const RrmxContext *c, const uint32_t **p,
                                    int *w, int *h, int *scale) {
  (void)c; (void)p; (void)w; (void)h; (void)scale; return false;
}
bool rrmx_api_has_active_overrides(const RrmxContext *c) { (void)c; return true; }
const char *rrmx_api_active_backend_name(const RrmxContext *c) { (void)c; return "spy"; }
const char *rrmx_api_status_message(RrmxStatus st) { (void)st; return "refused"; }

static void draw(Ppu *ppu) {
  snes_remix_prepare_frame();
  PpuBeginDrawing(ppu, (uint8_t *)s_fb, 256u * sizeof(uint32_t), kPpuRenderFlags_NewRenderer);
  for (int line = 0; line <= 224; ++line) ppu_runLine(ppu, line);
  snes_remix_capture_ppu_state();
  snes_remix_on_frame((uint8_t *)s_fb, 256u * sizeof(uint32_t), 256, 224);
}

static float at_x(int x) { return ((float)x + 0.5f) / 256.0f; }
static float at_y(int y) { return ((float)y + 0.5f) / 224.0f; }

int main(void) {
  Snes snes;
  memset(&snes, 0, sizeof(snes));
  snes.ppu = ppu_init();
  CHECK(snes.ppu != NULL);
  g_snes = &snes;
  Ppu *ppu = snes.ppu;
  ppu_reset(ppu);
  memset(ppu->vram, 0, sizeof(ppu->vram));
  memset(ppu->cgram, 0, sizeof(ppu->cgram));
  memset(ppu->highOam, 0, sizeof(ppu->highOam));
  for (int i = 0; i < 128; ++i) ppu->oam[i * 2] = 0xE000u;
  ppu->inidisp = 0x0Fu;
  ppu->bgmode = 1;
  ppu->bgXsc[0] = 0x30;
  ppu->bgTileAdr = 0x0001;
  ppu->screenEnabled[0] = 0x11;
  ppu->cgram[1] = 0x001Fu;                /* the layer is red */
  ppu->cgram[129] = 0x03E0u;              /* a green thing */
  ppu->cgram[128 + 5 * 16 + 1] = 0x7C00u; /* and a blue one of the same shape */
  for (int r = 0; r < 8; ++r) ppu->vram[0x1000 + 16 + r] = 0x00FFu;
  for (int i = 0; i < 32 * 32; ++i) ppu->vram[0x3000 + i] = 0x0001u;
  for (int r = 0; r < 8; ++r) ppu->vram[1 * 16 + r] = 0x00F0u; /* left half opaque */
  ppu->oam[0] = (uint16_t)((20 << 8) | 10);
  ppu->oam[1] = 0x3001u;
  ppu->oam[2] = (uint16_t)((40 << 8) | 50);
  ppu->oam[3] = 0x3A01u;

  /* The green figure has a second part below, and a blue one beside it is not part of it. */
  ppu->oam[4] = (uint16_t)((28 << 8) | 10);
  ppu->oam[5] = 0x3001u;
  ppu->oam[6] = (uint16_t)((20 << 8) | 18);
  ppu->oam[7] = 0x3A01u;

  /* Off: no option, nothing answers and nothing is kept. */
  SnesRemixThing t;
  snes_inspect_begin(NULL);
  CHECK(!snes_inspect_enabled());
  CHECK(snes_inspect_line("hold", false, false) == SNES_INSPECT_NOTHING);
  draw(ppu);
  CHECK(!snes_remix_thing_at(0.5f, 0.5f, &t));

  /* Never in a game with others. */
  snes_remix_init("test-game", "Test Game");
  (void)MAKE_DIR("inspect_good");
  (void)remove("inspect_good/picture.png");
  snes_inspect_begin("inspect_good");
  CHECK(snes_inspect_enabled());
  CHECK(snes_inspect_line("hold", true, false) == SNES_INSPECT_NOTHING);
  CHECK(snes_inspect_line("look", false, false) == SNES_INSPECT_NOTHING);
  CHECK(!snes_remix_is_active()); /* not held, so nothing was tried */

  CHECK(snes_inspect_line("hold", false, false) == SNES_INSPECT_HOLD);
  CHECK(snes_inspect_line("hold", false, true) == SNES_INSPECT_NOTHING);
  draw(ppu);
  CHECK(snes_remix_thing_at(at_x(11), at_y(22), &t));
  CHECK(t.sprite && t.palette == 0 && t.x == 10 && t.y == 20 && t.w == 8 && t.h == 8);
  CHECK(t.whole[0] == 10 && t.whole[1] == 20 && t.whole[2] == 8 && t.whole[3] == 16);
  const uint64_t shape = t.hash64;
  CHECK(snes_remix_thing_at(at_x(51), at_y(42), &t));
  CHECK(t.sprite && t.palette == 5 && t.hash64 == shape);
  /* Through the clear half of a thing one sees the layer. */
  CHECK(snes_remix_thing_at(at_x(15), at_y(22), &t));
  CHECK(!t.sprite && t.layer == 0);
  CHECK(snes_remix_thing_at(1.0f, 1.0f, &t) && !t.sprite);
  CHECK(!snes_remix_thing_at(1.5f, 0.5f, &t));
  CHECK(!snes_remix_thing_at((float)0x7fffffff, 0.5f, &t));

  /* A title that draws its own wider picture has the console's 256 dots in the middle. */
  static uint32_t wide[342 * 224];
  for (int y = 0; y < 224; ++y) memcpy(wide + y * 342 + 43, s_fb + y * 256, 256u * 4u);
  snes_remix_on_frame((uint8_t *)wide, 342u * sizeof(uint32_t), 342, 224);
  CHECK(snes_remix_thing_at((43.0f + 51.5f) / 342.0f, at_y(42), &t));
  CHECK(t.sprite && t.palette == 5 && t.x == 43 + 50 && t.frame_w == 342);
  CHECK(!snes_remix_thing_at(10.0f / 342.0f, at_y(42), &t));

  /* A look is shown, and a point still says what the game drew there. */
  CHECK(snes_inspect_line("look", false, true) == SNES_INSPECT_NOTHING);
  CHECK(snes_remix_is_active() && s_created == 1);
  snes_remix_on_frame((uint8_t *)s_fb, 256u * sizeof(uint32_t), 256, 224);
  CHECK(s_fb[0] == 0xFF123456u);
  draw(ppu);
  CHECK(snes_remix_thing_at(at_x(11), at_y(22), &t) && t.sprite && t.hash64 == shape);
  /* A file the core refuses changes nothing. */
  char err[64];
  CHECK(!snes_remix_try_look("elsewhere", err, sizeof(err)) && err[0]);
  CHECK(snes_remix_is_active() && s_contexts[0].alive);
  CHECK(snes_inspect_line("plain", false, true) == SNES_INSPECT_NOTHING);
  CHECK(!snes_remix_is_active() && s_destroyed == 1);
  CHECK(snes_remix_thing_at(at_x(11), at_y(22), &t) && t.sprite); /* still held */

  snes_inspect_presented((const uint8_t *)s_fb, 256u * 4u, 256, 224);
  FILE *png = fopen("inspect_good/picture.png", "rb");
  unsigned char head[4] = {0};
  CHECK(png && fread(head, 1, 4, png) == 4 && memcmp(head, "\x89PNG", 4) == 0);
  fclose(png);

  CHECK(snes_inspect_line("rm -rf", false, true) == SNES_INSPECT_NOTHING);
  CHECK(snes_inspect_line("go", false, true) == SNES_INSPECT_GO_ON);
  CHECK(!snes_remix_thing_at(at_x(11), at_y(22), &t));

  /* Over a pipe; and when the other side goes away the game goes on. */
  int ends[2];
  CHECK(pipe(ends) == 0);
  CHECK(dup2(ends[0], fileno(stdin)) >= 0);
  CHECK(snes_inspect_poll(false, false) == SNES_INSPECT_NOTHING);
  CHECK(write(ends[1], "ho", 2) == 2);
  CHECK(snes_inspect_poll(false, false) == SNES_INSPECT_NOTHING);
  CHECK(write(ends[1], "ld\r\n", 4) == 4);
  CHECK(snes_inspect_poll(false, false) == SNES_INSPECT_HOLD);
  CHECK(snes_inspect_poll(false, true) == SNES_INSPECT_NOTHING);
  close(ends[1]);
  CHECK(snes_inspect_poll(false, true) == SNES_INSPECT_GO_ON);
  CHECK(snes_inspect_poll(false, false) == SNES_INSPECT_NOTHING);
  snes_inspect_end();
  snes_remix_shutdown();
  ppu_free(ppu);
  printf("snes_inspect: ok\n");
  return 0;
}
