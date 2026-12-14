#ifndef SNESRECOMP_DESKTOP_HEADLESS_TAS_H
#define SNESRECOMP_DESKTOP_HEADLESS_TAS_H

#include <stdint.h>

/* Before host frame `frame` runs (after its input was read): SNESRECOMP_RAM_LOAD, SNESRECOMP_RAM_SAVE,
 * SNESRECOMP_STATE_SAVE, SNESRECOMP_EXIT_AFTER_GAME_FRAME and the SNESRECOMP_BEAM_TRACE window, on the game-frame
 * clock of headless_capture.c (SNESRECOMP_INPUT_CLOCK=joypad). */
void HeadlessTas_BeforeFrame(uint32_t frame);

#endif
