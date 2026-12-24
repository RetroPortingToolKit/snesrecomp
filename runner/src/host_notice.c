/* host_notice.c -- see host_notice.h. */
#include "host_notice.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#endif

static bool s_configured, s_unattended;
static SnesrecompNoticeBox s_box;

static void platform_box(const char *title, const char *text) {
#ifdef _WIN32
    MessageBoxA(NULL, text, title, MB_ICONWARNING | MB_OK);
#else
    (void)title;
    (void)text;   /* stderr has it */
#endif
}

bool snesrecomp_environment_unattended(const char *video_driver, const char *window_hidden,
                                       const char *launcher_hidden, const char *run_frames) {
    return (run_frames && atoi(run_frames) > 0) ||
           (video_driver && (!strcmp(video_driver, "dummy") || !strcmp(video_driver, "offscreen"))) ||
           (window_hidden && atoi(window_hidden)) || (launcher_hidden && atoi(launcher_hidden));
}

void snesrecomp_notice_configure(bool unattended, SnesrecompNoticeBox box) {
    s_configured = true;
    s_unattended = unattended;
    s_box = box;
}

bool snesrecomp_notice_unattended(void) {
    return s_configured ? s_unattended
                        : snesrecomp_environment_unattended(getenv("SDL_VIDEODRIVER"),
                                                            getenv("SNESRECOMP_WINDOW_HIDDEN"),
                                                            getenv("LNG_TEST_HIDDEN"),
                                                            getenv("SNESRECOMP_RUN_FRAMES"));
}

void snesrecomp_notice_box(const char *title, const char *text) {
    fflush(stderr);
    if (!snesrecomp_notice_unattended()) (s_box ? s_box : platform_box)(title, text);
}

int snesrecomp_notice_fatal(const char *title, const char *text) {
    fprintf(stderr, "Error: %s\n", text);
    snesrecomp_notice_box(title, text);
    return 1;
}
