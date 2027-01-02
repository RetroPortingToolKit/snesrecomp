/* SPDX-License-Identifier: MIT */
#include "snes_inspect.h"

#include "snes_remix.h"

#include <retro_presentation/png.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#endif

static char g_folder[1024];
static bool g_enabled;
static bool g_open;      /* the other side is still there */
static bool g_held;      /* the game waits because of us */
static bool g_announce;  /* say "held" once the game has paused */
static bool g_picture;
static char g_line[512];
static size_t g_line_len;
static bool g_line_too_long;

static void say(const char *text) {
  printf("@inspect %s\n", text);
  fflush(stdout);
}

/* Messages come from the remix core and may quote a path or a field. */
static void say_problem(const char *what, const char *why) {
  char clean[400];
  size_t n = 0;
  for (const char *p = why ? why : ""; *p && n + 1 < sizeof(clean); ++p) {
    const unsigned char c = (unsigned char)*p;
    clean[n++] = (c < 0x20 || c == '"' || c == '\\') ? ' ' : (char)c;
  }
  clean[n] = '\0';
  char out[512];
  snprintf(out, sizeof(out), "{\"event\":\"%s\",\"why\":\"%s\"}", what, clean);
  say(out);
}

/* Bytes read, 0 when there is nothing yet, -1 when the other side is gone. */
static int read_some(char *out, size_t cap) {
#ifdef _WIN32
  HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
  DWORD waiting = 0, got = 0;
  if (!in || in == INVALID_HANDLE_VALUE || !PeekNamedPipe(in, NULL, 0, NULL, &waiting, NULL)) return -1;
  if (!waiting) return 0;
  if (!ReadFile(in, out, waiting < cap ? waiting : (DWORD)cap, &got, NULL) || !got) return -1;
  return (int)got;
#else
  struct pollfd fd = {STDIN_FILENO, POLLIN, 0};
  if (poll(&fd, 1, 0) <= 0) return 0;
  const ssize_t got = read(STDIN_FILENO, out, cap);
  return got > 0 ? (int)got : -1;
#endif
}

void snes_inspect_begin(const char *folder) {
  snes_inspect_end();
  if (!folder || !folder[0] || strlen(folder) >= sizeof(g_folder)) return;
  snprintf(g_folder, sizeof(g_folder), "%s", folder);
  g_enabled = g_open = true;
#ifndef _WIN32
  /* The game must outlive the program that reads its answers. */
  signal(SIGPIPE, SIG_IGN);
#endif
  say("{\"event\":\"hello\",\"version\":1}");
}

bool snes_inspect_enabled(void) { return g_enabled; }

void snes_inspect_end(void) {
  if (g_enabled) snes_remix_keep_frame(false);
  g_enabled = g_open = g_held = g_announce = g_picture = g_line_too_long = false;
  g_line_len = 0;
  g_folder[0] = '\0';
}

static SnesInspectWish go_on(void) {
  if (!g_held) return SNES_INSPECT_NOTHING;
  g_held = g_announce = g_picture = false;
  snes_remix_keep_frame(false);
  return SNES_INSPECT_GO_ON;
}

SnesInspectWish snes_inspect_line(const char *line, bool with_others, bool paused) {
  (void)paused;
  if (!g_enabled) return SNES_INSPECT_NOTHING;
  float nx, ny;
  if (strcmp(line, "hold") == 0) {
    if (with_others) {
      say_problem("refused", "others are playing too");
      return SNES_INSPECT_NOTHING;
    }
    if (g_held) return SNES_INSPECT_NOTHING;
    g_held = g_announce = true;
    snes_remix_keep_frame(true);
    return SNES_INSPECT_HOLD;
  }
  if (strcmp(line, "go") == 0) {
    const SnesInspectWish wish = go_on();
    say("{\"event\":\"going\"}");
    return wish;
  }
  if (!g_held) {
    say_problem("refused", "the game is not held");
  } else if (sscanf(line, "at %f %f", &nx, &ny) == 2 && isfinite(nx) && isfinite(ny)) {
    SnesRemixThing t;
    char out[400];
    if (!snes_remix_thing_at(nx, ny, &t)) {
      say("{\"event\":\"thing\",\"kind\":\"none\"}");
    } else if (t.sprite) {
      snprintf(out, sizeof(out),
               "{\"event\":\"thing\",\"kind\":\"sprite\",\"target\":\"oam/hash/%016llx\",\"palette\":%d,"
               "\"color\":\"#%06x\",\"box\":[%d,%d,%d,%d],\"whole\":[%d,%d,%d,%d],\"frame\":[%d,%d]}",
               (unsigned long long)t.hash64, t.palette, (unsigned)(t.argb & 0xFFFFFFu), t.x, t.y, t.w, t.h,
               t.whole[0], t.whole[1], t.whole[2], t.whole[3], t.frame_w, t.frame_h);
      say(out);
    } else {
      snprintf(out, sizeof(out),
               "{\"event\":\"thing\",\"kind\":\"layer\",\"target\":\"bg/%d\",\"layer\":%d,"
               "\"color\":\"#%06x\",\"frame\":[%d,%d]}",
               t.layer, t.layer, (unsigned)(t.argb & 0xFFFFFFu), t.frame_w, t.frame_h);
      say(out);
    }
  } else if (strcmp(line, "look") == 0) {
    char err[256];
    if (snes_remix_try_look(g_folder, err, sizeof(err))) {
      g_picture = true;
      say("{\"event\":\"look\"}");
    } else {
      say_problem("look-refused", err);
    }
  } else if (strcmp(line, "plain") == 0) {
    snes_remix_drop_look();
    g_picture = true;
    say("{\"event\":\"look\"}");
  } else if (strcmp(line, "picture") == 0) {
    g_picture = true;
  } else {
    say_problem("refused", "unknown request");
  }
  return SNES_INSPECT_NOTHING;
}

SnesInspectWish snes_inspect_poll(bool with_others, bool paused) {
  if (!g_enabled) return SNES_INSPECT_NOTHING;
  if (g_announce && paused) {
    g_announce = false;
    g_picture = true;
    say("{\"event\":\"held\"}");
  }
  /* The player can also let the game go on with its own key. */
  if (g_held && !g_announce && !paused) {
    (void)go_on();
    say("{\"event\":\"going\"}");
  }
  char buf[256];
  /* One request per iteration: each may need a frame before the next. */
  while (g_open) {
    const int got = read_some(buf, 1);
    if (got == 0) break;
    if (got < 0) {
      g_open = false;
      return go_on();
    }
    if (buf[0] == '\n') {
      const bool skip = g_line_too_long;
      g_line[g_line_len] = '\0';
      g_line_len = 0;
      g_line_too_long = false;
      if (skip) {
        say_problem("refused", "the request is too long");
        break;
      }
      return snes_inspect_line(g_line, with_others, paused);
    }
    if (buf[0] == '\r') continue;
    if (g_line_len + 1 < sizeof(g_line)) g_line[g_line_len++] = buf[0];
    else g_line_too_long = true;
  }
  return SNES_INSPECT_NOTHING;
}

void snes_inspect_presented(const uint8_t *pixels, size_t pitch, int width, int height) {
  if (!g_picture || !pixels || width <= 0 || height <= 0) return;
  g_picture = false;
  char part[1100], whole[1100];
  snprintf(part, sizeof(part), "%s/picture.part", g_folder);
  snprintf(whole, sizeof(whole), "%s/picture.png", g_folder);
  bool ok = rp_png_write_argb(part, (const uint32_t *)pixels, width, height, (int)(pitch / 4u)) == 0;
#ifdef _WIN32
  if (ok) (void)remove(whole);
#endif
  ok = ok && rename(part, whole) == 0;
  if (!ok) {
    say_problem("picture-failed", "the picture could not be written");
    return;
  }
  char out[96];
  snprintf(out, sizeof(out), "{\"event\":\"picture\",\"size\":[%d,%d]}", width, height);
  say(out);
}
