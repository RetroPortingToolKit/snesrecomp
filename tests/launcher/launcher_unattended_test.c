/* A start with no ROM on the command line and none remembered: the picker
 * opens when someone is there to use it, and an unattended start fails at once
 * without one (runner/src/launcher.c, SnesRomIdentityPolicy.non_interactive).
 * The verdict comes from the host's own rule for the parsed command line
 * (desktop/host_rom_sequence.h SnesHostUnattended), so "game --paused" is
 * followed from its arguments to the picker. The picker is a stand-in.
 * Built by tests/v2/test_launcher_unattended.py.
 *
 *   launcher_unattended_test <game arguments...>
 *   launcher_unattended_test refuse <crc | sha | identity> <unattended: 0 | 1>
 * refuse: the remembered ROM is the wrong one. Someone there gets the reason
 * in a box and then the picker; an unattended start gets neither, whichever
 * entry point the port uses. */
#include <stdio.h>
#include <string.h>

#include "desktop/host_rom_sequence.h"
#include "host_notice.h"
#include "host_paths.h"
#include "launcher.h"
#include "launcher_cache.h"

void tier2_capture_configure(int exposed, int config_enabled, int launch_enabled) {
    (void)exposed; (void)config_enabled; (void)launch_enabled;
}

/* The feature groups are not under test. */
void snes_mod_group_set_reference_loader(void (*load)(void), const uint8_t sha256[32]) { (void)load; (void)sha256; }
bool snes_mod_group_set_reference_image(const uint8_t *rom, size_t size) { (void)rom; (void)size; return false; }
void host_report_breadcrumb(const char *fmt, ...) { (void)fmt; }
uint8 *ReadWholeFile(const char *name, size_t *length) { (void)name; (void)length; return NULL; }

static int pickers;
/* The player closes the picker. */
int snesrecomp_pick_rom_file(char *path, size_t capacity) {
    ++pickers;
    if (capacity) path[0] = 0;
    return 0;
}

static int boxes;
static void box(const char *title, const char *text) { ++boxes; (void)title; (void)text; }

static int refuse(const char *form, bool unattended, char *program) {
    char rom[1024], path[1024];
    if (!snesrecomp_exe_dir_path("wrong.sfc", rom, sizeof(rom))) return 2;
    FILE *f = fopen(rom, "wb");
    if (!f) return 2;
    for (int i = 0; i < 1024; ++i) fputc(i, f);
    fclose(f);
    if (!snesrecomp_rom_cache_write(rom)) return 2;
    snesrecomp_notice_configure(unattended, box);
    char *line[] = {program, NULL};
    const uint8_t digest[32] = {1};
    const SnesRomIdentityPolicy policy = {
        .required_sha256_hex = "0100000000000000000000000000000000000000000000000000000000000000",
        .subject = "Fixture", .non_interactive = unattended,
    };
    const int resolved =
        !strcmp(form, "crc") ? snesrecomp_launcher_resolve_rom(1, line, path, sizeof(path), 0x12345678u)
        : !strcmp(form, "sha") ? snesrecomp_launcher_resolve_rom_sha256(1, line, path, sizeof(path), digest)
        : snesrecomp_launcher_resolve_rom_identity(1, line, path, sizeof(path), &policy);
    printf("resolved %d boxes %d pickers %d\n", resolved, boxes, pickers);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "refuse")) return refuse(argv[2], argv[3][0] == '1', argv[0]);
    SnesrecompHostArgs args;
    if (!snesrecomp_host_args_parse(&argc, &argv, &args)) return 2;
    /* The sequence's other half is host_rom_sequence_test.c's. */
    (void)SnesHostPrepareCartridge; (void)SnesHostPatchChoice;
    const SnesRomIdentityPolicy policy = {
        .required_sha256_hex = "0000000000000000000000000000000000000000000000000000000000000000",
        .subject = "Fixture", .non_interactive = SnesHostUnattended(&args, NULL, NULL, NULL, NULL),
    };
    char path[1024];
    char *line[] = {argv[0], NULL};
    const int resolved = snesrecomp_launcher_resolve_rom_identity(1, line, path, sizeof(path), &policy);
    printf("resolved %d pickers %d\n", resolved, pickers);
    return 0;
}
