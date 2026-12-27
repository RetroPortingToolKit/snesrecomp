/*
 * config_roundtrip_test.c — config.ini must give back what the launcher put in.
 *
 * Every setting the pre-boot launcher edits is applied to g_config and then
 * written by WriteConfigFile. When a key is missing from that writer the value
 * still LOOKS applied for the rest of the session and silently reverts on the
 * next launch, which is indistinguishable from "the launcher forgets
 * everything". Fullscreen spent that whole life unwritten; so did the
 * per-player input sources, and VSync could not even represent Adaptive.
 *
 * These are round-trip assertions, not writer assertions: parse a file, change
 * the value the way the host does, write, parse again, compare. A future key
 * added to the launcher and forgotten in WriteConfigFile fails here.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* dup, dup2, fileno */
#endif
#include "config.h"
#include "host_pad_binding.h"
#include "display_aspect.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#define dup _dup
#define dup2 _dup2
#define close _close
#define fileno _fileno
#else
#include <unistd.h>
#endif

/* The host supplies Die(); the config code only calls it on allocation
 * failure and on a kvs lookup that names a key the table does not have --
 * both of which this harness wants to see as a hard, visible stop. */
void Die(const char *error) {
  fprintf(stderr, "FAIL: Die(%s)\n", error ? error : "(null)");
  exit(1);
}

static int g_failures;

#define CHECK(cond, ...)                                                      \
  do {                                                                        \
    if (!(cond)) {                                                            \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                    \
      fprintf(stderr, __VA_ARGS__);                                           \
      fprintf(stderr, "\n");                                                  \
      g_failures++;                                                           \
    }                                                                         \
  } while (0)

static const char *kPath = "config_roundtrip_test.ini";

static void write_file(const char *body) {
  FILE *f = fopen(kPath, "wb");
  if (!f) {
    fprintf(stderr, "FAIL: cannot create %s\n", kPath);
    exit(1);
  }
  fputs(body, f);
  fclose(f);
}

static char *read_file(void) {
  FILE *f = fopen(kPath, "rb");
  static char buf[16384];
  size_t n = 0;
  if (!f) return NULL;
  n = fread(buf, 1, sizeof(buf) - 1, f);
  buf[n] = '\0';
  fclose(f);
  return buf;
}

/* The shape a shipped config.ini has: sections, comments, and keys this test
 * does not touch, all of which must survive a rewrite. */
static const char *kBaseIni =
    "# snesrecomp config\n"
    "[General]\n"
    "SkipLauncher = 0\n"
    "Autosave = 1\n"            /* never written; must be preserved verbatim */
    "\n"
    "[Graphics]\n"
    "WindowScale = 3\n"
    "Fullscreen = 0\n"
    "# a comment inside the section\n"
    "IgnoreAspectRatio = 0\n"
    "VSync = 1\n"
    "\n"
    "[Sound]\n"
    "Volume = 100\n";

static void test_fullscreen_roundtrip(void) {
  write_file(kBaseIni);
  ParseConfigFile(kPath);
  CHECK(g_config.fullscreen == 0, "seeded fullscreen: got %d", g_config.fullscreen);

  /* What the host does with the launcher's Display row. */
  g_config.fullscreen = 1;
  WriteConfigFile(kPath);

  g_config.fullscreen = 0xEE;   /* poison: a stale value must not survive */
  ParseConfigFile(kPath);
  CHECK(g_config.fullscreen == 1,
        "borderless fullscreen did not survive the rewrite: got %d",
        g_config.fullscreen);

  /* Exclusive is a distinct third value, not a bool. */
  g_config.fullscreen = 2;
  WriteConfigFile(kPath);
  g_config.fullscreen = 0xEE;
  ParseConfigFile(kPath);
  CHECK(g_config.fullscreen == 2, "exclusive fullscreen: got %d",
        g_config.fullscreen);

  /* The rest of the file is still there. */
  const char *out = read_file();
  CHECK(out && strstr(out, "Autosave = 1"), "unwritten key was dropped");
  CHECK(out && strstr(out, "# a comment inside the section"),
        "comment was dropped");
}

/* A run-only full screen (RecompLauncher's Big Picture mode) must not become
 * the player's setting when the run saves its config for another reason. */
static void test_run_only_fullscreen(void) {
  write_file(kBaseIni);
  ParseConfigFile(kPath);
  ConfigSetRunFullscreen(1);
  CHECK(g_config.fullscreen == 1, "run-only fullscreen not in effect");
  ConfigChooseFullscreen(1);    /* the settings page handing back its row */
  WriteConfigFile(kPath);
  ParseConfigFile(kPath);
  CHECK(g_config.fullscreen == 0, "run-only fullscreen was saved: got %d",
        g_config.fullscreen);
  ConfigSetRunFullscreen(1);
  ConfigChooseFullscreen(0);    /* the player toggles off and on again */
  ConfigChooseFullscreen(1);
  WriteConfigFile(kPath);
  g_config.fullscreen = 0xEE;
  ParseConfigFile(kPath);
  CHECK(g_config.fullscreen == 1, "the player's own choice was not saved: got %d",
        g_config.fullscreen);
}

static void test_player_sources_roundtrip(void) {
  write_file(kBaseIni);
  ParseConfigFile(kPath);
  /* No [Controller] section: the host must be told so it can fall back to the
   * older EnableGamepadN spelling instead of to the seeded default. */
  CHECK(!ConfigHasPlayerSource(0), "SourceP1 reported present in a file without it");
  CHECK(!ConfigHasPlayerSource(1), "SourceP2 reported present in a file without it");

  /* Player 1 on a gamepad, player 2 on the keyboard -- the assignment
   * EnableGamepad1/2 cannot express, and the one two people sharing one
   * keyboard-and-one-pad actually use. */
  g_config.player_src[0] = 2;
  g_config.player_src[1] = 1;
  WriteConfigFile(kPath);

  g_config.player_src[0] = g_config.player_src[1] = 0xEE;
  ParseConfigFile(kPath);
  CHECK(ConfigHasPlayerSource(0) && ConfigHasPlayerSource(1),
        "SourceP1/SourceP2 were not written");
  CHECK(g_config.player_src[0] == 2, "player 1 source: got %d", g_config.player_src[0]);
  CHECK(g_config.player_src[1] == 1, "player 2 source: got %d (keyboard is 1)",
        g_config.player_src[1]);

  /* "Player 1: None" is also representable and must not read back as keyboard. */
  g_config.player_src[0] = 0;
  WriteConfigFile(kPath);
  g_config.player_src[0] = 0xEE;
  ParseConfigFile(kPath);
  CHECK(g_config.player_src[0] == 0, "player 1 none: got %d", g_config.player_src[0]);
}

static void test_blur_borders(void) {
  write_file(kBaseIni);
  g_config.blur_borders = false;
  ParseConfigFile(kPath);
  CHECK(!g_config.blur_borders, "blurred borders on without the key");
  g_config.blur_borders = true;
  WriteConfigFile(kPath);
  g_config.blur_borders = false;
  ParseConfigFile(kPath);
  CHECK(g_config.blur_borders, "BlurBorders did not survive the rewrite");
}

static void test_vsync_tristate(void) {
  write_file(kBaseIni);
  ParseConfigFile(kPath);
  CHECK(g_config.vsync == kSnesVSync_On, "legacy VSync = 1: got %d", g_config.vsync);

  g_config.vsync = kSnesVSync_Adaptive;
  WriteConfigFile(kPath);
  g_config.vsync = 0xEE;
  ParseConfigFile(kPath);
  CHECK(g_config.vsync == kSnesVSync_Adaptive,
        "Adaptive collapsed on the round trip: got %d", g_config.vsync);

  g_config.vsync = kSnesVSync_Off;
  WriteConfigFile(kPath);
  g_config.vsync = 0xEE;
  ParseConfigFile(kPath);
  CHECK(g_config.vsync == kSnesVSync_Off, "Off: got %d", g_config.vsync);

  /* Every boolean spelling an existing config.ini may hold still means what
   * it meant before VSync grew a third value. */
  static const struct { const char *text; uint8 want; } kLegacy[] = {
    { "0", kSnesVSync_Off },      { "1", kSnesVSync_On },
    { "false", kSnesVSync_Off },  { "true", kSnesVSync_On },
    { "off", kSnesVSync_Off },    { "on", kSnesVSync_On },
    { "no", kSnesVSync_Off },     { "yes", kSnesVSync_On },
    { "adaptive", kSnesVSync_Adaptive },
    { "2", kSnesVSync_Adaptive },
  };
  for (size_t i = 0; i < sizeof(kLegacy) / sizeof(kLegacy[0]); i++) {
    char body[512];
    snprintf(body, sizeof(body), "[Graphics]\nVSync = %s\n", kLegacy[i].text);
    write_file(body);
    g_config.vsync = 0xEE;
    ParseConfigFile(kPath);
    CHECK(g_config.vsync == kLegacy[i].want, "VSync = %s: got %d, want %d",
          kLegacy[i].text, g_config.vsync, kLegacy[i].want);
  }
}

/* A config.ini with none of these sections must still come back complete:
 * WriteConfigFile appends what it owns rather than losing it. */
static void test_written_from_nothing(void) {
  write_file("# empty\n");
  ParseConfigFile(kPath);
  g_config.fullscreen = 1;
  g_config.player_src[0] = 1;
  g_config.player_src[1] = 2;
  g_config.vsync = kSnesVSync_Adaptive;
  WriteConfigFile(kPath);

  g_config.fullscreen = 0xEE;
  g_config.player_src[0] = g_config.player_src[1] = 0xEE;
  g_config.vsync = 0xEE;
  ParseConfigFile(kPath);
  CHECK(g_config.fullscreen == 1, "fullscreen from a bare file: got %d",
        g_config.fullscreen);
  CHECK(g_config.player_src[0] == 1 && g_config.player_src[1] == 2,
        "sources from a bare file: got %d/%d", g_config.player_src[0],
        g_config.player_src[1]);
  CHECK(g_config.vsync == kSnesVSync_Adaptive, "vsync from a bare file: got %d",
        g_config.vsync);
}

/* [Rewind] is opt-in per host. A host that does not offer the launcher rows
 * must leave the file exactly as it found it -- that is the promise that lets
 * the keys be added to the shared writer without touching any existing port. */
static void test_rewind_opt_in(void) {
  /* Not opted in: a file with no rewind keys does not grow them... */
  write_file(kBaseIni);
  ParseConfigFile(kPath);
  WriteConfigFile(kPath);
  const char *out = read_file();
  CHECK(out && !strstr(out, "[Rewind]"),
        "a host that did not opt in still wrote a [Rewind] section");

  /* ...and a file that already has them keeps them byte for byte, including
   * a value this build would never have chosen. */
  write_file("[Rewind]\nEnabled = 1\nDepth = 137\nInterval = 9\n");
  ParseConfigFile(kPath);
  WriteConfigFile(kPath);
  out = read_file();
  CHECK(out && strstr(out, "Depth = 137"),
        "an existing rewind value was rewritten by a host that did not opt in");

  /* Opted in: the three rows round-trip like any other setting. */
  ConfigEnableRewindKeys();
  write_file(kBaseIni);
  ParseConfigFile(kPath);
  g_config.rewind_enabled = true;
  g_config.rewind_depth = 120;
  g_config.rewind_interval = 4;
  WriteConfigFile(kPath);

  g_config.rewind_enabled = false;
  g_config.rewind_depth = g_config.rewind_interval = -1;
  ParseConfigFile(kPath);
  CHECK(g_config.rewind_enabled, "rewind enable did not survive");
  CHECK(g_config.rewind_depth == 120, "rewind depth: got %d", g_config.rewind_depth);
  CHECK(g_config.rewind_interval == 4, "rewind interval: got %d",
        g_config.rewind_interval);

  /* Off is a real value, not an absent one. */
  g_config.rewind_enabled = false;
  WriteConfigFile(kPath);
  g_config.rewind_enabled = true;
  ParseConfigFile(kPath);
  CHECK(!g_config.rewind_enabled, "rewind off did not survive");
}

static void test_video_settings_roundtrip(void) {
  write_file("[Graphics]\nDisplayAspect = SquarePixels\nShader = assets/shaders/crt-soft.glslp\n");
  ParseConfigFile(kPath);
  CHECK(g_config.display_aspect == kSnesDisplayAspect_SquarePixels8x7,
        "pixel aspect alias not parsed");
  CHECK(g_config.shader && !strcmp(g_config.shader, "assets/shaders/crt-soft.glslp"),
        "shader preset not parsed");
  g_config.display_aspect = kSnesDisplayAspect_SquareFrame1x1;
  g_config.shader = "assets/shaders/warm-composite.glslp";
  WriteConfigFile(kPath);
  ParseConfigFile(kPath);
  CHECK(g_config.display_aspect == kSnesDisplayAspect_SquareFrame1x1,
        "pixel aspect did not survive");
  CHECK(g_config.shader && !strcmp(g_config.shader, "assets/shaders/warm-composite.glslp"),
        "shader preset did not survive");
  g_config.shader = NULL;
  WriteConfigFile(kPath);
  ParseConfigFile(kPath);
  CHECK(!g_config.shader, "cleared shader did not survive");
}

/* Multitap seats (players 3..). A two-seat host must not grow keys it does not
 * route; a five-seat host round-trips source, gamepad claim and a per-seat
 * [GamepadMap] ControlsPn line. */
static void test_multitap_seats_roundtrip(void) {
  ConfigSetPadSeats(2);
  write_file(kBaseIni);
  ParseConfigFile(kPath);
  CHECK(g_config.player_src[2] == 0 && !g_config.enable_gamepad[2],
        "seat 3 must start with no device");
  WriteConfigFile(kPath);
  char *out = read_file();
  CHECK(out && !strstr(out, "SourceP3") && !strstr(out, "EnableGamepad3"),
        "a two-seat host wrote multitap keys");

  ConfigSetPadSeats(5);
  g_config.player_src[2] = 1;  /* keyboard */
  g_config.player_src[3] = 2;  /* gamepad */
  g_config.enable_gamepad[3] = true;
  g_config.player_src[4] = 0;
  WriteConfigFile(kPath);
  out = read_file();
  CHECK(out && strstr(out, "SourceP5") && !strstr(out, "SourceP6"),
        "five-seat host must write exactly seats 3..5");
  g_config.player_src[2] = g_config.player_src[3] = g_config.player_src[4] = 0xEE;
  g_config.enable_gamepad[3] = false;
  ParseConfigFile(kPath);
  CHECK(ConfigHasPlayerSource(2) && ConfigHasPlayerSource(4), "SourceP3/P5 not read back");
  CHECK(g_config.player_src[2] == 1, "seat 3 source: got %d", g_config.player_src[2]);
  CHECK(g_config.player_src[3] == 2 && g_config.enable_gamepad[3],
        "seat 4 gamepad: src %d enable %d", g_config.player_src[3], g_config.enable_gamepad[3]);
  CHECK(g_config.player_src[4] == 0, "seat 5 none: got %d", g_config.player_src[4]);

  /* Default pad layout for seat 3, and an explicit ControlsP4 line. */
  CHECK(FindCmdForGamepadButton(kGamepadBtn_Start + 2 * kGamepadBtn_Count, 0) ==
            ConfigSeatControlsBase(2) + 5,
        "seat 3 Start does not map to its own Start");
  write_file("[GamepadMap]\nControlsP4 = DpadUp, DpadDown, DpadLeft, DpadRight, Start, Back, B, A, Y, X, Lb, Rb\n");
  ConfigReloadGamepadMap(kPath);
  CHECK(FindCmdForGamepadButton(kGamepadBtn_Back + 3 * kGamepadBtn_Count, 0) ==
            ConfigSeatControlsBase(3) + 5,
        "ControlsP4 Start on Back was not applied to seat 4");
  CHECK(FindCmdForGamepadButton(kGamepadBtn_Start + 2 * kGamepadBtn_Count, 0) ==
            ConfigSeatControlsBase(2) + 5,
        "seat 3 lost its default layout when seat 4 was configured");
  CHECK(ConfigSeatForControl(ConfigSeatControlsBase(4) + 11) == 4,
        "seat 5 R does not belong to seat 5");
  ConfigSetPadSeats(2);
}

static void test_pad_state_shortcuts(void) {
  write_file("[GamepadMap]\nSave = Back+X, Back+Y\nLoad = Back+A, Back+B\n");
  ConfigReloadGamepadMap(kPath);
  const uint32 back = 1u << kGamepadBtn_Back;
  const struct { int button, cmd; } want[] = {
    { kGamepadBtn_X, kKeys_Save }, { kGamepadBtn_Y, kKeys_Save + 1 },
    { kGamepadBtn_A, kKeys_Load }, { kGamepadBtn_B, kKeys_Load + 1 },
  };
  for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
    CHECK(FindCmdForGamepadButton(want[i].button, back) == want[i].cmd,
          "Back + button %d is not its state slot", want[i].button);
    CHECK(ConfigSeatForControl(FindCmdForGamepadButton(want[i].button, 0)) == 0,
          "button %d alone lost its control", want[i].button);
    CHECK(!GamepadButtonStartsShortcut(want[i].button), "button %d is not held first",
          want[i].button);
  }
  CHECK(GamepadButtonStartsShortcut(kGamepadBtn_Back), "Back starts the shortcuts");
  CHECK(!GamepadButtonStartsShortcut(kGamepadBtn_Back + kGamepadBtn_Count),
        "player 1's shortcuts withheld player 2's Back");
}

static void test_state_menu_binding(void) {
  const uint32_t gameplay = (1u << 4) | (1u << 10); /* Back + right shoulder */
  const uint32_t sticks = (1u << 7) | (1u << 8);
  int16_t axes[6] = {0};
  CHECK(!SnesHostPadBindingDown(SNES_HOST_STATE_MENU_PAD_DEFAULT, gameplay, axes),
        "default shortcut intercepted normal Select+R");
  CHECK(SnesHostPadBindingDown(SNES_HOST_STATE_MENU_PAD_DEFAULT, sticks, axes),
        "both stick clicks did not satisfy the default");
  CHECK(!SnesHostPadBindingDown(SNES_HOST_STATE_MENU_PAD_DEFAULT, 1u << 7, axes),
        "only one stick click satisfied the pair");
  CHECK(!SnesHostPadBindingDown(-1, sticks, axes), "cleared shortcut remained active");
  axes[5] = 20000;
  CHECK(SnesHostPadBindingDown(111, 0, axes), "positive trigger binding failed");
  CHECK(!SnesHostPadBindingDown(110, 0, axes), "positive trigger matched negative direction");
  CHECK(!SnesHostPadBindingValid(999), "out-of-range axis accepted");

  write_file("[Controller]\nSaveStateMenuPad = 1384\n[KeyMap]\nSaveStateMenu = Ctrl+F11\n");
  ParseConfigFile(kPath);
  CHECK(g_config.state_menu_pad_binding == SNES_HOST_STATE_MENU_PAD_DEFAULT,
        "saved controller shortcut not loaded");
  ConfigEnableStateMenuPadBinding();
  g_config.state_menu_pad_binding = 1; /* explicitly chosen south button */
  WriteConfigFile(kPath);
  g_config.state_menu_pad_binding = 0xEE;
  ParseConfigFile(kPath);
  CHECK(g_config.state_menu_pad_binding == 1, "remapped shortcut did not survive restart");
  CHECK(strstr(read_file(), "SaveStateMenu = Ctrl+F11"), "controller edit changed keyboard shortcut");
  g_config.state_menu_pad_binding = -1;
  WriteConfigFile(kPath);
  g_config.state_menu_pad_binding = 0xEE;
  ParseConfigFile(kPath);
  CHECK(g_config.state_menu_pad_binding == -1, "explicit clear did not survive restart");
  write_file("[Controller]\nSaveStateMenuPad = 999999999999999999999999\n");
  ParseConfigFile(kPath);
  CHECK(g_config.state_menu_pad_binding == 0, "overflowing shortcut was accepted");
}

static void test_guid_preference_roundtrip(void) {
  const char *lower = "aabbccddeeff00112233445566778899";
  const char *second = "11223344556677889900aabbccddeeff";
  ConfigSetPadSeats(2);
  write_file("[Controller]\n"
             "GuidP1=AABBCCDDEEFF00112233445566778899\n"
             "GuidP2=\n"
             "GuidP3=03000000000000000000000000000003\n"
             "[Controller.11223344556677889900aabbccddeeff]\nControls=A,B,X,Y\n");
  ParseConfigFile(kPath);
  CHECK(!strcmp(g_config.player_guid[0], lower), "GUID must canonicalize");
  CHECK(!g_config.player_guid[1][0], "empty GUID preserves automatic choice");
  CHECK(ConfigSetPlayerGuid(1, second), "valid second GUID");
  CHECK(!ConfigSetPlayerGuid(1, "bad"), "reject short GUID");
  CHECK(!ConfigSetPlayerGuid(1, "11223344556677889900aabbccddeeffx"), "reject trailing junk");
  CHECK(!ConfigSetPlayerGuid(kSnesHostPadSeats, second), "reject invalid seat");
  CHECK(!strcmp(g_config.player_guid[1], second), "invalid input preserves preference");
  WriteConfigFile(kPath);
  char *text = read_file();
  CHECK(strstr(text, "GuidP3=03000000000000000000000000000003"), "unrouted seat remains intact");
  CHECK(strstr(text, "Controls=A,B,X,Y"), "saved profile remains intact");
  ParseConfigFile(kPath);
  CHECK(!strcmp(g_config.player_guid[0], lower), "first preference survives restart");
  CHECK(!strcmp(g_config.player_guid[1], second), "second preference survives restart");
}

/* A number stored as a word, with no format: the word survives a rewrite. */
static uint8 s_voice = 0;
static int parse_voice(void *data, const char *value) {
  if (!strcmp(value, "none")) *(uint8 *)data = 0;
  else if (!strcmp(value, "Zira")) *(uint8 *)data = 2;
  else return 0;
  return 1;
}
static void test_binding_text_kept(void) {
  static const SnesConfigBinding kBind[] = {
      {"MyTitle", "Voice", SNES_CONFIG_U8, &s_voice, 0, parse_voice, NULL}};
  ConfigSetBindings(kBind, 1);
  write_file("[MyTitle]\nVoice = Zira\n");
  ParseConfigFile(kPath);
  WriteConfigFile(kPath);
  s_voice = 0;
  ParseConfigFile(kPath);
  CHECK(s_voice == 2, "the word was lost in a rewrite: %d", s_voice);
  s_voice = 7;                       /* changed in memory: a number, as before */
  WriteConfigFile(kPath);
  CHECK(strstr(read_file(), "Voice = 7\n") != NULL, "a changed value was not saved");
  ConfigSetBindings(NULL, 0);
}

/* More settings than any title has yet: each one is written and read back. */
static void test_many_bindings(void) {
  enum { kMany = 300 };
  static int value[kMany];
  static char key[kMany][16];
  static SnesConfigBinding bind[kMany];
  for (int i = 0; i < kMany; i++) {
    snprintf(key[i], sizeof(key[i]), "Option%d", i);
    bind[i] = (SnesConfigBinding){"Gameplay", key[i], SNES_CONFIG_INT, &value[i], 0, NULL, NULL};
    value[i] = 1000 + i;
  }
  ConfigSetBindings(bind, kMany);
  write_file("[Gameplay]\nOption0 = 5\n");
  WriteConfigFile(kPath);
  memset(value, 0, sizeof(value));
  ParseConfigFile(kPath);
  for (int i = 0; i < kMany; i++)
    CHECK(value[i] == 1000 + i, "%s came back as %d", key[i], value[i]);
  ConfigSetBindings(NULL, 0);
}

static int cmd_for(SDL_Keycode key, SDL_Keymod mod) { return FindCmdForSdlKey(key, mod); }

/* What config.ini files of the earlier versions say, one per shipped kind. */
#define OLD_SAVE "Save = Shift+F1,Shift+F2,Shift+F3,Shift+F4,Shift+F5,Shift+F6,Shift+F7,Shift+F8,Shift+F9,Shift+F10\n"
#define OLD_LOAD "Load =      F1,     F2,     F3,     F4,     F5,     F6,     F7,     F8,     F9,     F10\n"
#define OLD_LOAD_MOVED "Load = F1,F2,F3,F4,F5,F6,F11,F12,F9,F10\n"

static void read_keys(const char *text) {
  write_file(text);
  ParseConfigFile(kPath);
  ConfigReloadKeyMap(kPath);
}

/* F1-F4 and Shift+F1-F4 for slots 1-4, F7 panel, F8 rewind, and no key for
 * any other slot. */
static void check_state_keys(const char *what) {
  const SDL_Keycode f[12] = { SDLK_F1, SDLK_F2, SDLK_F3, SDLK_F4, SDLK_F5, SDLK_F6,
                              SDLK_F7, SDLK_F8, SDLK_F9, SDLK_F10, SDLK_F11, SDLK_F12 };
  for (int i = 0; i < 12; i++) {
    const int load = cmd_for(f[i], 0), save = cmd_for(f[i], KMOD_LSHIFT);
    const int want = i < 4 ? kKeys_Load + i : i == 6 ? kKeys_SaveStateMenu : i == 7 ? kKeys_Rewind : 0;
    CHECK(load == want, "%s: F%d is %d, not %d", what, i + 1, load, want);
    CHECK(save == (i < 4 ? kKeys_Save + i : 0), "%s: Shift+F%d is %d", what, i + 1, save);
  }
}

static void test_state_keys(void) {
  read_keys("[General]\nAutosave = 0\n");
  check_state_keys("new file");
  CHECK(!ConfigStateKeysMigrated(), "a new file was migrated");

  /* Old files. Slots 5 and up lose their keys; the file is left alone when
   * nothing else in it is old. */
  static const struct { const char *what, *text, *title_rewind; int moved; } old[] = {
    { "no panel or rewind line", "[KeyMap]\n" OLD_LOAD OLD_SAVE, NULL, 0 },
    { "engine default", "[KeyMap]\nSaveStateMenu = F11\nRewind = F12\n" OLD_LOAD OLD_SAVE, NULL, 1 },
    { "Super Metroid", "[KeyMap]\n" OLD_LOAD OLD_SAVE "SaveStateMenu = F11\nRewind = Shift+F12\n", "Shift+F12", 1 },
    { "F-Zero", "[KeyMap]\nRewind = R\nToggleRenderer = None\nSaveStateMenu = F7\n" OLD_LOAD_MOVED, "R", 1 },
    { "Mega Man X", "[KeyMap]\nSaveStateMenu = F7\nRewind = F8\n" OLD_LOAD_MOVED OLD_SAVE, NULL, 0 },
  };
  for (size_t i = 0; i < sizeof(old) / sizeof(old[0]); i++) {
    ConfigSetOldRewindKey(old[i].title_rewind);
    read_keys(old[i].text);
    check_state_keys(old[i].what);
    CHECK(ConfigStateKeysMigrated() == old[i].moved, "%s: migrated %d", old[i].what, !old[i].moved);
    CHECK(!strcmp(read_file(), old[i].text), "%s: reading rewrote the file", old[i].what);
    /* The host writes once when it moved a key. The slot lines stay. */
    WriteConfigFile(kPath);
    char *now = read_file();
    CHECK(strstr(now, "Load =") && strstr(now, "F9,") &&
          !strstr(now, "SaveStateMenu = F11") && !strstr(now, "Rewind = F12") &&
          !strstr(now, "Rewind = Shift+F12") && !strstr(now, "Rewind = R") &&
          strstr(now, "KeyMapVersion = 2"), "%s: the file does not name the new keys", old[i].what);
    CHECK(!ConfigStateKeysMigrated(), "%s: migrated twice", old[i].what);
    ConfigReloadKeyMap(kPath);
    check_state_keys(old[i].what);
  }
  ConfigSetOldRewindKey(NULL);

  /* The rewrite touches those two lines only: comments, spacing, order, slot
   * lines and unknown keys stay byte for byte. */
  read_keys("[KeyMap]\nKeyMapVersion = 2\n");
  WriteConfigFile(kPath);          /* every line the host writes by itself */
  char base[8192], text[9000];
  snprintf(base, sizeof(base), "%s", read_file());
  static const char kMine[] =
      "# my keys   \n; another comment\nTurbo   =  Tab\n" OLD_LOAD OLD_SAVE "MyOwnKey = 1  # note\n\n";
  const char *after = strstr(base, "[KeyMap]\nKeyMapVersion = 2\n");
  CHECK(after != NULL, "no [KeyMap] section in the host's own file");
  if (after) {
    after += strlen("[KeyMap]\nKeyMapVersion = 2\n");
    const int head = (int)(after - base) - (int)strlen("[KeyMap]\nKeyMapVersion = 2\n");
    snprintf(text, sizeof(text), "%.*s[KeyMap]\nSaveStateMenu = F11\n%sRewind = F12\n%s", head, base, kMine, after);
    read_keys(text);
    CHECK(ConfigStateKeysMigrated(), "the full old file was not migrated");
    WriteConfigFile(kPath);
    char want[9000];
    snprintf(want, sizeof(want), "%.*s[KeyMap]\nSaveStateMenu = F7\n%sRewind = F8\n", head, base, kMine);
    const char *got = read_file();
    CHECK(!strncmp(got, want, strlen(want)), "the rewrite changed another line");
    char *version = strstr((char *)got, "KeyMapVersion = 2\n");
    CHECK(version != NULL, "no version line");
    if (version) {   /* take the one new line out: the rest is the old rest */
      const size_t len = strlen("KeyMapVersion = 2\n");
      memmove(version, version + len, strlen(version + len) + 1);
      CHECK(!strcmp(got + strlen(want), after), "the rewrite changed the rest of the file");
    }
  }

  /* Chosen keys stay: other keys in an old file, R where the title never
   * shipped it, and a former default set after the move. */
  read_keys("[KeyMap]\nSaveStateMenu = F9\nRewind = R\nToggleRenderer = None\nLoad = F5,F6,F3,F4,F10\n");
  CHECK(cmd_for(SDLK_F9, 0) == kKeys_SaveStateMenu && cmd_for(SDLK_r, 0) == kKeys_Rewind &&
        cmd_for(SDLK_F5, 0) == kKeys_Load && cmd_for(SDLK_F6, 0) == kKeys_Load + 1 &&
        !cmd_for(SDLK_F1, 0) && !cmd_for(SDLK_F10, 0) && !cmd_for(SDLK_F7, 0),
        "a key the player chose moved");
  read_keys("[KeyMap]\nKeyMapVersion = 2\nSaveStateMenu = F11\nRewind = F12\n");
  CHECK(cmd_for(SDLK_F11, 0) == kKeys_SaveStateMenu && cmd_for(SDLK_F12, 0) == kKeys_Rewind &&
        !ConfigStateKeysMigrated(), "a key chosen after the move was moved");

  /* Set in the launcher while the game runs: the first read saw no old key. */
  read_keys("[General]\nAutosave = 0\n");
  write_file("[KeyMap]\nSaveStateMenu = F11\n");
  ConfigReloadKeyMap(kPath);
  CHECK(cmd_for(SDLK_F11, 0) == kKeys_SaveStateMenu, "the launcher's choice was moved");

  /* Duplicate keys. F7 already does something else: the old panel key stays,
   * so the panel does not lose its key. */
  read_keys("[KeyMap]\nTurbo = F7\nSaveStateMenu = F11\n");
  CHECK(cmd_for(SDLK_F7, 0) == kKeys_Turbo && cmd_for(SDLK_F11, 0) == kKeys_SaveStateMenu &&
        !ConfigStateKeysMigrated(), "F7 was taken from the player, or the panel lost its key");
  /* A default never takes a key the file uses, for a slot or anything else. */
  read_keys("[KeyMap]\nTurbo = F8\nLoad = F7\n");
  CHECK(cmd_for(SDLK_F8, 0) == kKeys_Turbo && cmd_for(SDLK_F7, 0) == kKeys_Load,
        "a default took a key the file uses");
  /* The panel and slot 1 on one key: the panel, in either order. */
  read_keys("[KeyMap]\nSaveStateMenu = F9\nLoad = F9,F2\n");
  CHECK(cmd_for(SDLK_F9, 0) == kKeys_SaveStateMenu && cmd_for(SDLK_F2, 0) == kKeys_Load + 1, "slot hid the panel");
  read_keys("[KeyMap]\nLoad = F9,F2\nSaveStateMenu = F9\n");
  CHECK(cmd_for(SDLK_F9, 0) == kKeys_SaveStateMenu, "slot hid the panel");

  /* Pads: the same four slots. */
  write_file("[GamepadMap]\nLoad = Back+A,Back+B,Back+X,Back+Y,Back+L1\nSave = ,,,,Back+R1\n");
  ConfigReloadGamepadMap(kPath);
  const uint32 back = 1u << kGamepadBtn_Back;
  CHECK(FindCmdForGamepadButton(kGamepadBtn_Y, back) == kKeys_Load + 3 &&
        FindCmdForGamepadButton(kGamepadBtn_L1, back) != kKeys_Load + 4 &&
        FindCmdForGamepadButton(kGamepadBtn_R1, back) != kKeys_Save + 4, "a pad button loads slot 5");
}

/* The renderer keys of older files: the build chooses the PPU renderer, so
 * they load without a complaint, bind nothing and leave the player's other
 * keys theirs; nothing the host writes brings them back. */
static void test_retired_renderer_keys(void) {
  static const char old[] = "[Graphics]\nNewRenderer = 0\nWindowScale = 4\n"
                            "[KeyMap]\nKeyMapVersion = 2\nToggleRenderer = r\nTurbo = Tab\n";
  static const char *log_path = "config_roundtrip_test.log";
  g_config.new_renderer = true;
  fflush(stderr);
  const int saved = dup(2);
  FILE *log = fopen(log_path, "wb");
  if (saved < 0 || !log) { CHECK(0, "no log for the parser's complaints"); return; }
  dup2(fileno(log), 2);
  read_keys(old);
  fflush(stderr);
  dup2(saved, 2);
  close(saved);
  fclose(log);
  char said[1024] = "";
  log = fopen(log_path, "rb");
  if (log) { said[fread(said, 1, sizeof(said) - 1, log)] = 0; fclose(log); }
  remove(log_path);
  CHECK(!said[0], "an old file is complained about: %s", said);
  CHECK(g_config.window_scale == 4 && cmd_for(SDLK_TAB, 0) == kKeys_Turbo, "the rest of the file was not read");
  CHECK(g_config.new_renderer, "NewRenderer still switches something");
  CHECK(!cmd_for(SDLK_r, 0), "ToggleRenderer still takes R");
  read_keys("[KeyMap]\nKeyMapVersion = 2\n");
  CHECK(!cmd_for(SDLK_r, 0), "ToggleRenderer has a default key");
  read_keys("[KeyMap]\nKeyMapVersion = 2\nToggleRenderer = r\nRewind = r\n");
  CHECK(cmd_for(SDLK_r, 0) == kKeys_Rewind, "a retired key keeps R from another action");
  write_file("[General]\nAutosave = 0\n");
  WriteConfigFile(kPath);
  CHECK(!strstr(read_file(), "Renderer = r") && !strstr(read_file(), "NewRenderer"), "the host writes a retired key");
}

int main(void) {
  test_guid_preference_roundtrip();
  ConfigEnableInputActions(1);
  write_file("[Controller]\nAction1Key=513\nAction1Pad=111\n");
  ParseConfigFile(kPath);
  CHECK(g_config.input_action_key[0]==513 && g_config.input_action_pad[0]==111,
        "title keyboard/mouse/controller actions not parsed");
  g_config.input_action_key[0]=33;g_config.input_action_pad[0]=9;
  WriteConfigFile(kPath);ParseConfigFile(kPath);
  CHECK(g_config.input_action_key[0]==33 && g_config.input_action_pad[0]==9,
        "title actions did not survive restart");
  g_config.input_action_key[0]=g_config.input_action_pad[0]=0;
  WriteConfigFile(kPath);ParseConfigFile(kPath);
  CHECK(!g_config.input_action_key[0] && !g_config.input_action_pad[0],
        "cleared title action did not survive restart");
  test_fullscreen_roundtrip();
  test_run_only_fullscreen();
  test_player_sources_roundtrip();
  test_blur_borders();
  test_vsync_tristate();
  test_written_from_nothing();
  test_video_settings_roundtrip();
  test_multitap_seats_roundtrip();
  test_pad_state_shortcuts();
  /* Last: it flips the process-wide opt-in and never flips it back. */
  test_rewind_opt_in();
  test_state_menu_binding();
  test_binding_text_kept();
  test_many_bindings();
  test_state_keys();
  test_retired_renderer_keys();
  remove(kPath);
  if (g_failures) {
    fprintf(stderr, "config round-trip: %d failure(s)\n", g_failures);
    return 1;
  }
  printf("config round-trip: ok\n");
  return 0;
}
