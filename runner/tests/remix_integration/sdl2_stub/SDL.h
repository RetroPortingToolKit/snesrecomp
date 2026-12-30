/* SPDX-License-Identifier: MIT
 * Minimal test-only SDL2 header stub for compiling runner/src/desktop/host_main.c
 * inside remix_host_parity_test.c when real SDL2 development headers are absent
 * (e.g. Windows CI, headless builds without SDL2 installed).
 * Never used in actual engine or player builds.
 */
#ifndef RRMX_TEST_SDL2_STUB_H
#define RRMX_TEST_SDL2_STUB_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SDLCALL
#define SDLCALL
#endif

typedef uint8_t Uint8;
typedef uint16_t Uint16;
typedef uint32_t Uint32;
typedef uint64_t Uint64;
typedef int16_t Sint16;
typedef int32_t Sint32;
typedef int64_t Sint64;

typedef enum SDL_bool {
  SDL_FALSE = 0,
  SDL_TRUE = 1,
} SDL_bool;

typedef struct SDL_Window SDL_Window;
typedef struct SDL_Renderer SDL_Renderer;
typedef struct SDL_Texture SDL_Texture;
typedef struct SDL_mutex SDL_mutex;
typedef struct SDL_Joystick SDL_Joystick;
typedef struct SDL_GameController SDL_GameController;
typedef struct SDL_AudioStream SDL_AudioStream;
typedef struct SDL_Surface {
  int w;
  int h;
  int pitch;
  void *pixels;
} SDL_Surface;

typedef Sint32 SDL_JoystickID;
typedef Uint32 SDL_AudioDeviceID;
typedef Uint32 SDL_WindowFlags;
typedef Sint32 SDL_Keycode;
typedef Uint16 SDL_Keymod;
typedef int SDL_Scancode;
typedef int SDL_GameControllerAxis;
typedef int SDL_GameControllerButton;
typedef int SDL_GamepadAxis;
typedef int SDL_GamepadButton;
typedef int SDL_DisplayID;
typedef int SDL_atomic_t;

typedef struct SDL_JoystickGUID {
  Uint8 data[16];
} SDL_JoystickGUID;

typedef struct SDL_Point {
  int x;
  int y;
} SDL_Point;

typedef struct SDL_Rect {
  int x;
  int y;
  int w;
  int h;
} SDL_Rect;

typedef struct SDL_FRect {
  float x;
  float y;
  float w;
  float h;
} SDL_FRect;

typedef struct SDL_DisplayMode {
  Uint32 format;
  int w;
  int h;
  int refresh_rate;
  void *driverdata;
} SDL_DisplayMode;

typedef struct SDL_RendererInfo {
  const char *name;
  Uint32 flags;
  Uint32 num_texture_formats;
  Uint32 texture_formats[16];
  int max_texture_width;
  int max_texture_height;
} SDL_RendererInfo;

typedef void (SDLCALL *SDL_AudioCallback)(void *userdata, Uint8 *stream, int len);

typedef struct SDL_AudioSpec {
  int freq;
  Uint16 format;
  Uint8 channels;
  Uint8 silence;
  Uint16 samples;
  Uint16 padding;
  Uint32 size;
  SDL_AudioCallback callback;
  void *userdata;
} SDL_AudioSpec;

typedef struct SDL_Keysym {
  SDL_Scancode scancode;
  SDL_Keycode sym;
  Uint16 mod;
  Uint32 unused;
} SDL_Keysym;

typedef struct SDL_KeyboardEvent {
  Uint32 type;
  Uint32 timestamp;
  Uint32 windowID;
  Uint8 state;
  Uint8 repeat;
  Uint8 padding2;
  Uint8 padding3;
  SDL_Keysym keysym;
} SDL_KeyboardEvent;

typedef struct SDL_WindowEvent {
  Uint32 type;
  Uint32 timestamp;
  Uint32 windowID;
  Uint8 event;
  Uint8 padding1;
  Uint8 padding2;
  Uint8 padding3;
  Sint32 data1;
  Sint32 data2;
} SDL_WindowEvent;

typedef struct SDL_ControllerDeviceEvent {
  Uint32 type;
  Uint32 timestamp;
  Sint32 which;
} SDL_ControllerDeviceEvent;

typedef struct SDL_ControllerAxisEvent {
  Uint32 type;
  Uint32 timestamp;
  SDL_JoystickID which;
  Uint8 axis;
  Sint16 value;
} SDL_ControllerAxisEvent;

typedef struct SDL_ControllerButtonEvent {
  Uint32 type;
  Uint32 timestamp;
  SDL_JoystickID which;
  Uint8 button;
  Uint8 state;
} SDL_ControllerButtonEvent;

typedef struct SDL_JoyDeviceEvent {
  Uint32 type;
  Uint32 timestamp;
  Sint32 which;
} SDL_JoyDeviceEvent;

typedef struct SDL_JoyAxisEvent {
  Uint32 type;
  Uint32 timestamp;
  SDL_JoystickID which;
  Uint8 axis;
  Sint16 value;
} SDL_JoyAxisEvent;

typedef struct SDL_JoyHatEvent {
  Uint32 type;
  Uint32 timestamp;
  SDL_JoystickID which;
  Uint8 hat;
  Uint8 value;
} SDL_JoyHatEvent;

typedef struct SDL_JoyButtonEvent {
  Uint32 type;
  Uint32 timestamp;
  SDL_JoystickID which;
  Uint8 button;
  Uint8 state;
} SDL_JoyButtonEvent;

typedef struct SDL_MouseWheelEvent {
  Uint32 type;
  Uint32 timestamp;
  Uint32 windowID;
  Uint32 which;
  Sint32 x;
  Sint32 y;
} SDL_MouseWheelEvent;

typedef struct SDL_MouseButtonEvent {
  Uint32 type;
  Uint32 timestamp;
  Uint32 windowID;
  Uint32 which;
  Uint8 button;
  Uint8 state;
  Uint8 clicks;
} SDL_MouseButtonEvent;

typedef union SDL_Event {
  Uint32 type;
  SDL_WindowEvent window;
  SDL_KeyboardEvent key;
  SDL_ControllerDeviceEvent cdevice;
  SDL_ControllerAxisEvent caxis;
  SDL_ControllerButtonEvent cbutton;
  SDL_JoyDeviceEvent jdevice;
  SDL_JoyAxisEvent jaxis;
  SDL_JoyHatEvent jhat;
  SDL_JoyButtonEvent jbutton;
  SDL_MouseWheelEvent wheel;
  SDL_MouseButtonEvent button;
  Uint8 padding[64];
} SDL_Event;

typedef enum SDL_HitTestResult {
  SDL_HITTEST_NORMAL = 0,
  SDL_HITTEST_DRAGGABLE = 1,
  SDL_HITTEST_RESIZE_TOPLEFT = 2,
  SDL_HITTEST_RESIZE_TOP = 3,
  SDL_HITTEST_RESIZE_TOPRIGHT = 4,
  SDL_HITTEST_RESIZE_RIGHT = 5,
  SDL_HITTEST_RESIZE_BOTTOMRIGHT = 6,
  SDL_HITTEST_RESIZE_BOTTOM = 7,
  SDL_HITTEST_RESIZE_BOTTOMLEFT = 8,
  SDL_HITTEST_RESIZE_LEFT = 9,
} SDL_HitTestResult;

typedef SDL_HitTestResult (SDLCALL *SDL_HitTest)(SDL_Window *win, const SDL_Point *area, void *data);

#define SDL_NUM_SCANCODES 512
#define SDL_SCANCODE_UNKNOWN 0
#define SDL_BLENDMODE_NONE 0
#define SDL_BLENDMODE_BLEND 1
#define SDL_BUTTON_LEFT 1
#define SDL_DISABLE 0
#define SDL_ENABLE 1
#define SDL_PRESSED 1
#define SDL_RELEASED 0
#define AUDIO_S16 0x8010
#define SDL_PIXELFORMAT_ARGB8888 0x16362004u
#define SDL_PIXELFORMAT_RGBA32 0x16762004u
#define SDL_TEXTUREACCESS_STATIC 0
#define SDL_TEXTUREACCESS_STREAMING 1

#define SDL_INIT_AUDIO 0x00000010u
#define SDL_INIT_VIDEO 0x00000020u
#define SDL_INIT_GAMECONTROLLER 0x00002000u

#define SDL_WINDOW_FULLSCREEN 0x00000001u
#define SDL_WINDOW_OPENGL 0x00000002u
#define SDL_WINDOW_HIDDEN 0x00000008u
#define SDL_WINDOW_BORDERLESS 0x00000010u
#define SDL_WINDOW_RESIZABLE 0x00000020u
#define SDL_WINDOW_MINIMIZED 0x00000040u
#define SDL_WINDOW_MAXIMIZED 0x00000080u
#define SDL_WINDOW_INPUT_FOCUS 0x00000200u
#define SDL_WINDOW_FULLSCREEN_DESKTOP 0x00001001u
#define SDL_WINDOWPOS_UNDEFINED 0x1FFF0000
#define SDL_WINDOWPOS_CENTERED 0x2FFF0000

#define SDL_RENDERER_SOFTWARE 0x00000001u
#define SDL_RENDERER_ACCELERATED 0x00000002u
#define SDL_RENDERER_PRESENTVSYNC 0x00000004u

#define SDL_GL_CONTEXT_MAJOR_VERSION 17
#define SDL_GL_CONTEXT_MINOR_VERSION 18
#define SDL_GL_CONTEXT_PROFILE_MASK 21
#define SDL_GL_CONTEXT_PROFILE_CORE 1

#define SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS "SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS"
#define SDL_HINT_RENDER_DRIVER "SDL_RENDER_DRIVER"
#define SDL_HINT_RENDER_SCALE_QUALITY "SDL_RENDER_SCALE_QUALITY"
#define SDL_MESSAGEBOX_ERROR 0x00000010u

#define KMOD_SHIFT 0x0003
#define KMOD_CTRL 0x00C0
#define KMOD_ALT 0x0300

#define SDLK_RETURN 13
#define SDLK_ESCAPE 27
#define SDLK_SPACE 32
#define SDLK_MINUS '-'
#define SDLK_EQUALS '='
#define SDLK_f 'f'
#define SDLK_l 'l'
#define SDLK_p 'p'
#define SDLK_r 'r'
#define SDLK_F7 0x40000040
#define SDLK_F8 0x40000041
#define SDLK_F10 0x40000043
#define SDLK_F11 0x40000044
#define SDLK_F12 0x40000045
#define SDLK_HOME 0x4000004A
#define SDLK_END 0x4000004D
#define SDLK_RIGHT 0x4000004F
#define SDLK_LEFT 0x40000050
#define SDLK_KP_MINUS 0x40000056
#define SDLK_KP_PLUS 0x40000057

#define SDL_HAT_UP 0x01
#define SDL_HAT_RIGHT 0x02
#define SDL_HAT_DOWN 0x04
#define SDL_HAT_LEFT 0x08

#define SDL_JOYSTICK_TYPE_GAMECONTROLLER 1

#define SDL_CONTROLLER_AXIS_LEFTX 0
#define SDL_CONTROLLER_AXIS_LEFTY 1
#define SDL_CONTROLLER_AXIS_RIGHTX 2
#define SDL_CONTROLLER_AXIS_RIGHTY 3
#define SDL_CONTROLLER_AXIS_TRIGGERLEFT 4
#define SDL_CONTROLLER_AXIS_TRIGGERRIGHT 5
#define SDL_CONTROLLER_AXIS_MAX 6

#define SDL_CONTROLLER_BUTTON_A 0
#define SDL_CONTROLLER_BUTTON_B 1
#define SDL_CONTROLLER_BUTTON_X 2
#define SDL_CONTROLLER_BUTTON_Y 3
#define SDL_CONTROLLER_BUTTON_BACK 4
#define SDL_CONTROLLER_BUTTON_GUIDE 5
#define SDL_CONTROLLER_BUTTON_START 6
#define SDL_CONTROLLER_BUTTON_LEFTSTICK 7
#define SDL_CONTROLLER_BUTTON_RIGHTSTICK 8
#define SDL_CONTROLLER_BUTTON_LEFTSHOULDER 9
#define SDL_CONTROLLER_BUTTON_RIGHTSHOULDER 10
#define SDL_CONTROLLER_BUTTON_DPAD_UP 11
#define SDL_CONTROLLER_BUTTON_DPAD_DOWN 12
#define SDL_CONTROLLER_BUTTON_DPAD_LEFT 13
#define SDL_CONTROLLER_BUTTON_DPAD_RIGHT 14
#define SDL_CONTROLLER_BUTTON_MAX 15

#define SDL_QUIT 0x100
#define SDL_APP_WILLENTERBACKGROUND 0x103
#define SDL_APP_DIDENTERBACKGROUND 0x104
#define SDL_APP_DIDENTERFOREGROUND 0x106
#define SDL_WINDOWEVENT 0x200
#define SDL_WINDOWEVENT_FOCUS_GAINED 12
#define SDL_WINDOWEVENT_FOCUS_LOST 13
#define SDL_KEYDOWN 0x300
#define SDL_KEYUP 0x301
#define SDL_MOUSEBUTTONDOWN 0x401
#define SDL_MOUSEWHEEL 0x403
#define SDL_JOYAXISMOTION 0x600
#define SDL_JOYHATMOTION 0x602
#define SDL_JOYBUTTONDOWN 0x603
#define SDL_JOYBUTTONUP 0x604
#define SDL_JOYDEVICEADDED 0x605
#define SDL_JOYDEVICEREMOVED 0x606
#define SDL_CONTROLLERAXISMOTION 0x650
#define SDL_CONTROLLERBUTTONDOWN 0x651
#define SDL_CONTROLLERBUTTONUP 0x652
#define SDL_CONTROLLERDEVICEADDED 0x653
#define SDL_CONTROLLERDEVICEREMOVED 0x654

#define SDL_memset memset

int SDL_Init(Uint32 flags);
void SDL_Quit(void);
Uint32 SDL_WasInit(Uint32 flags);
void SDL_SetMainReady(void);
void SDL_Delay(Uint32 ms);
Uint32 SDL_GetTicks(void);
Uint64 SDL_GetPerformanceCounter(void);
Uint64 SDL_GetPerformanceFrequency(void);
const char *SDL_GetError(void);
void SDL_ClearError(void);
int SDL_SetError(const char *fmt, ...);
int SDL_strcasecmp(const char *s1, const char *s2);
SDL_bool SDL_SetHint(const char *name, const char *value);
void SDL_free(void *mem);
SDL_bool SDL_AtomicCAS(SDL_atomic_t *a, int oldval, int newval);

SDL_mutex *SDL_CreateMutex(void);
void SDL_DestroyMutex(SDL_mutex *mutex);
int SDL_LockMutex(SDL_mutex *mutex);
int SDL_UnlockMutex(SDL_mutex *mutex);

int SDL_PollEvent(SDL_Event *event);
int SDL_PushEvent(SDL_Event *event);
void SDL_FlushEvent(Uint32 type);

SDL_Window *SDL_CreateWindow(const char *title, int x, int y, int w, int h, Uint32 flags);
void SDL_DestroyWindow(SDL_Window *window);
void SDL_ShowWindow(SDL_Window *window);
void SDL_HideWindow(SDL_Window *window);
void SDL_RaiseWindow(SDL_Window *window);
Uint32 SDL_GetWindowID(SDL_Window *window);
Uint32 SDL_GetWindowFlags(SDL_Window *window);
int SDL_GetWindowDisplayIndex(SDL_Window *window);
void SDL_GetWindowSize(SDL_Window *window, int *w, int *h);
void SDL_SetWindowSize(SDL_Window *window, int w, int h);
void SDL_SetWindowPosition(SDL_Window *window, int x, int y);
void SDL_SetWindowBordered(SDL_Window *window, SDL_bool bordered);
int SDL_SetWindowFullscreen(SDL_Window *window, Uint32 flags);
int SDL_SetWindowHitTest(SDL_Window *window, SDL_HitTest callback, void *callback_data);
int SDL_GetWindowBordersSize(SDL_Window *window, int *top, int *left, int *bottom, int *right);
SDL_Window *SDL_GetKeyboardFocus(void);
SDL_Window *SDL_GetMouseFocus(void);
int SDL_ShowSimpleMessageBox(Uint32 flags, const char *title, const char *message, SDL_Window *window);
void SDL_GL_GetDrawableSize(SDL_Window *window, int *w, int *h);
int SDL_GL_SetAttribute(int attr, int value);

int SDL_GetDisplayUsableBounds(int displayIndex, SDL_Rect *rect);
int SDL_GetCurrentDisplayMode(int displayIndex, SDL_DisplayMode *mode);
const char *SDL_GetCurrentVideoDriver(void);
const char *SDL_GetCurrentAudioDriver(void);

int SDL_GetNumRenderDrivers(void);
int SDL_GetRenderDriverInfo(int index, SDL_RendererInfo *info);
SDL_Renderer *SDL_CreateRenderer(SDL_Window *window, int index, Uint32 flags);
void SDL_DestroyRenderer(SDL_Renderer *renderer);
int SDL_GetRendererInfo(SDL_Renderer *renderer, SDL_RendererInfo *info);
int SDL_GetRendererOutputSize(SDL_Renderer *renderer, int *w, int *h);
int SDL_RenderSetLogicalSize(SDL_Renderer *renderer, int w, int h);
int SDL_RenderSetVSync(SDL_Renderer *renderer, int vsync);
int SDL_SetRenderDrawColor(SDL_Renderer *renderer, Uint8 r, Uint8 g, Uint8 b, Uint8 a);
int SDL_SetRenderDrawBlendMode(SDL_Renderer *renderer, int blendMode);
int SDL_RenderClear(SDL_Renderer *renderer);
int SDL_RenderFillRect(SDL_Renderer *renderer, const SDL_Rect *rect);
int SDL_RenderCopy(SDL_Renderer *renderer, SDL_Texture *texture, const SDL_Rect *srcrect, const SDL_Rect *dstrect);
void SDL_RenderPresent(SDL_Renderer *renderer);
int SDL_RenderReadPixels(SDL_Renderer *renderer, const SDL_Rect *rect, Uint32 format, void *pixels, int pitch);

SDL_Texture *SDL_CreateTexture(SDL_Renderer *renderer, Uint32 format, int access, int w, int h);
void SDL_DestroyTexture(SDL_Texture *texture);
int SDL_QueryTexture(SDL_Texture *texture, Uint32 *format, int *access, int *w, int *h);
int SDL_LockTexture(SDL_Texture *texture, const SDL_Rect *rect, void **pixels, int *pitch);
void SDL_UnlockTexture(SDL_Texture *texture);
int SDL_UpdateTexture(SDL_Texture *texture, const SDL_Rect *rect, const void *pixels, int pitch);
int SDL_SetTextureBlendMode(SDL_Texture *texture, int blendMode);

int SDL_ShowCursor(int toggle);
Uint32 SDL_GetGlobalMouseState(int *x, int *y);
const Uint8 *SDL_GetKeyboardState(int *numkeys);
SDL_Keymod SDL_GetModState(void);
SDL_Scancode SDL_GetScancodeFromKey(SDL_Keycode key);
const char *SDL_GetKeyName(SDL_Keycode key);

int SDL_GetNumAudioDevices(int iscapture);
const char *SDL_GetAudioDeviceName(int index, int iscapture);
SDL_AudioDeviceID SDL_OpenAudioDevice(const char *device, int iscapture, const SDL_AudioSpec *desired, SDL_AudioSpec *obtained, int allowed_changes);
void SDL_CloseAudioDevice(SDL_AudioDeviceID dev);
void SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on);
void SDL_MixAudioFormat(Uint8 *dst, const Uint8 *src, Uint16 format, Uint32 len, int volume);

int SDL_NumJoysticks(void);
SDL_bool SDL_IsGameController(int joystick_index);
SDL_GameController *SDL_GameControllerOpen(int joystick_index);
void SDL_GameControllerClose(SDL_GameController *gamecontroller);
SDL_GameController *SDL_GameControllerFromInstanceID(SDL_JoystickID joyid);
SDL_Joystick *SDL_GameControllerGetJoystick(SDL_GameController *gamecontroller);
int SDL_GameControllerGetPlayerIndex(SDL_GameController *gamecontroller);
const char *SDL_GameControllerName(SDL_GameController *gamecontroller);
Sint16 SDL_GameControllerGetAxis(SDL_GameController *gamecontroller, SDL_GameControllerAxis axis);
Uint8 SDL_GameControllerGetButton(SDL_GameController *gamecontroller, SDL_GameControllerButton button);
SDL_Joystick *SDL_JoystickOpen(int device_index);
void SDL_JoystickClose(SDL_Joystick *joystick);
SDL_JoystickID SDL_JoystickInstanceID(SDL_Joystick *joystick);
SDL_JoystickID SDL_JoystickGetDeviceInstanceID(int device_index);
int SDL_JoystickNumAxes(SDL_Joystick *joystick);
Sint16 SDL_JoystickGetAxis(SDL_Joystick *joystick, int axis);
const char *SDL_JoystickName(SDL_Joystick *joystick);
const char *SDL_JoystickNameForIndex(int device_index);
SDL_JoystickGUID SDL_JoystickGetGUID(SDL_Joystick *joystick);
void SDL_JoystickGetGUIDString(SDL_JoystickGUID guid, char *pszGUID, int cbGUID);
void SDL_JoystickSetPlayerIndex(SDL_Joystick *joystick, int player_index);
int SDL_JoystickAttachVirtual(int type, int naxes, int nbuttons, int nhats);
int SDL_JoystickSetVirtualAxis(SDL_Joystick *joystick, int axis, Sint16 value);
int SDL_JoystickSetVirtualButton(SDL_Joystick *joystick, int button, Uint8 value);

#ifdef __cplusplus
}
#endif

#endif /* RRMX_TEST_SDL2_STUB_H */
