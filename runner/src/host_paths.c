/*
 * host_paths.c — executable-relative and current-directory path policy.
 *
 * Kept separate from launcher.c because config, saves, mods, and command-line
 * paths all need this policy even when a game supplies its own ROM launcher.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE   /* readlink under -std=c11 */
#endif
#include "host_paths.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <direct.h>
#  define snesrecomp_chdir _chdir
#  define snesrecomp_getcwd _getcwd
#  define snesrecomp_mkdir(p) _mkdir(p)
static inline int snesrecomp_is_dir(const char *p) {
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
#else
#  include <sys/stat.h>
#  include <unistd.h>
#  define snesrecomp_chdir chdir
#  define snesrecomp_getcwd getcwd
#  define snesrecomp_mkdir(p) mkdir((p), 0777)
static inline int snesrecomp_is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
#endif
#ifdef __APPLE__
#  include <mach-o/dyld.h>
#endif

/* Ask the OS for the full path of the running executable. 0 where there is no
 * way to ask (e.g. Switch homebrew) or the answer does not come. */
static int query_exe_path(char *out, size_t max_len, int user_visible) {
    (void)user_visible;
#if defined(SNESRECOMP_NO_EXE_QUERY) || defined(NXDK)
    (void)out;
    (void)max_len;
    return 0;
#elif defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)max_len);
    return (n > 0 && n < max_len) ? 1 : 0;
#elif defined(__APPLE__)
    uint32_t size = (uint32_t)max_len;
    return _NSGetExecutablePath(out, &size) == 0 ? 1 : 0;
#elif defined(__linux__)
    /* Inside an AppImage, /proc/self/exe resolves inside the read-only mount.
     * $APPIMAGE instead identifies the user-visible file beside config.ini,
     * rom.cfg, and saves. */
    const char *appimg = getenv("APPIMAGE");
    if (user_visible && appimg && appimg[0]) {
        size_t len = strlen(appimg);
        if (len >= max_len) return 0;
        memcpy(out, appimg, len + 1);
        return 1;
    }
    ssize_t n = readlink("/proc/self/exe", out, max_len - 1);
    if (n <= 0) return 0;
    out[n] = '\0';
    return 1;
#else
    (void)out;
    (void)max_len;
    return 0;
#endif
}

/* Without an answer: the path the program was started by (argv[0]) and the
 * folder it was started in, both recorded by snesrecomp_set_program_path
 * before the working directory changes (into a data_dir, say). Where argv[0]
 * leads is only looked up when the OS did not answer (started_program). */
static char s_start_dir[1024];      /* with trailing separator; "" not settled */
static char s_program[1024];        /* argv[0] as given */
static char s_program_path[1024];   /* "" when argv[0] does not lead to a file */
static int s_program_looked_up;

static const char *last_separator(const char *path) {
    const char *last = NULL;
    for (const char *p = path; *p; ++p)
        if (*p == '/' || *p == '\\') last = p;
    return last;
}

/* The folder part of `path` with its separator, "" when it has none. */
static int folder_of(const char *path, char *out, size_t max_len) {
    const char *last = last_separator(path);
    const size_t n = last ? (size_t)(last - path) + 1 : 0;
    if (!n || n >= max_len) return 0;
    memcpy(out, path, n);
    out[n] = '\0';
    return 1;
}

static const char *start_dir(void) {
    if (!s_start_dir[0]) {
        char cwd[1000];
        if (snesrecomp_getcwd(cwd, sizeof(cwd)) && cwd[0]) {
            const char tail = cwd[strlen(cwd) - 1];
            snprintf(s_start_dir, sizeof(s_start_dir), "%s%s", cwd, tail == '/' || tail == '\\' ? "" : "/");
        }
    }
    return s_start_dir;
}

static int is_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

void snesrecomp_set_program_path(const char *program) {
    s_program_path[0] = '\0';
    s_program_looked_up = 0;
    if (!program || snprintf(s_program, sizeof(s_program), "%s", program) >= (int)sizeof(s_program))
        s_program[0] = '\0';
    (void)start_dir();
}

/* `path` as it stood when the program was started; `out` is absolute. */
static int from_start_dir(const char *path, char *out, size_t max_len) {
    /* Absolute as given: "/x", a drive "C:x" or a console's device "sdmc:/x". */
    const char *colon = strchr(path, ':'), *slash = last_separator(path);
    const int absolute = path[0] == '/' || path[0] == '\\' || (colon && slash && colon < slash);
    return snprintf(out, max_len, "%s%s", absolute ? "" : start_dir(), path) < (int)max_len;
}

/* The file argv[0] names, "" when it leads to none. Looked up once: a bare
 * name probes a file per PATH entry. */
static const char *started_program(void) {
    if (s_program_looked_up) return s_program_path;
    s_program_looked_up = 1;
    if (!s_program[0]) return s_program_path;
    char path[1024];
    if (!last_separator(s_program)) {
        /* A bare name: found through PATH, or in the start folder. */
#ifdef _WIN32
        const char separator = ';';
#else
        const char separator = ':';
#endif
        for (const char *at = getenv("PATH"); at && *at;) {
            const char *end = strchr(at, separator);
            const size_t n = end ? (size_t)(end - at) : strlen(at);
            char entry[1024];
            if (n && n < sizeof(entry) &&
                snprintf(entry, sizeof(entry), "%.*s/%s", (int)n, at, s_program) < (int)sizeof(entry) &&
                from_start_dir(entry, path, sizeof(path)) && is_file(path)) {
                snprintf(s_program_path, sizeof(s_program_path), "%s", path);
                return s_program_path;
            }
            at = end ? end + 1 : NULL;
        }
    }
    if (from_start_dir(s_program, path, sizeof(path)) && is_file(path))
        snprintf(s_program_path, sizeof(s_program_path), "%s", path);
    return s_program_path;
}

/* Full path of the running executable: the OS's answer, else the path it was
 * started by. Returns 1 on success. */
static int get_exe_path(char *out, size_t max_len, int user_visible) {
    if (query_exe_path(out, max_len, user_visible)) return 1;
    const char *started = started_program();
    return started[0] && snprintf(out, max_len, "%s", started) < (int)max_len;
}

/* --data-dir: absolute, with a trailing separator; empty when unset. */
static char s_data_dir[1024];

/* Directory containing the executable, with trailing separator. When neither
 * the OS nor argv[0] tells where the executable is, the folder the program
 * was started in; "./" when even that cannot be read. */
static void get_program_dir(char *out, size_t max_len) {
#ifdef __ANDROID__
    /* Android's executable is app_process, not the game library. The activity
     * supplies its private writable directory before entering SDL_main. */
    const char *storage = getenv("SNESRECOMP_DATA_DIR");
    if (storage && storage[0] == '/') {
        snprintf(out, max_len, "%s/", storage);
        return;
    }
#endif
    char exe_path[1024];
    if (get_exe_path(exe_path, sizeof(exe_path), 1) && folder_of(exe_path, out, max_len)) return;
    const char *start = start_dir();
    snprintf(out, max_len, "%s", start[0] && strlen(start) < max_len ? start : "./");
}

/* The folder the player's files belong to: --data-dir when a launcher named
 * one, otherwise the executable's. */
static void get_exe_dir(char *out, size_t max_len) {
    if (s_data_dir[0]) snprintf(out, max_len, "%s", s_data_dir);
    else get_program_dir(out, max_len);
}

/* Create every missing folder in `path`; the caller probes the last one. */
static void make_dirs(const char *path) {
    char buf[1024];
    if (snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf)) return;
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/' && *p != '\\') continue;
        if (p[-1] == ':' || p[-1] == '/' || p[-1] == '\\') continue;
        const char c = *p;
        *p = '\0';
        (void)snesrecomp_mkdir(buf);
        *p = c;
    }
    (void)snesrecomp_mkdir(buf);
}

static int dir_is_writable(const char *dir);

int snesrecomp_set_data_dir(const char *dir) {
    if (!dir) {
        s_data_dir[0] = '\0';
        return 1;
    }
    char abs[1024], with_sep[sizeof(s_data_dir)];
    if (!snesrecomp_abspath(dir, abs, sizeof(abs))) return 0;
    make_dirs(abs);
    const char last = abs[strlen(abs) - 1];
#ifdef _WIN32
    const char *sep = last == '/' || last == '\\' ? "" : "\\";
#else
    const char *sep = last == '/' ? "" : "/";
#endif
    if (snprintf(with_sep, sizeof(with_sep), "%s%s", abs, sep) >= (int)sizeof(with_sep)) return 0;
    if (!dir_is_writable(with_sep)) return 0;
    memcpy(s_data_dir, with_sep, sizeof(s_data_dir));
    return 1;
}

const char *snesrecomp_data_dir(void) { return s_data_dir[0] ? s_data_dir : NULL; }

/* The executable's WRITABLE folder, with trailing separator: its directory
 * (or --data-dir), or <dir>/<SNESRECOMP_TITLE_DATA_DIR>/ when the title's metadata names a
 * data_dir (title.json). Two executables built from one repository can then
 * sit in one folder without sharing config.ini, keybinds.ini, rom.cfg,
 * saves/ or their mod catalog and its state. Created on first use. Returns 0
 * when the executable directory cannot be determined, or the data_dir folder
 * cannot be made or is not a folder (a file of that name, a path too long):
 * a data_dir title then has no writable folder, never the base folder. */
static int get_writable_dir(char *out, size_t max_len) {
    get_exe_dir(out, max_len);
    if (out[0] == '.' && (out[1] == '/' || out[1] == '\\' || out[1] == '\0'))
        return 0;
#if defined(SNESRECOMP_TITLE_DATA_DIR)
    size_t n = strlen(out);
    if (snprintf(out + n, max_len - n, "%s", SNESRECOMP_TITLE_DATA_DIR) >= (int)(max_len - n))
        return 0;
    (void)snesrecomp_mkdir(out);   /* exists already, or the check below fails */
    if (!snesrecomp_is_dir(out)) return 0;
    n = strlen(out);
    if (n + 1 >= max_len) return 0;
    out[n] = '/';
    out[n + 1] = '\0';
#endif
    return 1;
}

int snesrecomp_settings_anchor(const char *program_path, const char *leaf, char *out, size_t max_len) {
    if (!out || max_len == 0) return 0;
    out[0] = '\0';
#if defined(SNESRECOMP_TITLE_DATA_DIR)
    (void)program_path;
    return snesrecomp_exe_dir_path(leaf, out, max_len);
#else
    if (s_data_dir[0]) return snesrecomp_exe_dir_path(leaf, out, max_len);
    if (!program_path) return 0;
    return snprintf(out, max_len, "%s", program_path) < (int)max_len;
#endif
}

int snesrecomp_writable_dir_target(char *out, size_t max_len) {
    if (!out || max_len == 0) return 0;
    get_exe_dir(out, max_len);
#if defined(SNESRECOMP_TITLE_DATA_DIR)
    size_t n = strlen(out);
    if (snprintf(out + n, max_len - n, "%s", SNESRECOMP_TITLE_DATA_DIR) >= (int)(max_len - n))
        return 0;
#endif
    return 1;
}

int snesrecomp_abspath(const char *path, char *out, size_t max_len) {
    if (!path || !*path || !out || max_len == 0) return 0;
#if SNESRECOMP_SDL_CONSOLE
    /* Device paths use a mount name followed by a colon. Vita also
     * accepts ux0:data/... without a slash after the colon. */
    const char *colon = strchr(path, ':');
    const char *sep = strpbrk(path, "/\\");
    if (path[0] == '/' || (colon && colon != path && (!sep || colon < sep))) {
        if (strlen(path) >= max_len) return 0;
        memcpy(out, path, strlen(path) + 1);
        return 1;
    }
    char cwd[1024];
    if (!snesrecomp_getcwd(cwd, sizeof(cwd))) return 0;
#ifdef NXDK
    int written = snprintf(out, max_len, "%s\\%s", cwd, path);
#else
    int written = snprintf(out, max_len, "%s/%s", cwd, path);
#endif
    return written >= 0 && (size_t)written < max_len;
#elif defined(_WIN32)
    char tmp[1024];
    if (!_fullpath(tmp, path, sizeof(tmp))) return 0;
    if (strlen(tmp) >= max_len) return 0;
    strcpy(out, tmp);
    return 1;
#else
    if (path[0] == '/') {
        if (strlen(path) >= max_len) return 0;
        strcpy(out, path);
        return 1;
    }
    char cwd[1024];
    if (!snesrecomp_getcwd(cwd, sizeof(cwd))) return 0;
    if (snprintf(out, max_len, "%s/%s", cwd, path) >= (int)max_len) return 0;
    return 1;
#endif
}

int snesrecomp_exe_path(char *out, size_t max_len) {
    if (!out || max_len == 0) return 0;
    out[0] = '\0';
    return get_exe_path(out, max_len, 1);
}

int snesrecomp_exe_basename(char *out, size_t max_len) {
    char exe_path[1024];
    if (!out || max_len == 0) return 0;
    out[0] = '\0';
    if (!get_exe_path(exe_path, sizeof(exe_path), 1)) return 0;

    const char *base = exe_path;
    for (const char *p = exe_path; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    if (!*base) return 0;

    size_t len = strlen(base);
    /* Strip a trailing ".exe" so the same name serves the CMake target on
     * every platform. Case-insensitive: Windows does not promise the case. */
    if (len > 4) {
        const char *ext = base + len - 4;
        if ((ext[0] == '.') &&
            (ext[1] == 'e' || ext[1] == 'E') &&
            (ext[2] == 'x' || ext[2] == 'X') &&
            (ext[3] == 'e' || ext[3] == 'E'))
            len -= 4;
    }
    if (len >= max_len) return 0;
    memcpy(out, base, len);
    out[len] = '\0';
    return 1;
}

int snesrecomp_install_dir_path(const char *leaf, char *out, size_t max_len) {
#ifdef __ANDROID__
    char dir[1024];
    if (!leaf || !out || !max_len) return 0;
    get_program_dir(dir, sizeof(dir));
    return snprintf(out, max_len, "%s%s", dir, leaf) < (int)max_len;
#else
    char executable[1024], folder[1024];
    if (!leaf || !out || !max_len) return 0;
    if (!get_exe_path(executable, sizeof(executable), 0) || !folder_of(executable, folder, sizeof(folder)))
        snprintf(folder, sizeof(folder), "%s", start_dir());
    return folder[0] && snprintf(out, max_len, "%s%s", folder, leaf) < (int)max_len;
#endif
}

int snesrecomp_shipped_path(const char *leaf, char *out, size_t max_len) {
    if (!leaf || !out || max_len == 0) return 0;
#if defined(SNESRECOMP_TITLE_DATA_DIR)
    char staged[1024];
    if (snprintf(staged, sizeof(staged), "%s/%s", SNESRECOMP_TITLE_DATA_DIR, leaf) >= (int)sizeof(staged))
        return 0;
#else
    const char *staged = leaf;
#endif
    char dir[1024];
    get_program_dir(dir, sizeof(dir));
    if (snprintf(out, max_len, "%s%s", dir, staged) < (int)max_len &&
        (is_file(out) || snesrecomp_is_dir(out)))
        return 1;
    return snesrecomp_install_dir_path(staged, out, max_len) && (is_file(out) || snesrecomp_is_dir(out));
}

int snesrecomp_exe_dir_path(const char *leaf, char *out, size_t max_len) {
    if (!leaf || !out || max_len == 0) return 0;
    char dir[1024];
    if (!get_writable_dir(dir, sizeof(dir))) return 0;
    if (snprintf(out, max_len, "%s%s", dir, leaf) >= (int)max_len) return 0;
    return 1;
}

/* Probe by creating a file: access(W_OK) is unreliable on Windows and inside
 * sandboxed mounts. */
static int dir_is_writable(const char *dir) {
    char probe[1024];
    if (snprintf(probe, sizeof(probe), "%s.snesrecomp_write_probe",
                 dir) >= (int)sizeof(probe))
        return 0;
    FILE *f = fopen(probe, "wb");
    if (!f) return 0;
    fclose(f);
    remove(probe);
    return 1;
}

int snesrecomp_anchor_to_exe_dir(void) {
    char dir[1024];
    if (!get_writable_dir(dir, sizeof(dir))) return 0;
    if (!dir_is_writable(dir)) {
        fprintf(stderr,
                "[Launcher] %s '%s' is not writable; "
                "config and saves stay in the current directory.\n",
                s_data_dir[0] ? "Data directory" : "Executable directory", dir);
        return 0;
    }
    if (snesrecomp_chdir(dir) != 0) {
        fprintf(stderr, "[Launcher] Could not change directory to '%s'.\n", dir);
        return 0;
    }
    fprintf(stderr, "[Launcher] Config/saves anchored to '%s'.\n", dir);
    return 1;
}

#if defined(SNESRECOMP_TITLE_DATA_DIR)
/* Is the working directory the executable's own folder, the one it shares
 * with other executables? Compared as folders, not as spellings. */
static int in_shared_dir(void) {
    char dir[1024];
    get_exe_dir(dir, sizeof(dir));
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION info[2];
    const char *names[2] = {dir, "."};
    for (int i = 0; i < 2; ++i) {
        HANDLE h = CreateFileA(names[i], 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h == INVALID_HANDLE_VALUE) return 0;
        BOOL ok = GetFileInformationByHandle(h, &info[i]);
        CloseHandle(h);
        if (!ok) return 0;
    }
    return info[0].dwVolumeSerialNumber == info[1].dwVolumeSerialNumber &&
           info[0].nFileIndexHigh == info[1].nFileIndexHigh &&
           info[0].nFileIndexLow == info[1].nFileIndexLow;
#else
    struct stat own, here;
    return stat(dir, &own) == 0 && stat(".", &here) == 0 &&
           own.st_dev == here.st_dev && own.st_ino == here.st_ino;
#endif
}
#endif

int snesrecomp_enter_writable_dir(const char *title, int explicit_config,
                                  char *reason, size_t reason_cap) {
    if (reason && reason_cap) reason[0] = '\0';
    if (s_data_dir[0]) {
        /* --data-dir: everything this run writes lands there, even beside an
         * explicit --config. Never the install folder: a launcher that
         * replaces it on update would delete what the player made. */
        if (snesrecomp_anchor_to_exe_dir()) return 1;
        if (reason && reason_cap)
            snprintf(reason, reason_cap, "--data-dir: the folder\n%s\ncannot be used for %s.", s_data_dir,
                     title && title[0] ? title : "this game");
        return -1;
    }
#if defined(SNESRECOMP_TITLE_DATA_DIR)
    if (explicit_config && !in_shared_dir()) return 0;
    if (snesrecomp_anchor_to_exe_dir()) return 1;
    char where[1024];
    if (!snesrecomp_writable_dir_target(where, sizeof(where)))
        snprintf(where, sizeof(where), "%s (beside the executable)", SNESRECOMP_TITLE_DATA_DIR);
    if (reason && reason_cap)
        snprintf(reason, reason_cap,
                 "%s keeps its settings and saves in the folder\n%s\n\nThat folder cannot be "
                 "created or written (a file of that name, a path too long, or no permission). "
                 "Move the game to a folder you can write to.",
                 title && title[0] ? title : "This game", where);
    return -1;
#else
    (void)title;
    return explicit_config ? 0 : snesrecomp_anchor_to_exe_dir();
#endif
}

/* Up to three folders up from the working directory, enter the first that
 * holds a config.ini. */
static void find_config_ini_above(void) {
    char buf[4096];
    if (!snesrecomp_getcwd(buf, sizeof(buf) - 32)) return;
    size_t pos = strlen(buf);
    for (int step = 0; pos != 0 && step < 3; step++) {
        memcpy(buf + pos, "/config.ini", 12);
        if (is_file(buf)) {
            buf[pos] = 0;
            if (step != 0) {
                printf("Found config.ini in %s\n", buf);
                int err = snesrecomp_chdir(buf);
                (void)err;
            }
            return;
        }
        pos--;
        while (pos != 0 && buf[pos] != '/' && buf[pos] != '\\') pos--;
    }
}

static int write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    fputs(text, f);
    fclose(f);
    return 1;
}

/* --data-dir, first run: start from a file the install ships (the port's own
 * config.ini, keybinds.ini). A file already in the data folder is the
 * player's and stays. */
static void seed_from_install(const char *leaf) {
    char from[1024], to[1024], chunk[8192];
    if (!s_data_dir[0] || !snesrecomp_shipped_path(leaf, from, sizeof(from)) ||
        !snesrecomp_exe_dir_path(leaf, to, sizeof(to)) || is_file(to))
        return;
    FILE *in = fopen(from, "rb");
    if (!in) return;
    FILE *out = fopen(to, "wb");
    int ok = out != NULL;
    for (size_t n; ok && (n = fread(chunk, 1, sizeof(chunk), in)) > 0;) ok = fwrite(chunk, 1, n, out) == n;
    ok = ok && !ferror(in);
    fclose(in);
    if (out && fclose(out) != 0) ok = 0;
    if (ok) {
        printf("[%s] Copied the shipped file into the data folder\n", leaf);
        return;
    }
    if (out) (void)remove(to); /* half a file is worse than the engine's defaults */
    fprintf(stderr, "[%s] could not copy the shipped file into the data folder\n", leaf);
}

/* First launch: a working config.ini where the run looks for it. */
static void seed_config_ini(const char *program_path, const char *text) {
    if (is_file("config.ini")) return;
    /* Prefer the anchored working directory: it is the .AppImage's folder (or
     * the executable's), while one derived from argv[0] would be inside the
     * read-only AppImage mount, where the write silently fails. */
    if (write_text("config.ini", text)) {
        printf("[config.ini] Generated config.ini in the anchored directory\n");
        return;
    }
    /* Not anchored (read-only install): beside the executable instead. With a
     * data_dir that is <data_dir>/config.ini, or nothing. */
    char anchor[1024], folder[1024], path[1100];
    if (!snesrecomp_settings_anchor(program_path, "config.ini", anchor, sizeof(anchor)) ||
        !folder_of(anchor, folder, sizeof(folder)))
        return;
    snprintf(path, sizeof(path), "%sconfig.ini", folder);
    if (!write_text(path, text)) {
        fprintf(stderr, "Warning: could not write default config.ini to %s\n", path);
        return;
    }
    printf("[config.ini] Generated %s\n", path);
    if (snesrecomp_chdir(folder) != 0) fprintf(stderr, "Warning: could not chdir to %s\n", folder);
}

int snesrecomp_start_in_writable_dir(const char *title, const char *program_path, int explicit_config,
                                     const char *default_config, char *reason, size_t reason_cap) {
    const int entered = snesrecomp_enter_writable_dir(title, explicit_config, reason, reason_cap);
    if (entered < 0) return entered;
    seed_from_install("keybinds.ini");
    if (explicit_config) return entered;
    seed_from_install("config.ini");
    /* Read-only install: the historical walk-up, so a copy in an unwritable
     * folder still finds a config. */
    if (!entered) find_config_ini_above();
    seed_config_ini(program_path, default_config ? default_config : "");
    return entered;
}

int snesrecomp_leave_shared_dir(void) {
#if defined(SNESRECOMP_TITLE_DATA_DIR)
    if (!in_shared_dir() || snesrecomp_anchor_to_exe_dir()) return 1;
    char dir[1024];
#ifdef _WIN32
    DWORD n = GetTempPathA(sizeof(dir), dir);
    if (!n || n >= sizeof(dir)) return 0;
#else
    const char *temp = getenv("TMPDIR");
    if (snprintf(dir, sizeof(dir), "%s/", temp && temp[0] ? temp : "/tmp") >= (int)sizeof(dir)) return 0;
#endif
    size_t at = strlen(dir);
    if (snprintf(dir + at, sizeof(dir) - at, "%s", SNESRECOMP_TITLE_DATA_DIR) >= (int)(sizeof(dir) - at))
        return 0;
    (void)snesrecomp_mkdir(dir);
    return snesrecomp_is_dir(dir) && snesrecomp_chdir(dir) == 0;
#else
    return 1;
#endif
}
