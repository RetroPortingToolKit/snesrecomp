"""A machine whose sound cannot start still plays the game (ROM-free, the host's real code with a controlled SDL)."""
import os
from pathlib import Path
import re
import shutil
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST = ROOT / "runner/src/desktop/host_main.c"


def function(source, name):
    match = re.search(r"(?m)^static (?:void|bool) " + name + r"\([^;]*?\)\s*\{", source)
    assert match, f"missing: {name}"
    end, depth = match.end(), 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t Uint32;
#define SDL_INIT_AUDIO 0x10u
#define SDL_INIT_VIDEO 0x20u
#define SDL_INIT_GAMECONTROLLER 0x2000u
static Uint32 broken, tried[4];
static int tries, messages;
static bool snesrecomp_sdl_init(Uint32 flags) { tried[tries++] = flags; return !(flags & broken); }
static const char *SDL_GetError(void) { return "nothing to play on"; }
static void host_report_breadcrumb(const char *format, ...) { (void)format; }
static void snes_osd_push(const char *text, int ms) { assert(strstr(text, "sound") && ms > 0); ++messages; }
@FUNCTIONS@
int main(void) {
  const Uint32 all = SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER;
  assert(InitSdl(all) && tries == 1 && tried[0] == all);
  tries = 0; broken = SDL_INIT_AUDIO;
  assert(InitSdl(all) && tries == 2 && tried[1] == (SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER));
  tries = 0; broken = SDL_INIT_VIDEO;
  assert(!InitSdl(all));                                       /* no picture: still a reason to stop */
  tries = 0;
  assert(!InitSdl(SDL_INIT_VIDEO) && tries == 1);              /* a capture never asks for sound */
  PlayWithoutSound();
  assert(messages == 1);
  return 0;
}
'''


def test_missing_sound_does_not_stop_the_start(tmp_path):
    compiler = os.environ.get("CC") or shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("C compiler required")
    source = HOST.read_text(encoding="utf-8")
    cfile = tmp_path / "no_audio.c"
    cfile.write_text(HARNESS.replace("@FUNCTIONS@", function(source, "InitSdl") + "\n" + function(source, "PlayWithoutSound")),
                     encoding="utf-8")
    exe = tmp_path / ("no_audio.exe" if os.name == "nt" else "no_audio")
    subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", str(cfile), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=10)


def test_the_start_goes_on_after_a_device_that_does_not_open():
    source = HOST.read_text(encoding="utf-8")
    failed = re.search(r"if \(g_audio_device == 0\) \{(.*?)\n    \}", source, re.S)
    assert failed and "PlayWithoutSound();" in failed[1] and "return" not in failed[1]
