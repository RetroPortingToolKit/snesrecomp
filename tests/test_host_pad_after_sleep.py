"""A pad that sleep takes away and brings back as a new device keeps its player."""
import re

from test_host_gamepad_seats import ROOT, SEATING, _function, _run_with_sdl3

PREFIX = r'''
static uint32 fake_ms = 1000;
#define SDL_GetTicks() fake_ms
static GamepadInfo g_gamepad[kSnesHostPadSeats];
static uint32 g_seat_instance[kSnesHostPadSeats], g_raw_in_use[kSnesHostPadSeats], g_pad_buttons;
static uint16 g_seat_pad[kSnesHostPadSeats], g_pad_tap;
static SDL_Joystick *g_selftest_pad;
static SDL_Window *g_window;
static bool g_overlay_modal, g_state_menu_pad_hotkey, g_state_menu_pad_armed, g_state_menu_pad_was_held;
void Die(const char *error) { fprintf(stderr,"%s\n",error); exit(2); }
static void HandleCommand(uint32 cmd, bool pressed) {}
static int HostConfiguredSeats(void) { return 3; }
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
static void GamepadsRestoreSeats(void);
'''

MAIN = r'''
static int bad;
static void Pump(void) {
  SDL_UpdateJoysticks();
  SDL_Event event;
  while(SDL_PollEvent(&event))HandleDeviceEvent(&event);
}
static void Send(Uint32 type) {
  SDL_Event event;
  memset(&event,0,sizeof event);
  event.type=type;
  HandleDeviceEvent(&event);
}
#define SLEEP() Send(SDL_EVENT_DID_ENTER_BACKGROUND)
#define WAKE() Send(SDL_EVENT_DID_ENTER_FOREGROUND)
static SDL_JoystickID Pad(void) {
  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;desc.vendor_id=0x1209;desc.product_id=2;
  desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;desc.name="Pad";
  return SDL_AttachVirtualJoystick(&desc);
}
/* SDL reports the returned pad before it removes the old one. */
static SDL_JoystickID Replace(SDL_JoystickID old) {
  SDL_JoystickID id=Pad();
  SDL_DetachVirtualJoystick(old);
  return id;
}
static void Expect(const char *what, SDL_JoystickID p1, SDL_JoystickID p2) {
  const SDL_JoystickID a=g_gamepad[0].joystick_id,b=g_gamepad[1].joystick_id,c=g_gamepad[2].joystick_id;
  if(a==(p1?p1:(SDL_JoystickID)-1)&&b==(p2?p2:(SDL_JoystickID)-1)&&c==(SDL_JoystickID)-1)return;
  printf("FAIL %s: seats %d %d %d, expected %d %d\n",what,(int)a,(int)b,(int)c,(int)p1,(int)p2);
  bad=1;
}
static void Reset(void) {
  int n=0;
  SDL_JoystickID *ids=SDL_GetJoysticks(&n);
  for(int i=0;i<n;++i)SDL_DetachVirtualJoystick(ids[i]);
  SDL_free(ids);
  fake_ms+=60000;
  Pump();
  for(int i=0;i<kSnesHostPadSeats;++i)g_config.enable_gamepad[i]=i<3;
}
int main(void) {
  if(!SDL_Init(SDL_INIT_GAMEPAD))return 70;
  FILE *f=fopen("empty.ini","wb");if(!f)return 72;
  fclose(f);
  ParseConfigFile("empty.ini");
  for(int i=0;i<kSnesHostPadSeats;++i)g_gamepad[i].joystick_id=-1;
  SDL_JoystickID a,b,c;

  Reset();a=Pad();Pump();Expect("one pad",a,0);
  SLEEP();WAKE();
  fake_ms+=3000;b=Replace(a);Pump();
  Expect("the pad came back after the wake",b,0);
  SDL_Joystick *held=SDL_OpenJoystick(b);
  SDL_SetJoystickVirtualButton(held,SDL_GAMEPAD_BUTTON_SOUTH,true);Pump();
  if(!g_pad_buttons){puts("FAIL the returned pad does not play");bad=1;}
  SLEEP();c=Replace(b);Pump();WAKE();
  Expect("the pad came back before the wake, second sleep at once",c,0);
  if(g_pad_buttons){puts("FAIL a button stayed held");bad=1;}
  fake_ms+=60000;SLEEP();WAKE();b=Pad();Pump();SDL_DetachVirtualJoystick(c);Pump();
  Expect("added and removed handled apart",b,0);

  Reset();a=Pad();Pump();b=Pad();Pump();Expect("two pads",a,b);
  SLEEP();WAKE();Expect("two pads, switched away and back",a,b);
  SDL_DetachVirtualJoystick(a);Pump();
  Expect("player 2 keeps player 2's seat when player 1's pad goes",0,b);
  SLEEP();WAKE();Expect("also after switching away again",0,b);

  Reset();a=Pad();Pump();b=Pad();Pump();
  SLEEP();WAKE();
  a=Replace(a);b=Replace(b);Pump();
  Expect("two pads replaced one after the other",a,b);
  SLEEP();fake_ms+=60000;WAKE();
  {const SDL_JoystickID x=Pad(),y=Pad();
   SDL_DetachVirtualJoystick(a);SDL_DetachVirtualJoystick(b);Pump();
   Expect("two pads replaced together",x,y);}

  Reset();g_config.enable_gamepad[0]=0;a=Pad();Pump();Expect("player 1 on the keyboard",0,a);
  for(int i=0;i<3;++i){SLEEP();WAKE();}
  Expect("switching away changes nothing",0,a);
  b=Replace(a);Pump();Expect("the keyboard player gets no pad",0,b);

  Reset();a=Pad();Pump();SLEEP();WAKE();fake_ms+=15001;
  b=Pad();Pump();SDL_DetachVirtualJoystick(a);Pump();
  Expect("long after the wake a second pad stays player 2",0,b);
  SDL_Quit();
  return bad;
}
'''


def test_a_pad_that_returns_from_sleep_keeps_its_player(tmp_path):
    source = (ROOT / 'runner/src/desktop/host_main.c').read_text(encoding='utf-8')
    events = _function(source, 'HandleDeviceEvent')
    events = '{' + events[events.index('  GamepadInfo *gi;'):]
    struct = re.search(r'(?ms)^typedef struct GamepadInfo \{.*?^\} GamepadInfo;', source).group(0)
    start = source.index('enum { kPadWakeMs')
    state = source[start:source.index('static bool GamepadsWakeWindow', start)]
    functions = '\n'.join(_function(source, name) for name in (
        'SetPadButtonOrFallthrough', 'EndPadTap', 'HandleGamepadInput') + SEATING + (
        'GamepadsWakeWindow', 'GamepadsBackgrounded', 'GamepadsForegrounded',
        'GamepadReleaseSeat', 'GamepadsRestoreSeats'))
    _run_with_sdl3(tmp_path, 'after_sleep', '#include "config.h"\n#include <stdio.h>\n#include <stdlib.h>\n'
                   '#include <string.h>\n' + struct + PREFIX + state + functions +
                   '\nstatic bool HandleDeviceEvent(const SDL_Event *event) ' + events + MAIN)
