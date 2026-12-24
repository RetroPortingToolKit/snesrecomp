#ifndef SNESRECOMP_FIXED_CONTENT_H
#define SNESRECOMP_FIXED_CONTENT_H
/*
 * Fixed content: an executable built to play one patched game (a ROM hack)
 * from the same program as the original.
 *
 * The title's metadata (title.json "fixed_content") pins the patch by size
 * and SHA-256 and the image it builds from the verified original by SHA-256.
 * The player supplies both files -- the original ROM and the patch; nothing
 * derived from the patch ships. At boot the host builds the image IN MEMORY
 * (snes_fixed_content_build) before the title's prepare_rom; it is never
 * written to disk and the original file stays read-only. A different,
 * truncated or missing patch is refused with the reason.
 *
 * The launcher asks for the patch right below the ROM, as a required system
 * file; --patch <path> names it on the command line. Either way it is
 * remembered like the ROM, in patch.cfg in the executable's writable folder
 * (host_paths.h): a start that fails never replaces the remembered one.
 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SnesFixedContent {
    const char *name;            /* the patched game and its version: "Some Hack 1.2" */
    const char *patch_label;     /* what the player is asked for */
    const char *patch_patterns;  /* picker globs, comma-separated ("*.ips,*.IPS") */
    size_t patch_size;
    uint8_t patch_sha256[32];
    uint8_t image_sha256[32];
} SnesFixedContent;

/* Fill `out` from hex digests. 1 on success; 0 when a digest is not 64 hex
 * digits or a field is missing -- its text fields can be printed all the
 * same, and no patch or image passes its checks. */
int snes_fixed_content_init(SnesFixedContent *out, const char *name, const char *patch_label,
                            const char *patch_patterns, size_t patch_size,
                            const char *patch_sha256_hex, const char *image_sha256_hex);

/* This executable's fixed content (the SNESRECOMP_FIXED_CONTENT_* definitions
 * snesrecomp_add_game derives from title.json), or NULL when it plays the
 * original. */
const SnesFixedContent *snes_fixed_content(void);

/* Is `path` the pinned patch? 1 yes; 0 with the reason (missing, unreadable,
 * truncated, a different file). */
int snes_fixed_content_check_patch(const SnesFixedContent *content, const char *path,
                                   char *reason, size_t reason_cap);

/* Build the image: `rom` is the ROM as read (a 512-byte copier header is
 * ignored), `patch_path` the player's patch. The ROM is checked first against
 * `original_sha256`, the title's ROM identity (NULL: the title has none, and
 * the build is refused): a different ROM is reported as such, before the
 * patch is read, never blamed on the patch. `original_name` names the game
 * in that reason. On success *out is a malloc-owned image whose SHA-256 is
 * the pinned one. On failure nothing is allocated and `reason` says why. */
int snes_fixed_content_build(const SnesFixedContent *content, const uint8_t *rom, size_t rom_size,
                             const uint8_t *original_sha256, const char *original_name,
                             const char *patch_path, uint8_t **out, size_t *out_size,
                             char *reason, size_t reason_cap);

/* The remembered patch path (patch.cfg in the writable folder). */
int snes_fixed_content_patch_cache_read(char *out, size_t cap);
int snes_fixed_content_patch_cache_write(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* SNESRECOMP_FIXED_CONTENT_H */
