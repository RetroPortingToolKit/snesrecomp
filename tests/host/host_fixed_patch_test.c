/* The patch of a fixed-content executable as the launcher sees it
 * (runner/src/desktop/host_fixed_patch.h, the code host_main.c runs): one
 * required system file whose row, verdict and patch.cfg follow the state the
 * start builds from. Built by tests/v2/test_host_fixed_patch.py, which pins
 * good.ips. */
#include "desktop/host_fixed_patch.h"

#include <stdio.h>
#include <string.h>

void host_report_breadcrumb(const char *fmt, ...) { (void)fmt; }
void tier2_capture_configure(int a, int b, int c) { (void)a; (void)b; (void)c; }

static int fails;
static void check(int ok, const char *what) {
  if (!ok) { fprintf(stderr, "FAIL: %s\n", what); fails++; }
}
static RecompLauncherCSystemFile row(void) {
  RecompLauncherCSystemFile out;
  memset(&out, 0xEE, sizeof(out));
  check(g_fixed_files.count(g_fixed_files.ctx) == 1 && g_fixed_files.get(g_fixed_files.ctx, 0, &out), "one row");
  return out;
}
static int remembers(const char *path) {
  char known[1024];
  return snes_fixed_content_patch_cache_read(known, sizeof(known)) ? !strcmp(known, path) : !path[0];
}

int main(void) {
  RecompLauncherCSystemFile f, other;
  HostFixedPatchSet(snes_fixed_content(), NULL);
  f = row();
  check(!strcmp(f.id, "patch") && !strcmp(f.label, "Fixture patch") && f.required && !f.verified && !f.path[0], "empty row");
  check(!strcmp(f.status, "No Fixture patch selected."), "nothing selected");
  check(!strcmp(f.noun, "Patch"), "the button says Browse For Patch");
  check(!strcmp(f.file_patterns, "*.ips,*.IPS"), "the declared types");
  check(!g_fixed_files.get(NULL, 1, &other) && !g_fixed_files.set(NULL, "rom", "good.ips") && !g_fixed_patch[0], "no other row");

  check(!g_fixed_files.set(NULL, "patch", "cut.ips"), "an incomplete patch is refused");
  f = row();
  check(!f.verified && !strcmp(f.path, "cut.ips") && strstr(f.status, "cut.ips is incomplete: ") &&
        strstr(f.status, " bytes. Download it again."), "... with the byte counts");
  check(!g_fixed_files.set(NULL, "patch", "other.ips"), "a different patch is refused");
  f = row();
  check(!f.verified && strstr(f.status, "other.ips is a different patch (SHA-256 ") &&
        strstr(f.status, "the Fixture patch is "), "... with both hashes");
  check(remembers(""), "a refused pick is not remembered");

  check(g_fixed_files.set(NULL, "patch", "good.ips"), "the patch is accepted");
  f = row();
  check(f.verified && !strcmp(f.status, "Fixture patch verified.") && !strcmp(g_fixed_patch, "good.ips") &&
        g_fixed_patch_ok, "... and is what the start builds from");
  check(remembers("good.ips"), "... and remembered at once");
  check(!g_fixed_files.set(NULL, "patch", "other.ips") && remembers("good.ips"), "a refused pick leaves patch.cfg alone");
  check(g_fixed_files.set(NULL, "patch", "") && !row().verified && remembers(""), "Clear forgets it");
  if (fails) return 1;
  puts("ok: host_fixed_patch");
  return 0;
}
