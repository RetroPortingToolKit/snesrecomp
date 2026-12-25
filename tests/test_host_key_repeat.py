"""A held key repeats: only what is meant to run on (volume, window size, the controls) takes the repeats."""
import os
import pathlib
import re
import shutil
import subprocess

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[1]


def _function(source, name):
    match = re.search(r'(?m)^static bool ' + name + r'\([^;{]*\)\s*\{', source)
    if not match:
        return ''
    return source[match.start():source.index('\n}\n', match.end()) + 3]


STUBS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
enum { SDL_KEYDOWN = 1 };
typedef struct { int type, key, mod, repeat; } SDL_Event;
#define SNESRECOMP_SDL_EVENT_KEY(event) ((event).key)
#define SNESRECOMP_SDL_EVENT_MOD(event) ((event).mod)
#define SNESRECOMP_SDL_EVENT_REPEAT(event) ((event).repeat)
enum { kKeys_Null, kKeys_Controls, kKeys_Save, kKeys_Turbo, kKeys_Fullscreen, kKeys_Pause, kKeys_WindowBigger,
       kKeys_WindowSmaller, kKeys_VolumeUp, kKeys_VolumeDown, kKeys_Total };
static int ConfigSeatForControl(int cmd) { return cmd == kKeys_Controls ? 0 : -1; }
static int FindCmdForSdlKey(int key, int mod) { return key; }   /* the key is its command */
static int runs;
static void HandleInput(int key, int mod, bool pressed) { runs += pressed; }
'''


def test_a_held_key_toggles_once(tmp_path):
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc')
    if not cc:
        pytest.skip('C compiler required')
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    start = source.index('      case SDL_KEYDOWN:\n#if SNESRECOMP_TRACE')
    block = source[start:source.index('      case SDL_KEYUP:', start)]
    cfile = tmp_path / 'repeat.c'
    cfile.write_text(STUBS + _function(source, 'KeyRunsWhileHeld') + r'''
static void main_loop(SDL_Event event) {
  switch (event.type) {
''' + block + r'''
  }
}
static int bad;
static void hold(const char *name, int key, int want) {
  runs = 0;
  for (int i = 0; i < 8; ++i) main_loop((SDL_Event){SDL_KEYDOWN, key, 0, i > 0});
  if (runs == want) return;
  printf("%s held for 8 key-down events: expected it to run %d time(s), it ran %d\n", name, want, runs);
  ++bad;
}
int main(void) {
  hold("Pause", kKeys_Pause, 1);
  hold("Fullscreen", kKeys_Fullscreen, 1);
  hold("Save", kKeys_Save, 1);
  hold("VolumeUp", kKeys_VolumeUp, 8);
  hold("WindowSmaller", kKeys_WindowSmaller, 8);
  hold("a control", kKeys_Controls, 8);
  return bad != 0;
}
''', encoding='utf-8')
    exe = tmp_path / ('repeat.exe' if os.name == 'nt' else 'repeat')
    subprocess.run([cc, '-std=c11', str(cfile), '-o', str(exe)], check=True)
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, run.stdout
