#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "coverage_bundle.h"
#include "common_rtl.h"
#include "snes/interp_bridge.h"
#include "snes/tier2_capture.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#include <process.h>
#define bundle_mkdir(p) _mkdir(p)
#define bundle_pid _getpid
#else
#include <sys/stat.h>
#include <unistd.h>
#define bundle_mkdir(p) mkdir(p, 0700)
#define bundle_pid getpid
#endif

static char s_directory[1024], s_manifest[1200], s_journal[1200];
static const char *s_title;
static const char *const s_env_names[] = {"SNESRECOMP_TIER2_MANIFEST",
    "SNESRECOMP_TIER2_JOURNAL", "SNESRECOMP_COVERAGE_PROOF_DIR"};
static char *s_previous_env[3];
static int s_previous_capture;
static bool set_env(const char *name, const char *value) {
#ifdef _WIN32
  return _putenv_s(name, value) == 0;
#else
  return setenv(name, value, 1) == 0;
#endif
}
static void restore_environment(void) {
  for (unsigned i = 0; i < 3; ++i) {
    if (s_previous_env[i]) set_env(s_env_names[i], s_previous_env[i]);
    else {
#ifdef _WIN32
      _putenv_s(s_env_names[i], "");
#else
      unsetenv(s_env_names[i]);
#endif
    }
    free(s_previous_env[i]); s_previous_env[i] = NULL;
  }
}
static bool identifier(const char *text) {
  if (!text || !*text) return false;
  for (; *text; ++text)
    if (!isalnum((unsigned char)*text) && *text != '_' && *text != '-') return false;
  return true;
}
bool SnesCoverageBundleStart(const char *title, const char *prefix) {
  if (s_title || !identifier(title) || !identifier(prefix)) return false;
  /* SNESRECOMP_COVERAGE_BUNDLE_DIR=<dir>: parent directory for normal-play coverage bundles;
   * default coverage_bundles. */
  const char *root = getenv("SNESRECOMP_COVERAGE_BUNDLE_DIR");
  if (!root || !*root) root = "coverage_bundles";
  if (bundle_mkdir(root) != 0 && errno != EEXIST) return false;
  time_t now = time(NULL);
  struct tm *parts = localtime(&now);
  char stamp[32];
  if (!parts || !strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", parts)) return false;
  for (unsigned attempt = 0; ; ++attempt) {
    if (attempt == 100) return false;
    int n = snprintf(s_directory, sizeof(s_directory), "%s/%s_%s_p%lu_%02u",
        root, prefix, stamp, (unsigned long)bundle_pid(), attempt);
    if (n < 0 || (size_t)n >= sizeof(s_directory)) return false;
    /* A session never overwrites an earlier bundle. */
    if (bundle_mkdir(s_directory) == 0) break;
    if (errno != EEXIST) return false;
  }
  snprintf(s_manifest, sizeof(s_manifest), "%s/tier2_%s.json", s_directory, title);
  snprintf(s_journal, sizeof(s_journal), "%s/tier2_%s.jsonl", s_directory, title);
  for (unsigned i = 0; i < 3; ++i) {
    /* SNESRECOMP_COVERAGE_PROOF_DIR: set to the open coverage bundle's directory for the
     * session; any earlier value is saved here and restored when the bundle ends. */
    const char *previous = getenv(s_env_names[i]);
    if (previous) {
      s_previous_env[i] = malloc(strlen(previous) + 1);
      if (!s_previous_env[i]) {
        /* No environment mutation has happened yet. */
        for (unsigned j = 0; j < i; ++j) { free(s_previous_env[j]); s_previous_env[j] = NULL; }
        return false;
      }
      strcpy(s_previous_env[i], previous);
    }
  }
  s_previous_capture = tier2_capture_enabled();
  if (!set_env("SNESRECOMP_TIER2_MANIFEST", s_manifest) ||
      !set_env("SNESRECOMP_TIER2_JOURNAL", s_journal) ||
      !set_env("SNESRECOMP_COVERAGE_PROOF_DIR", s_directory)) {
    restore_environment();
    return false;
  }
  s_title = title;
  tier2_capture_set_selection(1);
  fprintf(stderr, "[coverage] normal-play bundle: %s\n", s_directory);
  return true;
}
static int copy_save(const char *source, const char *directory) {
  FILE *input = fopen(source, "rb");
  if (!input) return 0;
  const char *name = source;
  for (const char *p = source; *p; ++p) if (*p == '/' || *p == '\\') name = p + 1;
  char destination[1400];
  snprintf(destination, sizeof(destination), "%s/%s", directory, name);
  FILE *output = fopen(destination, "wb");
  if (!output) { fclose(input); return 0; }
  bool ok = true;
  char buffer[16384];
  size_t size;
  while ((size = fread(buffer, 1, sizeof(buffer), input)) != 0)
    if (fwrite(buffer, 1, size, output) != size) { ok = false; break; }
  if (ferror(input)) ok = false;
  if (fclose(output) != 0) ok = false;
  fclose(input);
  return ok;
}
void SnesCoverageBundleFinish(unsigned frames) {
  if (!s_title) return;
  Tier2CoverageWriteDefaultManifest(s_title);
  tier2_capture_close();
  char saves[1100], source[1200];
  snprintf(saves, sizeof(saves), "%s/saves", s_directory);
  int copied = 0;
  if (bundle_mkdir(saves) == 0) {
    RtlSramFilePath(source, sizeof(source));
    if (source[0])
      copied += copy_save(source, saves);
    for (int slot = 0; slot < 12; ++slot) {
      RtlSaveSlotPath(slot, source, sizeof(source));
      if (source[0])
        copied += copy_save(source, saves);
    }
  }
  char summary[1200];
  snprintf(summary, sizeof(summary), "%s/coverage_proof_summary.json", s_directory);
  FILE *output = fopen(summary, "wb");
  if (output) {
    fprintf(output, "{\"schema\":\"SNES coverage proof bundle v1\","
        "\"proof_level\":\"coverage_bundle_v1\",\"frames\":%u,\"saves_copied\":%d,"
        "\"manifest\":\"tier2_%s.json\",\"journal\":\"tier2_%s.jsonl\"}\n",
        frames, copied, s_title, s_title);
    fclose(output);
  } else fprintf(stderr, "[coverage] unable to write summary: %s\n", summary);
  restore_environment();
  tier2_capture_set_selection(s_previous_capture);
  s_title = NULL;
}
