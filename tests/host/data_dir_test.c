/* The executable's writable folder (host_paths.h) with and without a title
 * data_dir (SNESRECOMP_TITLE_DATA_DIR), and the files kept there: rom.cfg
 * (launcher_cache.c), patch.cfg (fixed_content.c) and the keybinds anchor.
 * A data_dir that cannot be used (a file of that name) gives no folder and
 * NO fallback: nothing is read from or written beside the executable, whose
 * files belong to another executable. Built by tests/v2/test_data_dir.py.
 *
 * enter: the startup step (snesrecomp_enter_writable_dir) from the current
 * folder, with or without --config. start: the host's whole folder step, which
 * also provides a config.ini. leave: where a run report may go. where: the
 * folders of a build that cannot ask the OS for its path, before and after the
 * working directory changes.
 *
 *   data_dir_test ok | blocked <program path>
 *   data_dir_test enter <explicit config: 0 | 1>
 *   data_dir_test start <explicit config: 0 | 1>
 *   data_dir_test leave
 *   data_dir_test where <argv[0] to record, or "">
 * enter and leave print the result and then create "witness" in the working
 * directory, so the caller sees where relative files of the run would land. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fixed_content.h"
#include "host_paths.h"
#include "launcher_cache.h"

static int fails;
static void check(int ok, const char *what) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); ++fails; }
}

static int exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

static void witness(void) {
    FILE *f = fopen("witness", "wb");
    check(f != NULL, "working directory is writable");
    if (f) fclose(f);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "enter")) {
        char reason[1400] = "unset";
        const int entered = snesrecomp_enter_writable_dir("Fixture Hack", atoi(argv[2]), reason, sizeof(reason));
        check((reason[0] != 0) == (entered < 0), "a reason exactly when refused");
        printf("entered %d\n%s\n", entered, reason);
        if (entered >= 0) witness();
        return fails != 0;
    }
    if (argc == 3 && !strcmp(argv[1], "start")) {
        char reason[1400] = "unset";
        const int entered = snesrecomp_start_in_writable_dir("Fixture Hack", argv[0], atoi(argv[2]), "[seeded]\n",
                                                             reason, sizeof(reason));
        printf("entered %d\n%s\n", entered, reason);
        if (entered >= 0) witness();
        return fails != 0;
    }
    if (argc == 3 && !strcmp(argv[1], "where")) {
        char path[1024];
        snesrecomp_set_program_path(argv[2]);
        printf("exe %s\n", snesrecomp_exe_path(path, sizeof(path)) ? path : "?");
        printf("assets %s\n", snesrecomp_install_dir_path("assets", path, sizeof(path)) ? path : "?");
        char reason[1400];
        printf("entered %d\n", snesrecomp_enter_writable_dir("Fixture Hack", 0, reason, sizeof(reason)));
        printf("config %s\n", snesrecomp_exe_dir_path("config.ini", path, sizeof(path)) ? path : "?");
        witness();
        return fails != 0;
    }
    if (argc == 2 && !strcmp(argv[1], "leave")) {
        const int left = snesrecomp_leave_shared_dir();
        printf("left %d\n", left);
        if (left) witness();
        return fails != 0;
    }
    if (argc != 3) return 2;
    const int blocked = !strcmp(argv[1], "blocked");
    const char *program = argv[2];
    char path[1024], anchor[1024], target[1024], beside[1024];

    check(snesrecomp_writable_dir_target(target, sizeof(target)), "the intended folder is known");
    check(snesrecomp_install_dir_path("rom.cfg", beside, sizeof(beside)), "the executable's folder");
#if defined(SNESRECOMP_TITLE_DATA_DIR)
    check(strstr(target, SNESRECOMP_TITLE_DATA_DIR) != NULL, "the intended folder is the data_dir");
#endif

    if (!blocked) {
        check(snesrecomp_exe_dir_path("rom.cfg", path, sizeof(path)), "writable folder available");
#if defined(SNESRECOMP_TITLE_DATA_DIR)
        check(strstr(path, SNESRECOMP_TITLE_DATA_DIR) != NULL, "rom.cfg is in the data_dir");
        check(snesrecomp_settings_anchor(program, "keybinds.ini", anchor, sizeof(anchor)) &&
              strstr(anchor, SNESRECOMP_TITLE_DATA_DIR) && strstr(anchor, "keybinds.ini"),
              "keybinds anchor in the data_dir");
#else
        check(snesrecomp_settings_anchor(program, "keybinds.ini", anchor, sizeof(anchor)) &&
              !strcmp(anchor, program), "keybinds anchor beside the executable");
#endif
        check(snesrecomp_rom_cache_write("C:/roms/game.sfc") && exists(path), "rom.cfg written there");
        check(snesrecomp_anchor_to_exe_dir(), "anchored to the writable folder");
    } else {
        check(!snesrecomp_exe_dir_path("rom.cfg", path, sizeof(path)), "no writable folder");
        check(!snesrecomp_settings_anchor(program, "keybinds.ini", anchor, sizeof(anchor)),
              "no keybinds anchor (never beside the executable)");
        check(!snesrecomp_rom_cache_write("C:/roms/game.sfc"), "rom.cfg not written");
        char cached[512];
        check(!snesrecomp_rom_cache_read(cached, sizeof(cached)), "rom.cfg beside the executable not read");
        check(!snes_fixed_content_patch_cache_write("C:/hack.ips"), "patch.cfg not written");
        check(!snes_fixed_content_patch_cache_read(cached, sizeof(cached)), "patch.cfg not read");
        check(!snesrecomp_anchor_to_exe_dir(), "not anchored");
        check(!exists("patch.cfg") && !exists("rom.cfg.new"), "nothing written in the start folder");
    }
    if (fails) return 1;
    printf("ok: data_dir %s\n", argv[1]);
    return 0;
}
