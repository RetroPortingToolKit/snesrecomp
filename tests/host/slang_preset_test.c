/* GPU-free checks for RetroArch slang preset support (runner/src/desktop/
 * slang_preset.c): preset selection by path, parameter step mapping, the
 * saved-override file and the env override list. */
#include "slang_preset.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_failures;
#define CHECK(cond, ...) do { if (!(cond)) { g_failures++; \
  fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
  fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void TestSelection(void) {
  CHECK(SnesSlang_IsPresetPath("assets/shaders/crt-royale.slangp"), "plain .slangp");
  CHECK(SnesSlang_IsPresetPath("C:\\Shaders\\CRT.SLANGP"), "upper case");
  CHECK(SnesSlang_IsPresetPath("x.SlAnGp"), "mixed case");
  CHECK(!SnesSlang_IsPresetPath("assets/shaders/crt-soft.glslp"), ".glslp stays GLSL");
  CHECK(!SnesSlang_IsPresetPath("crt.slang"), "a single .slang pass is not a preset");
  CHECK(!SnesSlang_IsPresetPath(".slangp"), "bare extension");
  CHECK(!SnesSlang_IsPresetPath(""), "empty = no shader");
  CHECK(!SnesSlang_IsPresetPath(NULL), "NULL = no shader");
  CHECK(!SnesSlang_IsPresetPath("crt.slangp.bak"), "only the ending decides");
}

static void TestStatusText(void) {
  for (int s = kSnesSlang_Ok; s <= kSnesSlang_FrameFailed; s++) {
    const char *t = SnesSlang_StatusText((SnesSlangStatus)s);
    CHECK(t && !strncmp(t, "SLANG: ", 7), "status %d text", s);
    for (const char *c = t; *c; c++)
      CHECK(!(*c >= 'a' && *c <= 'z'), "status %d is capitals (8x8 OSD font)", s);
  }
  CHECK(strstr(SnesSlang_StatusText(kSnesSlang_LibMissing), "NOT FOUND"), "missing lib");
}

static SnesSlangParam Param(float init, float mn, float mx, float step) {
  SnesSlangParam p;
  memset(&p, 0, sizeof(p));
  snprintf(p.name, sizeof(p.name), "p");
  p.initial = p.value = init; p.minimum = mn; p.maximum = mx; p.step = step;
  return p;
}

static void TestSteps(void) {
  SnesSlangParam p = Param(0.5f, 0.0f, 1.0f, 0.05f);
  CHECK(SnesSlangParam_StepCount(&p) == 20, "0..1 by 0.05 = 20 steps, got %d", SnesSlangParam_StepCount(&p));
  CHECK(SnesSlangParam_ToIndex(&p, 0.5f) == 10, "0.5 -> 10");
  CHECK(SnesSlangParam_ToIndex(&p, -3.0f) == 0, "clamp low");
  CHECK(SnesSlangParam_ToIndex(&p, 9.0f) == 20, "clamp high");
  CHECK(fabsf(SnesSlangParam_FromIndex(&p, 7) - 0.35f) < 1e-6f, "7 -> 0.35");
  CHECK(SnesSlangParam_FromIndex(&p, 99) == 1.0f, "index clamps to max");
  CHECK(SnesSlangParam_FromIndex(&p, -1) == 0.0f, "index clamps to min");
  for (int i = 0; i <= 20; i++)
    CHECK(SnesSlangParam_ToIndex(&p, SnesSlangParam_FromIndex(&p, i)) == i, "round trip %d", i);

  /* A range that is not a whole number of steps stops short of max. */
  SnesSlangParam q = Param(1.0f, 1.0f, 2.0f, 0.3f);
  CHECK(SnesSlangParam_StepCount(&q) == 3, "1..2 by 0.3 = 3 steps");
  CHECK(fabsf(SnesSlangParam_FromIndex(&q, 3) - 1.9f) < 1e-5f, "last step 1.9");

  /* Negative ranges (e.g. a convergence offset). */
  SnesSlangParam r = Param(0.0f, -2.0f, 2.0f, 0.5f);
  CHECK(SnesSlangParam_ToIndex(&r, 0.0f) == 4, "0 in -2..2 by .5 -> 4");
  CHECK(SnesSlangParam_FromIndex(&r, 0) == -2.0f, "index 0 -> -2");

  /* Fixed parameters: step 0, or an empty range, never move. */
  SnesSlangParam z = Param(3.0f, 0.0f, 10.0f, 0.0f);
  CHECK(SnesSlangParam_StepCount(&z) == 0, "step 0");
  CHECK(SnesSlangParam_FromIndex(&z, 5) == 3.0f, "step 0 keeps value");
  SnesSlangParam e = Param(1.0f, 1.0f, 1.0f, 0.1f);
  CHECK(SnesSlangParam_StepCount(&e) == 0, "empty range");
}

static void TestFormat(void) {
  char b[32];
  SnesSlangParam_FormatValue(0.35f, b, sizeof(b)); CHECK(!strcmp(b, "0.35"), "0.35: %s", b);
  SnesSlangParam_FormatValue(2.0f, b, sizeof(b)); CHECK(!strcmp(b, "2"), "2: %s", b);
  SnesSlangParam_FormatValue(-0.0f, b, sizeof(b)); CHECK(!strcmp(b, "0"), "-0: %s", b);
  SnesSlangParam_FormatValue(-1.25f, b, sizeof(b)); CHECK(!strcmp(b, "-1.25"), "-1.25: %s", b);
  SnesSlangParam_FormatValue(100.0f, b, sizeof(b)); CHECK(!strcmp(b, "100"), "100: %s", b);
}

static SnesSlangOverrides g_o, g_o2;

static void TestOverrides(void) {
  SnesSlangOverrides_Clear(&g_o);
  const char *file =
      "# comment\n"
      "\n"
      "assets/shaders/crt.slangp\tGAMMA\t2.4\r\n"
      "assets/shaders/crt.slangp\tMASK\t0.5\n"
      "other.slangp\tGAMMA\t1.8\n"
      "broken line without tabs\n"
      "x.slangp\tNOVALUE\t\n"
      "x.slangp\tBAD\t1.0abc\n"
      "x.slangp\t\t1\n"
      "assets/shaders/crt.slangp\tGAMMA\t2.2";   /* later line wins, no final newline */
  CHECK(SnesSlangOverrides_Parse(&g_o, file) == 4, "4 good lines");
  CHECK(g_o.count == 3, "3 distinct overrides, got %d", g_o.count);
  float v = 0;
  CHECK(SnesSlangOverrides_Get(&g_o, "assets/shaders/crt.slangp", "GAMMA", &v) && fabsf(v - 2.2f) < 1e-6f, "GAMMA 2.2");
  CHECK(SnesSlangOverrides_Get(&g_o, "other.slangp", "GAMMA", &v) && fabsf(v - 1.8f) < 1e-6f, "per preset");
  CHECK(!SnesSlangOverrides_Get(&g_o, "other.slangp", "MASK", &v), "no cross-preset leak");

  /* Setting a value back to the preset's own removes the override. */
  CHECK(SnesSlangOverrides_Set(&g_o, "assets/shaders/crt.slangp", "MASK", 0.3f, 0.3f), "reset");
  CHECK(!SnesSlangOverrides_Get(&g_o, "assets/shaders/crt.slangp", "MASK", &v), "MASK gone");
  CHECK(g_o.count == 2, "count after reset");
  CHECK(SnesSlangOverrides_Set(&g_o, "new.slangp", "SCAN", 0.75f, 1.0f), "add");

  char text[4096];
  size_t n = SnesSlangOverrides_Write(&g_o, text, sizeof(text));
  CHECK(n == strlen(text) && n > 0, "write length");
  SnesSlangOverrides_Clear(&g_o2);
  CHECK(SnesSlangOverrides_Parse(&g_o2, text) == 3, "round trip parses 3");
  CHECK(SnesSlangOverrides_Get(&g_o2, "new.slangp", "SCAN", &v) && fabsf(v - 0.75f) < 1e-6f, "SCAN survives");

  /* A full table refuses, rather than dropping someone else's value. */
  SnesSlangOverrides_Clear(&g_o);
  char name[32];
  for (int i = 0; i < kSnesSlangMaxOverrides; i++) {
    snprintf(name, sizeof(name), "P%d", i);
    CHECK(SnesSlangOverrides_Set(&g_o, "a.slangp", name, 1.0f, 0.0f), "fill %d", i);
  }
  CHECK(!SnesSlangOverrides_Set(&g_o, "a.slangp", "ONE_TOO_MANY", 1.0f, 0.0f), "full");
  CHECK(SnesSlangOverrides_Set(&g_o, "a.slangp", "P3", 2.0f, 0.0f), "update in place when full");
  /* Truncated output stays NUL-terminated and line-whole. */
  n = SnesSlangOverrides_Write(&g_o, text, 200);
  CHECK(n < 200 && text[n] == 0 && (n == 0 || text[n - 1] == '\n'), "truncation");
}

typedef struct { int n; char names[8][64]; float values[8]; } Applied;
static void Apply(void *ud, const char *name, float value) {
  Applied *a = (Applied *)ud;
  if (a->n < 8) { snprintf(a->names[a->n], 64, "%s", name); a->values[a->n] = value; }
  a->n++;
}

static void TestEnvList(void) {
  Applied a;
  memset(&a, 0, sizeof(a));
  int n = SnesSlang_ParseParamList(" GAMMA = 2.4 ;MASK=0.5,bad, =3;NOPE=x;SCAN=-1 ", Apply, &a);
  CHECK(n == 3 && a.n == 3, "3 applied, got %d", n);
  CHECK(!strcmp(a.names[0], "GAMMA") && fabsf(a.values[0] - 2.4f) < 1e-6f, "GAMMA");
  CHECK(!strcmp(a.names[1], "MASK") && a.values[1] == 0.5f, "MASK");
  CHECK(!strcmp(a.names[2], "SCAN") && a.values[2] == -1.0f, "SCAN");
  CHECK(SnesSlang_ParseParamList(NULL, Apply, &a) == 0, "NULL env");
  CHECK(SnesSlang_ParseParamList("", Apply, &a) == 0, "empty env");
}

int main(void) {
  TestSelection();
  TestStatusText();
  TestSteps();
  TestFormat();
  TestOverrides();
  TestEnvList();
  if (g_failures) { fprintf(stderr, "slang_preset_test: %d failure(s)\n", g_failures); return 1; }
  printf("slang_preset_test: ok\n");
  return 0;
}
