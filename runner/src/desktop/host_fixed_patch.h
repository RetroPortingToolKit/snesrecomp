#pragma once
/* The player's patch in an executable built for fixed content
 * (fixed_content.h): the one the next start builds from, its verdict, and the
 * launcher's required system file for it. One state, so the launcher's Home,
 * its System card and the start itself cannot disagree. In a header like
 * host_rom_sequence.h, so tests/host/host_fixed_patch_test.c drives the code
 * host_main.c runs. */
#include <stdio.h>
#include <string.h>
#include "fixed_content.h"
#include "host_args.h"
#include "host_report.h"
#if defined(RECOMP_LAUNCHER)
#include "recomp_launcher.h"
#endif

static char g_fixed_patch[SNESRECOMP_HOST_ARGS_PATH_MAX];
static char g_fixed_patch_status[512];
static int g_fixed_patch_ok;

static void HostFixedPatchSet(const SnesFixedContent *content, const char *path) {
  snprintf(g_fixed_patch, sizeof(g_fixed_patch), "%s", path ? path : "");
  g_fixed_patch_ok = snes_fixed_content_check_patch(content, g_fixed_patch, g_fixed_patch_status,
                                                    sizeof(g_fixed_patch_status));
  if (g_fixed_patch_ok)
    snprintf(g_fixed_patch_status, sizeof(g_fixed_patch_status), "%s verified.", content->patch_label);
}

#if defined(RECOMP_LAUNCHER_HAS_SYSTEM_FILES)
static int HostFixedFileCount(void *ctx) { (void)ctx; return snes_fixed_content() ? 1 : 0; }
static int HostFixedFileGet(void *ctx, int index, RecompLauncherCSystemFile *out) {
  (void)ctx;
  const SnesFixedContent *content = snes_fixed_content();
  if (!content || index != 0 || !out) return 0;
  memset(out, 0, sizeof(*out));
  snprintf(out->id, sizeof(out->id), "patch");
  snprintf(out->label, sizeof(out->label), "%s", content->patch_label);
  snprintf(out->path, sizeof(out->path), "%s", g_fixed_patch);
  snprintf(out->status, sizeof(out->status), "%s", g_fixed_patch_status);
  snprintf(out->file_patterns, sizeof(out->file_patterns), "%s", content->patch_patterns);
#if defined(RECOMP_LAUNCHER_HAS_SYSTEM_FILE_NOUN)
  snprintf(out->noun, sizeof(out->noun), "Patch");
#endif
  out->required = 1;
  out->verified = g_fixed_patch_ok;
  return 1;
}
/* A pick in the launcher. An accepted one is remembered at once, an empty one
 * forgets it; a refused one is only shown. */
static int HostFixedFileSet(void *ctx, const char *id, const char *path) {
  (void)ctx;
  if (!snes_fixed_content() || !id || strcmp(id, "patch")) return 0;
  HostFixedPatchSet(snes_fixed_content(), path);
  if (!g_fixed_patch[0]) {
    (void)snes_fixed_content_patch_cache_write("");
    return 1;
  }
  if (g_fixed_patch_ok && !snes_fixed_content_patch_cache_write(g_fixed_patch))
    fprintf(stderr, "[content] could not remember the patch path\n");
  host_report_breadcrumb("patch picked: %s", g_fixed_patch_ok ? "verified" : g_fixed_patch_status);
  return g_fixed_patch_ok;
}
static RecompLauncherCSystemFiles g_fixed_files = {
  NULL, HostFixedFileCount, HostFixedFileGet, HostFixedFileSet,
};
#endif
