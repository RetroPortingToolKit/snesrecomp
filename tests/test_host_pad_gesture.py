"""Controller gestures: which button sets the host accepts, and what it refuses."""
import os
import pathlib
import re
import shutil
import subprocess

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[1]


def _function(source, name):
    match = re.search(r'(?m)^static (?:void|bool|int) ' + name + r'\([^;]*?\)\s*\{', source)
    assert match, name
    depth, end = 1, match.end()
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end]


STUBS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint16_t uint16;
typedef uint32_t uint32;
#define SNES_PAD_B      (1u << 0)
#define SNES_PAD_Y      (1u << 1)
#define SNES_PAD_SELECT (1u << 2)
#define SNES_PAD_START  (1u << 3)
#define SNES_PAD_UP     (1u << 4)
#define SNES_PAD_DOWN   (1u << 5)
#define SNES_PAD_LEFT   (1u << 6)
#define SNES_PAD_RIGHT  (1u << 7)
#define SNES_PAD_A      (1u << 8)
#define SNES_PAD_X      (1u << 9)
#define SNES_PAD_L      (1u << 10)
#define SNES_PAD_R      (1u << 11)
enum { kGamepadBtn_Back = 4, kGamepadBtn_Guide = 5, kGamepadBtn_L3 = 7, kGamepadBtn_R3 = 8 };
typedef struct PadGesture {
  uint16 pad;
  uint32 raw;
  bool ok;
  bool was_held;
} PadGesture;
'''

MAIN = r'''
int main(void) {
  PadGesture g;

  /* A single non-SNES button is a gesture: the game never reads it. */
  PadGestureConfigure(&g, "Guide", "Select+L3", "t", "K");
  assert(g.ok && g.pad == 0 && g.raw == (1u << kGamepadBtn_Guide));
  PadGestureConfigure(&g, "home", "Select+L3", "t", "K");
  assert(g.ok && g.pad == 0 && g.raw == (1u << kGamepadBtn_Guide));
  PadGestureConfigure(&g, "R3", "Select+L3", "t", "K");
  assert(g.ok && g.pad == 0 && g.raw == (1u << kGamepadBtn_R3));

  /* A single SNES button is refused; the fallback is used instead. */
  PadGestureConfigure(&g, "Select", "Select+L3", "t", "K");
  assert(g.ok && g.pad == SNES_PAD_SELECT && g.raw == (1u << kGamepadBtn_L3));
  PadGestureConfigure(&g, "b", "Guide", "t", "K");
  assert(g.ok && g.pad == 0 && g.raw == (1u << kGamepadBtn_Guide));

  /* Two-button gestures work as before. */
  PadGestureConfigure(&g, "Select+R3", "Select+L3", "t", "K");
  assert(g.ok && g.pad == SNES_PAD_SELECT && g.raw == (1u << kGamepadBtn_R3));

  /* "none" disables. */
  PadGestureConfigure(&g, "none", "Guide", "t", "K");
  assert(!g.ok);
  puts("ok");
  return 0;
}
'''


def test_pad_gestures_accept_one_non_snes_button(tmp_path):
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc')
    if not cc:
        pytest.skip('C compiler required')
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    cfile = tmp_path / 'pad_gesture.c'
    cfile.write_text(STUBS + _function(source, 'PadGestureParse') +
                     _function(source, 'PadGestureConfigure') + MAIN, encoding='utf-8')
    exe = tmp_path / 'pad_gesture.exe'
    build = subprocess.run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', str(cfile), '-o', str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stderr
    result = subprocess.run([str(exe)], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == 'ok'
