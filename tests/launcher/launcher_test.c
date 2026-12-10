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
    char exe_dir[1024], install_cfg[1024], data_parent[1024], data[1024];
    char cfg[1024], cached[1024], cwd[1024], blocked[1100];
    if (!snesrecomp_exe_dir_path("", exe_dir, sizeof(exe_dir)) ||
        !snesrecomp_install_dir_path("rom.cfg", install_cfg, sizeof(install_cfg)))
        fail("could not resolve the executable directory");
    if (snprintf(data_parent, sizeof(data_parent), "%slauncher_test_data", exe_dir) >= (int)sizeof(data_parent))
        fail("data directory path too long");
    if (snprintf(data, sizeof(data), "%s/nested", data_parent) >= (int)sizeof(data))
        fail("nested data directory path too long");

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

    /* A named ROM that cannot be opened fails instead of "continuing anyway",
     * and is not cached: an external launcher passing a stale path must get a
     * failed exit, and the next plain launch must not inherit the bad path. */
    char missing_path[1024];
    if (!snesrecomp_exe_dir_path("launcher_test_missing.sfc",
                                 missing_path, sizeof(missing_path)))
        fail("could not resolve the missing-ROM path");
    remove(missing_path);
    if (!snesrecomp_rom_cache_write(rom_path))
        fail("could not seed the ROM cache");
    char *missing_argv[] = {"launcher_test", missing_path, NULL};
    if (snesrecomp_launcher_resolve_rom_identity(
            2, missing_argv, resolved, sizeof(resolved), NULL) != 0)
        fail("identity resolver accepted a named ROM that does not exist");
    if (snesrecomp_launcher_resolve_rom(
            2, missing_argv, resolved, sizeof(resolved), crc) != 0)
        fail("CRC32 resolver accepted a named ROM that does not exist");
    if (snesrecomp_launcher_resolve_rom_sha256_multi(
            2, missing_argv, resolved, sizeof(resolved), hashes, 1) != 0)
        fail("multi-hash resolver accepted a named ROM that does not exist");
    if (!snesrecomp_rom_cache_read(cached, sizeof(cached)) ||
        strcmp(cached, rom_path) != 0)
        fail("a missing named ROM replaced the cached ROM path");

    /* Unattended runs never reach a dialog. Without this switch the two
     * calls below would open the native file picker and wait forever. */
    snesrecomp_launcher_set_interactive(0);
    char *bare_argv[] = {"launcher_test", NULL};
    if (!snesrecomp_rom_cache_write(missing_path))
        fail("could not seed a stale ROM cache");
    if (snesrecomp_launcher_resolve_rom_identity(
            1, bare_argv, resolved, sizeof(resolved), NULL) != 0)
        fail("non-interactive resolver accepted a stale cached ROM");
    remove(cfg_path);
    if (snesrecomp_launcher_resolve_rom_identity(
            1, bare_argv, resolved, sizeof(resolved), NULL) != 0)
        fail("non-interactive resolver invented a ROM with none available");
    /* The cached ROM still resolves without a dialog. */
    if (!snesrecomp_rom_cache_write(rom_path) ||
        !snesrecomp_launcher_resolve_rom_identity(
            1, bare_argv, resolved, sizeof(resolved), NULL) ||
        strcmp(resolved, rom_path) != 0)
        fail("non-interactive resolver refused a readable cached ROM");
    snesrecomp_launcher_set_interactive(1);

    check_data_dir(rom_path, cfg_path);

    remove(rom_path);
    remove(cfg_path);
    puts("launcher_test: PASS");
    return 0;
}
