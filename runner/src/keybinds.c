/*
 * keybinds.c — SNES controller keybinds, INI-driven.
 *
 * INI lives next to the exe as keybinds.ini. Auto-generated with sane
 * defaults when missing. Edit and restart to apply.
 */
#include "keybinds.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <stddef.h>

/* ── Defaults ─────────────────────────────────────────────────────────────── */
/*
 * Defaults match the SMW/Zelda3-HLE legacy layout:
 *   D-pad: Arrow keys
 *   Select: RShift     Start: Return
 *   Y/B (face L/D):    A / Z
 *   X/A (face U/R):    S / X
 *   L/R (shoulders):   C / V
 */

/* Optional per-target defaults; other hosts retain the legacy C/V layout. */
#ifndef RECOMP_DEFAULT_KEY_L
#define RECOMP_DEFAULT_KEY_L SDL_SCANCODE_C
#endif
#ifndef RECOMP_DEFAULT_KEY_R
#define RECOMP_DEFAULT_KEY_R SDL_SCANCODE_V
#endif

/* One literal for the default layout, shared by the boot state and the
 * launcher's Reset-to-Defaults (keybinds_reset_player). */
#define KEYBINDS_DEFAULTS { \
    .p1 = { \
        .a      = SDL_SCANCODE_X, \
        .b      = SDL_SCANCODE_Z, \
        .x      = SDL_SCANCODE_S, \
        .y      = SDL_SCANCODE_A, \
        .l      = RECOMP_DEFAULT_KEY_L, \
        .r      = RECOMP_DEFAULT_KEY_R, \
        .start  = SDL_SCANCODE_RETURN, \
        .select = SDL_SCANCODE_RSHIFT, \
        .up     = SDL_SCANCODE_UP, \
        .down   = SDL_SCANCODE_DOWN, \
        .left   = SDL_SCANCODE_LEFT, \
        .right  = SDL_SCANCODE_RIGHT, \
    }, \
    /* Player 2 gets the SAME defaults as player 1.
     *
     * It used to be entirely unbound, because the host applied both players'
     * keyboard bits every frame: any key player 2 owned would drive player 2
     * even when a gamepad was, so an empty map stood in for a gate that did
     * not exist. The host now applies keyboard only to slots whose source IS
     * the keyboard, so identical defaults are safe -- and a player who picks
     * Keyboard for slot 2 finds it already playable instead of having to bind
     * twelve buttons by hand first.
     *
     * Two slots both set to Keyboard do share these keys. That is a
     * configuration a player has to choose, and rebinding one of them is the
     * answer; it is not a reason to ship slot 2 unusable. */ \
    .p2 = { \
        .a      = SDL_SCANCODE_X, \
        .b      = SDL_SCANCODE_Z, \
        .x      = SDL_SCANCODE_S, \
        .y      = SDL_SCANCODE_A, \
        .l      = RECOMP_DEFAULT_KEY_L, \
        .r      = RECOMP_DEFAULT_KEY_R, \
        .start  = SDL_SCANCODE_RETURN, \
        .select = SDL_SCANCODE_RSHIFT, \
        .up     = SDL_SCANCODE_UP, \
        .down   = SDL_SCANCODE_DOWN, \
        .left   = SDL_SCANCODE_LEFT, \
        .right  = SDL_SCANCODE_RIGHT, \
    }, \
}

static KeyBinds s_binds = KEYBINDS_DEFAULTS;
static const KeyBinds s_default_binds = KEYBINDS_DEFAULTS;

typedef struct {
    const char *name;
    size_t      offset;  /* offset into PlayerBinds */
} ButtonDef;

static const ButtonDef s_buttons[] = {
    { "a",      offsetof(PlayerBinds, a)      },
    { "b",      offsetof(PlayerBinds, b)      },
    { "x",      offsetof(PlayerBinds, x)      },
    { "y",      offsetof(PlayerBinds, y)      },
    { "l",      offsetof(PlayerBinds, l)      },
    { "r",      offsetof(PlayerBinds, r)      },
    { "start",  offsetof(PlayerBinds, start)  },
    { "select", offsetof(PlayerBinds, select) },
    { "up",     offsetof(PlayerBinds, up)     },
    { "down",   offsetof(PlayerBinds, down)   },
    { "left",   offsetof(PlayerBinds, left)   },
    { "right",  offsetof(PlayerBinds, right)  },
    { NULL, 0 }
};

/* The shared launcher and PlayStation host already use 512 + SDL button,
 * stored in INI files as Mouse1 through Mouse5. Keep these outside the SDL
 * keyboard range even when a binding is inspected by a keyboard-only caller. */
enum { kMouseBindBase = 512, kMouseBindCount = 5 };
static const char *const kMouseNames[] = {
    "Mouse1", "Mouse2", "Mouse3", "Mouse4", "Mouse5",
};

/* ── INI parsing helpers ──────────────────────────────────────────────────── */

static void trim(char *s) {
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n-1])) s[--n] = '\0';
    char *start = s;
    while (*start && isspace((unsigned char)*start)) start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
}

static SDL_Scancode name_to_scancode(const char *name) {
    if (!name || !*name) return SDL_SCANCODE_UNKNOWN;
    SDL_Scancode sc = SDL_GetScancodeFromName(name);
    if (sc != SDL_SCANCODE_UNKNOWN) return sc;
    /* Normalise common short aliases. */
    char buf[32];
    size_t i = 0;
    for (; name[i] && i < sizeof(buf) - 1; i++) buf[i] = (char)tolower((unsigned char)name[i]);
    buf[i] = '\0';
    if (!strncmp(buf, "mouse", 5) && buf[5] >= '1' &&
        buf[5] < '1' + kMouseBindCount && !buf[6])
        return (SDL_Scancode)(kMouseBindBase + buf[5] - '0');
    if (!strcmp(buf, "enter") || !strcmp(buf, "return")) return SDL_SCANCODE_RETURN;
    if (!strcmp(buf, "tab"))                              return SDL_SCANCODE_TAB;
    if (!strcmp(buf, "space"))                            return SDL_SCANCODE_SPACE;
    if (!strcmp(buf, "lshift"))                           return SDL_SCANCODE_LSHIFT;
    if (!strcmp(buf, "rshift"))                           return SDL_SCANCODE_RSHIFT;
    if (!strcmp(buf, "lctrl"))                            return SDL_SCANCODE_LCTRL;
    if (!strcmp(buf, "rctrl"))                            return SDL_SCANCODE_RCTRL;
    if (!strcmp(buf, "backslash"))                        return SDL_SCANCODE_BACKSLASH;
    if (!strcmp(buf, "escape") || !strcmp(buf, "esc"))    return SDL_SCANCODE_ESCAPE;
    if (!strcmp(buf, "backspace"))                        return SDL_SCANCODE_BACKSPACE;
    if (!strcmp(buf, "none") || !strcmp(buf, ""))         return SDL_SCANCODE_UNKNOWN;
    return SDL_SCANCODE_UNKNOWN;
}

static const char *scancode_to_name(SDL_Scancode sc) {
    if (sc == SDL_SCANCODE_UNKNOWN) return "None";
    if ((int)sc > kMouseBindBase && (int)sc <= kMouseBindBase + kMouseBindCount)
        return kMouseNames[(int)sc - kMouseBindBase - 1];
    const char *name = SDL_GetScancodeName(sc);
    return (name && name[0]) ? name : "None";
}

/* ── File I/O ─────────────────────────────────────────────────────────────── */

static char s_ini_path[512] = {0};

static void derive_ini_path(const char *exe_path) {
#if defined(__linux__)
    /* Match host_paths.c: argv[0] names the read-only AppImage payload,
     * while APPIMAGE names the file beside the launcher's writable settings. */
    const char *appimage = getenv("APPIMAGE");
    if (appimage && *appimage) exe_path = appimage;
#endif
    if (!exe_path || !*exe_path) {
        strcpy(s_ini_path, "keybinds.ini");
        return;
    }
    const char *slash = NULL;
    for (const char *p = exe_path; *p; p++)
        if (*p == '/' || *p == '\\') slash = p;
    if (slash) {
        size_t dir_len = (size_t)(slash - exe_path) + 1;
        if (dir_len + 13 < sizeof(s_ini_path)) {
            memcpy(s_ini_path, exe_path, dir_len);
            strcpy(s_ini_path + dir_len, "keybinds.ini");
            return;
        }
    }
    strcpy(s_ini_path, "keybinds.ini");
}

/* Sections [player3].. that the file named; kept on rewrite even when empty. */
static unsigned s_extra_named;

static int player_has_binding(const PlayerBinds *pb) {
    const SDL_Scancode *sc = (const SDL_Scancode *)pb;
    for (size_t i = 0; i < sizeof(*pb) / sizeof(*sc); ++i)
        if (sc[i] != SDL_SCANCODE_UNKNOWN) return 1;
    return 0;
}

static void write_player_section(FILE *f, const char *section, const PlayerBinds *pb) {
    fprintf(f, "[%s]\n", section);
    for (const ButtonDef *bd = s_buttons; bd->name; bd++) {
        SDL_Scancode sc = *(const SDL_Scancode *)((const char *)pb + bd->offset);
        fprintf(f, "%-7s = %s\n", bd->name, scancode_to_name(sc));
    }
    fprintf(f, "\n");
}

static void write_defaults(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
        "# SNES Controller Keybinds\n"
        "# Edit values to customize. Restart the game to apply.\n"
        "# Use SDL key names. Common: A B C ... Z, 0-9, F1-F12, Up Down Left Right,\n"
        "# Return, Tab, Space, Left Shift, Right Shift, Left Ctrl, Right Ctrl,\n"
        "# Backspace, Escape, Backslash. Use \"None\" to leave a button unbound.\n"
        "#\n"
        "# Both players default to the same keys. Only a player whose Input\n"
        "# source is Keyboard reads them, so this is not a conflict unless you\n"
        "# put BOTH players on the keyboard -- rebind one if you do.\n"
        "\n");
    write_player_section(f, "player1", &s_binds.p1);
    write_player_section(f, "player2", &s_binds.p2);
    for (int i = 0; i < KEYBINDS_MAX_PLAYERS - 2; ++i) {
        if (!(s_extra_named & (1u << i)) && !player_has_binding(&s_binds.extra[i]))
            continue;
        char section[16];
        snprintf(section, sizeof(section), "player%d", i + 3);
        write_player_section(f, section, &s_binds.extra[i]);
    }
    fclose(f);
    printf("[Keybinds] Wrote %s\n", path);
}

static void load_ini(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;

    PlayerBinds *current = NULL;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (!line[0] || line[0] == '#' || line[0] == ';') continue;

        if (line[0] == '[') {
            char *end = strchr(line, ']');
            if (end) *end = '\0';
            const char *section = line + 1;
            current = NULL;
            if (!strcmp(section, "player1"))      current = &s_binds.p1;
            else if (!strcmp(section, "player2")) current = &s_binds.p2;
            else if (!strncmp(section, "player", 6) && section[6] >= '3' &&
                     section[6] <= '0' + KEYBINDS_MAX_PLAYERS && !section[7]) {
                int extra = section[6] - '3';
                current = &s_binds.extra[extra];
                s_extra_named |= 1u << extra;
            }
            continue;
        }

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line, *val = eq + 1;
        trim(key); trim(val);
        for (char *c = key; *c; c++) *c = (char)tolower((unsigned char)*c);

        if (!current) continue;

        for (const ButtonDef *bd = s_buttons; bd->name; bd++) {
            if (!strcmp(key, bd->name)) {
                SDL_Scancode sc = name_to_scancode(val);
                *(SDL_Scancode *)((char *)current + bd->offset) = sc;
                break;
            }
        }
    }
    fclose(f);
    printf("[Keybinds] Loaded %s\n", path);
}

/* ── Public API ───────────────────────────────────────────────────────────── */

static void load_or_create(void);

void keybinds_init(const char *exe_path) {
    derive_ini_path(exe_path);
    load_or_create();
}

void keybinds_init_file(const char *ini_path) {
    if (ini_path && *ini_path && strlen(ini_path) < sizeof(s_ini_path))
        strcpy(s_ini_path, ini_path);
    else
        strcpy(s_ini_path, "keybinds.ini");
    load_or_create();
}

static void load_or_create(void) {
    /* Re-callable: the host reloads after an in-game launcher edited the file,
     * and a binding the file no longer names must not survive from before. */
    s_binds = s_default_binds;
    s_extra_named = 0;
    FILE *test = fopen(s_ini_path, "r");
    if (test) {
        fclose(test);
        load_ini(s_ini_path);
    } else {
        write_defaults(s_ini_path);
    }
}

const KeyBinds *keybinds_get(void) {
    return &s_binds;
}

/* ── Rebind API (launcher Configure view) ────────────────────────────────── */

int keybinds_button_count(void) {
    return (int)(sizeof(s_buttons) / sizeof(s_buttons[0])) - 1;  /* minus NULL terminator */
}

const char *keybinds_button_name(int button) {
    if (button < 0 || button >= keybinds_button_count()) return "?";
    return s_buttons[button].name;
}

static PlayerBinds *player_binds(int player) {
    if (player >= 3 && player <= KEYBINDS_MAX_PLAYERS) return &s_binds.extra[player - 3];
    return (player == 2) ? &s_binds.p2 : &s_binds.p1;
}

static const PlayerBinds *default_binds(int player) {
    if (player >= 3 && player <= KEYBINDS_MAX_PLAYERS) return &s_default_binds.extra[player - 3];
    return (player == 2) ? &s_default_binds.p2 : &s_default_binds.p1;
}

SDL_Scancode keybinds_get_button(int player, int button) {
    if (button < 0 || button >= keybinds_button_count()) return SDL_SCANCODE_UNKNOWN;
    return *(SDL_Scancode *)((char *)player_binds(player) + s_buttons[button].offset);
}

void keybinds_set_button(int player, int button, SDL_Scancode sc) {
    if (button < 0 || button >= keybinds_button_count()) return;
    *(SDL_Scancode *)((char *)player_binds(player) + s_buttons[button].offset) = sc;
}

void keybinds_reset_player(int player) {
    *player_binds(player) = *default_binds(player);
}

void keybinds_save(void) {
    if (!s_ini_path[0])
        strcpy(s_ini_path, "keybinds.ini");
    write_defaults(s_ini_path);   /* writes the CURRENT s_binds, header included */
}

/* Keyboard-local joypad bitmask layout; converted to the runner's serial
 * controller mask by the desktop host before RtlRunFrame().
 * Returns 0 if either `keys` is NULL or player is out of range. */
static bool binding_is_down(const uint8_t *keys, uint32_t mouse_buttons,
                            SDL_Scancode sc) {
    const int code = (int)sc;
    if (code > kMouseBindBase && code <= kMouseBindBase + kMouseBindCount)
        return (mouse_buttons & SDL_BUTTON(code - kMouseBindBase)) != 0;
    return keys && code > SDL_SCANCODE_UNKNOWN && code < SDL_SCANCODE_COUNT &&
           keys[code];
}

int keybinds_binding_down(const uint8_t *keys, uint32_t mouse_buttons, int binding) {
    return binding_is_down(keys, mouse_buttons, (SDL_Scancode)binding);
}

uint32_t keybinds_mouse_event(uint32_t buttons, uint32_t window_id,
                              const SDL_Event *event) {
    if (!window_id) return 0;
#if SNESRECOMP_SDL3
    if ((event->type == SDL_EVENT_WINDOW_FOCUS_LOST ||
         event->type == SDL_EVENT_WINDOW_HIDDEN) && event->window.windowID == window_id)
        return 0;
#else
    if (event->type == SDL_WINDOWEVENT && event->window.windowID == window_id &&
        (event->window.event == SDL_WINDOWEVENT_FOCUS_LOST ||
         event->window.event == SDL_WINDOWEVENT_HIDDEN))
        return 0;
#endif
    if (event->type != SDL_MOUSEBUTTONDOWN && event->type != SDL_MOUSEBUTTONUP)
        return buttons;
    const unsigned button = event->button.button;
    if (event->button.windowID != window_id || event->button.which == SDL_TOUCH_MOUSEID ||
        button < 1 || button > kMouseBindCount)
        return buttons;
    return event->type == SDL_MOUSEBUTTONDOWN
        ? buttons | SDL_BUTTON(button)
        : buttons & ~SDL_BUTTON(button);
}

uint16_t keybinds_read_player_desktop(const uint8_t *keys, uint32_t mouse_buttons,
                                     int player) {
    if (player < 1 || player > KEYBINDS_MAX_PLAYERS) return 0;
    const PlayerBinds *pb = player_binds(player);
    /* s_buttons is in INI order. The guest gets the runner's seat layout. */
    static const uint8_t kRunnerBits[] = { 8, 0, 9, 1, 10, 11, 3, 2, 4, 5, 6, 7 };
    uint16_t b = 0;
    for (int i = 0; s_buttons[i].name; ++i) {
        const SDL_Scancode sc = *(const SDL_Scancode *)((const char *)pb + s_buttons[i].offset);
        if (binding_is_down(keys, mouse_buttons, sc)) b |= 1u << kRunnerBits[i];
    }
    return b;
}

uint16_t keybinds_read_player_runner(const uint8_t *keys, int player) {
    return keybinds_read_player_desktop(keys, 0, player);
}

uint16_t keybinds_read_player(const uint8_t *keys, int player) {
    const uint16_t runner = keybinds_read_player_runner(keys, player);
    uint16_t keyboard = 0;
    for (unsigned i = 0; i < 12; ++i)
        keyboard |= ((runner >> i) & 1u) << (11 - i);
    return keyboard;
}
