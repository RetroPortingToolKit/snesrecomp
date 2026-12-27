"""The old saves/<title>.srm is copied whole or not at all (common_rtl.c)."""
import os
from pathlib import Path
import shutil
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[1]

PREFIX = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir(path, mode) _mkdir(path)
#endif
typedef uint8_t uint8;
#define RTL_SAVE_PATH_MAX 1024
static char s_save_root[RTL_SAVE_PATH_MAX] = "saves";
static int save_path_built(int n, char *buf, size_t cap, const char *what) {
  (void)what;
  if (n < 0 || (size_t)n >= cap) { buf[0] = 0; return 0; }
  return 1;
}
void RtlEnsureSaveDir(void) { mkdir("saves", 0755); }
int RtlWriteSramImage(const char *path, const uint8 *bytes, size_t size);
/* A disk with this many bytes left; a full one cuts a plain write short and
 * fails an atomic one without touching the target. */
static size_t disk;
static size_t disk_fwrite(const void *p, size_t one, size_t n, FILE *f) {
  const size_t fits = n < disk ? n : disk;
  disk -= fits;
  return fwrite(p, one, fits, f);
}
static int recomp_atomic_file_store(const char *path, const void *p, size_t n) {
  if (n > disk) return 0;
  FILE *f = fopen(path, "wb");
  return f && fwrite(p, 1, n, f) == n && !fclose(f);
}
#define fwrite disk_fwrite
'''

MAIN = r'''
#undef fwrite
static long size(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fclose(f);
  return n;
}
int main(void) {
  static uint8 save[8192];
  memset(save, 0x55, sizeof(save));
  mkdir("saves", 0755);
  FILE *f = fopen("saves/Old Game.srm", "wb");
  if (!f || fwrite(save, 1, sizeof(save), f) != sizeof(save) || fclose(f)) return 2;
  disk = 4096;
  RtlMigrateLegacySram("Old Game");
  const long full = size("saves/save.srm");
  disk = 1 << 20;                       /* room again at the next start */
  RtlMigrateLegacySram("Old Game");
  const long later = size("saves/save.srm");
  printf("disk full: %ld bytes, next start: %ld bytes, old file: %ld bytes\n",
         full, later, size("saves/Old Game.srm"));
  return !(full == -1 && later == 8192 && size("saves/Old Game.srm") == 8192);
}
'''


def _function(source, signature):
    start = source.index(signature)
    return source[start:source.index("\n}", start) + 3]


def test_a_full_disk_leaves_no_partial_save(tmp_path):
    cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    source = (ROOT / "runner/src/common_rtl.c").read_text(encoding="utf-8")
    code = tmp_path / "migrate.c"
    code.write_text(PREFIX + "".join(_function(source, name) for name in (
        "void RtlSramFilePath(", "void RtlMigrateLegacySram(",
        "int RtlWriteSramImage(")) + MAIN, encoding="utf-8")
    exe = tmp_path / ("migrate.exe" if os.name == "nt" else "migrate")
    built = subprocess.run([cc, "-std=gnu11", str(code), "-o", str(exe)],
                           capture_output=True, text=True)
    assert built.returncode == 0, built.stdout + built.stderr
    ran = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True)
    assert ran.returncode == 0, ran.stdout + ran.stderr
