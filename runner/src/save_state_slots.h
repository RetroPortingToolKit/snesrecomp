#ifndef SNES_SAVE_STATE_SLOTS_H
#define SNES_SAVE_STATE_SLOTS_H

/* The quick slot never overwrites one of the twelve numbered saves. */
#define SNES_SAVESTATE_SLOTS 12
#define SNES_SAVESTATE_QUICK_SLOT SNES_SAVESTATE_SLOTS
/* Hotkeys used to reach twenty slots, if the player typed that many into
 * config.ini. The panel lists those above the quick slot that hold a state. */
#define SNES_SAVESTATE_MAX_SLOTS 20

#endif
