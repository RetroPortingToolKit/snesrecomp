"""The real stick handler gives a direction at every full tilt, up-left included."""
import pathlib
import re
import shutil
import subprocess

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[1]

PROGRAM = r'''
#include <stdint.h>
#include <stdio.h>
typedef uint8_t uint8; typedef uint32_t uint32; typedef int16_t Sint16;
enum { SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY, SDL_CONTROLLER_AXIS_RIGHTX,
       SDL_CONTROLLER_AXIS_RIGHTY, SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_CONTROLLER_AXIS_TRIGGERRIGHT };
enum { kGamepadBtn_L2, kGamepadBtn_R2 };
typedef struct {
  Sint16 last_axis_x, last_axis_y, right_axis_x, right_axis_y, left_trigger, right_trigger;
  int axis_buttons;
} GamepadInfo;
static GamepadInfo g_gamepad[2];
static int deadzone_setting;
static int ConfigPlayerDeadzone(int seat) { (void)seat; return deadzone_setting; }
static void HandleGamepadInput(GamepadInfo *gi, int button, int pressed) { (void)gi; (void)button; (void)pressed; }
@FUNCTIONS@
int main(void) {
  /* up 0x10, down 0x20, left 0x40, right 0x80 */
  static const struct { int x, y, want; } tilt[] = {
    {0, -32768, 0x10}, {32767, -32768, 0x90}, {32767, 0, 0x80}, {32767, 32767, 0xa0},
    {0, 32767, 0x20}, {-32768, 32767, 0x60}, {-32768, 0, 0x40}, {-32768, -32768, 0x50},
    {-32767, -32767, 0x50}, {0, 0, 0},
  };
  static const int deadzones[] = {0, 1, 10000, 32767};
  int bad = 0;
  for (unsigned d = 0; d < sizeof deadzones / sizeof *deadzones; ++d)
    for (unsigned i = 0; i < sizeof tilt / sizeof *tilt; ++i) {
      deadzone_setting = deadzones[d];
      HandleGamepadAxisInput(&g_gamepad[1], SDL_CONTROLLER_AXIS_LEFTX, (Sint16)tilt[i].x);
      HandleGamepadAxisInput(&g_gamepad[1], SDL_CONTROLLER_AXIS_LEFTY, (Sint16)tilt[i].y);
      if (g_gamepad[1].axis_buttons != tilt[i].want) {
        printf("deadzone %d stick %d,%d gave %#x, not %#x\n", deadzones[d], tilt[i].x, tilt[i].y,
               (unsigned)g_gamepad[1].axis_buttons, (unsigned)tilt[i].want);
        ++bad;
      }
    }
  return bad;
}
'''


def _function(source, start):
    begin = re.search(r'(?m)^static ' + re.escape(start) + r'\([^;]*?\)\s*\{', source)
    assert begin, start
    return source[begin.start():source.index('\n}\n', begin.end()) + 3]


@pytest.mark.parametrize('optimize', ['-O0', '-O2'])
def test_every_full_tilt_has_its_direction(tmp_path, optimize):
    compiler = shutil.which('gcc') or shutil.which('cc') or shutil.which('clang')
    if not compiler:
        pytest.skip('no C compiler')
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    functions = _function(source, 'float ApproximateAtan2') + _function(source, 'void HandleGamepadAxisInput')
    (tmp_path / 'stick.c').write_text(PROGRAM.replace('@FUNCTIONS@', functions), encoding='utf-8')
    exe = tmp_path / 'stick.exe'
    subprocess.run([compiler, optimize, '-fno-strict-aliasing', str(tmp_path / 'stick.c'), '-o', str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True)
    assert result.returncode == 0, result.stdout
