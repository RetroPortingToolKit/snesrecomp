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
 * Build an absolute path for `leaf` inside the writable per-user folder,
 * independent of the current working directory. That folder is the one set
 * with snesrecomp_set_data_dir() (--data-dir) when there is one, otherwise the
 * executable's directory (Android: SNESRECOMP_DATA_DIR, set by the activity's
 * native entry point). Returns 0 when the folder cannot be determined.
 */
int snesrecomp_exe_dir_path(const char *leaf, char *out, size_t max_len);
/* Read-only installed assets: beside the executable even under --data-dir,
 * and inside an AppImage mount rather than beside its user-visible file.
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

/*
 * Full path of the running executable -- inside an AppImage, the .AppImage
 * file itself, which is what a relaunch must start. Returns 0 when the
 * platform has no way to ask.
 */
int snesrecomp_exe_path(char *out, size_t max_len);

/*
 * Basename of the running executable, without directory and without a
 * trailing ".exe". This is the name CMake built the target under, so it is
 * what a self-rebuild needs for both `cmake --build --target` and for finding
 * the freshly built binary to relaunch. Returns 0 when the executable path
 * cannot be determined (platforms without a query mechanism).
 */
int snesrecomp_exe_basename(char *out, size_t max_len);

/*
 * Change the working directory to the writable per-user folder (--data-dir,
 * else the executable's directory) so
 * relative config and save paths remain stable regardless of launch context.
 * Call this before opening files. If the directory cannot be determined or is
 * not writable, the current working directory remains unchanged. Returns 1
 * when the directory was changed and 0 when it was left alone.
 */
int snesrecomp_anchor_to_exe_dir(void);

#ifdef __cplusplus
}
#endif
