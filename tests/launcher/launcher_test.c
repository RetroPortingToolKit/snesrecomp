/* Focused regression test for launcher resolution and SMC header stripping. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define getcwd _getcwd
#define chdir _chdir
#define rmdir _rmdir
#else
#include <unistd.h>
#endif

#include "crc32.h"
#include "launcher.h"
#include "launcher_cache.h"
#include "host_paths.h"
#include "sha256.h"

static void fail(const char *message) {
    fprintf(stderr, "launcher_test: FAIL: %s\n", message);
    exit(1);
}

static void write_headered_rom(const char *path,
                               const uint8_t *payload, size_t payload_size) {
    FILE *f = fopen(path, "wb");
    if (!f) fail("could not create test ROM");
    uint8_t header[512] = {0};
    if (fwrite(header, 1, sizeof(header), f) != sizeof(header) ||
        fwrite(payload, 1, payload_size, f) != payload_size) {
        fclose(f);
        fail("could not write test ROM");
    }
    fclose(f);
}

static void write_text_file(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f || fputs(text, f) < 0 || fclose(f) != 0) fail("could not write a test file");
}

static void read_text_file(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    out[f ? fread(out, 1, cap - 1, f) : 0] = '\0';
    if (f) fclose(f);
}

static int starts_with(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static int file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

/* --data-dir: rom.cfg and the cwd anchor move to the launcher's folder; the
 * install path does not. `rom_path` is a file beside the executable. */
static void check_data_dir(const char *rom_path, const char *exe_cfg_path) {
    char exe_dir[1024], install_cfg[1024], data_parent[1100], data[1200];
    char cfg[1024], cached[1024], cwd[1024], blocked[1100];
    if (!snesrecomp_exe_dir_path("", exe_dir, sizeof(exe_dir)) ||
        !snesrecomp_install_dir_path("rom.cfg", install_cfg, sizeof(install_cfg)))
        fail("could not resolve the executable directory");
    snprintf(data_parent, sizeof(data_parent), "%slauncher_test_data", exe_dir);
    snprintf(data, sizeof(data), "%s/nested", data_parent);

    /* Created when missing, made absolute, ends in a separator. */
    if (!snesrecomp_set_data_dir(data) || !snesrecomp_data_dir())
        fail("--data-dir refused a folder it could create");
    const char *dir = snesrecomp_data_dir();
    const char last = dir[strlen(dir) - 1];
    if (!strstr(dir, "launcher_test_data") || (last != '/' && last != '\\'))
        fail("the data folder is not absolute with a trailing separator");

    if (!snesrecomp_exe_dir_path("rom.cfg", cfg, sizeof(cfg)) || !starts_with(cfg, dir))
        fail("rom.cfg did not move to the data folder");
    char install_now[1024];
    if (!snesrecomp_install_dir_path("rom.cfg", install_now, sizeof(install_now)) ||
        strcmp(install_now, install_cfg) != 0)
        fail("the install path moved with --data-dir");

    remove(exe_cfg_path);
    if (!snesrecomp_rom_cache_write(rom_path) ||
        !file_exists(cfg) || file_exists(exe_cfg_path))
        fail("rom.cfg was not written to the data folder only");
    if (!snesrecomp_rom_cache_read(cached, sizeof(cached)) || strcmp(cached, rom_path) != 0)
        fail("rom.cfg in the data folder did not round-trip");

    char before[1024];
    if (!getcwd(before, sizeof(before))) fail("getcwd");
    /* getcwd has no trailing separator; the data folder does. */
    if (!snesrecomp_anchor_to_exe_dir() || !getcwd(cwd, sizeof(cwd)) ||
        strlen(cwd) + 1 != strlen(dir) || strncmp(cwd, dir, strlen(cwd)) != 0)
        fail("the cwd anchor did not move to the data folder");
    if (chdir(before) != 0) fail("chdir back");
    if (!snesrecomp_settings_anchor("elsewhere/game", "keybinds.ini", cached, sizeof(cached)) ||
        !starts_with(cached, dir))
        fail("keybinds.ini did not move to the data folder");

    /* First run: the shipped config.ini is the start, even with the caller in
     * another folder; the player's edit then stays. A file the install does
     * not ship is not made up. */
    char shipped[1024], own[1024], keys[1024], reason[1400], text[64] = "";
    if (!snesrecomp_install_dir_path("config.ini", shipped, sizeof(shipped)) || file_exists(shipped) ||
        !snesrecomp_exe_dir_path("config.ini", own, sizeof(own)) ||
        !snesrecomp_exe_dir_path("keybinds.ini", keys, sizeof(keys)))
        fail("the config paths, or a config.ini beside the test");
    write_text_file(shipped, "shipped");
    if (snesrecomp_start_in_writable_dir("Test", "launcher_test", 0, "default", reason, sizeof(reason)) != 1)
        fail("the run did not start in the data folder");
    read_text_file(own, text, sizeof(text));
    if (strcmp(text, "shipped") != 0) fail("the shipped config.ini was not the first run's");
    write_text_file(own, "player");
    if (chdir(before) != 0 ||
        snesrecomp_start_in_writable_dir("Test", "launcher_test", 1, "default", reason, sizeof(reason)) != 1 ||
        !getcwd(cwd, sizeof(cwd)) || strncmp(cwd, dir, strlen(cwd)) != 0)
        fail("--config with --data-dir did not start in the data folder");
    read_text_file(own, text, sizeof(text));
    if (strcmp(text, "player") != 0) fail("the player's config.ini was replaced");
    if (file_exists(keys)) fail("a keybinds.ini the install does not ship was made up");
    remove(own);
    remove(shipped);
    if (chdir(before) != 0) fail("chdir back");

    /* A folder that cannot exist (its parent is a file) is refused, and the
     * folder already set stays. */
    snprintf(blocked, sizeof(blocked), "%s/sub", rom_path);
    if (snesrecomp_set_data_dir(blocked))
        fail("--data-dir accepted a folder under a file");
    if (!snesrecomp_data_dir() || strcmp(snesrecomp_data_dir(), dir) != 0)
        fail("a refused --data-dir replaced the folder already set");

    remove(cfg);
    if (rmdir(data) != 0 || rmdir(data_parent) != 0)
        fail("could not remove the data folder (something else was written there)");

    /* Cleared, everything is beside the executable again. */
    snesrecomp_set_data_dir(NULL);
    if (snesrecomp_data_dir() ||
        !snesrecomp_exe_dir_path("rom.cfg", cfg, sizeof(cfg)) || strcmp(cfg, exe_cfg_path) != 0)
        fail("clearing --data-dir did not restore the executable folder");
}

int main(void) {
    uint8_t payload[1024];
    for (size_t i = 0; i < sizeof(payload); i++)
        payload[i] = (uint8_t)(i * 37u + 11u);

    char rom_path[1024];
    char cfg_path[1024];
    if (!snesrecomp_exe_dir_path("launcher_test_rom.bin",
                                 rom_path, sizeof(rom_path)) ||
        !snesrecomp_exe_dir_path("rom.cfg", cfg_path, sizeof(cfg_path)))
        fail("could not resolve executable directory");
    write_headered_rom(rom_path, payload, sizeof(payload));

    char *argv[] = {"launcher_test", rom_path, NULL};
    char resolved[1024];
    uint32_t crc = crc32_compute(payload, sizeof(payload));
    if (!snesrecomp_launcher_resolve_rom(
            2, argv, resolved, sizeof(resolved), crc))
        fail("CRC32 resolver rejected a headered ROM");
    if (strcmp(resolved, rom_path) != 0)
        fail("CRC32 resolver changed the absolute ROM path");

    char cached[1024];
    if (!snesrecomp_rom_cache_read(cached, sizeof(cached)) ||
        strcmp(cached, rom_path) != 0)
        fail("resolver did not persist the selected ROM");

    if (!snesrecomp_rom_cache_write("cache-roundtrip.sfc") ||
        !snesrecomp_rom_cache_read(cached, sizeof(cached)) ||
        strcmp(cached, "cache-roundtrip.sfc") != 0)
        fail("ROM cache API did not round-trip");

    uint8_t sha[32];
    sha256_compute(payload, sizeof(payload), sha);
    if (!snesrecomp_launcher_resolve_rom_sha256(
            2, argv, resolved, sizeof(resolved), sha))
        fail("SHA-256 resolver rejected a headered ROM");

    uint8_t hashes[1][32];
    memcpy(hashes[0], sha, sizeof(sha));
    if (!snesrecomp_launcher_resolve_rom_sha256_multi(
            2, argv, resolved, sizeof(resolved), hashes, 1))
        fail("multi-hash resolver rejected a known headered ROM");

    if (snesrecomp_launcher_resolve_rom(
            2, argv, resolved, 0, crc) != 0)
        fail("zero-size output buffer was accepted");
    if (snesrecomp_rom_cache_read(cached, 0) != 0)
        fail("zero-size cache output buffer was accepted");
    if (snesrecomp_rom_cache_write("") != 0)
        fail("empty ROM cache path was accepted");

    check_data_dir(rom_path, cfg_path);

    remove(rom_path);
    remove(cfg_path);
    puts("launcher_test: PASS");
    return 0;
}
