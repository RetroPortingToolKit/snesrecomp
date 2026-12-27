"""The real mapped and raw allocators must honor the launcher's reservations."""
import os
import pathlib
import re
import shutil
import subprocess

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[1]

PAD_STATE = r'''
typedef struct {
  SDL_Joystick *joystick; bool raw_joystick, used; int index,joystick_id;
  uint32_t modifiers; uint16_t last_cmd[kGamepadBtn_Count];
} GamepadInfo;
static int lifted;
static void HandleGamepadInput(GamepadInfo *gi, int button, bool pressed) { lifted += !pressed; }
'''


def _function(source, name):
    match = re.search(r'(?m)^static (?:void|bool) ' + name + r'\([^;]*?\)\s*\{', source)
    assert match, name
    depth, end = 1, match.end()
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end]


STUBS = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t uint8;
typedef uint32_t uint32;
typedef int SDL_JoystickID;
typedef struct { int id; } SDL_Joystick;
typedef SDL_Joystick SDL_GameController;
enum { kGamepadBtn_Count = 17 };
''' + PAD_STATE + r'''
#define kSnesHostPadSeats 2
#define SNESRECOMP_SDL3 1
typedef struct {
  int enable_gamepad[2], player_src[2];
  int fullscreen, window_width, window_height, window_scale, display_aspect;
  int frame_blend, display_perf_title, run_ahead, rewind_enabled, rewind_depth, rewind_interval;
  char player_guid[2][33];
} Config;
static Config g_config;
static GamepadInfo g_gamepad[2];
static uint32 g_seat_instance[2], g_raw_in_use[2];
static SDL_Joystick *g_selftest_pad;
static SDL_Joystick devices[] = {{1},{2},{3},{4}};
static int connected[] = {2,3}, nconnected = 2, raw_closed;
static int HostConfiguredSeats(void) { return 2; }
static bool SelftestPadExcludes(int id) { return false; }
static GamepadInfo *GetGamepadInfo(int id) {
  for (int i=0;i<2;i++) if (g_gamepad[i].joystick_id==id) return &g_gamepad[i];
  return NULL;
}
static bool SDL_IsGameController(int id) { return id != 1; }
static SDL_Joystick *SDL_JoystickOpen(int id) { return &devices[id-1]; }
static void SDL_JoystickClose(SDL_Joystick *p) { ++raw_closed; }
static int SDL_JoystickInstanceID(SDL_Joystick *p) { return p->id; }
typedef struct { int id; } SDL_JoystickGUID;
static SDL_JoystickGUID SDL_JoystickGetGUID(SDL_Joystick *p) {
  return (SDL_JoystickGUID){p->id};
}
static void SDL_JoystickGetGUIDString(SDL_JoystickGUID guid, char *out, int size) {
  snprintf(out,size,"%032x",guid.id);
}
#define SDL_GetJoystickGUID SDL_JoystickGetGUID
#define SDL_GUIDToString SDL_JoystickGetGUIDString
static const char *SDL_JoystickName(SDL_Joystick *p) { return "raw"; }
static SDL_GameController *SDL_GameControllerOpen(int id) { return &devices[id-1]; }
static void SDL_GameControllerClose(SDL_GameController *p) {}
static const char *SDL_GameControllerName(SDL_GameController *p) { return "identical pad"; }
static const char *SDL_GetError(void) { return "fake"; }
static SDL_Joystick *SDL_GameControllerGetJoystick(SDL_GameController *p) { return p; }
static int SDL_GameControllerGetPlayerIndex(SDL_GameController *p) { return 0; }
static SDL_JoystickID *SDL_GetGamepads(int *n) {
  *n=nconnected; int *ids=malloc((size_t)nconnected*sizeof(int));
  memcpy(ids,connected,(size_t)nconnected*sizeof(int)); return ids;
}
#define SDL_free free
static void OpenOneJoystick(int i);
'''

# Seating functions of host_main.c, in the order they are defined there.
SEATING = ('SeatHeldForOtherPad', 'SeatGuidMatches', 'UnseatRawJoystick', 'SeatRawJoystick',
           'SeatOpenToGamepad', 'OpenOneGamepad', 'OpenOneJoystick')


def test_mapped_raw_and_disconnected_reservations(tmp_path):
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc')
    if not cc:
        pytest.skip('C compiler required')
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    functions = '\n'.join(_function(source, name) for name in SEATING)
    cfile = tmp_path / 'seats.c'
    cfile.write_text(STUBS + functions + r'''
#define CHECK(a, b) do { \
  if (g_gamepad[0].joystick_id!=(a) || g_gamepad[1].joystick_id!=(b)) { \
    printf("line %d: seats %d,%d, expected %d,%d\n", __LINE__, \
           g_gamepad[0].joystick_id, g_gamepad[1].joystick_id, (a), (b)); \
    return 1; \
  } } while (0)
static void reset(void) {
  memset(&g_config,0,sizeof(g_config));
  memset(g_gamepad,0,sizeof(g_gamepad));
  for (int i=0;i<2;i++) { g_config.enable_gamepad[i]=1; g_gamepad[i].joystick_id=-1; }
  g_seat_instance[0]=3; g_seat_instance[1]=4;
  connected[0]=2; connected[1]=3; nconnected=2;
}
int main(void) {
  reset(); OpenOneGamepad(3); OpenOneGamepad(2);
  assert(g_gamepad[0].joystick_id==2 && g_gamepad[1].joystick_id==3);
  reset(); strcpy(g_config.player_guid[0],"00000000000000000000000000000003");
  OpenOneGamepad(3); OpenOneGamepad(2); /* Explicit physical choice wins. */
  assert(g_gamepad[0].joystick_id==2 && g_gamepad[1].joystick_id==3);
  reset(); OpenOneGamepad(1);
  assert(g_gamepad[0].joystick_id==-1 && g_gamepad[1].joystick_id==-1 && raw_closed==1);
  OpenOneGamepad(3); OpenOneGamepad(2);
  assert(g_gamepad[0].joystick_id==2 && g_gamepad[1].joystick_id==3);
  reset(); connected[0]=3; nconnected=1;
  OpenOneGamepad(1); OpenOneGamepad(3);
  assert(g_gamepad[0].joystick_id==1 && g_gamepad[1].joystick_id==3);
  /* Nothing picked: an unmapped joystick listed first (a wireless receiver on
   * Linux) must not leave the real gamepad as player 2. */
  reset(); g_seat_instance[0]=g_seat_instance[1]=0;
  OpenOneGamepad(1); assert(g_gamepad[0].joystick_id==1);
  g_gamepad[0].modifiers=1u<<2; g_gamepad[0].last_cmd[2]=9; lifted=0;
  OpenOneGamepad(3); CHECK(3, 1);
  assert(lifted==1 && !g_gamepad[1].modifiers); /* No button left held down. */
  assert(g_gamepad[1].raw_joystick && g_gamepad[1].index==1 && !g_gamepad[0].raw_joystick);
  /* With both seats taken by such devices the gamepad still gets one. */
  reset(); g_seat_instance[0]=g_seat_instance[1]=0;
  g_gamepad[1]=(GamepadInfo){.joystick=&devices[3],.raw_joystick=true,.index=1,.joystick_id=4};
  OpenOneGamepad(1); OpenOneGamepad(3); CHECK(3, 4);
  /* A second gamepad takes the next seat, not the first one's. */
  OpenOneGamepad(2); CHECK(3, 2);
  /* No other seat allowed: the unmapped joystick is let go. */
  reset(); g_seat_instance[0]=0; g_config.enable_gamepad[1]=0; raw_closed=0;
  OpenOneGamepad(1); OpenOneGamepad(3); CHECK(3, -1);
  assert(raw_closed==1);
  /* An unmapped pad someone is playing with keeps its player. */
  reset(); g_seat_instance[0]=g_seat_instance[1]=0;
  OpenOneGamepad(1); g_gamepad[0].used=true; OpenOneGamepad(3); CHECK(1, 3);
  /* So does one the launcher picked, by device or by saved GUID. */
  reset(); g_seat_instance[0]=2; g_seat_instance[1]=0;
  OpenOneGamepad(1); OpenOneGamepad(3); CHECK(1, 3);
  reset(); g_seat_instance[0]=g_seat_instance[1]=0;
  strcpy(g_config.player_guid[0],"00000000000000000000000000000001");
  OpenOneGamepad(1); OpenOneGamepad(3); CHECK(1, 3);
  return 0;
}
''', encoding='utf-8')
    exe = tmp_path / ('seats.exe' if os.name == 'nt' else 'seats')
    build = subprocess.run([cc, '-std=c11', str(cfile), '-o', str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, run.stdout + run.stderr


def test_shortcut_button_reaches_the_game_only_without_a_shortcut(tmp_path):
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc')
    if not cc:
        pytest.skip('C compiler required')
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    stubs = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
enum { kGamepadBtn_X, kGamepadBtn_Start, kGamepadBtn_Back, kGamepadBtn_R3, kGamepadBtn_Count };
enum { kCmd_X = 1, kCmd_Start, kCmd_Select, kCmd_Save };
typedef struct { uint32 modifiers; uint8 index, withheld; uint16 last_cmd[kGamepadBtn_Count]; } GamepadInfo;
static uint32 game;
static int saves;
static int ConfigSeatForControl(int cmd) { return cmd >= kCmd_X && cmd <= kCmd_Select ? 0 : -1; }
static int FindCmdForGamepadButton(int button, uint32 modifiers) {
  if (button == kGamepadBtn_X && (modifiers & (1u << kGamepadBtn_Back))) return kCmd_Save;
  return button == kGamepadBtn_R3 ? 0 : button + kCmd_X;
}
static bool GamepadButtonStartsShortcut(int button) { return button == kGamepadBtn_Back; }
static void SetPadButtonOrFallthrough(uint32 cmd, bool pressed) {
  if (cmd == kCmd_Save) saves += pressed;
  else game = pressed ? game | (1u << cmd) : game & ~(1u << cmd);
}
static uint16 g_pad_tap;
'''
    functions = '\n'.join(_function(source, name) for name in ('EndPadTap', 'HandleGamepadInput'))
    cfile = tmp_path / 'shortcut.c'
    cfile.write_text(stubs + functions + r'''
int main(void) {
  const uint32 select = 1u << kCmd_Select, start = 1u << kCmd_Start, x = 1u << kCmd_X;
  GamepadInfo pad = {0};
  HandleGamepadInput(&pad, kGamepadBtn_Back, true); assert(!game);
  HandleGamepadInput(&pad, kGamepadBtn_X, true); assert(!game && saves == 1);
  HandleGamepadInput(&pad, kGamepadBtn_X, false);
  HandleGamepadInput(&pad, kGamepadBtn_X, true); assert(!game && saves == 2);
  HandleGamepadInput(&pad, kGamepadBtn_Back, false); assert(!game && !g_pad_tap);
  HandleGamepadInput(&pad, kGamepadBtn_X, false);
  /* Alone: one guest frame of Select on release. */
  HandleGamepadInput(&pad, kGamepadBtn_Back, true); EndPadTap(); assert(!game);
  HandleGamepadInput(&pad, kGamepadBtn_Back, false); assert(game == select);
  EndPadTap(); assert(!game);
  /* With another control or an unmapped button: an ordinary hold. */
  const int others[] = {kGamepadBtn_Start, kGamepadBtn_R3};
  for (int i = 0; i < 2; ++i) {
    HandleGamepadInput(&pad, kGamepadBtn_Back, true);
    HandleGamepadInput(&pad, others[i], true); EndPadTap();
    assert(game == (select | (i ? 0 : start)));
    HandleGamepadInput(&pad, kGamepadBtn_Back, false); assert(game == (i ? 0 : start));
    HandleGamepadInput(&pad, others[i], false); assert(!game);
  }
  /* The run button held first stays held and starts nothing. */
  HandleGamepadInput(&pad, kGamepadBtn_X, true);
  HandleGamepadInput(&pad, kGamepadBtn_Back, true); assert(game == x);
  HandleGamepadInput(&pad, kGamepadBtn_Back, false); assert(game == (x | select));
  EndPadTap(); assert(game == x && saves == 2);
  return 0;
}
''', encoding='utf-8')
    exe = tmp_path / ('shortcut.exe' if os.name == 'nt' else 'shortcut')
    build = subprocess.run([cc, '-std=c11', str(cfile), '-o', str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, run.stdout + run.stderr


def test_live_physical_selection_without_source_kind_change(tmp_path):
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc')
    if not cc:
        pytest.skip('C compiler required')
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    support = r'''
#define SNESRECOMP_SDL_GLES2_ONLY 1
#define SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP 4096
#define SDL_WINDOW_FULLSCREEN 1
#define kMaxWindowScale 8
static uint32 g_win_flags;
static void *g_window;
static int g_current_window_scale, reassigned;
static const char *g_program_path=".";
static struct { void (*Reconfigure)(void); } g_renderer_funcs;
typedef struct { bool rewind_settings; } TestGame;
static TestGame game;
static const TestGame *g_game=&game;
static int IntMin(int a,int b) { return a<b?a:b; }
static void SDL_SetWindowFullscreen(void *window,uint32 flags) {}
static void RefreshGameCursor(bool force) {}
static void ChangeWindowScale(int scale) {}
static void FrameBlendConfigure(void) {}
static void snes_osd_set_fps_visible(int visible) { (void)visible; }
static void snes_runahead_set_frames(int frames) {}
static int snesrecomp_get_run_ahead(void) { return g_config.run_ahead; }
static void snes_rewind_set_defaults(int enabled,int depth,int interval) {}
static void snes_rewind_shutdown(void) {}
static void snes_rewind_configure(void) {}
static void keybinds_init(const char *path) {}
static const char *HostKeybindsAnchor(const char *path) { return path; }
static void ReassignGamepads(void) { ++reassigned; }
'''
    functions = '\n'.join(_function(source, name) for name in
                          ('SeatHeldForOtherPad', 'ApplyLiveSettings'))
    main = r'''
int main(void) {
  g_config.enable_gamepad[0]=1; g_config.player_src[0]=2;
  g_gamepad[0].joystick_id=2; g_gamepad[1].joystick_id=-1;
  g_seat_instance[0]=3;
  Config before=g_config;
  strcpy(g_config.player_guid[1],"00000000000000000000000000000003");
  ApplyLiveSettings(&before);
  if (reassigned) return 40; /* Unchanged selection must not disconnect input. */
  before=g_config; /* An inactive player's stored preference does not reseat. */
  g_seat_instance[0]=4; /* The launcher selected the other connected pad. */
  ApplyLiveSettings(&before);
  if (reassigned!=1) {
    fputs("Different connected gamepad was ignored while Source stayed Gamepad\n",stderr);
    return 41;
  }
  g_gamepad[0].joystick_id=3;
  ApplyLiveSettings(&before);
  if (reassigned!=1) return 42;
  g_seat_instance[0]=100; /* Absent preference must not churn a working fallback. */
  ApplyLiveSettings(&before);
  if (reassigned!=1) return 43;
  connected[0]=99; nconnected=1;
  ApplyLiveSettings(&before);
  if (reassigned!=2) return 44;
  g_config.enable_gamepad[0]=0;
  ApplyLiveSettings(&before);
  if (reassigned!=3) return 45;
  before=g_config; g_config.player_src[0]=1;
  ApplyLiveSettings(&before);
  if (reassigned!=4) return 46;
  return 0;
}
'''
    cfile = tmp_path / 'live.c'
    cfile.write_text(STUBS + support + functions + main, encoding='utf-8')
    exe = tmp_path / ('live.exe' if os.name == 'nt' else 'live')
    build = subprocess.run([cc, '-std=c11', str(cfile), '-o', str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, run.stdout + run.stderr


def _run_with_sdl3(tmp_path, name, code):
    """Compile `code` with the real config.c, run it, and check it returned 0."""
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc')
    pkg = os.environ.get('PKG_CONFIG') or shutil.which('pkg-config')
    if not cc or not pkg:
        pytest.skip('C compiler and SDL3 development package required')
    flags = subprocess.run([pkg, '--cflags', '--libs', 'sdl3'], capture_output=True,
                           text=True)
    if flags.returncode:
        pytest.skip('SDL3 development package required')
    import shlex
    # This is a console-only input test, even if SDL's package defaults to GUI.
    sdl_flags = [flag for flag in shlex.split(flags.stdout) if flag != '-mwindows']
    cfile = tmp_path / (name + '.c')
    cfile.write_text(code, encoding='utf-8')
    exe = tmp_path / (name + ('.exe' if os.name == 'nt' else ''))
    build = subprocess.run([cc, '-std=c11', '-DSDL_MAIN_HANDLED', '-DSNESRECOMP_SDL3=1',
                           '-I' + str(ROOT / 'runner/src'),
                           '-I' + str(ROOT / 'runner/src/desktop'),
                           '-I' + str(ROOT / 'external/shared-cores/recomp-input-core/include'),
                           str(cfile), str(ROOT / 'runner/src/desktop/config.c'),
                           str(ROOT / 'external/shared-cores/recomp-input-core/src/recomp_input.c'),
                           str(ROOT / 'runner/src/util.c'), *sdl_flags, '-o', str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True)
    assert run.returncode == 0, run.stdout + run.stderr


def test_saved_guid_routes_real_config_to_virtual_gamepad(tmp_path):
    """Exercise the actual INI parser and allocator, without a launcher window."""
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    prefix = r'''
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
''' + PAD_STATE + r'''
static GamepadInfo g_gamepad[kSnesHostPadSeats];
static uint32 g_seat_instance[kSnesHostPadSeats], g_raw_in_use[kSnesHostPadSeats];
static SDL_Joystick *g_selftest_pad;
void Die(const char *error) { fprintf(stderr,"%s\n",error); exit(2); }
static int HostConfiguredSeats(void) { return 2; }
static bool SelftestPadExcludes(uint32 id) { return false; }
static GamepadInfo *GetGamepadInfo(uint32 id) {
  for(int i=0;i<kSnesHostPadSeats;++i)
    if((uint32)g_gamepad[i].joystick_id==id)return &g_gamepad[i];
  return NULL;
}
static void OpenOneJoystick(int i);
'''
    functions = '\n'.join(_function(source, name) for name in SEATING)
    main = r'''
int main(void) {
  if(!SDL_Init(SDL_INIT_GAMEPAD))return 70;
  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;desc.vendor_id=0x1209;
  desc.naxes=SDL_GAMEPAD_AXIS_COUNT;desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
  desc.axis_mask=(1u<<SDL_GAMEPAD_AXIS_COUNT)-1;
  desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;
  desc.name="Preference test A";desc.product_id=1;
  SDL_JoystickID a=SDL_AttachVirtualJoystick(&desc);
  desc.name="Preference test B";desc.product_id=2;
  SDL_JoystickID b=SDL_AttachVirtualJoystick(&desc);
  if(!a||!b||!SDL_IsGamepad(a)||!SDL_IsGamepad(b))return 71;
  char guid[33];SDL_GUIDToString(SDL_GetJoystickGUIDForID(b),guid,sizeof guid);
  FILE *f=fopen("preferred.ini","wb");if(!f)return 72;
  fprintf(f,"[Controller]\nSourceP1=2\nSourceP2=0\nGuidP1=%s\n"
            "[GamepadMap]\nEnableGamepad1=true\nEnableGamepad2=false\n",guid);
  fclose(f);
  ParseConfigFile("preferred.ini");
  if(g_config.player_src[0]!=2||!g_config.enable_gamepad[0]||g_config.enable_gamepad[1])return 73;
  for(int i=0;i<kSnesHostPadSeats;++i)g_gamepad[i].joystick_id=-1;
  OpenOneGamepad(a);OpenOneGamepad(b);
  int result=g_gamepad[0].joystick_id==(int)b?0:74;
  if(result)fprintf(stderr,"Saved GUID chose %u but allocator seated %d\n",(unsigned)b,g_gamepad[0].joystick_id);
  SDL_Gamepad *pa=SDL_GetGamepadFromID(a),*pb=SDL_GetGamepadFromID(b);
  if(pa)SDL_CloseGamepad(pa);if(pb)SDL_CloseGamepad(pb);
  SDL_DetachVirtualJoystick(a);SDL_DetachVirtualJoystick(b);SDL_Quit();
  return result;
}
'''
    _run_with_sdl3(tmp_path, 'saved_guid', prefix + functions + main)


def test_gamepad_plays_when_an_unmapped_joystick_is_listed_first(tmp_path):
    """On Linux a wireless receiver can be a joystick SDL lists before the pad."""
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    events = _function(source, 'HandleDeviceEvent')
    events = '{' + events[events.index('  GamepadInfo *gi;'):]
    struct = re.search(r'(?ms)^typedef struct GamepadInfo \{.*?^\} GamepadInfo;', source).group(0)
    prefix = r'''
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
''' + struct + r'''
static GamepadInfo g_gamepad[kSnesHostPadSeats];
static uint32 g_seat_instance[kSnesHostPadSeats], g_raw_in_use[kSnesHostPadSeats], g_pad_buttons;
static uint16 g_seat_pad[kSnesHostPadSeats], g_pad_tap;
static SDL_Joystick *g_selftest_pad;
static bool g_overlay_modal;
static bool g_state_menu_pad_hotkey, g_state_menu_pad_armed, g_state_menu_pad_was_held;
static SDL_Window *g_window;
/* test_host_pad_after_sleep.py runs the real ones. */
static void GamepadsBackgrounded(void) {}
static void GamepadsForegrounded(void) {}
static void GamepadsRestoreSeats(void) {}
void Die(const char *error) { fprintf(stderr,"%s\n",error); exit(2); }
static void HandleCommand(uint32 cmd, bool pressed) {}
static int HostConfiguredSeats(void) { return 2; }
static bool SelftestPadExcludes(uint32 id) { return false; }
static GamepadInfo *GetGamepadInfo(uint32 id) {
  for(int i=0;i<kSnesHostPadSeats;++i)
    if((uint32)g_gamepad[i].joystick_id==id)return &g_gamepad[i];
  return NULL;
}
static int RemapSdlButton(int button) { return button==SDL_GAMEPAD_BUTTON_SOUTH ? kGamepadBtn_A : -1; }
static void HandleGamepadAxisInput(GamepadInfo *gi, int axis, Sint16 value) {}
static void HandleGamepadInput(GamepadInfo *gi, int button, bool pressed);
static void OpenOneJoystick(int i);
'''
    functions = '\n'.join(_function(source, name) for name in (
        'SetPadButtonOrFallthrough', 'EndPadTap', 'HandleGamepadInput') + SEATING + ('OpenAllGamepads', 'ReassignGamepads'))
    main = r'''
static void Pump(void) {
  SDL_UpdateJoysticks();
  SDL_Event event;
  while(SDL_PollEvent(&event))HandleDeviceEvent(&event);
}
/* The player whose bits change while `button` of `joystick` is down, or 0. */
static int PlayerOf(SDL_Joystick *joystick, int button) {
  SDL_SetJoystickVirtualButton(joystick,button,true); Pump();
  const uint32 down=g_pad_buttons;
  SDL_SetJoystickVirtualButton(joystick,button,false); Pump();
  if(g_pad_buttons)return -1;
  return down&0xfffu ? 1 : down>>12 ? 2 : 0;
}
int main(void) {
  if(!SDL_Init(SDL_INIT_GAMEPAD))return 70;
  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.vendor_id=0x1209;desc.nbuttons=4;desc.name="Receiver";desc.product_id=1;
  SDL_JoystickID receiver=SDL_AttachVirtualJoystick(&desc);
  desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;desc.name="Pad";desc.product_id=2;
  SDL_JoystickID pad=SDL_AttachVirtualJoystick(&desc);
  if(!receiver||!pad||SDL_IsGamepad(receiver)||!SDL_IsGamepad(pad))return 71;
  FILE *f=fopen("empty.ini","wb");if(!f)return 72;
  fclose(f);
  ParseConfigFile("empty.ini");
  for(int i=0;i<kSnesHostPadSeats;++i)g_gamepad[i].joystick_id=-1;
  OpenAllGamepads();
  SDL_Joystick *r=SDL_OpenJoystick(receiver),*p=SDL_OpenJoystick(pad);
  Pump(); /* SDL also announces both devices as events. */
  const int pad_player=PlayerOf(p,SDL_GAMEPAD_BUTTON_SOUTH);
  if(pad_player!=1) {
    fprintf(stderr,"The gamepad plays as player %d\n",pad_player);
    return 73;
  }
  if(PlayerOf(r,0)!=2)return 74;
  /* Unplugged and back: a pad in use is not moved by the other device. */
  SDL_DetachVirtualJoystick(receiver);Pump();
  if(g_gamepad[1].joystick_id!=-1||PlayerOf(p,SDL_GAMEPAD_BUTTON_SOUTH)!=1)return 75;
  /* The unmapped one alone is player 1, and stays so once it is played with. */
  SDL_DetachVirtualJoystick(pad);Pump();
  desc.type=SDL_JOYSTICK_TYPE_UNKNOWN;desc.nbuttons=4;desc.button_mask=0;desc.name="Old pad";
  SDL_JoystickID old=SDL_AttachVirtualJoystick(&desc);
  SDL_Joystick *o=SDL_OpenJoystick(old);Pump();
  if(PlayerOf(o,0)!=1)return 76;
  desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;desc.name="Pad";
  pad=SDL_AttachVirtualJoystick(&desc);p=SDL_OpenJoystick(pad);Pump();
  if(PlayerOf(o,0)!=1||PlayerOf(p,SDL_GAMEPAD_BUTTON_SOUTH)!=2)return 77;
  /* A settings change in the running game seats every device again. */
  ReassignGamepads();Pump();
  if(PlayerOf(o,0)!=1||PlayerOf(p,SDL_GAMEPAD_BUTTON_SOUTH)!=2)return 78;
  SDL_Quit();
  return 0;
}
'''
    _run_with_sdl3(tmp_path, 'listed_first', prefix + functions +
                   '\nstatic bool HandleDeviceEvent(const SDL_Event *event) ' + events + main)
