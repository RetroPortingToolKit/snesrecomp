/* Fixed content (runner/src/fixed_content.c) on a synthetic image and patch
 * written by tests/v2/test_fixed_content.py: the pinned patch builds the
 * pinned image in memory; a missing, truncated, different or non-patch file
 * and a patch that builds another image are refused with the reason; the
 * remembered path lives in the executable's writable folder (data_dir). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fixed_content.h"
#include "host_paths.h"
#include "sha256.h"

static int fails;
static void check(int ok, const char *what) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); ++fails; }
}

static unsigned char *slurp(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *data = malloc((size_t)n + 1);
    *size = fread(data, 1, (size_t)n, f);
    fclose(f);
    return data;
}

/* argv: dir patch_size patch_sha image_sha */
int main(int argc, char **argv) {
    if (argc != 5) return 2;
    const char *dir = argv[1];
    char path[1024], rom_path[1024];
    snprintf(rom_path, sizeof(rom_path), "%s/stock.sfc", dir);
    size_t rom_size = 0;
    unsigned char *rom = slurp(rom_path, &rom_size);
    check(rom != NULL, "stock fixture readable");

    SnesFixedContent c;
    check(snes_fixed_content_init(&c, "Fixture Hack 1.0", "Fixture patch", "*.ips",
                                  (size_t)strtoul(argv[2], NULL, 10), argv[3], argv[4]),
          "init from hex digests");
    SnesFixedContent bad;
    check(!snes_fixed_content_init(&bad, "x", "y", "*.ips", 1, "00", argv[4]), "short digest refused");
    check(!snes_fixed_content_init(&bad, "x", "y", "*.ips", 1, argv[3], NULL), "missing digest refused");

    char why[640];
    uint8_t original[32];
    sha256_compute(rom, rom_size, original);
    snprintf(path, sizeof(path), "%s/good.ips", dir);
    check(snes_fixed_content_check_patch(&c, path, why, sizeof(why)), "pinned patch accepted");

    unsigned char *image = NULL;
    size_t image_size = 0;
    check(snes_fixed_content_build(&c, rom, rom_size, original, "Fixture Game", path, &image, &image_size, why, sizeof(why)) &&
          image && image_size == 0x10000 && image[0x8123] == 0xAB, "pinned image built in memory");
    free(image);

    /* A copier header on the original is ignored. */
    unsigned char *headered = calloc(1, rom_size + 0x200);
    memcpy(headered + 0x200, rom, rom_size);
    check(snes_fixed_content_build(&c, headered, rom_size + 0x200, original, "Fixture Game", path, &image, &image_size, why,
                                   sizeof(why)), "copier header ignored");
    free(image);
    free(headered);

    static const char kDifferent[] = "is a different patch", kCut[] = "is incomplete";
    static const char kNoPatch[] = "is not a patch file";
    struct { const char *file, *expect; } refused[] = {
        {"missing.ips", "was not found"},
        {"truncated.ips", kCut},
        {"other.ips", kDifferent},
        {"notapatch.ips", kNoPatch},
        /* Shorter than the pinned patch says nothing by itself. */
        {"smaller.ips", kDifferent}, {"smaller-trailer.ips", kDifferent}, {"smaller.bps", kDifferent},
        {"noeof.ips", kCut}, {"header.ips", kCut}, {"magic.ips", kCut}, {"empty.ips", kCut},
        {"cut.bps", kCut},
        {"small-junk.ips", kNoPatch},
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, refused[i].file);
        why[0] = 0;
        int ok = snes_fixed_content_check_patch(&c, path, why, sizeof(why));
        check(!ok && strstr(why, refused[i].expect) != NULL, refused[i].file);
        check(!strstr(why, "ROM"), "a patch refusal never names the ROM");
        image = (unsigned char *)1;
        ok = snes_fixed_content_build(&c, rom, rom_size, original, "Fixture Game", path, &image, &image_size, why, sizeof(why));
        check(!ok && image == NULL && strstr(why, refused[i].expect) != NULL, "build refuses the same");
    }
    check(!snes_fixed_content_check_patch(&c, "", why, sizeof(why)) && strstr(why, "No Fixture patch"),
          "no patch selected");

    /* Another ROM is named as such, before the patch is even read: never
     * blamed on the patch, whichever patch file is given. */
    rom[0x10] ^= 0xFF;
    snprintf(path, sizeof(path), "%s/good.ips", dir);
    why[0] = 0;
    check(!snes_fixed_content_build(&c, rom, rom_size, original, "Fixture Game", path, &image, &image_size, why, sizeof(why)) &&
          strstr(why, "The ROM is not the original Fixture Game") && !strstr(why, "patch (SHA") &&
          !strstr(why, "built an image"), "other ROM: the ROM is named, not the patch");
    snprintf(path, sizeof(path), "%s/missing.ips", dir);
    check(!snes_fixed_content_build(&c, rom, rom_size, original, "Fixture Game", path, &image, &image_size, why, sizeof(why)) &&
          strstr(why, "The ROM is not the original"), "other ROM reported before a missing patch");
    rom[0x10] ^= 0xFF;
    /* A build with no ROM identity cannot build fixed content. */
    snprintf(path, sizeof(path), "%s/good.ips", dir);
    check(!snes_fixed_content_build(&c, rom, rom_size, NULL, "Fixture Game", path, &image, &image_size, why, sizeof(why)) &&
          strstr(why, "no identity"), "no ROM identity: refused");
    /* The image digest still stands behind the ROM check (a pinned patch
     * that builds another image: tampered metadata). */
    {
        SnesFixedContent other = c;
        other.image_sha256[0] ^= 1;
        check(!snes_fixed_content_build(&other, rom, rom_size, original, "Fixture Game", path, &image, &image_size,
                                        why, sizeof(why)) && strstr(why, "is not Fixture Hack 1.0"),
              "image digest still checked");
        check(strstr(why, "are the right files") && !strstr(why, "different patch") &&
              !strstr(why, "ROM is not"), "image mismatch: neither file is blamed");
    }
    /* No ROM, or an empty one: said as such, whatever the patch. */
    check(!snes_fixed_content_build(&c, NULL, 0, original, "Fixture Game", path, &image, &image_size, why, sizeof(why)) &&
          strstr(why, "The ROM of Fixture Game is missing or empty") && !strstr(why, "Fixture patch"),
          "missing ROM: the ROM is named");

    /* Remembered path: in the writable folder, a data_dir when declared. */
    check(snes_fixed_content_patch_cache_write("C:/somewhere/good.ips"), "cache written");
    char back[512];
    check(snes_fixed_content_patch_cache_read(back, sizeof(back)) && !strcmp(back, "C:/somewhere/good.ips"),
          "cache read back");
    char where[1024];
    check(snesrecomp_exe_dir_path("patch.cfg", where, sizeof(where)), "writable folder known");
    FILE *f = fopen(where, "rb");
    check(f != NULL, "patch.cfg is in the writable folder");
    if (f) fclose(f);
#if defined(SNESRECOMP_TITLE_DATA_DIR)
    check(strstr(where, SNESRECOMP_TITLE_DATA_DIR) != NULL, "writable folder is the data_dir");
#endif
    check(snes_fixed_content_patch_cache_write(""), "cache cleared");
    check(!snes_fixed_content_patch_cache_read(back, sizeof(back)), "cleared cache reads empty");

    check(snes_fixed_content() == NULL, "no metadata: plays the original");
    {
        /* Undeclared types: the file dialog offers the formats this engine
         * applies, never every file. */
        SnesFixedContent any;
        (void)snes_fixed_content_init(&any, "Hack", "Hack patch", "", 5, NULL, NULL);
        check(!strcmp(any.patch_patterns, "*.ips,*.IPS,*.bps,*.BPS"), "default patterns");
    }
    free(rom);
    if (fails) return 1;
    printf("ok: fixed_content\n");
    return 0;
}
