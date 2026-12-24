#include "fixed_content.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host_paths.h"
#include "rom_patch.h"
#include "sha256.h"

enum { kMaxPatch = 16u << 20, kMaxImage = 16u << 20, kCopierHeader = 0x200 };

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_digest(const char *hex, uint8_t out[32]) {
    if (!hex || strlen(hex) != 64) return 0;
    for (int i = 0; i < 32; ++i) {
        int hi = hex_digit(hex[2 * i]), lo = hex_digit(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return 1;
}

static void short_hex(const uint8_t digest[32], char out[17]) {
    for (int i = 0; i < 8; ++i) snprintf(out + 2 * i, 3, "%02x", digest[i]);
}

int snes_fixed_content_init(SnesFixedContent *out, const char *name, const char *patch_label,
                            const char *patch_patterns, size_t patch_size,
                            const char *patch_sha256_hex, const char *image_sha256_hex) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    /* Every text field is printable whatever the verdict: a refused table is
     * still shown (it refuses every patch), its missing names in words. */
    static const char invalid[] = "the patch this build names (invalid build metadata)";
    const int complete = name && name[0] && patch_label && patch_label[0] && patch_size;
    out->name = name && name[0] ? name : invalid;
    out->patch_label = patch_label && patch_label[0] ? patch_label : invalid;
    /* Undeclared: every format snes_rom_patch_apply reads. Both spellings,
     * because the file dialogs of Linux match case. */
    out->patch_patterns = patch_patterns && patch_patterns[0] ? patch_patterns
                                                              : "*.ips,*.IPS,*.bps,*.BPS";
    out->patch_size = patch_size;
    return complete && parse_digest(patch_sha256_hex, out->patch_sha256) &&
           parse_digest(image_sha256_hex, out->image_sha256);
}

const SnesFixedContent *snes_fixed_content(void) {
#if defined(SNESRECOMP_FIXED_CONTENT_NAME)
    static SnesFixedContent content;
    static int parsed;
    if (!parsed) {
        (void)snes_fixed_content_init(&content, SNESRECOMP_FIXED_CONTENT_NAME,
                                      SNESRECOMP_FIXED_CONTENT_PATCH_LABEL,
                                      SNESRECOMP_FIXED_CONTENT_PATCH_PATTERNS,
                                      (size_t)SNESRECOMP_FIXED_CONTENT_PATCH_SIZE,
                                      SNESRECOMP_FIXED_CONTENT_PATCH_SHA256,
                                      SNESRECOMP_FIXED_CONTENT_IMAGE_SHA256);
        parsed = 1;
    }
    /* The build validated the metadata; an invalid table still refuses every
     * patch rather than running the original under this executable's name. */
    return &content;
#else
    return NULL;
#endif
}

/* Read a whole file up to `max` bytes. NULL with *size = 0 when it cannot be
 * opened, *size = (size_t)-1 when it is larger than `max`. */
static uint8_t *read_file(const char *path, size_t max, size_t *size) {
    *size = 0;
    FILE *f = path && path[0] ? fopen(path, "rb") : NULL;
    if (!f) return NULL;
    uint8_t *data = NULL;
    size_t used = 0, cap = 0;
    for (;;) {
        if (used == cap) {
            size_t next = cap ? cap * 2 : 64 * 1024;
            if (next > max + 1) next = max + 1;
            if (next <= cap) { free(data); fclose(f); *size = (size_t)-1; return NULL; }
            uint8_t *grown = realloc(data, next);
            if (!grown) { free(data); fclose(f); return NULL; }
            data = grown; cap = next;
        }
        size_t n = fread(data + used, 1, cap - used, f);
        used += n;
        if (n == 0) break;
    }
    int failed = ferror(f);
    fclose(f);
    if (failed) { free(data); return NULL; }
    if (used > max) { free(data); *size = (size_t)-1; return NULL; }
    *size = used;
    return data ? data : malloc(1);
}

static uint8_t *read_patch(const SnesFixedContent *c, const char *path, size_t *size,
                           char *reason, size_t cap) {
    if (!path || !path[0]) {
        snprintf(reason, cap, "No %s selected.", c->patch_label);
        return NULL;
    }
    FILE *probe = fopen(path, "rb");
    if (!probe) {
        snprintf(reason, cap, "The %s was not found: %s", c->patch_label, path);
        return NULL;
    }
    fclose(probe);
    uint8_t *data = read_file(path, kMaxPatch, size);
    if (!data) {
        snprintf(reason, cap, *size == (size_t)-1 ? "%s is far larger than the %s."
                                                  : "%s could not be read.",
                 path, c->patch_label);
        return NULL;
    }
    uint8_t digest[32];
    sha256_compute(data, *size, digest);
    if (!memcmp(digest, c->patch_sha256, 32)) return data;
    char got[17], want[17];
    short_hex(digest, got);
    short_hex(c->patch_sha256, want);
    /* A shorter file is only called incomplete when it stops in the middle of
     * a patch: a smaller patch that is whole is simply another one. */
    if (*size < c->patch_size && snes_rom_patch_cut_short(data, *size))
        snprintf(reason, cap, "%s is incomplete: %zu of the %s's %zu bytes. Download it again.",
                 path, *size, c->patch_label, c->patch_size);
    else if (snes_rom_patch_detect(data, *size) == kRomPatchFormat_Unknown)
        snprintf(reason, cap, "%s is not a patch file (no IPS or BPS header); this game needs the %s.",
                 path, c->patch_label);
    else
        snprintf(reason, cap, "%s is a different patch (SHA-256 %s..., the %s is %s...).",
                 path, got, c->patch_label, want);
    free(data);
    return NULL;
}

int snes_fixed_content_check_patch(const SnesFixedContent *content, const char *path,
                                   char *reason, size_t reason_cap) {
    char scratch[8];
    if (!reason || !reason_cap) { reason = scratch; reason_cap = sizeof(scratch); }
    reason[0] = 0;
    if (!content) { snprintf(reason, reason_cap, "This game takes no patch."); return 0; }
    size_t size = 0;
    uint8_t *data = read_patch(content, path, &size, reason, reason_cap);
    free(data);
    return data != NULL;
}

int snes_fixed_content_build(const SnesFixedContent *content, const uint8_t *rom, size_t rom_size,
                             const uint8_t *original_sha256, const char *original_name,
                             const char *patch_path, uint8_t **out, size_t *out_size,
                             char *reason, size_t reason_cap) {
    char scratch[8];
    if (!reason || !reason_cap) { reason = scratch; reason_cap = sizeof(scratch); }
    reason[0] = 0;
    if (out) *out = NULL;
    if (out_size) *out_size = 0;
    if (!content || !out || !out_size) {
        snprintf(reason, reason_cap, "No content to build.");
        return 0;
    }
    if (!rom || !rom_size) {
        snprintf(reason, reason_cap, "The ROM of %s is missing or empty; %s is built from it.",
                 original_name && original_name[0] ? original_name : "the original game", content->name);
        return 0;
    }
    if (rom_size % 0x8000u == kCopierHeader) { rom += kCopierHeader; rom_size -= kCopierHeader; }
    {
        const char *game = original_name && original_name[0] ? original_name : "the original game";
        uint8_t digest[32];
        sha256_compute(rom, rom_size, digest);
        if (!original_sha256) {
            snprintf(reason, reason_cap, "This build has no identity for %s's ROM, so %s cannot be "
                     "built from it.", game, content->name);
            return 0;
        }
        if (memcmp(digest, original_sha256, 32)) {
            char got[17], want[17];
            short_hex(digest, got);
            short_hex(original_sha256, want);
            snprintf(reason, reason_cap, "The ROM is not the original %s (SHA-256 %s..., expected "
                     "%s...). %s is built from that ROM and the %s.", game, got, want,
                     content->name, content->patch_label);
            return 0;
        }
    }
    size_t patch_size = 0;
    uint8_t *patch = read_patch(content, patch_path, &patch_size, reason, reason_cap);
    if (!patch) return 0;
    uint8_t *image = NULL;
    size_t image_size = 0;
    RomPatchStatus status = snes_rom_patch_apply(rom, rom_size, patch, patch_size, kMaxImage,
                                                 &image, &image_size);
    free(patch);
    if (status != kRomPatch_Ok) {
        snprintf(reason, reason_cap, "The %s does not apply to this ROM: %s.", content->patch_label,
                 snes_rom_patch_status_text(status));
        return 0;
    }
    uint8_t digest[32];
    sha256_compute(image, image_size, digest);
    if (memcmp(digest, content->image_sha256, 32)) {
        char got[17], want[17];
        short_hex(digest, got);
        short_hex(content->image_sha256, want);
        free(image);
        /* Both inputs are the pinned ones, so neither file is at fault. */
        snprintf(reason, reason_cap, "The ROM and the %s are the right files, but the image built from "
                 "them is not %s (SHA-256 %s..., expected %s...). This build is defective.",
                 content->patch_label, content->name, got, want);
        return 0;
    }
    *out = image;
    *out_size = image_size;
    return 1;
}

/* patch.cfg in the writable folder; never a bare name (with a data_dir that
 * would be another executable's folder, host_paths.h). */
static int cache_path(char *out, size_t cap) {
    return snesrecomp_exe_dir_path("patch.cfg", out, cap);
}

int snes_fixed_content_patch_cache_read(char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    char path[1100];
    if (!cache_path(path, sizeof(path))) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char *got = fgets(out, (int)cap, f);
    fclose(f);
    if (!got) { out[0] = 0; return 0; }
    size_t n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = 0;
    return n != 0;
}

int snes_fixed_content_patch_cache_write(const char *patch) {
    char path[1100];
    if (!cache_path(path, sizeof(path))) return 0;
    if (!patch || !patch[0]) return remove(path) == 0;
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    int ok = fprintf(f, "%s\n", patch) >= 0;
    if (fclose(f)) ok = 0;
    return ok;
}
