/* See headless_capture.h. Pure C, no SDL: the host wires it in. */
#include "headless_capture.h"

#include "../host_args.h"

#include <retro_presentation/capture.h>
#include <retro_presentation/png.h>

#include <ctype.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#define HC_MKDIR(p) _mkdir(p)
#define HC_SETENV(k, v) _putenv_s((k), (v))
#else
#include <sys/stat.h>
#include <sys/types.h>
#define HC_MKDIR(p) mkdir((p), 0755)
#define HC_SETENV(k, v) setenv((k), (v), 1)
#endif

#define HC_SIM_HZ 60.0988
#define HC_AUDIO_RATE 48000

static struct {
  bool enabled;
  bool failed;
  char out_dir[1024];
  int width, height;
  long from, to;
  int every;
  long exit_frame;
  FILE *wav;
  uint64_t wav_frames;
  uint64_t png_count;
  uint32_t *canvas;    /* ARGB, the output canvas */
  uint32_t *placed;    /* the picture fitted into its viewport */
  size_t placed_cap;
  uint32_t *rows;      /* bottom-up sources, flipped top-down */
  size_t rows_cap;
  /* Input schedule. */
  struct Step { long frame; int pad; uint16_t buttons; } *steps;
  int step_count;
  int next_step;
  uint16_t held[4];
} g_hc;

/* ---- helpers ---- */

/* Frames are encoded by recomp-presentation-core's dependency-free PNG writer
 * (stored deflate, RGB): large files, an intermediate that
 * tools/frames_to_raw.py packs into a lossless video. */

static bool grow(uint32_t **buf, size_t *cap, size_t pixels) {
  if (*cap >= pixels) return true;
  uint32_t *grown = (uint32_t *)realloc(*buf, pixels * sizeof(uint32_t));
  if (!grown) return false;
  *buf = grown;
  *cap = pixels;
  return true;
}

/* ---- WAV ---- */

static bool wav_header(FILE *f, uint32_t data_bytes) {
  uint8_t h[44];
  memcpy(h, "RIFF", 4);
  uint32_t v = 36 + data_bytes;
  h[4] = v & 0xFF; h[5] = (v >> 8) & 0xFF; h[6] = (v >> 16) & 0xFF; h[7] = (v >> 24) & 0xFF;
  memcpy(h + 8, "WAVEfmt ", 8);
  uint32_t fmt_len = 16;
  memcpy(h + 16, &fmt_len, 4);
  uint16_t pcm = 1, ch = 2, bits = 16, align = 4;
  uint32_t rate = HC_AUDIO_RATE, bps = HC_AUDIO_RATE * 4;
  memcpy(h + 20, &pcm, 2); memcpy(h + 22, &ch, 2);
  memcpy(h + 24, &rate, 4); memcpy(h + 28, &bps, 4);
  memcpy(h + 32, &align, 2); memcpy(h + 34, &bits, 2);
  memcpy(h + 36, "data", 4);
  memcpy(h + 40, &data_bytes, 4);
  return fseek(f, 0, SEEK_SET) == 0 && fwrite(h, 1, sizeof(h), f) == sizeof(h);
}

/* ---- input schedule ---- */

static uint16_t parse_buttons(const char *s) {
  static const struct { const char *name; uint16_t bit; } kNames[] = {
    {"B", 0x001}, {"Y", 0x002}, {"SELECT", 0x004}, {"START", 0x008},
    {"UP", 0x010}, {"DOWN", 0x020}, {"LEFT", 0x040}, {"RIGHT", 0x080},
    {"A", 0x100}, {"X", 0x200}, {"L", 0x400}, {"R", 0x800},
  };
  uint16_t m = 0;
  while (*s) {
    while (*s == '+' || *s == ' ' || *s == '\t') s++;
    size_t n = 0;
    while (s[n] && s[n] != '+' && s[n] != ' ' && s[n] != '\t' && s[n] != '\r' &&
           s[n] != '\n') n++;
    if (!n) break;
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
      size_t l = strlen(kNames[i].name);
      if (l == n) {
        size_t k = 0;
        while (k < n && toupper((unsigned char)s[k]) == kNames[i].name[k]) k++;
        if (k == n) { m |= kNames[i].bit; break; }
      }
    }
    s += n;
  }
  return m;
}

static int cmp_step(const void *x, const void *y) {
  const struct Step *a = (const struct Step *)x, *b = (const struct Step *)y;
  if (a->frame != b->frame) return a->frame < b->frame ? -1 : 1;
  return a->pad - b->pad;
}

static bool load_input(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  int cap = 64;
  g_hc.steps = (struct Step *)malloc((size_t)cap * sizeof(struct Step));
  if (!g_hc.steps) {
    fclose(f);
    return false;
  }
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    char *c = strchr(line, '#');
    if (c) *c = 0;
    char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || *p == '\n' || *p == '\r') continue;
    if (strncmp(p, "ports", 5) == 0 && (p[5] == ' ' || p[5] == '\t')) {
      /* "ports <port 1> <port 2>", each "pad" or "none": what the recording had plugged in (a TAS movie's
       * controller setup). A game can tell an empty port from a pad, so a replay must match it. */
      void RtlSetPadConnected(int slot, int connected);
      char a[16] = "", b[16] = "";
      if (sscanf(p + 5, "%15s %15s", a, b) != 2) return fclose(f), false;
        if ((strcmp(a, "pad") != 0 && strcmp(a, "none") != 0) ||
            (strcmp(b, "pad") != 0 && strcmp(b, "none") != 0)) return fclose(f), false;
      for (int port = 0; port < 2; port++) {
        const char *v = port ? b : a;
        RtlSetPadConnected(port, strcmp(v, "pad") == 0);
      }
      continue;
    }
    char *end;
    long frame = strtol(p, &end, 10);
    if (end == p) continue;
    p = end;
    while (*p == ' ' || *p == '\t') p++;
    int pad = 0;
    if (isdigit((unsigned char)p[0]) && p[1] == ':') {
      pad = p[0] - '1';
      if (pad < 0 || pad > 3) continue;
      p += 2;
    }
    while (*p == ' ' || *p == '\t') p++;
    uint16_t b = (*p == '-') ? 0 : parse_buttons(p);
    if (g_hc.step_count == cap) {
      cap *= 2;
      struct Step *grown = (struct Step *)realloc(g_hc.steps, (size_t)cap * sizeof(struct Step));
      if (!grown) {
        fclose(f);
        return false;
      }
      g_hc.steps = grown;
    }
    g_hc.steps[g_hc.step_count++] = (struct Step){frame, pad, b};
  }
  const bool read = !ferror(f);
  if (fclose(f) != 0 || !read) return false;
  qsort(g_hc.steps, (size_t)g_hc.step_count, sizeof(struct Step), cmp_step);
  return true;
}

/* ---- public ---- */

bool HeadlessCapture_Configure(const struct SnesrecompHostArgs *args) {
  const char *out = args ? args->capture_out : NULL;
  const char *wav = args ? args->capture_wav : NULL;
  const char *in = args ? args->input_script : NULL;
  const char *env_out = getenv("SNESRECOMP_CAPTURE_OUT");
  const char *env_wav = getenv("SNESRECOMP_CAPTURE_WAV");
  if (!out && env_out && *env_out) out = env_out;
  if (!wav && env_wav && *env_wav) wav = env_wav;
  g_hc.width = args && args->capture_width ? args->capture_width : 1920;
  g_hc.height = args && args->capture_height ? args->capture_height : 1080;
  g_hc.from = args ? args->capture_from : -1;
  g_hc.to = args ? args->capture_to : -1;
  g_hc.every = args && args->capture_every > 0 ? args->capture_every : 1;
  g_hc.exit_frame = args ? args->exit_at_frame : -1;
  if (in && !load_input(in)) {
    fprintf(stderr, "capture: could not read input script '%s'\n", in);
    g_hc.failed = true;
    return false;
  }
  if (!out && !wav) {
    /* Input scripting and --exit-at-frame alone do not imply capture mode. */
    return false;
  }
  g_hc.enabled = true;
  if (out) {
    if (strlen(out) >= sizeof(g_hc.out_dir) ||
        (HC_MKDIR(out) != 0 && errno != EEXIST)) {
      fprintf(stderr, "capture: cannot create frame directory '%s'\n", out);
      g_hc.failed = true;
      return true;
    }
    memcpy(g_hc.out_dir, out, strlen(out) + 1);
    g_hc.canvas = (uint32_t *)malloc((size_t)g_hc.width * (size_t)g_hc.height * sizeof(uint32_t));
    if (!g_hc.canvas) {
      fprintf(stderr, "capture: cannot allocate %dx%d frame canvas\n",
              g_hc.width, g_hc.height);
      g_hc.failed = true;
      return true;
    }
  }
  if (wav) {
    g_hc.wav = fopen(wav, "wb");
    if (!g_hc.wav || !wav_header(g_hc.wav, 0)) {
      fprintf(stderr, "capture: cannot start WAV '%s'\n", wav);
      g_hc.failed = true;
      return true;
    }
  }
  return true;
}

bool HeadlessCapture_Enabled(void) { return g_hc.enabled; }
bool HeadlessCapture_Failed(void) { return g_hc.failed; }

void HeadlessCapture_SelectVideoDriver(bool opengl) {
  if (!opengl) {
    HC_SETENV("SDL_VIDEODRIVER", "dummy");
  }
#if defined(__linux__) && !defined(__ANDROID__)
  else if (!getenv("SDL_VIDEODRIVER") && !getenv("DISPLAY") &&
           !getenv("WAYLAND_DISPLAY")) {
    HC_SETENV("SDL_VIDEODRIVER", "offscreen");
  }
#endif
}

void HeadlessCapture_OutputSize(int *width, int *height) {
  if (width) *width = g_hc.width;
  if (height) *height = g_hc.height;
}

int HeadlessCapture_AudioRate(void) { return HC_AUDIO_RATE; }
bool HeadlessCapture_AudioEnabled(void) { return g_hc.enabled; }

static bool frame_in_range(uint32_t frame) {
  if (g_hc.from >= 0 && (long)frame < g_hc.from) return false;
  if (g_hc.to >= 0 && (long)frame > g_hc.to) return false;
  return true;
}

static bool png_wanted(uint32_t frame) {
  const long base = g_hc.from >= 0 ? g_hc.from : 1;
  return g_hc.canvas && frame_in_range(frame) && ((long)frame - base) % g_hc.every == 0;
}

/* SNESRECOMP_PPU_DUMP=1 reads back every frame into the canvas (not only the ones written as PNGs), so that
 * HeadlessCapture_SaveLast can write the frame a checkpoint falls on. */
static bool keep_last(void) {
  static int keep = -1;
  if (keep < 0) keep = getenv("SNESRECOMP_PPU_DUMP") != NULL;
  return keep && g_hc.canvas;
}

bool HeadlessCapture_FrameWanted(uint32_t frame) { return png_wanted(frame) || keep_last(); }

void HeadlessCapture_Present(const uint8_t *bgra, int pitch, int w, int h,
                             int vx, int vy, int vw, int vh, uint32_t frame) {
  if (!HeadlessCapture_FrameWanted(frame)) return;
  const bool wanted = png_wanted(frame);
  if (!bgra || w <= 0 || h <= 0) {
    fprintf(stderr, "capture: no presented pixels for frame %u\n", frame);
    g_hc.failed = true;
    return;
  }
  const int W = g_hc.width, H = g_hc.height;
  if (vw <= 0 || vh <= 0) { vx = 0; vy = 0; vw = W; vh = H; }
  /* The shared capture fit wants top-down rows with a positive stride. */
  const uint32_t *source = (const uint32_t *)bgra;
  int stride = pitch / 4;
  if (pitch < 0) {
    if (!grow(&g_hc.rows, &g_hc.rows_cap, (size_t)w * (size_t)h)) {
      fprintf(stderr, "capture: cannot allocate %dx%d source rows\n", w, h);
      g_hc.failed = true;
      return;
    }
    for (int y = 0; y < h; y++)
      memcpy(g_hc.rows + (size_t)y * (size_t)w, bgra + (ptrdiff_t)y * pitch,
             (size_t)w * sizeof(uint32_t));
    source = g_hc.rows;
    stride = w;
  }
  /* recomp-presentation-core scales the picture into the presenter's
   * viewport (nearest sampling, opaque); the canvas around it stays black. */
  if (!grow(&g_hc.placed, &g_hc.placed_cap, (size_t)vw * (size_t)vh)) {
    fprintf(stderr, "capture: cannot allocate %dx%d viewport\n", vw, vh);
    g_hc.failed = true;
    return;
  }
  rp_capture_argb(source, w, h, stride, g_hc.placed, vw, vh);
  for (size_t i = 0; i < (size_t)W * (size_t)H; i++) g_hc.canvas[i] = 0xFF000000u;
  const int x0 = vx < 0 ? 0 : vx, x1 = vx + vw > W ? W : vx + vw;
  const int y0 = vy < 0 ? 0 : vy, y1 = vy + vh > H ? H : vy + vh;
  for (int y = y0; y < y1 && x0 < x1; y++)
    memcpy(g_hc.canvas + (size_t)y * (size_t)W + (size_t)x0,
           g_hc.placed + (size_t)(y - vy) * (size_t)vw + (size_t)(x0 - vx),
           (size_t)(x1 - x0) * sizeof(uint32_t));
  if (!wanted) return;
  char path[1200];
  snprintf(path, sizeof(path), "%s/frame_%06u.png", g_hc.out_dir, frame);
  if (rp_png_write_argb(path, g_hc.canvas, W, H, W) == 0) {
    g_hc.png_count++;
  } else {
    fprintf(stderr, "capture: failed to write frame '%s'\n", path);
    g_hc.failed = true;
  }
}

bool HeadlessCapture_SaveLast(const char *path) {
  return g_hc.canvas &&
         rp_png_write_argb(path, g_hc.canvas, g_hc.width, g_hc.height, g_hc.width) == 0;
}

int HeadlessCapture_AudioFramesFor(uint32_t frame) {
  int64_t b = (int64_t)((double)HC_AUDIO_RATE * (double)frame / HC_SIM_HZ + 0.5);
  int64_t a = (int64_t)((double)HC_AUDIO_RATE * (double)(frame - 1) / HC_SIM_HZ + 0.5);
  return (int)(b - a);
}

void HeadlessCapture_Audio(const int16_t *samples, int frames, uint32_t frame) {
  if (!g_hc.wav || !frame_in_range(frame)) return;
  if (fwrite(samples, 4, (size_t)frames, g_hc.wav) != (size_t)frames) {
    fprintf(stderr, "capture: WAV sample write failed\n");
    g_hc.failed = true;
    return;
  }
  g_hc.wav_frames += (uint64_t)frames;
}

/* The script's frame numbers count host frames by default. With SNESRECOMP_INPUT_CLOCK=joypad they count game
 * frames: host frames in which the guest read its controllers. Two builds whose timing differs by a few lag
 * frames (the compiled tier and the interpreter) then receive every press on the same game frame. */
/* The guest's controller-read flag (set by the joypad on every read, cleared here each host frame), wired by the
 * host with HeadlessCapture_SetJoypadReadMark. Without it the game-frame clock does not advance. */
static uint8_t *g_hc_joypad_mark;

void HeadlessCapture_SetJoypadReadMark(uint8_t *mark) { g_hc_joypad_mark = mark; }
static int g_hc_clock_mode = -1;      /* -1 unresolved, 0 host frames, 1 game frames */
static uint32_t g_hc_last_host, g_hc_game_frames;
static int g_hc_start_done;
static FILE *g_hc_clock_log;          /* SNESRECOMP_INPUT_CLOCK_LOG: "<host frame> <game frame>" per frame */

static uint32_t hc_clock(uint32_t frame, bool tick) {
  if (g_hc_clock_mode < 0) {
    const char *e = getenv("SNESRECOMP_INPUT_CLOCK");
    g_hc_clock_mode = (e && strcmp(e, "joypad") == 0) ? 1 : 0;
    const char *lp = getenv("SNESRECOMP_INPUT_CLOCK_LOG");
    if (lp && lp[0]) g_hc_clock_log = fopen(lp, "w");
  }
  if (g_hc_clock_mode && !g_hc_start_done) {
    /* SNESRECOMP_GAME_FRAME_START=N: the run starts after game frame N, e.g. from a state saved by
     * SNESRECOMP_STATE_SAVE at N and loaded with --load-state, so the input script stays on the same frames. */
    g_hc_start_done = 1;
    const char *e = getenv("SNESRECOMP_GAME_FRAME_START");
    if (e && e[0]) g_hc_game_frames = (uint32_t)strtoul(e, NULL, 10);
  }
  if (tick && frame != g_hc_last_host) {
    if (g_hc_joypad_mark && *g_hc_joypad_mark) g_hc_game_frames++;
    if (g_hc_joypad_mark) *g_hc_joypad_mark = 0;
    g_hc_last_host = frame;
    if (g_hc_clock_log) fprintf(g_hc_clock_log, "%u %u\n", frame, g_hc_game_frames + 1);
  }
  return g_hc_clock_mode ? g_hc_game_frames + 1 : frame;
}

uint32_t HeadlessCapture_GameFramesDone(void) { return g_hc_game_frames; }

/* SNESRECOMP_INPUT_RECORD=FILE: write player 1's buttons as an --input-script on the game-frame clock (replay with
 * SNESRECOMP_INPUT_CLOCK=joypad). A line is written whenever the buttons change; when several changes fall on one
 * game frame (lag frames), the last one is what the game read, and replay applies the last one too. */
static FILE *g_hc_rec;
static int g_hc_rec_init;
static uint16_t g_hc_rec_last;

void HeadlessCapture_RecordInput(uint32_t frame, uint32_t word) {
  static const char *const kNames[12] = {"B", "Y", "SELECT", "START", "UP", "DOWN", "LEFT", "RIGHT",
                                         "A", "X", "L", "R"};
  if (!g_hc_rec_init) {
    g_hc_rec_init = 1;
    const char *p = getenv("SNESRECOMP_INPUT_RECORD");
    if (p && p[0] && !(g_hc_rec = fopen(p, "w")))
      fprintf(stderr, "input record: cannot open %s\n", p);
  }
  if (!g_hc_rec) return;
  const uint16_t b = (uint16_t)(word & 0xFFF);
  if (b == g_hc_rec_last) return;
  g_hc_rec_last = b;
  fprintf(g_hc_rec, "%u ", hc_clock(frame, false));
  if (!b) fputs("-", g_hc_rec);
  for (int i = 0, first = 1; i < 12; i++)
    if (b & (1u << i)) { fprintf(g_hc_rec, "%s%s", first ? "" : "+", kNames[i]); first = 0; }
  fputc('\n', g_hc_rec);
  fflush(g_hc_rec);
}

static void hc_advance(uint32_t frame) {
  while (g_hc.next_step < g_hc.step_count &&
         g_hc.steps[g_hc.next_step].frame <= (long)frame) {
    const struct Step *s = &g_hc.steps[g_hc.next_step++];
    g_hc.held[s->pad] = s->buttons;
  }
}

bool HeadlessCapture_HasInput(void) { return g_hc.step_count > 0; }
void HeadlessCapture_ReleaseInput(void) {
  g_hc.step_count = g_hc.next_step = 0;
  memset(g_hc.held, 0, sizeof(g_hc.held));
}

uint16_t HeadlessCapture_Pad(unsigned seat, uint32_t frame) {
  hc_advance(hc_clock(frame, false));
  return seat < 4 ? g_hc.held[seat] : 0;
}

uint32_t HeadlessCapture_InputWord(uint32_t frame) {
  hc_advance(hc_clock(frame, true));
  return (uint32_t)g_hc.held[0] | ((uint32_t)g_hc.held[1] << 12);
}

uint32_t HeadlessCapture_ExitFrame(void) {
  return g_hc.exit_frame > 0 ? (uint32_t)g_hc.exit_frame : 0;
}

void HeadlessCapture_Finish(void) {
  if (g_hc.wav) {
    const bool header_ok = wav_header(g_hc.wav, (uint32_t)(g_hc.wav_frames * 4));
    if (fclose(g_hc.wav) != 0 || !header_ok) {
      fprintf(stderr, "capture: WAV finalization failed\n");
      g_hc.failed = true;
    }
    g_hc.wav = NULL;
  }
  free(g_hc.steps);
  free(g_hc.canvas);
  free(g_hc.placed);
  free(g_hc.rows);
  g_hc.steps = NULL;
  g_hc.canvas = NULL;
  g_hc.placed = NULL;
  g_hc.rows = NULL;
  g_hc.placed_cap = g_hc.rows_cap = 0;
  if (g_hc.enabled)
    fprintf(stderr,
            "capture: %llu frames written, %llu audio samples, present size %dx%d\n",
            (unsigned long long)g_hc.png_count, (unsigned long long)g_hc.wav_frames,
            g_hc.width, g_hc.height);
}
