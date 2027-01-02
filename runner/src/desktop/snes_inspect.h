/* SPDX-License-Identifier: MIT
 * Hold the game, say what is at a point of the picture, and show a changed look.
 *
 * Off unless the program that started the game passed --inspect <folder>. That
 * program is the only one that can use it: requests come in on standard input,
 * one per line, and answers go out on standard output as lines that start with
 * "@inspect ". No socket is opened, no guest memory is read out or written,
 * and the only files touched are remix.json (read) and picture.png (written)
 * in that folder. When the other side goes away, a held game goes on.
 * docs/INSPECT.md describes the lines.
 */
#ifndef SNESRECOMP_SNES_INSPECT_H
#define SNESRECOMP_SNES_INSPECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum SnesInspectWish {
  SNES_INSPECT_NOTHING = 0,
  /* Run one more frame, so that its layers and sprites are kept, then pause. */
  SNES_INSPECT_HOLD,
  SNES_INSPECT_GO_ON,
} SnesInspectWish;

/* `folder` NULL or empty leaves everything off. */
void snes_inspect_begin(const char *folder);
bool snes_inspect_enabled(void);

/* Once per host iteration. `with_others` refuses to hold an online game. */
SnesInspectWish snes_inspect_poll(bool with_others, bool paused);

/* The finished picture, before messages are drawn over it. */
void snes_inspect_presented(const uint8_t *pixels, size_t pitch, int width, int height);

void snes_inspect_end(void);

/* One line, as if it had come from standard input. For tests. */
SnesInspectWish snes_inspect_line(const char *line, bool with_others, bool paused);

#ifdef __cplusplus
}
#endif

#endif /* SNESRECOMP_SNES_INSPECT_H */
