/* slang_preset.c -- see slang_preset.h. No GL, no librashader. */
#include "slang_preset.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int SnesSlang_IsPresetPath(const char *path) {
  static const char kExt[] = ".slangp";
  size_t n, k = sizeof(kExt) - 1;
  if (!path) return 0;
  n = strlen(path);
  if (n <= k) return 0;
  for (size_t i = 0; i < k; i++)
    if (tolower((unsigned char)path[n - k + i]) != kExt[i]) return 0;
  return 1;
}

const char *SnesSlang_StatusText(SnesSlangStatus status) {
  switch (status) {
    case kSnesSlang_Ok:           return "SLANG: OK";
    case kSnesSlang_NotBuilt:     return "SLANG: THIS BUILD HAS NO LIBRASHADER SUPPORT";
    case kSnesSlang_LibMissing:   return "SLANG: LIBRASHADER NOT FOUND";
    case kSnesSlang_AbiMismatch:  return "SLANG: LIBRASHADER VERSION NOT SUPPORTED";
    case kSnesSlang_PresetFailed: return "SLANG: PRESET COULD NOT BE READ";
    case kSnesSlang_ChainFailed:  return "SLANG: PRESET FAILED TO COMPILE";
    case kSnesSlang_FrameFailed:  return "SLANG: PRESET FAILED WHILE DRAWING";
  }
  return "SLANG: ERROR";
}

int SnesSlangParam_StepCount(const SnesSlangParam *p) {
  if (!p || !(p->step > 0.0f) || !(p->maximum > p->minimum)) return 0;
  double n = floor(((double)p->maximum - p->minimum) / p->step + 1e-4);
  if (n < 0) return 0;
  if (n > 100000) n = 100000;   /* a menu row, not a slider for floats */
  return (int)n;
}

int SnesSlangParam_ToIndex(const SnesSlangParam *p, float value) {
  int n = SnesSlangParam_StepCount(p);
  if (n == 0) return 0;
  double i = floor(((double)value - p->minimum) / p->step + 0.5);
  if (i < 0) return 0;
  if (i > n) return n;
  return (int)i;
}

float SnesSlangParam_FromIndex(const SnesSlangParam *p, int index) {
  int n = SnesSlangParam_StepCount(p);
  if (n == 0) return p ? p->value : 0.0f;
  if (index < 0) index = 0;
  if (index > n) index = n;
  double v = (double)p->minimum + (double)index * p->step;
  if (v > p->maximum) v = p->maximum;
  return (float)v;
}

void SnesSlangParam_FormatValue(float value, char *out, size_t cap) {
  if (!out || !cap) return;
  snprintf(out, cap, "%.4f", (double)value);
  char *dot = strchr(out, '.');
  if (!dot) return;
  char *end = out + strlen(out) - 1;
  while (end > dot && *end == '0') *end-- = 0;
  if (end == dot) *end = 0;
  if (!strcmp(out, "-0")) snprintf(out, cap, "0");
}

void SnesSlangOverrides_Clear(SnesSlangOverrides *o) {
  if (o) o->count = 0;
}

static int FindOverride(const SnesSlangOverrides *o, const char *preset, const char *name) {
  for (int i = 0; i < o->count; i++)
    if (!strcmp(o->item[i].preset, preset) && !strcmp(o->item[i].name, name)) return i;
  return -1;
}

static int StoreOverride(SnesSlangOverrides *o, const char *preset, const char *name, float value) {
  if (strlen(preset) >= sizeof(o->item[0].preset) || strlen(name) >= sizeof(o->item[0].name))
    return 0;
  int i = FindOverride(o, preset, name);
  if (i < 0) {
    if (o->count >= kSnesSlangMaxOverrides) return 0;
    i = o->count++;
    snprintf(o->item[i].preset, sizeof(o->item[i].preset), "%s", preset);
    snprintf(o->item[i].name, sizeof(o->item[i].name), "%s", name);
  }
  o->item[i].value = value;
  return 1;
}

/* strtof that accepts only a whole, finite number. */
static int ParseFloat(const char *s, const char *end, float *out) {
  char buf[64];
  size_t n = (size_t)(end - s);
  if (n == 0 || n >= sizeof(buf)) return 0;
  memcpy(buf, s, n);
  buf[n] = 0;
  char *stop;
  float v = strtof(buf, &stop);
  while (*stop == ' ' || *stop == '\t' || *stop == '\r') stop++;
  if (stop == buf || *stop || !isfinite(v)) return 0;
  *out = v;
  return 1;
}

int SnesSlangOverrides_Parse(SnesSlangOverrides *o, const char *text) {
  int accepted = 0;
  if (!o || !text) return 0;
  while (*text) {
    const char *eol = strchr(text, '\n');
    const char *line_end = eol ? eol : text + strlen(text);
    const char *t1 = memchr(text, '\t', (size_t)(line_end - text));
    const char *t2 = t1 ? memchr(t1 + 1, '\t', (size_t)(line_end - t1 - 1)) : NULL;
    if (*text != '#' && t1 && t2 && t1 > text && t2 > t1 + 1) {
      char preset[256], name[64];
      size_t np = (size_t)(t1 - text), nn = (size_t)(t2 - t1 - 1);
      float v;
      if (np < sizeof(preset) && nn < sizeof(name) && ParseFloat(t2 + 1, line_end, &v)) {
        memcpy(preset, text, np); preset[np] = 0;
        memcpy(name, t1 + 1, nn); name[nn] = 0;
        if (StoreOverride(o, preset, name, v)) accepted++;
      }
    }
    text = eol ? eol + 1 : line_end;
  }
  return accepted;
}

int SnesSlangOverrides_Get(const SnesSlangOverrides *o, const char *preset,
                           const char *name, float *value) {
  if (!o || !preset || !name) return 0;
  int i = FindOverride(o, preset, name);
  if (i < 0) return 0;
  if (value) *value = o->item[i].value;
  return 1;
}

int SnesSlangOverrides_Set(SnesSlangOverrides *o, const char *preset,
                           const char *name, float value, float initial) {
  if (!o || !preset || !name) return 0;
  if (fabsf(value - initial) <= 1e-6f * (1.0f + fabsf(initial))) {
    int i = FindOverride(o, preset, name);
    if (i >= 0) {
      memmove(&o->item[i], &o->item[i + 1], sizeof(o->item[0]) * (size_t)(o->count - i - 1));
      o->count--;
    }
    return 1;
  }
  return StoreOverride(o, preset, name, value);
}

size_t SnesSlangOverrides_Write(const SnesSlangOverrides *o, char *out, size_t cap) {
  size_t len = 0;
  if (!out || !cap) return 0;
  out[0] = 0;
  len = (size_t)snprintf(out, cap,
      "# RetroArch slang preset parameters (preset<TAB>parameter<TAB>value).\n"
      "# Written by the in-game settings; only values that differ from the preset's own.\n");
  if (len >= cap) { out[cap - 1] = 0; return cap - 1; }
  for (int i = 0; o && i < o->count; i++) {
    char v[32];
    SnesSlangParam_FormatValue(o->item[i].value, v, sizeof(v));
    int w = snprintf(out + len, cap - len, "%s\t%s\t%s\n",
                     o->item[i].preset, o->item[i].name, v);
    if (w < 0 || (size_t)w >= cap - len) { out[len] = 0; break; }
    len += (size_t)w;
  }
  return len;
}

int SnesSlang_ParseParamList(const char *text,
                             void (*apply)(void *ud, const char *name, float value),
                             void *ud) {
  int applied = 0;
  if (!text || !apply) return 0;
  while (*text) {
    size_t n = strcspn(text, ";,");
    const char *eq = memchr(text, '=', n);
    if (eq) {
      const char *a = text, *b = eq;
      while (a < b && isspace((unsigned char)*a)) a++;
      while (b > a && isspace((unsigned char)b[-1])) b--;
      const char *vs = eq + 1, *ve = text + n;
      while (vs < ve && isspace((unsigned char)*vs)) vs++;
      char name[64];
      float v;
      if (b > a && (size_t)(b - a) < sizeof(name) && ParseFloat(vs, ve, &v)) {
        memcpy(name, a, (size_t)(b - a)); name[b - a] = 0;
        apply(ud, name, v);
        applied++;
      }
    }
    text += n;
    if (*text) text++;
  }
  return applied;
}
