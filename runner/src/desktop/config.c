// Adapted from snesrev/smw src/config.c (MIT, (c) 2023 snesrev, (c) 2021
// elzo_d), then substantially reworked for the Mega Man X trilogy hosts.
// See THIRD_PARTY_ATTRIBUTION.md; this project's own work here is PolyForm
// Noncommercial, the retained upstream material stays MIT.
#include "config.h"
#include "types.h"
#include <stdarg.h>
#include <limits.h>
#include <errno.h>
#include <stdlib.h>
#include "host_pad_binding.h"
#include <stdio.h>
#include <string.h>
#include "sdl_compat.h"
#include "util.h"

enum {
  kKeyMod_ScanCode = 0x200,
  kKeyMod_Alt = 0x400,
  kKeyMod_Shift = 0x800,
  kKeyMod_Ctrl = 0x1000,
};

Config g_config;
int ConfigPlayerDeadzone(int player) {
  return player >= 0 && player < kSnesHostPadSeats &&
      g_config.gamepad_deadzone_player[player] >= 0
      ? g_config.gamepad_deadzone_player[player] : g_config.gamepad_deadzone;
}
/* Set when a [KeyMap] line carried a binding this framework used to GENERATE
 * as its default and has since changed; the line is read as the new default
 * and WriteConfigFile rewrites it, so the file stops disagreeing with the
 * binding. See ParseKeyArray. */
static bool s_keymap_migrated;
bool ConfigKeyMapMigrated(void) { return s_keymap_migrated; }
static bool s_deadzone_migrated;
bool ConfigDeadzoneMigrated(void) { return s_deadzone_migrated; }
/* Set per player when [Controller] SourceP1/SourceP2 was actually present. */
static bool s_player_src_seen[kSnesHostPadSeats];
static int s_pad_seats = 2;
void ConfigSetPadSeats(int seats) {
  s_pad_seats = seats < 2 ? 2 : seats > kSnesHostPadSeats ? kSnesHostPadSeats : seats;
}
int ConfigPadSeats(void) { return s_pad_seats; }
/* [Rewind] is written only for a host that offers the launcher rows, so a
 * port that does not opt in keeps a byte-identical config.ini. */
static bool s_rewind_keys;
void ConfigEnableRewindKeys(void) { s_rewind_keys = true; }
static bool s_state_menu_pad_binding;
void ConfigEnableStateMenuPadBinding(void) { s_state_menu_pad_binding = true; }
static int s_input_actions;
void ConfigEnableInputActions(int count) { s_input_actions = count >= 0 && count <= 3 ? count : 0; }
bool ConfigHasPlayerSource(int player) {
  return (unsigned)player < kSnesHostPadSeats && s_player_src_seen[player];
}
static bool s_widescreen_seen;
bool ConfigHasWidescreen(void) { return s_widescreen_seen; }

#define REMAP_SDL_KEYCODE(key) (((key) & SDLK_SCANCODE_MASK ? kKeyMod_ScanCode : 0) | ((key) & (kKeyMod_ScanCode - 1)))
#define _(x) REMAP_SDL_KEYCODE(x)
#define S(x) REMAP_SDL_KEYCODE(x) | kKeyMod_Shift
#define A(x) REMAP_SDL_KEYCODE(x) | kKeyMod_Alt
#define C(x) REMAP_SDL_KEYCODE(x) | kKeyMod_Ctrl
#define N 0
static uint16 kDefaultKbdControls[kKeys_Total] = {
  0,
  // Controls
  _(SDLK_UP), _(SDLK_DOWN), _(SDLK_LEFT), _(SDLK_RIGHT), _(SDLK_RSHIFT), _(SDLK_RETURN), _(SDLK_x), _(SDLK_z), _(SDLK_s), _(SDLK_a), _(SDLK_c), _(SDLK_v),
  // ControlsP2
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  // LoadState: four quick slots; the save-state panel has all of them.
  _(SDLK_F1), _(SDLK_F2), _(SDLK_F3), _(SDLK_F4), N, N, N, N, N, N, N, N, N, N, N, N, N, N, N, N,
  // SaveState
  S(SDLK_F1), S(SDLK_F2), S(SDLK_F3), S(SDLK_F4), N, N, N, N, N, N, N, N, N, N, N, N, N, N, N, N,
  // Fullscreen, Reset, Pause, PauseDimmed, Turbo, WindowBigger, WindowSmaller, DisplayPerf, ToggleRenderer (retired), ToggleWidescreen
  A(SDLK_RETURN), C(SDLK_r), S(SDLK_p), _(SDLK_p), _(SDLK_TAB), N, N, _(SDLK_f), N, A(SDLK_w),
  // VolumeUp VolumeDown: the keypad's + and -, which collide with nothing
  // else in this table. They were unbound, so a player had no way to change
  // the volume in-game unless their config.ini said otherwise.
  _(SDLK_KP_PLUS), _(SDLK_KP_MINUS),
  /* SaveStateMenu / Rewind: the keys recomp-ui shows for them, and the same
   * in every title. F12 is not a default for anything: Steam takes its
   * screenshots with it. */
  _(SDLK_F7),
  _(SDLK_F8),
  /* Desktop capture has its own key, without taking a state/rewind F-key. */
#if defined(__ANDROID__) || SNESRECOMP_SDL_GLES2_ONLY || SNESRECOMP_SDL_CONSOLE
  N,
#else
  _(SDLK_PRINTSCREEN),
#endif
};
/* Ctrl+L collides with nothing in the table above. Unbound for a host that
 * does not offer the in-game launcher, so its KeyMap is unchanged. */
void ConfigUseInGameLauncherDefaults(void) {
  kDefaultKbdControls[kKeys_OpenLauncher] = C(SDLK_l);
}
void ConfigUsePresentationDebugDefaults(void) {
#if SNESRECOMP_DEBUG_RINGS
  kDefaultKbdControls[kKeys_PresentationDebug] = C(SDLK_F5);
  kDefaultKbdControls[kKeys_PresentationStepForward] = C(SDLK_F6);
  kDefaultKbdControls[kKeys_PresentationStepBack] = C(SDLK_F7);
#endif
}
#undef _
#undef A
#undef C
#undef S
#undef N

typedef struct KeyNameId {
  const char *name;
  uint16 id, size;
} KeyNameId;

#define M(n) {#n, kKeys_##n, kKeys_##n##_Last - kKeys_##n + 1}
#define S(n) {#n, kKeys_##n, 1}
static const KeyNameId kKeyNameId[] = {
  {"Null", kKeys_Null, 65535},
  M(Controls), M(ControlsP2),
  M(ControlsP3), M(ControlsP4), M(ControlsP5), M(ControlsP6), M(ControlsP7), M(ControlsP8),
  M(Load), M(Save),
  S(Fullscreen), S(Reset),
  S(Pause), S(PauseDimmed), S(Turbo), S(WindowBigger), S(WindowSmaller), S(VolumeUp), S(VolumeDown), S(DisplayPerf), S(ToggleRenderer), S(ToggleWidescreen),
  S(SaveStateMenu), S(Rewind), S(Screenshot), S(OpenLauncher),
  S(ToggleVSync), S(ToggleFrameBlend), S(ToggleRunAhead),
  S(PresentationDebug), S(PresentationStepForward), S(PresentationStepBack),
};
#undef S
#undef M
typedef struct KeyMapHashEnt {
  uint16 key, cmd, next;
} KeyMapHashEnt;

static uint16 keymap_hash_first[255];
static KeyMapHashEnt *keymap_hash;
static int keymap_hash_size;
static bool has_keynameid[countof(kKeyNameId)];

static bool IsMenuCmd(int cmd) {
  return cmd == kKeys_SaveStateMenu || cmd == kKeys_Rewind;
}

static bool IsSlotCmd(int cmd) {
  return cmd >= kKeys_Load && cmd <= kKeys_Save_Last;
}

static bool s_adding_defaults;

static const char *CmdLabel(int cmd, char *buf, size_t size) {
  for (int i = 1; i < countof(kKeyNameId); i++) {
    if (cmd < kKeyNameId[i].id || cmd >= kKeyNameId[i].id + kKeyNameId[i].size) continue;
    if (kKeyNameId[i].size == 1) snprintf(buf, size, "%s", kKeyNameId[i].name);
    else snprintf(buf, size, "%s %d", kKeyNameId[i].name, cmd - kKeyNameId[i].id + 1);
    return buf;
  }
  return "?";
}

static const char *KeyLabel(uint16 key, char *buf, size_t size) {
  SDL_Keycode code = key & (kKeyMod_ScanCode - 1);
  if (key & kKeyMod_ScanCode) code |= SDLK_SCANCODE_MASK;
  snprintf(buf, size, "%s%s%s%s", key & kKeyMod_Ctrl ? "Ctrl+" : "",
           key & kKeyMod_Alt ? "Alt+" : "", key & kKeyMod_Shift ? "Shift+" : "",
           SDL_GetKeyName(code));
  return buf;
}

static bool KeyMapHash_Add(uint16 key, uint16 cmd) {
  if (!key)
    return false;

  if (cmd == kKeys_Controls)
    g_config.has_keyboard_controls |= 1;
  else if (cmd == kKeys_ControlsP2)
    g_config.has_keyboard_controls |= 2;

  if ((keymap_hash_size & 0xff) == 0) {
    if (keymap_hash_size > 10000)
      Die("Too many keys");
    keymap_hash = (KeyMapHashEnt*)realloc(keymap_hash, sizeof(KeyMapHashEnt) * (keymap_hash_size + 256));
  }
  int i = keymap_hash_size++;
  KeyMapHashEnt *ent = &keymap_hash[i];
  ent->key = key;
  ent->cmd = cmd;
  ent->next = 0;
  int j = (uint32)key % 255;

  uint16 *cur = &keymap_hash_first[j];
  while (*cur) {
    KeyMapHashEnt *ent = &keymap_hash[*cur - 1];
    if (ent->key == key) {
      /* Launcher-editable menu actions the file names take precedence over
       * slot shortcuts, independently of line order. Their defaults do not
       * take a key the file gives to a slot. */
      const uint16 holder = ent->cmd;
      keymap_hash_size--;
      if ((IsMenuCmd(cmd) && IsSlotCmd(holder) && !s_adding_defaults) ||
          (IsMenuCmd(holder) && IsSlotCmd(cmd))) {
        const uint16 menu = IsMenuCmd(cmd) ? cmd : holder, slot = IsMenuCmd(cmd) ? holder : cmd;
        char k[48], c[32], m[32];
        ent->cmd = menu;
        fprintf(stderr, "[KeyMap] %s is %s; %s has no key\n", KeyLabel(key, k, sizeof(k)),
                CmdLabel(menu, m, sizeof(m)), CmdLabel(slot, c, sizeof(c)));
        return true;
      }
      return holder == cmd;
    }
    cur = &ent->next;
  }
  *cur = i + 1;
  return true;
}

static int KeyMapHash_Find(uint16 key) {
  int i = keymap_hash_first[key % 255];
  while (i) {
    KeyMapHashEnt *ent = &keymap_hash[i - 1];
    if (ent->key == key)
      return ent->cmd;
    i = ent->next;
  }
  return 0;
}

int FindCmdForSdlKey(SDL_Keycode code, SDL_Keymod mod) {
  if (code & ~(SDLK_SCANCODE_MASK | 0x1ff))
    return 0;
  int key = 0;
  if (code != SDLK_LALT && code != SDLK_RALT)
    key |= mod & KMOD_ALT ? kKeyMod_Alt : 0;
  if (code != SDLK_LCTRL && code != SDLK_RCTRL)
    key |= mod & KMOD_CTRL ? kKeyMod_Ctrl : 0;
  if (code != SDLK_LSHIFT && code != SDLK_RSHIFT)
    key |= mod & KMOD_SHIFT ? kKeyMod_Shift : 0;
  key |= REMAP_SDL_KEYCODE(code);
  return KeyMapHash_Find(key);
}

/* Defaults for every action the file does not mention. A key the file already
 * uses stays with the file, and the action left without one is named. */
static void AddDefaultKeyboardControls(void) {
  s_adding_defaults = true;
  for (int i = 1; i < countof(kKeyNameId); i++) {
    if (has_keynameid[i]) continue;
    int size = kKeyNameId[i].size, k = kKeyNameId[i].id;
    for (int j = 0; j < size; j++, k++) {
      const uint16 key = kDefaultKbdControls[k];
      if (key && !KeyMapHash_Add(key, k)) {
        char kb[48], c[32], h[32];
        fprintf(stderr, "[KeyMap] %s is %s; %s has no key\n", KeyLabel(key, kb, sizeof(kb)),
                CmdLabel(KeyMapHash_Find(key), h, sizeof(h)), CmdLabel(k, c, sizeof(c)));
      }
    }
  }
  s_adding_defaults = false;
}

/* "Ctrl+", "Alt+" and "Shift+" before an SDL key name; 0 for an unknown one. */
static uint16 ParseKeyCombo(const char *s) {
  int mod = 0;
  for (;;) {
    if (StringStartsWithNoCase(s, "Shift+")) mod |= kKeyMod_Shift, s += 6;
    else if (StringStartsWithNoCase(s, "Ctrl+")) mod |= kKeyMod_Ctrl, s += 5;
    else if (StringStartsWithNoCase(s, "Alt+")) mod |= kKeyMod_Alt, s += 4;
    else break;
  }
  const SDL_Keycode key = SDL_GetKeyFromName(s);
  return key == SDLK_UNKNOWN ? 0 : (uint16)(mod | REMAP_SDL_KEYCODE(key));
}

/* Keys the save-state panel and rewind were shipped with before F7 and F8.
 * config.ini files written then name them, so a file from before
 * KeyMapVersion 2 that still does is read as the current default and those
 * lines are rewritten once. Any other key is the player's and stays, and so
 * does one of these set after that. */
#define KEYMAP_VERSION 2
static uint16 s_title_old_rewind;    /* what this title shipped, if different */
static uint16 s_old_state_key[2];    /* read from the file being parsed */
static bool s_state_key_moved[2];
static int s_keymap_version;
void ConfigSetOldRewindKey(const char *name) {
  s_title_old_rewind = name ? ParseKeyCombo(name) : 0;
}
bool ConfigStateKeysMigrated(void) { return s_state_key_moved[0] || s_state_key_moved[1]; }

static bool IsOldStateKey(int cmd, uint16 key) {
  if (cmd == kKeys_SaveStateMenu) return key == (REMAP_SDL_KEYCODE(SDLK_F11));
  return cmd == kKeys_Rewind &&
         (key == (REMAP_SDL_KEYCODE(SDLK_F12)) || (key && key == s_title_old_rewind));
}

/* Called at the end of each file, when its version and every other key are
 * known. `move` is false for a file whose keys are all the player's. */
static void SettleOldStateKeys(bool move) {
  for (int i = 0; i < 2; i++) {
    const uint16 cmd = i ? kKeys_Rewind : kKeys_SaveStateMenu, old = s_old_state_key[i];
    const uint16 now = kDefaultKbdControls[cmd];
    char k[48], n[48], c[32];
    s_old_state_key[i] = 0;
    if (!old) continue;
    const int holder = KeyMapHash_Find(now);
    if (move && s_keymap_version < KEYMAP_VERSION && (!holder || holder == cmd)) {
      KeyMapHash_Add(now, cmd);
      s_state_key_moved[i] = true;
      fprintf(stderr, "[KeyMap] %s moved from %s to %s\n", CmdLabel(cmd, c, sizeof(c)),
              KeyLabel(old, k, sizeof(k)), KeyLabel(now, n, sizeof(n)));
    } else if (!KeyMapHash_Add(old, cmd)) {
      fprintf(stderr, "Duplicate key: '%s'\n", KeyLabel(old, k, sizeof(k)));
    }
  }
}

/* Slots 5 and up have no hotkeys, on the keyboard or a pad. Older files list
 * up to ten; the rest of the line is ignored and stays as it is in the file. */
static bool NoHotkeyForSlot(int first_cmd, int index, const char *entry) {
  static bool said;
  if ((first_cmd != kKeys_Load && first_cmd != kKeys_Save) || index < kSlotHotkeys) return false;
  if (*entry && !StringEqualsNoCase(entry, "None") && !StringEqualsNoCase(entry, "(unbound)") && !said) {
    said = true;
    fprintf(stderr, "[KeyMap] Only slots 1-4 have hotkeys. Keys for other slots are ignored; "
                    "the save-state panel (F7) has every slot.\n");
  }
  return true;
}

static void ParseKeyArray(char *value, int cmd, int size) {
  char *s;
  int i = 0;
  const int first = cmd;
  for (; (i < size || size == 1) && (s = NextDelim(&value, ',')) != NULL;
       i++, cmd += (cmd != 0 && size != 1)) {
    if (*s == 0 || StringEqualsNoCase(s, "None") || StringEqualsNoCase(s, "(unbound)"))
      continue;
    if (NoHotkeyForSlot(first, i, s))
      continue;
    uint16 key = ParseKeyCombo(s);
    /* Volume keys. The config.ini this host wrote on a first launch said
     * "VolumeUp = Shift+=" / "VolumeDown = Shift+-" for years; the defaults
     * are Keypad + / Keypad - now (they collide with nothing, and Shift+=
     * is not a key most players find). A file still carrying that generated
     * pair is read as the new pair, rewritten once, and said so -- otherwise
     * every existing install keeps the old keys forever and "the volume keys
     * do nothing" is the report. A deliberate Shift+= can be kept by binding
     * VolumeDown to anything but Shift+-. */
    if (cmd == kKeys_VolumeUp && key == (kKeyMod_Shift | REMAP_SDL_KEYCODE(SDLK_EQUALS))) {
      key = REMAP_SDL_KEYCODE(SDLK_KP_PLUS); s_keymap_migrated = true;
    } else if (cmd == kKeys_VolumeDown && key == (kKeyMod_Shift | REMAP_SDL_KEYCODE(SDLK_MINUS))) {
      key = REMAP_SDL_KEYCODE(SDLK_KP_MINUS); s_keymap_migrated = true;
    }
    if (!key) {
      fprintf(stderr, "Unknown key: '%s'\n", s);
      continue;
    }
    if (IsOldStateKey(cmd, key)) {
      s_old_state_key[cmd == kKeys_Rewind] = key;
      continue;
    }
    if (!KeyMapHash_Add(key, cmd))
      fprintf(stderr, "Duplicate key: '%s'\n", s);
  }
}

typedef struct GamepadMapEnt {
  uint32 modifiers;
  uint16 cmd, next;
} GamepadMapEnt;

static uint16 joymap_first[kGamepadBtn_Count * kSnesHostPadSeats];  // one block per seat
static GamepadMapEnt *joymap_ents;
static int joymap_size;
static uint8 has_assigned_joypad_controls;   /* bit per seat */


static int CountBits32(uint32 n) {
  int count = 0;
  for (; n != 0; count++)
    n &= (n - 1);
  return count;
}

static void GamepadMap_Add(int button, uint32 modifiers, uint16 cmd) {
  /* Grow every 64 entries, which is the 64 this grows BY. The test was
   * `(joymap_size & 0xff) == 0` -- a check every 256 against an allocation of
   * 64 -- so entry 64 wrote one element past the block and quietly corrupted
   * the heap. A single parse of a shipped config.ini stops short of 64 (12
   * default binds per player plus whatever [GamepadMap] names), which is why
   * nothing had tripped it; parse the same config twice and it does. */
  if ((joymap_size & 0x3f) == 0) {
    if (joymap_size > 1000)
      Die("Too many joypad keys");
    joymap_ents = (GamepadMapEnt*)realloc(joymap_ents, sizeof(GamepadMapEnt) * (joymap_size + 64));
    if (!joymap_ents) Die("realloc failure");
  }
  uint16 *p = &joymap_first[button];
  // Insert it as early as possible but before after any entry with more modifiers.
  int cb = CountBits32(modifiers);
  while (*p && cb < CountBits32(joymap_ents[*p - 1].modifiers))
    p = &joymap_ents[*p - 1].next;
  int i = joymap_size++;
  GamepadMapEnt *ent = &joymap_ents[i];
  ent->modifiers = modifiers;
  ent->cmd = cmd;
  ent->next = *p;
  *p = i + 1;
}

int FindCmdForGamepadButton(int button, uint32 modifiers) {
  GamepadMapEnt *ent;
  for(int e = joymap_first[button]; e != 0; e = ent->next) {
    ent = &joymap_ents[e - 1];
    if ((modifiers & ent->modifiers) == ent->modifiers)
      return ent->cmd;
  }
  return 0;
}

bool GamepadButtonStartsShortcut(int button) {
  const int held = button % kGamepadBtn_Count, first = button - held;
  for (int i = first; i < first + kGamepadBtn_Count; i++)
    for (int e = joymap_first[i]; e != 0; e = joymap_ents[e - 1].next)
      if (joymap_ents[e - 1].modifiers & (1u << held))
        return true;
  return false;
}

static int ParseGamepadButtonName(const char **value) {
  const char *s = *value;
  // Longest substring first
  static const char *const kGamepadKeyNames[] = {
    "Back", "Guide", "Start", "L3", "R3",
    "L1", "R1", "DpadUp", "DpadDown", "DpadLeft", "DpadRight", "L2", "R2",
    "Lb", "Rb", "A", "B", "X", "Y"
  };
  static const uint8 kGamepadKeyIds[] = {
    kGamepadBtn_Back, kGamepadBtn_Guide, kGamepadBtn_Start, kGamepadBtn_L3, kGamepadBtn_R3,
    kGamepadBtn_L1, kGamepadBtn_R1, kGamepadBtn_DpadUp, kGamepadBtn_DpadDown, kGamepadBtn_DpadLeft, kGamepadBtn_DpadRight, kGamepadBtn_L2, kGamepadBtn_R2,
    kGamepadBtn_L1, kGamepadBtn_R1, kGamepadBtn_A, kGamepadBtn_B, kGamepadBtn_X, kGamepadBtn_Y,
  };
  for (size_t i = 0; i != countof(kGamepadKeyNames); i++) {
    const char *r = StringStartsWithNoCase(s, kGamepadKeyNames[i]);
    if (r) {
      *value = r;
      return kGamepadKeyIds[i];
    }
  }
  return kGamepadBtn_Invalid;
}

static const uint8 kDefaultGamepadCmds[] = {
  kGamepadBtn_DpadUp, kGamepadBtn_DpadDown, kGamepadBtn_DpadLeft, kGamepadBtn_DpadRight, kGamepadBtn_Back, kGamepadBtn_Start,
  kGamepadBtn_B, kGamepadBtn_A, kGamepadBtn_Y, kGamepadBtn_X, kGamepadBtn_L1, kGamepadBtn_R1,
};

/* Default [GamepadMap] bindings for every seat whose ControlsPn line is absent. */
static void AddDefaultGamepadControls(void) {
  for (int seat = 0; seat < s_pad_seats; ++seat) {
    if (has_assigned_joypad_controls & (1u << seat)) continue;
    for (int i = 0; i < (int)countof(kDefaultGamepadCmds); i++)
      GamepadMap_Add(kDefaultGamepadCmds[i] + seat * kGamepadBtn_Count, 0,
                     ConfigSeatControlsBase(seat) + i);
  }
}

static void ParseGamepadArray(int gamepad, char *value, int cmd, int size) {
  char *s;
  int i = 0;
  const int first = cmd;
  for (; i < size && (s = NextDelim(&value, ',')) != NULL; i++, cmd += (cmd != 0)) {
    if (*s == 0 || NoHotkeyForSlot(first, i, s))
      continue;
    int gamepad_cur = gamepad;
    uint32 modifiers = 0;
    const char *ss = s;
    for (;;) {
      int button = ParseGamepadButtonName(&ss);
      if (button == kGamepadBtn_Invalid) BAD: {
        fprintf(stderr, "Unknown gamepad button: '%s'\n", s);
        break;
      }
      while (*ss == ' ' || *ss == '\t') ss++;
      if (*ss == '+') {
        ss++;
        modifiers |= 1 << button;
      } else if (*ss == 0) {
        GamepadMap_Add(button + gamepad_cur * kGamepadBtn_Count, modifiers, cmd);
        break;
      } else
        goto BAD;
    }
  }
}

static void RegisterDefaultKeys(void) {
  AddDefaultKeyboardControls();
  AddDefaultGamepadControls();
}

static int GetIniSection(const char *s) {
  if (StringEqualsNoCase(s, "[KeyMap]"))
    return 0;
  if (StringEqualsNoCase(s, "[Graphics]"))
    return 1;
  if (StringEqualsNoCase(s, "[Sound]"))
    return 2;
  if (StringEqualsNoCase(s, "[General]"))
    return 3;
  if (StringEqualsNoCase(s, "[Features]"))
    return 4;
  if (StringEqualsNoCase(s, "[GamepadMap]"))
    return 5;
  if (StringEqualsNoCase(s, "[Netplay]"))
    return 6;
  if (StringEqualsNoCase(s, "[Controller]"))
    return 7;
  /* [Controller.<guid>] -- a saved per-device profile. The launcher owns
   * these; the runner only needs to not treat them as a malformed file. Each
   * one would otherwise print "Invalid .ini section" on every start. */
  if (StringStartsWithNoCase(s, "[Controller."))
    return 8;
  /* HOST-owned sections, for the same reason as [Controller.<guid>] above:
   * the runner does not read them, but a per-game host does (its own
   * config reader opens the same file), and every one of them printed
   * "Invalid .ini section" on every start. A section this core has no
   * business parsing is not a malformed file. */
  if (StringEqualsNoCase(s, "[Video]") ||
      StringEqualsNoCase(s, "[Emulation]"))
    return 9;
  if (StringEqualsNoCase(s, "[Rewind]"))
    return 10;
  if (StringEqualsNoCase(s, "[Diagnostics]")) return 11;
  return -1;
}

/* [Graphics] VSync is tri-state (see kSnesVSync_* in config.h). Every boolean
 * spelling an older config.ini could hold still means exactly what it meant;
 * "adaptive" (or a bare 2) is the new third value. */
static bool ParseVSync(const char *value, uint8 *result) {
  bool b;
  if (StringEqualsNoCase(value, "adaptive") || StringEqualsNoCase(value, "2")) {
    *result = kSnesVSync_Adaptive;
    return true;
  }
  if (!ParseBool(value, &b)) return false;
  *result = b ? kSnesVSync_On : kSnesVSync_Off;
  return true;
}

/* [Controller] SourceP1/SourceP2: which device drives each player, matching
 * the launcher's three-way row -- 0 none, 1 keyboard, 2 gamepad. EnableGamepadN
 * cannot carry this: it has no way to say "player 2 is on the keyboard". */
static bool ParsePlayerSource(int player, const char *value) {
  long v = strtol(value, (char **)NULL, 10);
  if (v < 0 || v > 2) return false;
  g_config.player_src[player] = (int)v;
  s_player_src_seen[player] = true;
  return true;
}

bool ConfigSetPlayerGuid(int player, const char *value) {
  if ((unsigned)player >= kSnesHostPadSeats || !value) return false;
  while (*value == ' ' || *value == '\t') ++value;
  size_t length = strspn(value, "0123456789abcdefABCDEF");
  if (length != 0 && length != 32) return false;
  const char *tail = value + length;
  while (*tail == ' ' || *tail == '\t') ++tail;
  if (*tail && *tail != '#' && *tail != ';') return false;
  for (size_t i = 0; i < length; ++i)
    g_config.player_guid[player][i] = value[i] >= 'A' && value[i] <= 'F'
        ? value[i] + ('a' - 'A') : value[i];
  g_config.player_guid[player][length] = '\0';
  return true;
}

static bool HandleIniConfig(int section, const char *key, char *value) {
  if (section == 11) {
    bool enabled;
    if (!ParseBool(value, &enabled)) return false;
    if (StringEqualsNoCase(key, "ExposeCoverageMod")) g_config.expose_coverage_mod = enabled;
    else if (StringEqualsNoCase(key, "CoverageCapture")) g_config.coverage_capture = enabled;
    else return false;
    return true;
  }
  if (section == 0) {
    if (StringEqualsNoCase(key, "KeyMapVersion")) {
      s_keymap_version = (int)strtol(value, NULL, 10);
      return true;
    }
    for (int i = 0; i < countof(kKeyNameId); i++) {
      if (StringEqualsNoCase(key, kKeyNameId[i].name)) {
        has_keynameid[i] = true;
        /* ToggleRenderer: the build chooses the PPU renderer, so an old file's
         * line is accepted and takes no key. */
        if (kKeyNameId[i].id != kKeys_ToggleRenderer)
          ParseKeyArray(value, kKeyNameId[i].id, kKeyNameId[i].size);
        return true;
      }
    }
  } else if (section == 5) {
    if (StringStartsWithNoCase(key, "EnableGamepad") && key[13] >= '1' &&
        key[13] < '1' + kSnesHostPadSeats && !key[14]) {
      return ParseBool(value, &g_config.enable_gamepad[key[13] - '1']);
    } else if (StringEqualsNoCase(key, "GamepadDeadzone")) {
      g_config.gamepad_deadzone = (int)strtol(value, (char**)NULL, 10);
      /* The generated default was 10000 raw units for years, which the
       * launcher shows as 30% -- far past where any stick rests, so the first
       * third of every throw was dead and the pad felt unresponsive. The
       * default is 10% now. A file still carrying the old generated number is
       * read as the new one and rewritten once, the same treatment the volume
       * keys got; a deliberate 30% survives as any other value near it, e.g.
       * 9999 or 10001. */
      if (g_config.gamepad_deadzone == SNES_CONFIG_LEGACY_DEADZONE) {
        g_config.gamepad_deadzone = SNES_CONFIG_DEFAULT_DEADZONE;
        s_deadzone_migrated = true;
      }
      return true;
    } else {
      for (int i = 0; i < countof(kKeyNameId); i++) {
        if (StringEqualsNoCase(key, kKeyNameId[i].name)) {
          int id = kKeyNameId[i].id;
          int seat = ConfigSeatForControl(id);
          if (seat >= 0) has_assigned_joypad_controls |= (uint8)(1u << seat);
          ParseGamepadArray(seat > 0 ? seat : 0, value, kKeyNameId[i].id, kKeyNameId[i].size);
          return true;
        }
      }
    }
  } else if (section == 7) {
    if (StringStartsWithNoCase(key, "Action") && key[6] >= '1' && key[6] <= '3' &&
        (StringEqualsNoCase(key + 7, "Key") || StringEqualsNoCase(key + 7, "Pad"))) {
      char *end; errno = 0;
      long value_number = strtol(value, &end, 10);
      while (*end == ' ' || *end == '\t') ++end;
      bool pad = StringEqualsNoCase(key + 7, "Pad");
      if (errno == ERANGE || end == value || (*end && *end != '#' && *end != ';') ||
          value_number < 0 || value_number > INT_MAX ||
          (!pad && (value_number > 517 || value_number == 512)) ||
          (pad && !SnesHostPadBindingValid((int)value_number))) return false;
      (pad ? g_config.input_action_pad : g_config.input_action_key)[key[6]-'1'] = (int)value_number;
      return true;
    }
    if (StringEqualsNoCase(key, "SaveStateMenuPad")) {
      char *end;
      errno = 0;
      long binding = strtol(value, &end, 10);
      while (*end == ' ' || *end == '\t') ++end;
      if (errno == ERANGE || end == value || (*end && *end != '#' && *end != ';') ||
          binding < -1 || binding > INT_MAX ||
          !SnesHostPadBindingValid((int)binding)) return false;
      g_config.state_menu_pad_binding = (int)binding;
      return true;
    } else if (StringEqualsNoCase(key, "RewindGesture")) {
      snprintf(g_config.rewind_gesture, sizeof(g_config.rewind_gesture), "%s", value);
      return true;
    } else if (StringEqualsNoCase(key, "LauncherGesture")) {
      snprintf(g_config.launcher_gesture, sizeof(g_config.launcher_gesture), "%s", value);
      return true;
    } else if (StringStartsWithNoCase(key, "SourceP") && key[7] >= '1' &&
               key[7] < '1' + kSnesHostPadSeats && !key[8]) {
      return ParsePlayerSource(key[7] - '1', value);
    } else if (StringStartsWithNoCase(key, "GuidP") && key[5] >= '1' &&
               key[5] < '1' + kSnesHostPadSeats && !key[6]) {
      return ConfigSetPlayerGuid(key[5] - '1', value);
    }
    if (StringStartsWithNoCase(key, "DeadzoneP") && key[9] >= '1' &&
        key[9] < '1' + kSnesHostPadSeats && !key[10]) {
      char *end; long percent = strtol(value, &end, 10);
      if (end == value || (*end && *end != ' ' && *end != '\t') || percent < 0 || percent > 100)
        return false;
      g_config.gamepad_deadzone_player[key[9] - '1'] = (int)((percent * 32767 + 50) / 100);
      return true;
    }
    /* Other launcher-owned keys are accepted silently so
     * the runner does not report the launcher's own keys as unknown. */
    return true;
  } else if (section == 8) {
    return true;                 /* saved profile; launcher-owned */
  } else if (section == 10) {
    /* [Rewind]: the launcher's rewind rows, for a host that offers them
     * (SnesDesktopHostGame.rewind_settings). The ring keeps whole-machine
     * snapshots, so depth and interval are real memory decisions and belong
     * in the file next to the switch that turns them on. */
    if (StringEqualsNoCase(key, "Enabled")) {
      return ParseBool(value, &g_config.rewind_enabled);
    } else if (StringEqualsNoCase(key, "Depth")) {
      g_config.rewind_depth = (int)strtol(value, (char **)NULL, 10);
      return true;
    } else if (StringEqualsNoCase(key, "Interval")) {
      g_config.rewind_interval = (int)strtol(value, (char **)NULL, 10);
      return true;
    }
    return true;                 /* host-owned rewind keys */
  } else if (section == 9) {
    /* [Video] / [Emulation]: the spellings a per-game host (Gundam Wing)
     * used for the settings the framework host now owns. Accepted so a
     * config.ini written for that host keeps meaning the same thing. */
    if (StringEqualsNoCase(key, "FrameBlend")) {
      return ParseBool(value, &g_config.frame_blend);
    } else if (StringEqualsNoCase(key, "Vsync")) {
      return ParseVSync(value, &g_config.vsync);
    } else if (StringEqualsNoCase(key, "Renderer")) {
      snprintf(g_config.renderer, sizeof(g_config.renderer), "%s", value);
      return true;
    } else if (StringEqualsNoCase(key, "LinearFilter")) {
      return ParseBool(value, &g_config.linear_filtering);
    } else if (StringEqualsNoCase(key, "RunAhead")) {
      g_config.run_ahead = (int)strtol(value, (char **)NULL, 10);
      return true;
    }
    return true;                 /* other host-owned keys */
  } else if (section == 1) {
    if (StringEqualsNoCase(key, "FrameBlend")) {
      return ParseBool(value, &g_config.frame_blend);
    } else if (StringEqualsNoCase(key, "VSync")) {
      return ParseVSync(value, &g_config.vsync);
    } else if (StringEqualsNoCase(key, "Renderer")) {
      snprintf(g_config.renderer, sizeof(g_config.renderer), "%s", value);
      return true;
    } else if (StringEqualsNoCase(key, "WindowSize")) {
      char *s;
      if (StringEqualsNoCase(value, "Auto")){
        g_config.window_width  = 0;
        g_config.window_height = 0;
        return true;
      }
      while ((s = NextDelim(&value, 'x')) != NULL) {
        if(g_config.window_width == 0) {
          g_config.window_width = atoi(s);
        } else {
          g_config.window_height = atoi(s);
          return true;
        }
      }
    } else if (StringEqualsNoCase(key, "NewRenderer")) {
      /* Retired: the build chooses the PPU renderer. Old files still carry it. */
      bool ignored;
      return ParseBool(value, &ignored);
    } else if (StringEqualsNoCase(key, "Mode7Enabled")) {
      return ParseBool(value, &g_config.mode7.enabled);
    } else if (StringEqualsNoCase(key, "Mode7Supersample")) {
      return SnesHdParseSampling(value,&g_config.mode7.supersample);
    } else if (StringEqualsNoCase(key, "Mode7Scale")) {
      return SnesHdParseScale(value, &g_config.mode7.scale);
    } else if (StringEqualsNoCase(key, "IgnoreAspectRatio")) {
      return ParseBool(value, &g_config.ignore_aspect_ratio);
    } else if (StringEqualsNoCase(key, "DisplayAspect")) {
      return SnesDisplayAspect_Parse(value, &g_config.display_aspect);
    } else if (StringEqualsNoCase(key, "Fullscreen")) {
      g_config.fullscreen = (uint8)strtol(value, (char**)NULL, 10);
      return true;
    } else if (StringEqualsNoCase(key, "WindowScale")) {
      g_config.window_scale = (uint8)strtol(value, (char**)NULL, 10);
      return true;
    } else if (StringEqualsNoCase(key, "OutputMethod")) {
      g_config.output_method = StringEqualsNoCase(value, "SDL-Software") ? kOutputMethod_SDLSoftware :
                               StringEqualsNoCase(value, "OpenGL") ? kOutputMethod_OpenGL : kOutputMethod_SDL;
      return true;
    } else if (StringEqualsNoCase(key, "LinearFiltering")) {
      return ParseBool(value, &g_config.linear_filtering);
    } else if (StringEqualsNoCase(key, "BlurBorders")) {
      return ParseBool(value, &g_config.blur_borders);
    } else if (StringEqualsNoCase(key, "IntegerScaling")) {
      return ParseBool(value, &g_config.integer_scaling);
    } else if (StringEqualsNoCase(key, "NoSpriteLimits")) {
      return ParseBool(value, &g_config.no_sprite_limits);
    } else if (StringEqualsNoCase(key, "Widescreen")) {
      s_widescreen_seen = true;
      return ParseBool(value, &g_config.widescreen);
    } else if (StringEqualsNoCase(key, "Shader")) {
      g_config.shader = *value ? value : NULL;
      return true;
    }
  } else if (section == 2) {
    if (StringEqualsNoCase(key, "Volume")) {
      int v = (int)strtol(value, (char **)NULL, 10);
      g_config.volume = v < 0 ? 0 : v > 100 ? 100 : v;
      return true;
    } else if (StringEqualsNoCase(key, "EnableAudio")) {
      return ParseBool(value, &g_config.enable_audio);
    } else if (StringEqualsNoCase(key, "AudioFreq")) {
      g_config.audio_freq = (uint16)strtol(value, (char**)NULL, 10);
      return true;
    } else if (StringEqualsNoCase(key, "AudioChannels")) {
      g_config.audio_channels = (uint8)strtol(value, (char**)NULL, 10);
      return true;
    } else if (StringEqualsNoCase(key, "AudioSamples")) {
      g_config.audio_samples = (uint16)strtol(value, (char**)NULL, 10);
      return true;
    }
  } else if (section == 3) {
    if (StringEqualsNoCase(key, "RunAhead")) {
      g_config.run_ahead = (int)strtol(value, (char **)NULL, 10);
      return true;
    } else if (StringEqualsNoCase(key, "Autosave")) {
      g_config.autosave = (bool)strtol(value, (char **)NULL, 10);
      return true;
    } else if (StringEqualsNoCase(key, "DisplayPerfInTitle")) {
      return ParseBool(value, &g_config.display_perf_title);
    } else if (StringEqualsNoCase(key, "DisableFrameDelay")) {
      return ParseBool(value, &g_config.disable_frame_delay);
    } else if (StringEqualsNoCase(key, "EnableSnes9xOracle")) {
      return ParseBool(value, &g_config.enable_snes9x_oracle);
    } else if (StringEqualsNoCase(key, "SkipLauncher")) {
      return ParseBool(value, &g_config.skip_launcher);
    }
  } else if (section == 6) {
    if (StringEqualsNoCase(key, "PlayerName")) {
      snprintf(g_config.netplay_player_name,
               sizeof(g_config.netplay_player_name), "%s", value);
      return true;
    }
  } else if (section == 4) {
  }
  return false;
}

static const SnesConfigBinding *s_bindings;
static int s_binding_count;
/* A numeric binding with its own parse but no format: the text its parse last
 * took, and the value that gave. The writer puts that text back while the
 * value is the same, because the default number may be one parse cannot read. */
typedef struct { char *text; unsigned char value[sizeof(double)]; bool warned; } BindingText;
static BindingText *s_binding_text; /* one per binding */
void ConfigSetBindings(const SnesConfigBinding *bindings, int count) {
  if (count < 0 || (count && !bindings)) {
    char msg[96];
    snprintf(msg, sizeof(msg), "ConfigSetBindings: %d bindings%s", count,
             count < 0 ? ", a negative count" : " but no list of them");
    Die(msg);
  }
  for (int i = 0; i < s_binding_count; ++i) free(s_binding_text[i].text);
  free(s_binding_text);
  s_binding_text = count ? (BindingText *)calloc((size_t)count, sizeof(*s_binding_text)) : NULL;
  if (count && !s_binding_text) Die("ConfigSetBindings: out of memory");
  s_bindings = bindings; s_binding_count = count;
}
/* Bytes of a numeric binding's value; 0 for a string, which is its own text. */
static size_t BindingValueSize(const SnesConfigBinding *b) {
  switch (b->type) {
    case SNES_CONFIG_BOOL: return sizeof(bool);
    case SNES_CONFIG_U8: return sizeof(uint8);
    case SNES_CONFIG_U16: return sizeof(uint16);
    case SNES_CONFIG_INT: return sizeof(int);
    case SNES_CONFIG_FLOAT: return sizeof(float);
    case SNES_CONFIG_DOUBLE: return sizeof(double);
    default: return 0;
  }
}
static void BindingKeepText(int i, const char *value) {
  const SnesConfigBinding *b = &s_bindings[i];
  const size_t size = BindingValueSize(b), n = strlen(value) + 1;
  if (b->format || !size) return;
  char *text = (char *)malloc(n);
  if (text) memcpy(text, value, n);
  free(s_binding_text[i].text);
  s_binding_text[i].text = text;
  memcpy(s_binding_text[i].value, b->data, size);
}
static int ExtraSection(const char *section) {
  for (int i=0;i<s_binding_count;++i)
    if (StringEqualsNoCase(section,s_bindings[i].section)) return 1;
  return 0;
}
static int ParseExtraConfig(const char *section,const char *key,const char *value) {
  for (int i=0;i<s_binding_count;++i) {
    const SnesConfigBinding *b=&s_bindings[i];
    if (!StringEqualsNoCase(section,b->section) || !StringEqualsNoCase(key,b->key)) continue;
    if (b->parse) {
      if (!b->parse(b->data,value)) return 0;
      BindingKeepText(i,value);
      return 1;
    }
    if (b->type==SNES_CONFIG_BOOL) return ParseBool(value,(bool *)b->data);
    if (b->type==SNES_CONFIG_STRING) {
      if (!b->capacity || strlen(value)>=b->capacity) return 0;
      memcpy(b->data,value,strlen(value)+1); return 1;
    }
    char *end;
    errno=0;
    if (b->type==SNES_CONFIG_FLOAT || b->type==SNES_CONFIG_DOUBLE) {
      double v=strtod(value,&end);
      if (errno || end==value || *end) return 0;
      if (b->type==SNES_CONFIG_FLOAT) *(float *)b->data=(float)v;
      else *(double *)b->data=v;
    } else {
      long v=strtol(value,&end,0);
      if (errno || end==value || *end) return 0;
      if (b->type==SNES_CONFIG_U8) { if (v<0 || v>255) return 0; *(uint8 *)b->data=(uint8)v; }
      else if (b->type==SNES_CONFIG_U16) { if (v<0 || v>65535) return 0; *(uint16 *)b->data=(uint16)v; }
      else { if (v<INT_MIN || v>INT_MAX) return 0; *(int *)b->data=(int)v; }
    }
    return 1;
  }
  return -1;
}
static int FormatExtraConfig(int i,char *out,size_t capacity) {
  const SnesConfigBinding *b=&s_bindings[i];
  if (b->format) return b->format(b->data,out,capacity);
  int n;
  const size_t size=BindingValueSize(b);
  if (b->parse && size) {
    if (s_binding_text[i].text && !memcmp(s_binding_text[i].value,b->data,size)) {
      n=snprintf(out,capacity,"%s",s_binding_text[i].text);
      return n>=0 && (size_t)n<capacity;
    }
    if (!s_binding_text[i].warned) {
      s_binding_text[i].warned=true;
      fprintf(stderr,"[config] [%s] %s has a parse but no format: saved as a plain number\n",
              b->section,b->key);
    }
  }
  switch (b->type) {
    case SNES_CONFIG_BOOL: n=snprintf(out,capacity,"%d",*(const bool *)b->data); break;
    case SNES_CONFIG_U8: n=snprintf(out,capacity,"%u",*(const uint8 *)b->data); break;
    case SNES_CONFIG_U16: n=snprintf(out,capacity,"%u",*(const uint16 *)b->data); break;
    case SNES_CONFIG_INT: n=snprintf(out,capacity,"%d",*(const int *)b->data); break;
    case SNES_CONFIG_FLOAT: n=snprintf(out,capacity,"%.9g",*(const float *)b->data); break;
    case SNES_CONFIG_DOUBLE: n=snprintf(out,capacity,"%.17g",*(const double *)b->data); break;
    case SNES_CONFIG_STRING: n=snprintf(out,capacity,"%s",(const char *)b->data); break;
    default: return 0;
  }
  return n>=0 && (size_t)n<capacity;
}

static bool ParseOneConfigFile(const char *filename, int depth) {
  char *filedata = (char*)ReadWholeFile(filename, NULL), *p;
  if (!filedata)
    return false;

  int section = -2;
  char section_name[64] = "";
  g_config.memory_buffer = filedata;

  for (int lineno = 1; (p = NextLineStripComments(&filedata)) != NULL; lineno++) {
    if (*p == 0)
      continue; // empty line
    if (*p == '[') {
      snprintf(section_name,sizeof(section_name),"%s",p+1);
      char *end=strchr(section_name,']'); if (end) *end=0;
      section = GetIniSection(p);
      if (section < 0 && !ExtraSection(section_name))
        fprintf(stderr, "%s:%d: Invalid .ini section %s\n", filename, lineno, p);
    } else if (*p == '!' && SkipPrefix(p + 1, "include ")) {
      char *tt = p + 8;
      char *new_filename = ReplaceFilenameWithNewPath(filename, NextPossiblyQuotedString(&tt));
      if (depth > 10 || !ParseOneConfigFile(new_filename, depth + 1))
        fprintf(stderr, "Warning: Unable to read %s\n", new_filename);
      free(new_filename);
    } else if (section == -2) {
      fprintf(stderr, "%s:%d: Expecting [section]\n", filename, lineno);
    } else {
      char *v = SplitKeyValue(p);
      if (v == NULL) {
        fprintf(stderr, "%s:%d: Expecting 'key=value'\n", filename, lineno);
        continue;
      }
      int extra=ParseExtraConfig(section_name,p,v);
      if (extra==0 || (extra<0 && section>=0 && !HandleIniConfig(section,p,v)))
        fprintf(stderr, "%s:%d: Can't parse '%s'\n", filename, lineno, p);
    }
  }
  return true;
}

void ParseConfigFile(const char *filename) {
  g_config.mode7 = SnesHdDefaultSettings();
  g_config.enable_audio = true;
  g_config.vsync = kSnesVSync_On;
  g_config.coverage_capture = -1;
  g_config.volume = 100;
  /* Audio defaults match the values shipped in config.ini's [Sound]
   * section. Without these a release with no config.ini next to the
   * exe leaves audio_freq/audio_channels/audio_samples at 0, which
   * either makes SDL_OpenAudioDevice fail or opens a degenerate
   * device with frames-per-block math that produces silence. */
  /* 32040 = the SPC's true output rate (1.024 MHz / 32): the DSP's
   * native blocks pass through 1:1 with no resampling and no pitch
   * error. 32000 played everything -2.2 cents flat (issue #4). */
  g_config.audio_freq = 32040;
  g_config.audio_channels = 2;
  g_config.audio_samples = 512;
  /* Default to gamepad-enabled so a freshly-extracted release (no
   * config.ini next to the exe) still picks up a plugged-in
   * SDL_GameController via OpenOneGamepad. Explicit `EnableGamepad1
   * = false` in config.ini overrides this. */
  g_config.enable_gamepad[0] = true;
  g_config.enable_gamepad[1] = true;
  /* Seeded BEFORE the file is read, so a config.ini with no [Controller]
   * section behaves exactly as it did before the section existed: player 1 on
   * the keyboard, player 2 silent until someone assigns it a device. Leaving
   * these zero would have read as "no slot uses the keyboard" and taken the
   * keyboard away from every existing install. */
  g_config.player_src[0] = 1;   /* keyboard */
  g_config.player_src[1] = 0;   /* none */
  /* Multitap seats 3.. start with no device and no gamepad claim, so an
   * extra controller never lands on a seat nobody asked for. */
  for (int i = 2; i < kSnesHostPadSeats; ++i) {
    g_config.enable_gamepad[i] = false;
    g_config.player_src[i] = 0;
  }
  for (int i = 0; i < kSnesHostPadSeats; ++i) s_player_src_seen[i] = false;
  s_widescreen_seen = false;
  memset(g_config.player_guid, 0, sizeof(g_config.player_guid));
  g_config.gamepad_deadzone = SNES_CONFIG_DEFAULT_DEADZONE;
  for (int i = 0; i < kSnesHostPadSeats; ++i) g_config.gamepad_deadzone_player[i] = -1;
  g_config.display_aspect = kSnesDisplayAspect_Crt4x3;
  g_config.skip_launcher = false;
  g_config.state_menu_pad_binding = 0;
  memset(g_config.input_action_key, 0, sizeof(g_config.input_action_key));
  memset(g_config.input_action_pad, 0, sizeof(g_config.input_action_pad));
  /* Rewind's built-in ring, matching snes_rewind.c's own defaults so a host
   * that opts into the launcher rows starts from what it already had. */
  g_config.rewind_enabled = true;
  g_config.rewind_depth = 60;
  g_config.rewind_interval = 6;
  /* Default ON to preserve current behaviour across other ports that
   * share this framework code; per-game .ini sets it false where the
   * oracle is incompatible with the repro workflow. See config.h doc. */
  g_config.enable_snes9x_oracle = true;

  /* The config is config.ini next to the exe (cwd is anchored there
   * by main), or whatever --config said. No alternate names, no
   * search: the pre-1.0.7 config.user.ini layer is gone. */
  if (filename == NULL)
    filename = "config.ini";
  s_keymap_version = 0;
  if (!ParseOneConfigFile(filename, 0))
    fprintf(stderr, "Warning: Unable to read config file %s\n", filename);
  /* No title ever shipped a config.local.ini: its keys are the player's. */
  SettleOldStateKeys(strcmp(filename, "config.local.ini") != 0);
  RegisterDefaultKeys();
}

/* Re-apply the [KeyMap] section from `filename` after the launcher's hotkey
 * editor rewrote it. Resets ONLY the keyboard command map — the gamepad map
 * and every scalar setting keep their live, launcher-edited values (a full
 * ParseConfigFile here would clobber non-persisted fields like output_method
 * back to the file's stale values). Keyboard defaults are then re-registered
 * for entries the file doesn't mention, matching ParseConfigFile's order. */
/* Re-read one section of `filename`, then of config.local.ini -- the order the
 * host parsed them at boot, so a local override survives a reload. Nothing a
 * binding section holds outlives parsing (keys resolve to codes immediately),
 * so the buffers can be freed, unlike ParseConfigFile's memory_buffer, which
 * strings like `shader` point into. `bindings_only` skips the scalar keys
 * that share [GamepadMap] with the bindings. */
static void ReloadSection(const char *filename, const char *section, int id,
                          bool bindings_only) {
  const char *files[2] = { filename ? filename : "config.ini", "config.local.ini" };
  for (int f = 0; f < 2; f++) {
    char *filedata = (char *)ReadWholeFile(files[f], NULL);
    if (!filedata)
      continue;
    char *iter = filedata, *p;
    int in_section = 0;
    s_keymap_version = 0;
    while ((p = NextLineStripComments(&iter)) != NULL) {
      if (*p == 0)
        continue;
      if (*p == '[') {
        in_section = StringEqualsNoCase(p, section);
        continue;
      }
      if (!in_section)
        continue;
      char *v = SplitKeyValue(p);
      if (!v)
        continue;
      if (bindings_only && (StringEqualsNoCase(p, "EnableGamepad1") ||
                            StringEqualsNoCase(p, "EnableGamepad2") ||
                            StringEqualsNoCase(p, "GamepadDeadzone")))
        continue;
      HandleIniConfig(id, p, v);
    }
    /* A key set in the launcher since the file was first read stays, even one
     * of the old defaults. The file still names an old default itself only
     * when it could not be rewritten. */
    if (id == 0) SettleOldStateKeys(f == 0 && ConfigStateKeysMigrated());
    free(filedata);
  }
}

void ConfigReloadKeyMap(const char *filename) {
  memset(keymap_hash_first, 0, sizeof(keymap_hash_first));
  free(keymap_hash);
  keymap_hash = NULL;
  keymap_hash_size = 0;
  memset(has_keynameid, 0, sizeof(has_keynameid));
  g_config.has_keyboard_controls = 0;

  ReloadSection(filename, "[KeyMap]", 0, false);

  /* Keyboard defaults for anything [KeyMap] didn't mention (the keyboard
   * half of RegisterDefaultKeys; the joypad half is deliberately not
   * re-run — the gamepad map was untouched above). */
  AddDefaultKeyboardControls();
}

/* The [GamepadMap] counterpart of ConfigReloadKeyMap. The launcher's
 * controller page writes the Controls / ControlsP2 lines (and any command
 * bound to a pad button) straight into the file AFTER the host parsed it, so
 * without this a rebind made in the launcher did nothing until the next run.
 * Only the button bindings are re-read: EnableGamepadN and GamepadDeadzone
 * are scalar settings the host already holds live, and re-reading them here
 * would undo an edit the host has not written yet. */
void ConfigReloadGamepadMap(const char *filename) {
  memset(joymap_first, 0, sizeof(joymap_first));
  free(joymap_ents);
  joymap_ents = NULL;
  joymap_size = 0;
  has_assigned_joypad_controls = 0;

  ReloadSection(filename, "[GamepadMap]", 5, true);

  /* The joypad half of RegisterDefaultKeys. */
  AddDefaultGamepadControls();
}

/* ---------------------------------------------------------------------------
 * WriteConfigFile — persist the launcher-editable settings (surgical in-place
 * update preserving comments + [KeyMap]/[GamepadMap]).
 * ------------------------------------------------------------------------- */

typedef struct CfgKV {
  const char *section, *key;
  char        val[1024];
  int         done;
} CfgKV;

typedef struct CfgBuf { char *p; size_t len, cap; } CfgBuf;

static void CfgBuf_AddN(CfgBuf *b, const char *s, size_t n) {
  if (b->len + n + 1 > b->cap) {
    b->cap = (b->len + n + 1) * 2;
    b->p = (char *)realloc(b->p, b->cap);
    if (!b->p) Die("realloc failure");
  }
  memcpy(b->p + b->len, s, n);
  b->len += n;
  b->p[b->len] = 0;
}
static void CfgBuf_Str(CfgBuf *b, const char *s) { CfgBuf_AddN(b, s, strlen(s)); }

static void CfgBuf_EmitKV(CfgBuf *b, const CfgKV *kv) {
  CfgBuf_Str(b, kv->key);
  CfgBuf_Str(b, " = ");
  CfgBuf_Str(b, kv->val);
  CfgBuf_Str(b, "\n");
}

static void CfgFlushSection(CfgBuf *out, CfgKV *kvs, int n, const char *sec) {
  if (!sec || !*sec)
    return;
  for (int i = 0; i < n; i++)
    if (!kvs[i].done && StringEqualsNoCase(sec, kvs[i].section)) {
      CfgBuf_EmitKV(out, &kvs[i]);
      kvs[i].done = 1;
    }
}

/* Address a kvs row by the name it actually carries. The values used to be
 * assigned through hardcoded indices (kvs[0], kvs[1], ...), so inserting a row
 * anywhere but the end silently reassigned every value after it -- a trap that
 * had to be disarmed before Fullscreen could be added in its natural place. */
static CfgKV *CfgFind(CfgKV *kvs, int n, const char *section, const char *key) {
  for (int i = 0; i < n; i++)
    if (StringEqualsNoCase(section, kvs[i].section) &&
        StringEqualsNoCase(key, kvs[i].key))
      return &kvs[i];
  Die("WriteConfigFile: no kvs row for the requested key");
  return NULL;
}

static void CfgSet(CfgKV *kvs, int n, const char *section, const char *key,
                   const char *fmt, ...) {
  CfgKV *kv = CfgFind(kvs, n, section, key);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(kv->val, sizeof(kv->val), fmt, ap);
  va_end(ap);
}

/* Leave this key exactly as the file already has it (or absent). */
static void CfgSkip(CfgKV *kvs, int n, const char *section, const char *key) {
  CfgFind(kvs, n, section, key)->done = 1;
}

static int CfgLineIsKey(const char *line, const char *key) {
  const char *p = line;
  while (*p == ' ' || *p == '\t') p++;
  if (*p == '#') { p++; while (*p == ' ' || *p == '\t') p++; }
  const char *r = StringStartsWithNoCase(p, key);
  if (!r)
    return 0;
  while (*r == ' ' || *r == '\t') r++;
  return *r == '=';
}

/* The player's setting while a run-only one stands in for it, else -1. */
static int s_saved_fullscreen = -1;

void ConfigSetRunFullscreen(uint8 mode) {
  if (s_saved_fullscreen < 0) s_saved_fullscreen = g_config.fullscreen;
  g_config.fullscreen = mode;
}

void ConfigChooseFullscreen(uint8 mode) {
  /* A settings page hands back every row, changed or not. */
  if (mode != g_config.fullscreen) s_saved_fullscreen = -1;
  g_config.fullscreen = mode;
}

void WriteConfigFile(const char *filename) {
  if (filename == NULL)
    filename = "config.ini";

  static const CfgKV core_kvs[] = {
    { "Graphics", "Mode7Enabled" },
    { "Graphics", "Mode7Scale" },
    { "Graphics", "Mode7Supersample" },
    { "Graphics", "WindowScale" },
    { "Graphics", "Fullscreen" },
    { "Graphics", "DisplayAspect" },
    { "Graphics", "OutputMethod" },
    { "Graphics", "LinearFiltering" },
    { "Graphics", "IntegerScaling" },
    { "Graphics", "BlurBorders" },
    { "Graphics", "Shader" },
    { "Graphics", "Widescreen" },
    { "Sound",    "EnableAudio" },
    { "Sound",    "AudioFreq" },
    { "GamepadMap", "EnableGamepad1" },
    { "GamepadMap", "EnableGamepad2" },
    { "General",    "SkipLauncher" },
    { "General",    "DisplayPerfInTitle" },
    { "GamepadMap", "GamepadDeadzone" },
    { "Netplay",    "PlayerName" },
    { "Graphics",   "FrameBlend" },
    { "Graphics",   "VSync" },
    { "Graphics",   "Renderer" },
    { "General",    "RunAhead" },
    { "Sound",      "Volume" },
    { "Controller", "SourceP1" },
    { "Controller", "SaveStateMenuPad" },
    { "Controller", "Action1Key" }, { "Controller", "Action1Pad" },
    { "Controller", "Action2Key" }, { "Controller", "Action2Pad" },
    { "Controller", "Action3Key" }, { "Controller", "Action3Pad" },
    { "Controller", "SourceP2" },
    { "Controller", "DeadzoneP1" }, { "Controller", "DeadzoneP2" },
    { "Controller", "DeadzoneP3" }, { "Controller", "DeadzoneP4" },
    { "Controller", "DeadzoneP5" }, { "Controller", "DeadzoneP6" },
    { "Controller", "DeadzoneP7" }, { "Controller", "DeadzoneP8" },
    { "Controller", "GuidP1" }, { "Controller", "GuidP2" },
    { "Controller", "GuidP3" }, { "Controller", "GuidP4" },
    { "Controller", "GuidP5" }, { "Controller", "GuidP6" },
    { "Controller", "GuidP7" }, { "Controller", "GuidP8" },
    { "GamepadMap", "EnableGamepad3" }, { "Controller", "SourceP3" },
    { "GamepadMap", "EnableGamepad4" }, { "Controller", "SourceP4" },
    { "GamepadMap", "EnableGamepad5" }, { "Controller", "SourceP5" },
    { "GamepadMap", "EnableGamepad6" }, { "Controller", "SourceP6" },
    { "GamepadMap", "EnableGamepad7" }, { "Controller", "SourceP7" },
    { "GamepadMap", "EnableGamepad8" }, { "Controller", "SourceP8" },
    { "Rewind",     "Enabled" },
    { "Rewind",     "Depth" },
    { "Rewind",     "Interval" },
    /* Only after a migration (see ParseKeyArray): [KeyMap] is otherwise the
     * player's, and left exactly as written. */
    { "KeyMap",     "VolumeUp" },
    { "KeyMap",     "VolumeDown" },
    { "KeyMap",     "KeyMapVersion" },
    { "KeyMap",     "SaveStateMenu" },
    { "KeyMap",     "Rewind" },
  };
  /* About 1 KB a row, so not on the stack. */
  CfgKV *kvs = (CfgKV *)calloc(countof(core_kvs) + (size_t)s_binding_count, sizeof(*kvs));
  if (!kvs) {
    fprintf(stderr, "Warning: out of memory, config file %s not written\n", filename);
    return;
  }
  memcpy(kvs,core_kvs,sizeof(core_kvs));
  int N = (int)countof(core_kvs);
  for (int i=0;i<s_binding_count;++i) {
    int core=0;
    for (unsigned j=0;j<countof(core_kvs);++j)
      if (StringEqualsNoCase(core_kvs[j].section,s_bindings[i].section) &&
          StringEqualsNoCase(core_kvs[j].key,s_bindings[i].key)) { core=1; break; }
    if (core) continue;
    CfgKV *kv=&kvs[N++];
    kv->section=s_bindings[i].section; kv->key=s_bindings[i].key;
    if (!FormatExtraConfig(i,kv->val,sizeof(kv->val)))
      Die("Unable to save an extra configuration setting");
  }
  CfgSet(kvs, N, "Graphics", "Mode7Enabled", "%d", g_config.mode7.enabled);
  CfgSet(kvs, N, "Graphics", "Mode7Scale", "%u", g_config.mode7.scale);
  CfgSet(kvs, N, "Graphics", "Mode7Supersample", "%u", g_config.mode7.supersample);
  CfgSet(kvs, N, "Graphics", "WindowScale", "%d",
         g_config.window_scale ? g_config.window_scale : 3);
  CfgSet(kvs, N, "Graphics", "Fullscreen", "%d",
         s_saved_fullscreen >= 0 ? s_saved_fullscreen : (int)g_config.fullscreen);
  CfgSet(kvs, N, "Graphics", "DisplayAspect", "%s",
         SnesDisplayAspect_Name(g_config.display_aspect));
  CfgSet(kvs, N, "Graphics", "OutputMethod", "%s",
         g_config.output_method == kOutputMethod_OpenGL ? "OpenGL" :
         g_config.output_method == kOutputMethod_SDLSoftware ? "SDL-Software" : "SDL");
  CfgSet(kvs, N, "Graphics", "LinearFiltering", "%d", g_config.linear_filtering ? 1 : 0);
  CfgSet(kvs, N, "Graphics", "IntegerScaling", "%d", g_config.integer_scaling ? 1 : 0);
  CfgSet(kvs, N, "Graphics", "BlurBorders", "%d", g_config.blur_borders ? 1 : 0);
  CfgSet(kvs, N, "Graphics", "Shader", "%s", g_config.shader ? g_config.shader : "");
  CfgSet(kvs, N, "Graphics", "Widescreen", "%d", g_config.widescreen ? 1 : 0);
  CfgSet(kvs, N, "Sound", "EnableAudio", "%d", g_config.enable_audio ? 1 : 0);
  CfgSet(kvs, N, "Sound", "AudioFreq", "%d", (int)g_config.audio_freq);
  CfgSet(kvs, N, "GamepadMap", "EnableGamepad1", "%s",
         g_config.enable_gamepad[0] ? "true" : "false");
  CfgSet(kvs, N, "GamepadMap", "EnableGamepad2", "%s",
         g_config.enable_gamepad[1] ? "true" : "false");
  CfgSet(kvs, N, "General", "SkipLauncher", "%d", g_config.skip_launcher ? 1 : 0);
  CfgSet(kvs, N, "General", "DisplayPerfInTitle", "%d", g_config.display_perf_title ? 1 : 0);
  CfgSet(kvs, N, "GamepadMap", "GamepadDeadzone", "%d", g_config.gamepad_deadzone);
  for (int player = 0; player < kSnesHostPadSeats; ++player) {
    char key[32]; snprintf(key, sizeof(key), "DeadzoneP%d", player + 1);
    CfgSet(kvs, N, "Controller", key, "%d", (ConfigPlayerDeadzone(player) * 100 + 16383) / 32767);
  }
  CfgSet(kvs, N, "Netplay", "PlayerName", "%s", g_config.netplay_player_name);
  CfgSet(kvs, N, "Graphics", "FrameBlend", "%d", g_config.frame_blend ? 1 : 0);
  CfgSet(kvs, N, "Graphics", "VSync", "%s",
         g_config.vsync == kSnesVSync_Adaptive ? "adaptive" :
         g_config.vsync == kSnesVSync_Off ? "0" : "1");
  CfgSet(kvs, N, "Graphics", "Renderer", "%s",
         g_config.renderer[0] ? g_config.renderer : "auto");
  CfgSet(kvs, N, "General", "RunAhead", "%d", g_config.run_ahead);
  CfgSet(kvs, N, "Sound", "Volume", "%d", g_config.volume);
  for (int i = 0; i < 3; ++i) {
    char key[24];
    snprintf(key, sizeof(key), "Action%dKey", i + 1);
    if (i < s_input_actions) CfgSet(kvs, N, "Controller", key, "%d", g_config.input_action_key[i]);
    else CfgSkip(kvs, N, "Controller", key);
    snprintf(key, sizeof(key), "Action%dPad", i + 1);
    if (i < s_input_actions) CfgSet(kvs, N, "Controller", key, "%d", g_config.input_action_pad[i]);
    else CfgSkip(kvs, N, "Controller", key);
  }
  if (s_state_menu_pad_binding)
    CfgSet(kvs, N, "Controller", "SaveStateMenuPad", "%d", g_config.state_menu_pad_binding);
  else
    CfgSkip(kvs, N, "Controller", "SaveStateMenuPad");
  CfgSet(kvs, N, "Controller", "SourceP1", "%d", g_config.player_src[0]);
  CfgSet(kvs, N, "Controller", "SourceP2", "%d", g_config.player_src[1]);
  for (int seat = 0; seat < kSnesHostPadSeats; ++seat) {
    char guid[16];
    snprintf(guid, sizeof(guid), "GuidP%d", seat + 1);
    if (seat < s_pad_seats)
      CfgSet(kvs, N, "Controller", guid, "%s", g_config.player_guid[seat]);
    else
      CfgSkip(kvs, N, "Controller", guid);
  }
  for (int seat = 2; seat < kSnesHostPadSeats; ++seat) {
    char gp[24], src[16];
    snprintf(gp, sizeof(gp), "EnableGamepad%d", seat + 1);
    snprintf(src, sizeof(src), "SourceP%d", seat + 1);
    if (seat < s_pad_seats) {
      CfgSet(kvs, N, "GamepadMap", gp, "%s", g_config.enable_gamepad[seat] ? "true" : "false");
      CfgSet(kvs, N, "Controller", src, "%d", g_config.player_src[seat]);
    } else {
      CfgSkip(kvs, N, "GamepadMap", gp);   /* not routed: leave the file alone */
      CfgSkip(kvs, N, "Controller", src);
    }
  }
  if (s_rewind_keys) {
    CfgSet(kvs, N, "Rewind", "Enabled", "%d", g_config.rewind_enabled ? 1 : 0);
    CfgSet(kvs, N, "Rewind", "Depth", "%d", g_config.rewind_depth);
    CfgSet(kvs, N, "Rewind", "Interval", "%d", g_config.rewind_interval);
  } else {
    /* Not offered by this host: leave whatever the file says untouched. */
    CfgSkip(kvs, N, "Rewind", "Enabled");
    CfgSkip(kvs, N, "Rewind", "Depth");
    CfgSkip(kvs, N, "Rewind", "Interval");
  }
  if (s_keymap_migrated) {
    CfgSet(kvs, N, "KeyMap", "VolumeUp", "%s", "Keypad +");
    CfgSet(kvs, N, "KeyMap", "VolumeDown", "%s", "Keypad -");
  } else {
    /* [KeyMap] is the player's; only a migration may rewrite it. */
    CfgSkip(kvs, N, "KeyMap", "VolumeUp");
    CfgSkip(kvs, N, "KeyMap", "VolumeDown");
  }
  CfgSet(kvs, N, "KeyMap", "KeyMapVersion", "%d", KEYMAP_VERSION);
  for (int i = 0; i < 2; i++) {
    const char *name = i ? "Rewind" : "SaveStateMenu";
    if (s_state_key_moved[i]) CfgSet(kvs, N, "KeyMap", name, "%s", i ? "F8" : "F7");
    else CfgSkip(kvs, N, "KeyMap", name);
  }

  char *data = NULL;
  long sz = 0;
  FILE *f = fopen(filename, "rb");
  if (f) {
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = (char *)malloc((size_t)(sz > 0 ? sz : 0) + 1);
    if (data && sz > 0 && fread(data, 1, (size_t)sz, f) != (size_t)sz) { data[0] = 0; sz = 0; }
    if (data) data[sz] = 0;
    fclose(f);
  }

  CfgBuf out = { 0 };
  char cur[64] = "";
  for (char *s = data; s && *s; ) {
    char *eol = strchr(s, '\n');
    size_t llen = eol ? (size_t)(eol - s) : strlen(s);
    char line[2048];
    size_t cpy = llen < sizeof(line) - 1 ? llen : sizeof(line) - 1;
    memcpy(line, s, cpy);
    line[cpy] = 0;
    if (cpy && line[cpy - 1] == '\r') line[cpy - 1] = 0;
    s = eol ? eol + 1 : s + llen;

    const char *t = line;
    while (*t == ' ' || *t == '\t') t++;
    if (*t == '[') {
      CfgFlushSection(&out, kvs, N, cur);
      const char *nm = t + 1;
      int k = 0;
      while (nm[k] && nm[k] != ']' && k < (int)sizeof(cur) - 1) { cur[k] = nm[k]; k++; }
      cur[k] = 0;
      CfgBuf_Str(&out, line);
      CfgBuf_Str(&out, "\n");
      continue;
    }

    int matched = 0;
    if (*cur) {
      for (int i = 0; i < N; i++)
        if (!kvs[i].done && StringEqualsNoCase(cur, kvs[i].section) && CfgLineIsKey(line, kvs[i].key)) {
          CfgBuf_EmitKV(&out, &kvs[i]);
          kvs[i].done = 1;
          matched = 1;
          break;
        }
      if (!matched && StringEqualsNoCase(cur, "Sound") &&
          (CfgLineIsKey(line, "Msu1Enabled") ||
           CfgLineIsKey(line, "Msu1Dir"))) {
        matched = 1;
      }
    }
    if (!matched && (StringEqualsNoCase(cur, "Video") || StringEqualsNoCase(cur, "Emulation")) &&
        (CfgLineIsKey(line, "FrameBlend") || CfgLineIsKey(line, "Vsync") ||
         CfgLineIsKey(line, "Renderer") || CfgLineIsKey(line, "LinearFilter") ||
         CfgLineIsKey(line, "RunAhead")))
      matched = 1; /* Canonical Graphics/General values were emitted above. */
    if (!matched) {
      CfgBuf_Str(&out, line);
      CfgBuf_Str(&out, "\n");
    }
  }

  CfgFlushSection(&out, kvs, N, cur);
  for (int i = 0; i < N; i++) {
    if (kvs[i].done)
      continue;
    CfgBuf_Str(&out, "\n[");
    CfgBuf_Str(&out, kvs[i].section);
    CfgBuf_Str(&out, "]\n");
    for (int j = i; j < N; j++)
      if (!kvs[j].done && StringEqualsNoCase(kvs[j].section, kvs[i].section)) {
        CfgBuf_EmitKV(&out, &kvs[j]);
        kvs[j].done = 1;
      }
  }

  FILE *o = fopen(filename, "wb");
  if (o) {
    if (out.p) fwrite(out.p, 1, out.len, o);
    fclose(o);
    /* Once: from here on the file says which keys the player chose. */
    s_state_key_moved[0] = s_state_key_moved[1] = false;
  } else {
    fprintf(stderr, "Warning: unable to write config file %s\n", filename);
  }
  free(out.p);
  free(kvs);
  free(data);
}
