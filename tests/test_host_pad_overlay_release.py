"""A pad button bound to fast forward and let go inside a panel must end it."""
import os
import pathlib
import re
import shutil
import subprocess

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[1]

STUBS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint8_t uint8; typedef uint16_t uint16; typedef uint32_t uint32;
enum { kKeys_Controls = 1, kKeys_Controls_Last = 12, kKeys_ControlsP2 = 13, kKeys_ControlsP2_Last = 24,
       kKeys_ControlsP3 = 25, kKeys_Load = 100, kKeys_Turbo = 200 };
static uint32 g_pad_buttons;
static uint16 g_seat_pad[8];
static bool g_overlay_modal, g_turbo;
static int loads;
static int ConfigSeatForControl(int j) { return j <= 12 ? 0 : j <= 24 ? 1 : -1; }
/* As in the host: only fast forward acts on a release. */
static void HandleCommand(uint32 j, bool pressed) {
  if (j == kKeys_Turbo) g_turbo = pressed;
  else if (pressed && j == kKeys_Load) loads++;
}
'''

MAIN = r'''
static int bad;
static void check(bool ok, const char *what) { if (!ok) { printf("FAIL %s\n", what); bad = 1; } }
int main(void) {
  SetPadButtonOrFallthrough(kKeys_Turbo, true);
  g_overlay_modal = true;
  SetPadButtonOrFallthrough(kKeys_Turbo, false);
  check(!g_turbo, "fast forward stays on after a release inside a panel");
  SetPadButtonOrFallthrough(kKeys_Turbo, true);
  check(!g_turbo, "a press inside a panel starts fast forward");
  SetPadButtonOrFallthrough(kKeys_Load, true);
  SetPadButtonOrFallthrough(kKeys_Load, false);
  check(loads == 0, "a state loads behind a panel");
  SetPadButtonOrFallthrough(kKeys_Controls, true);
  check(g_pad_buttons != 0, "the panel cannot be navigated");
  g_overlay_modal = false;
  SetPadButtonOrFallthrough(kKeys_Load, true);
  check(loads == 1, "a state does not load in the game");
  return bad;
}
'''


def test_release_inside_a_panel_reaches_the_host(tmp_path):
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc')
    if not cc:
        pytest.skip('C compiler required')
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    match = re.search(r'(?ms)^static void SetPadButtonOrFallthrough\([^;]*?\) \{.*?^\}', source)
    assert match
    cfile = tmp_path / 'release.c'
    cfile.write_text(STUBS + match.group(0) + MAIN, encoding='utf-8')
    exe = tmp_path / ('release.exe' if os.name == 'nt' else 'release')
    build = subprocess.run([cc, '-std=c11', str(cfile), '-o', str(exe)], capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, run.stdout + run.stderr
