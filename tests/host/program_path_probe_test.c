/* What naming the executable costs at boot (host_paths.c): nothing is opened
 * where the OS can name it, whatever argv[0] is; elsewhere argv[0] is looked
 * up when first needed, and once. Includes the source to count its fopen
 * calls. Built by tests/v2/test_data_dir.py, also with SNESRECOMP_NO_EXE_QUERY.
 *
 *   program_path_probe_test <argv[0] to record> */
#include <stdio.h>
static unsigned opened;
static FILE *counted_fopen(const char *path, const char *mode) { ++opened; return fopen(path, mode); }
#define fopen counted_fopen
#include "host_paths.c"

int main(int argc, char **argv) {
    char path[1024];
    if (argc != 2) return 2;
    snesrecomp_set_program_path(argv[1]);
    printf("recorded %u\n", opened);
    for (int i = 0; i < 2; ++i) {
        const int found = snesrecomp_exe_path(path, sizeof(path));
        (void)snesrecomp_install_dir_path("assets", path, sizeof(path));
        (void)snesrecomp_exe_dir_path("config.ini", path, sizeof(path));
        printf("asked %u found %d\n", opened, found);
    }
    return 0;
}
