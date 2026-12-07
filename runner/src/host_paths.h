#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Resolve `path` against the current working directory into an absolute path.
 * This also works for paths that do not exist yet. Use it for relative
 * command-line paths before calling snesrecomp_anchor_to_exe_dir().
 * Returns 1 on success.
 */
int snesrecomp_abspath(const char *path, char *out, size_t max_len);

/*
 * Record argv[0] and the start folder, first thing in main and before the
 * working directory changes; no file is touched. Windows, macOS and Linux are asked where the executable is; on any
 * other platform (or when the OS gives no answer) this is how it is found --
 * a path, a bare name looked up in PATH or the start folder, once, when first
 * needed -- and without it
 * the executable's folder is taken to be the one the program was started in.
 */
void snesrecomp_set_program_path(const char *program);

/*
 * Build an absolute path for `leaf` inside the executable's writable folder
 * (Android: SNESRECOMP_DATA_DIR, set by the activity's native entry point),
 * independent of the current working directory. The writable folder is the
 * executable's directory (or snesrecomp_set_data_dir's), or its <data_dir>/ subfolder when the title's
 * metadata declares one (SNESRECOMP_TITLE_DATA_DIR, title.json "data_dir"),
 * so two executables in one folder keep separate config, saves and mods.
 * Returns 0 when the executable directory cannot be determined, or when a
 * declared data_dir cannot be used (it is never replaced by the base folder:
 * callers in a data_dir build have no fallback).
 */
int snesrecomp_exe_dir_path(const char *leaf, char *out, size_t max_len);
/* The writable folder the executable should have (the data_dir path when one
 * is declared), whether or not it exists: for the message that refuses to
 * start without it. Returns 0 when the executable directory is unknown. */
int snesrecomp_writable_dir_target(char *out, size_t max_len);
/* A path whose folder holds a settings file `leaf` (keybinds.ini): for
 * helpers that take "a path beside which the file sits". Without a data_dir,
 * `program_path` itself (the historical folder beside the executable); with
 * one, <data_dir>/<leaf>, and 0 when that folder cannot be used -- never the
 * folder beside the executable, which another executable shares. */
int snesrecomp_settings_anchor(const char *program_path, const char *leaf, char *out, size_t max_len);
/* Read-only installed assets: inside an AppImage mount, rather than beside
 * its user-visible file, and beside the executable even under --data-dir.
 * Android uses the activity's extracted data folder. */
int snesrecomp_install_dir_path(const char *leaf, char *out, size_t max_len);

/*
 * Send every writable per-user file (config, keybinds, rom.cfg, saves, mod
 * state, logs, run reports) to `dir` instead of the executable's folder, so a
 * launcher can replace the install without losing them. `dir` is made
 * absolute against the current directory and created if missing. Returns 0,
 * changing nothing, when it cannot be created or written; NULL clears it.
 * Call before anything opens a file.
 */
int snesrecomp_set_data_dir(const char *dir);
/* The folder set above, with a trailing separator, or NULL when unset. */
const char *snesrecomp_data_dir(void);
/* Under --data-dir: `leaf` as the build staged it into the folder that would
 * be writable without the flag (beside the executable or .AppImage, else in
 * the AppImage's mount; in <data_dir>/ when the title declares one). Returns
 * 0 when the install has no such file or folder. */
int snesrecomp_shipped_path(const char *leaf, char *out, size_t max_len);

/*
 * Full path of the running executable -- inside an AppImage, the .AppImage
 * file itself, which is what a relaunch must start. Returns 0 when neither the
 * platform nor argv[0] (snesrecomp_set_program_path) tells.
 */
int snesrecomp_exe_path(char *out, size_t max_len);

/*
 * Basename of the running executable, without directory and without a
 * trailing ".exe". This is the name CMake built the target under, so it is
 * what a self-rebuild needs for both `cmake --build --target` and for finding
 * the freshly built binary to relaunch. Returns 0 when the executable path
 * cannot be determined (snesrecomp_exe_path).
 */
int snesrecomp_exe_basename(char *out, size_t max_len);

/*
 * Change the working directory to the executable's writable folder (see
 * snesrecomp_exe_dir_path) so
 * relative config and save paths remain stable regardless of launch context.
 * Call this before opening files. If the directory cannot be determined or is
 * not writable, the current working directory remains unchanged. Returns 1
 * when the directory was changed and 0 when it was left alone; a data_dir
 * title must then refuse to start (its settings and saves would otherwise
 * land in another executable's folder).
 */
int snesrecomp_anchor_to_exe_dir(void);

/*
 * The startup form: settle the working directory every relative file of the
 * run (config.ini, saves/, mods/, reports) resolves against. `explicit_config`:
 * --config was given, so the caller chose the profile's folder.
 *   1  the working directory is now the executable's writable folder;
 *   0  it was left alone: an explicit profile, or (without a data_dir) a
 *      folder that cannot be written;
 *  -1  refused (a data_dir title only): its folder cannot be made or written,
 *      and the working directory may be the folder it shares with another
 *      executable. `reason` is the message for the player; do not start.
 * An explicit profile never leaves a data_dir title in the shared folder: with
 * that as the working directory it still moves into its data_dir.
 */
int snesrecomp_enter_writable_dir(const char *title, int explicit_config,
                                  char *reason, size_t reason_cap);
/*
 * The desktop host's whole folder step: the above and, unless the caller gave
 * --config, a config.ini to run with -- found up to three folders up when the
 * executable's own folder cannot be written, else `default_config` written on
 * the first launch. Same results; on -1 nothing has been written or entered.
 */
int snesrecomp_start_in_writable_dir(const char *title, const char *program_path, int explicit_config,
                                     const char *default_config, char *reason, size_t reason_cap);
/*
 * Before writing a run report (which happens on every exit, also one before or
 * instead of the step above): with a data_dir, leave the folder shared with
 * other executables for the data_dir, or for <temp>/<data_dir> when that is
 * unusable. 0 when neither works: write nothing. 1 and no change otherwise.
 */
int snesrecomp_leave_shared_dir(void);

#ifdef __cplusplus
}
#endif
