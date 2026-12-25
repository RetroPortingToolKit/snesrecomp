/* Firmware loader for the NEC DSP variants, using synthetic placeholder files
 * in a temporary directory. No firmware is read or needed. Built twice (LLE
 * and SNESRECOMP_DSP1_HLE=1): DSP-2/3/4 must use the low-level core either
 * way. */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#endif

#include "../posix_env_compat.h"
#include "cart.h"
#include "dsp1.h"

static int check(int cond, const char *msg) {
  if (cond) return 0;
  fprintf(stderr, "FAIL: %s\n", msg);
  return 1;
}

static int write_file(const char *path, size_t size) {
  FILE *f = fopen(path, "wb");
  if (!f) return 0;
  for (size_t i = 0; i < size; i++) fputc(0, f);
  return fclose(f) == 0;
}

static char log_path[1100];
static int saved_stderr = -1;

static void log_begin(void) {
  fflush(stderr);
  saved_stderr = dup(2);
  if (!freopen(log_path, "w", stderr)) exit(2);
}

/* Returns the captured log text in a static buffer. */
static const char *log_end(void) {
  static char text[4096];
  fflush(stderr);
  dup2(saved_stderr, 2);
  close(saved_stderr);
  FILE *f = fopen(log_path, "rb");
  size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
  if (f) fclose(f);
  text[n] = 0;
  return text;
}

static int load(Dsp1 *d, int variant, const char **log) {
  log_begin();
  int r = dsp1_load_variant_firmware(d, variant, NULL);
  *log = log_end();
  return r;
}

/* A new directory for the placeholder files. */
static int make_dir(char *dir, size_t size) {
#ifdef _WIN32
  /* No /tmp, and older MinGW runtimes lack mkdtemp. */
  const char *temp = getenv("TEMP");
  snprintf(dir, size, "%s/dsp_variant_loader_XXXXXX", temp ? temp : ".");
  return !_mktemp_s(dir, strlen(dir) + 1) && !_mkdir(dir);
#else
  snprintf(dir, size, "/tmp/dsp_variant_loader_XXXXXX");
  return mkdtemp(dir) != NULL;
#endif
}

int main(void) {
  char dir[1000];
  if (!make_dir(dir, sizeof dir)) return 2;
  if (chdir(dir)) return 2;
  snprintf(log_path, sizeof log_path, "%s/log.txt", dir);
  unsetenv("SNESRECOMP_DSP1_ROM");
  unsetenv("SNESRECOMP_DSP2_ROM");
  unsetenv("SNESRECOMP_DSP3_ROM");
  unsetenv("SNESRECOMP_DSP4_ROM");

  int fails = 0;
  const char *log;
  const int hle_build = SNESRECOMP_DSP1_HLE;

  for (int v = NEC_DSP_2; v <= NEC_DSP_4; v++) {
    char name[32], env[32], alt[1100], msg[160];
    snprintf(name, sizeof name, "dsp%d.rom", v);
    snprintf(env, sizeof env, "SNESRECOMP_DSP%d_ROM", v);
    snprintf(alt, sizeof alt, "%s/other%d.rom", dir, v);
    Dsp1 *d = dsp1_create();
    if (!d) return 2;

    /* Missing: one clear message, chip idle, no crash. */
    int r = load(d, v, &log);
    snprintf(msg, sizeof msg, "DSP-%d: missing firmware is not loaded", v);
    fails += check(r == 0 && !dsp1_firmware_loaded(d), msg);
    snprintf(msg, sizeof msg, "DSP-%d: message names file and variable", v);
    fails += check(strstr(log, name) && strstr(log, env), msg);
    snprintf(msg, sizeof msg, "DSP-%d: runs on the low-level core", v);
    fails += check(!dsp1_hle_active(d) && dsp1_variant(d) == v, msg);
    uint64_t clock = 0;
    for (int i = 0; i < 100; i++) {
      clock += 4096;
      dsp1_sync(d, clock);
      (void)dsp1_read(d, 1);
      dsp1_write(d, 0, 0x00);
    }
    snprintf(msg, sizeof msg, "DSP-%d: no instructions run without firmware", v);
    fails += check(dsp1_instructions_executed(d) == 0, msg);

    /* Wrong sizes are rejected. */
    fails += check(write_file(name, 8191), "write short file");
    r = load(d, v, &log);
    snprintf(msg, sizeof msg, "DSP-%d: 8191-byte file rejected", v);
    fails += check(r == 0 && strstr(log, "expected 8192"), msg);
    fails += check(write_file(name, 8193), "write long file");
    r = load(d, v, &log);
    snprintf(msg, sizeof msg, "DSP-%d: 8193-byte file rejected", v);
    fails += check(r == 0 && !dsp1_firmware_loaded(d), msg);

    /* dspN.rom in the working directory. */
    fails += check(write_file(name, 8192), "write dspN.rom");
    r = load(d, v, &log);
    snprintf(msg, sizeof msg, "DSP-%d: dsp%d.rom loads", v, v);
    fails += check(r == 1 && dsp1_firmware_loaded(d) && strstr(log, name), msg);
    snprintf(msg, sizeof msg, "DSP-%d: LLE even when the build is HLE=%d", v,
             hle_build);
    fails += check(!dsp1_hle_active(d) && dsp1_variant(d) == v, msg);
    remove(name);

    /* dspN.bin fallback. */
    snprintf(name, sizeof name, "dsp%d.bin", v);
    fails += check(write_file(name, 8192), "write dspN.bin");
    r = load(d, v, &log);
    snprintf(msg, sizeof msg, "DSP-%d: dsp%d.bin loads", v, v);
    fails += check(r == 1 && strstr(log, name), msg);
    remove(name);

    /* The environment variable wins over dspN.rom. */
    snprintf(name, sizeof name, "dsp%d.rom", v);
    fails += check(write_file(name, 8192) && write_file(alt, 8192),
                   "write both files");
    setenv(env, alt, 1);
    r = load(d, v, &log);
    snprintf(msg, sizeof msg, "DSP-%d: %s takes priority", v, env);
    fails += check(r == 1 && strstr(log, alt), msg);
    unsetenv(env);
    remove(name);
    remove(alt);

    /* Another variant's file is not used. */
    int other = v == NEC_DSP_4 ? NEC_DSP_2 : v + 1;
    snprintf(name, sizeof name, "dsp%d.rom", other);
    fails += check(write_file(name, 8192), "write other variant file");
    r = load(d, v, &log);
    snprintf(msg, sizeof msg, "DSP-%d: ignores dsp%d.rom", v, other);
    fails += check(r == 0, msg);
    remove(name);
    dsp1_destroy(d);
  }

  /* DSP-1 keeps its existing behavior: the compiled implementation decides,
   * and dsp1_load_firmware still works. */
  {
    Dsp1 *d = dsp1_create();
    if (!d) return 2;
    fails += check(write_file("dsp1b.rom", 8192), "write dsp1b.rom");
    log_begin();
    int r = dsp1_load_firmware(d, NULL);
    log = log_end();
    fails += check(r == !hle_build, "DSP-1 loads only in an LLE build");
    fails += check(dsp1_hle_active(d) == hle_build && dsp1_variant(d) == 1,
                   "DSP-1 follows the build selection");
    remove("dsp1b.rom");
    dsp1_destroy(d);
  }

  if (fails) return 1;
  printf("dsp1_variant_loader_test (%s): PASS\n", hle_build ? "HLE" : "LLE");
  return 0;
}
