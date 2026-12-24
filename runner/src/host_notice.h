#pragma once
/*
 * Messages for the player outside the running game: why a ROM is refused, why
 * the game cannot start. One path for every caller -- the desktop host and the
 * console ROM resolver (launcher.c) -- so that none of them opens a window in
 * a start nobody is watching: the text always goes to stderr (the session
 * log), and to a message box only when someone is there to close it.
 */
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The part of "is nobody there" that the environment tells: a video driver
 * without a display, a hidden window (<PREFIX>_WINDOW_HIDDEN, the launcher's
 * LNG_TEST_HIDDEN), a run that ends by itself (<PREFIX>_RUN_FRAMES). Values
 * as getenv returns them, NULL if unset. */
bool snesrecomp_environment_unattended(const char *video_driver, const char *window_hidden,
                                       const char *launcher_hidden, const char *run_frames);

typedef void (*SnesrecompNoticeBox)(const char *title, const char *text);

/* The host's verdict for this start (it also knows the command line), and how
 * it shows a box (NULL: the platform's own -- a message box on Windows, none
 * elsewhere). Until this is called the environment decides. */
void snesrecomp_notice_configure(bool unattended, SnesrecompNoticeBox box);
bool snesrecomp_notice_unattended(void);

/* The box alone, for a text already logged. Nothing when unattended. */
void snesrecomp_notice_box(const char *title, const char *text);
/* The program cannot go on: "Error: <text>" on stderr, then the box. Returns
 * the exit code of a refused start (never 0). */
int snesrecomp_notice_fatal(const char *title, const char *text);

#ifdef __cplusplus
}
#endif
