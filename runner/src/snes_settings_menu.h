#ifndef SNES_SETTINGS_MENU_H
#define SNES_SETTINGS_MENU_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * In-game settings: a full-screen panel over the frozen game, like the
 * save-state browser (snes_savestate_menu.h) and drawn the same way (a
 * software panel any presenter can show, pad or keyboard). Ported from the
 * Illusion of Gaia port's menu, with room for a help text under the list.
 *
 * The menu is a list of items registered at start-up: the host registers
 * its own (display, audio, achievements, system), a game adds its own
 * (snes_settings_menu_add from its on_machine_ready hook). Items read and
 * write through callbacks, so the menu holds no settings of its own.
 *
 * An item marked `restart` changes what the NEXT launch does, not this one.
 * Give it `running` (the value this session started with) and the row says
 * "NEXT LAUNCH" whenever the chosen value differs from what is running.
 *
 * Host wiring, like the save-state browser: open it from a command
 * (snes_settings_menu_open), then while snes_settings_menu_is_open() run a
 * modal loop that calls poll_nav / handle_key and presents
 * snes_settings_menu_overlay_image().
 */

#define SNES_SETTINGS_W 512
#define SNES_SETTINGS_H 448

typedef enum {
  kSnesSetting_Header,   /* section title, not selectable */
  kSnesSetting_Info,     /* a line of text from value_text, not selectable */
  kSnesSetting_Toggle,   /* get/set 0 or 1; A or Left/Right flips */
  kSnesSetting_Choice,   /* get/set 0..count-1 over `choices` */
  kSnesSetting_Range,    /* get/set min..max by step (held: faster) */
  kSnesSetting_Action,   /* A runs action(); `confirm` asks for a second A */
} SnesSettingKind;

typedef struct SnesSettingItem {
  SnesSettingKind kind;
  const char *label;                  /* drawn in capitals (8x8 font) */
  int (*get)(void *ud);
  void (*set)(void *ud, int value);
  /* Optional text for the value (Range, Info); NULL: the number. */
  void (*value_text)(void *ud, int value, char *out, size_t cap);
  const char *const *choices;         /* Choice labels */
  int count;                          /* Choice: number of choices */
  int min, max, step;                 /* Range */
  void (*action)(void *ud);           /* Action */
  void *ud;
  int restart;                        /* applies on the next launch */
  int confirm;                        /* Action: press A twice */
  /* Optional, shown under the list while the item is selected. */
  const char *help;
  /* restart items: the value in effect this session (NULL: unknown). */
  int (*running)(void *ud);
  /* Drawn dimmed (still changeable): e.g. an option of a feature that is
   * off. NULL: never. */
  int (*dimmed)(void *ud);
  int indent;                         /* option rows under their feature */
} SnesSettingItem;

/* Items are copied (strings are not: keep them alive). */
int snes_settings_menu_add(const SnesSettingItem *item);
void snes_settings_menu_clear(void);
int snes_settings_menu_count(void);

void snes_settings_menu_open(void);
void snes_settings_menu_close(void);
int snes_settings_menu_is_open(void);
/* Set while open when any item changed: the host persists its settings. */
int snes_settings_menu_take_dirty(void);
/* The selected item's index (tests). */
int snes_settings_menu_selected(void);

/* Pad: Up/Down select, Left/Right change, A toggles/runs, B closes. */
void snes_settings_menu_poll_nav(uint32_t inputs, uint32_t ticks_ms);
/* Keyboard (SDL keycodes): arrows, Enter/Space, Escape/Backspace. A host
 * whose keyboard also drives the pad word must not pass the keys that are
 * pad controls here as well (they would act twice). */
void snes_settings_menu_handle_key(int key, int repeat);

int snes_settings_menu_overlay_image(const uint32_t **pixels, int *w, int *h);

#ifdef __cplusplus
}
#endif

#endif
