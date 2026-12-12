#pragma once
/*
 * shader_warmup.h -- when the desktop OpenGL presenter builds its GPU programs.
 *
 * A GPU program costs most the first time it is used, not when it is created:
 * drivers defer part of the compile to the first draw (Mesa compiles the
 * variant for the bound state there), and the HD Mode 7 programs used to be
 * created on the first Mode 7 frame, which can be any frame of play. Super
 * Mario Kart's attract demo presented its first Mode 7 frame in 184 ms on a
 * warm NVIDIA cache. The presenter therefore builds and draws once with every
 * program the current settings can use before the first frame, and again
 * whenever a setting that selects programs changes (docs/WINDOWS_STARTUP_TIMING.md).
 *
 * Policy only; no GL here, so it can be unit tested.
 *
 *   [Graphics] ShaderWarmup = 1        default; 0 restores build-on-first-use
 *   SNESRECOMP_SHADER_WARMUP=0|1       overrides the config key
 *   SNESRECOMP_SHADER_CACHE_BUST=1     diagnostic: a per-process #define in
 *                                      every host GLSL source, so a driver's
 *                                      persistent cache misses and compiles
 *                                      are measured cold
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* 1, 0, or -1 when the variable is unset or not a recognisable switch. */
static inline int SnesHostEnvSwitch(const char *value) {
  if (!value || !*value) return -1;
  if (!strcmp(value, "1") || !strcmp(value, "on") || !strcmp(value, "true")) return 1;
  if (!strcmp(value, "0") || !strcmp(value, "off") || !strcmp(value, "false")) return 0;
  return -1;
}

/* The environment wins over the config key when it says something usable. */
static inline bool SnesHostSwitch(const char *env_value, bool config_value) {
  const int env = SnesHostEnvSwitch(env_value);
  return env >= 0 ? env != 0 : config_value;
}

static inline bool SnesShaderWarmupEnabled(bool config_value) {
  return SnesHostSwitch(getenv("SNESRECOMP_SHADER_WARMUP"), config_value);
}

/* "" normally. With SNESRECOMP_SHADER_CACHE_BUST=1, one #define line unique to
 * this process (wall-clock nanoseconds), to be placed after a #version line. */
static inline const char *SnesShaderCacheBust(void) {
  static char line[64];
  static int state;   /* 0 not yet decided, 1 off, 2 on */
  if (!state) {
    state = SnesHostEnvSwitch(getenv("SNESRECOMP_SHADER_CACHE_BUST")) == 1 ? 2 : 1;
    if (state == 2) {
      struct timespec now;
      timespec_get(&now, TIME_UTC);
      snprintf(line, sizeof(line), "#define SNESRECOMP_CACHE_BUST_%llx_%lx\n",
               (unsigned long long)now.tv_sec, (unsigned long)now.tv_nsec);
    }
  }
  return state == 2 ? line : "";
}

/* Split a source that starts with a #version line so the cache-bust line can
 * follow it. Returns the length of the #version line (0 when there is none). */
static inline size_t SnesShaderVersionLineLength(const char *source) {
  if (!source || strncmp(source, "#version", 8)) return 0;
  const char *nl = strchr(source, '\n');
  return nl ? (size_t)(nl - source) + 1 : strlen(source);
}
