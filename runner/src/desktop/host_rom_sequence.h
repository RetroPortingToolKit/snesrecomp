#pragma once
/* Pre-boot cartridge sequence of the desktop host (host_main.c), kept in a
 * header so tests/host/host_rom_sequence_test.c can drive the exact code the
 * host runs with fake title hooks, without SDL or a machine.
 *
 * Order, and why:
 *   1. prepare_rom     -- the title may replace/grow the in-memory cartridge
 *                         (the on-disk file stays read-only).
 *   2. on_rom_loaded   -- observers see the bytes SnesInit will load. Before
 *                         beads-8wg.2.290 this ran ahead of prepare_rom, so a
 *                         title saw the pre-replacement buffer.
 *   0. fixed content   -- an executable built for one patched game (title.json
 *                         "fixed_content") builds that game's image IN MEMORY
 *                         from the verified original ROM and the player's
 *                         patch (fixed_content.h); prepare_rom sees it.
 * SnesHostPrepareCartridge runs them in that order; the host makes no other
 * call. It also registers where the feature groups' copy of the original comes
 * from (mod_group.h), without reading it. After SnesInit the only valid image is g_rom / cart->rom
 * (host_main.h). Also here, so the same test covers them: which ROM the start
 * accepts and when it is remembered (SnesHostResolveRom, SnesHostRememberStart),
 * the mod plan's refusal, the command line with when a refusal may open a
 * window (SnesHostReadCommandLine), and which game the ROM wording names. */
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_main.h"
#include "fixed_content.h"
#include "host_args.h"
#include "host_notice.h"
#include "host_report.h"
#include "mod_group.h"
#include "rom_identity.h"
#include "launcher.h"
#include "launcher_cache.h"
#include "sha256.h"
#include "util.h"

enum { SNES_HOST_REFUSAL_MAX = 2048 };   /* room for two paths */

/* Is nobody there to answer a file picker or a message box? True with an
 * input script (--script, --input-script), a frame dump, a capture, a run
 * that ends by itself (--exit-at-frame, <PREFIX>_RUN_FRAMES), a video driver
 * without a display, or a hidden window (<PREFIX>_WINDOW_HIDDEN, the
 * launcher's LNG_TEST_HIDDEN): a refusal then goes to stderr and the log with
 * exit code 1. --paused is an interactive start (it only skips the launcher)
 * and is not one of them. The strings are environment values, NULL if unset. */
static inline bool SnesHostUnattended(const SnesrecompHostArgs *args, const char *video_driver,
                                      const char *window_hidden, const char *launcher_hidden,
                                      const char *run_frames) {
  return args->script_file || args->input_script || args->framedump_dir ||
         args->capture_out || args->capture_wav || args->exit_at_frame > 0 ||
         snesrecomp_environment_unattended(video_driver, window_hidden, launcher_hidden, run_frames);
}

/* The command line of a start, and with it the first thing every later step
 * depends on: whether a refusal may open a window. Settled here, before
 * anything that can refuse to start with one (the writable folder, the ROM,
 * the patch, the mods all come later and need `args`). `prefixed_env` reads a
 * <PREFIX>_ variable, `plain_env` any other. -1: go on; else the exit code of
 * a start that ends here (--help, a line that cannot be read). */
static inline int SnesHostReadCommandLine(const SnesDesktopHostGame *game, const SnesFixedContent *content,
                                          const char *program, int *argc, char ***argv, SnesrecompHostArgs *args,
                                          const char *(*prefixed_env)(const char *name),
                                          const char *(*plain_env)(const char *name), SnesrecompNoticeBox box) {
  if (!snesrecomp_host_args_parse(argc, argv, args)) return 2;
  snesrecomp_notice_configure(
      SnesHostUnattended(args, plain_env("SDL_VIDEODRIVER"), prefixed_env("WINDOW_HIDDEN"),
                         plain_env("LNG_TEST_HIDDEN"), prefixed_env("RUN_FRAMES")), box);
  if (args->help) { snesrecomp_host_args_usage(program, NULL); return 0; }
  if (!snesrecomp_host_args_reject_unknown(*argc, *argv, program, NULL)) return 2;
  if (args->patch && !content) {
    fprintf(stderr, "--patch: %s plays no patched content\n\n", game->display_name);
    snesrecomp_host_args_usage(program, NULL);
    return 2;
  }
  return -1;
}

/* The original game, as all ROM wording names it: what the player looks for is
 * its dump, also when this executable plays a patched game under a name of its
 * own (the patch's wording names that one, fixed_content.h). */
static inline const char *SnesHostRomName(const SnesDesktopHostGame *game) {
  if (game->rom_name && game->rom_name[0]) return game->rom_name;
  return game->display_name && game->display_name[0] ? game->display_name : "the original game";
}

static inline const char *SnesHostRomHelp(const SnesDesktopHostGame *game) {
  if (game->rom_help && game->rom_help[0]) return game->rom_help;
  return "Headered (.smc) and headerless (.sfc) copies of the right dump both "
         "work; renaming a file does not change which dump it is.";
}

/* The dumps ROM prompts know: the port's catalog, plus "<original> (<region>)"
 * for the generated-from ROM when the port's catalog does not list it (its
 * text goes into `label`). malloc-owned; NULL with *count = 0 when out of
 * memory. */
static inline SnesRomRevision *SnesHostRomCatalog(const SnesDesktopHostGame *game, char *label,
                                                  size_t label_cap, int *count) {
  const int listed = game->rom_revisions && game->num_rom_revisions > 0 ? game->num_rom_revisions : 0;
  SnesRomRevision *catalog = (SnesRomRevision *)calloc((size_t)listed + 1, sizeof(*catalog));
  *count = 0;
  if (!catalog) return NULL;
  if (listed) memcpy(catalog, game->rom_revisions, (size_t)listed * sizeof(*catalog));
  *count = listed;
  const char *sha = game->expected_sha256_hex;
  if (sha && strlen(sha) == 64 && snes_rom_revision_find_sha256(catalog, listed, sha) < 0) {
    const char *region = game->region && game->region[0] ? game->region : NULL;
    snprintf(label, label_cap, region ? "%s (%s)" : "%s", SnesHostRomName(game), region);
    SnesRomRevision *own = &catalog[(*count)++];
    own->label = label;
    own->sha256_hex = sha;
    own->crc32_hex = game->expected_crc32_hex;
  }
  return catalog;
}

/* What the console path (rom.cfg, the file picker) asks for and says. An
 * executable that builds a patched game (`content`) can only start from the
 * original's own dump, so there a mismatch is final (strict); every other
 * title keeps its warning for a ROM named on the command line. */
static inline SnesRomIdentityPolicy SnesHostRomPolicy(const SnesDesktopHostGame *game,
                                                      const SnesFixedContent *content, bool identity_known,
                                                      const SnesRomRevision *catalog, int count,
                                                      bool unattended) {
  SnesRomIdentityPolicy policy;
  memset(&policy, 0, sizeof(policy));
  policy.required_sha256_hex = identity_known ? game->expected_sha256_hex : NULL;
  policy.catalog = catalog;
  policy.catalog_count = count;
  policy.subject = SnesHostRomName(game);
  policy.help = SnesHostRomHelp(game);
  policy.non_interactive = unattended;
  policy.strict = content != NULL;
  policy.defer_remember = 1;
  return policy;
}

/* What this executable calls itself when it cannot start. */
static inline const char *SnesHostStartName(const SnesDesktopHostGame *game, const SnesFixedContent *content) {
  return content ? content->name : game->display_name && game->display_name[0] ? game->display_name : "the game";
}

/* The ROM of this start, into `out`. `settled`: `out` already holds the one
 * the launcher returned or, with SkipLauncher, the remembered one; it is only
 * checked again for an executable that must have the original's dump. Else
 * `candidate` (named on the command line, or found beside the executable; ""
 * for none), else rom.cfg, else the picker. 0: no ROM, with `message` the
 * refusal to show the player, or "" when there was simply none. Nothing is
 * remembered here (SnesHostRememberStart). */
static inline int SnesHostResolveRom(const SnesDesktopHostGame *game, const SnesFixedContent *content,
                                     SnesRomIdentityPolicy policy, bool settled, const char *candidate,
                                     char *out, size_t out_cap, char *message, size_t cap) {
  char refusal[SNES_HOST_REFUSAL_MAX - 256] = "";
  char chosen[SNESRECOMP_HOST_ARGS_PATH_MAX];
  char program[] = "game";
  message[0] = 0;
  if (settled && !policy.strict) return 1;
  snprintf(chosen, sizeof(chosen), "%s", settled ? out : candidate ? candidate : "");
  char *line[] = { program, chosen, NULL };
  policy.refusal = refusal;
  policy.refusal_cap = sizeof(refusal);
  if (snesrecomp_launcher_resolve_rom_identity(chosen[0] ? 2 : 1, line, out, out_cap, &policy)) return 1;
  if (refusal[0])
    snprintf(message, cap, "Cannot start %s.\n\n%s\n\nStart it with --launcher, or with --rom and the right "
             "file, to choose another ROM.", SnesHostStartName(game, content), refusal);
  return 0;
}

/* Remember the files of this start: the ROM (rom.cfg) and, for a fixed-content
 * executable, the player's patch (patch.cfg), wherever they were named -- the
 * launcher or --rom and --patch. A start that fails must not lose the files
 * that worked before: until the start has succeeded, a path is only stored
 * where none is remembered yet, and a patch only once it is verified. */
static inline void SnesHostRememberStart(const SnesFixedContent *content, const char *rom_path,
                                         const char *patch_path, bool patch_ok, bool started) {
  char known[SNESRECOMP_HOST_ARGS_PATH_MAX];
  bool remembered = snesrecomp_rom_cache_read(known, sizeof(known)) != 0;
  if (!remembered || (started && strcmp(known, rom_path))) (void)snesrecomp_rom_cache_write(rom_path);
  if (!content || !patch_path || !patch_path[0]) return;
  remembered = snes_fixed_content_patch_cache_read(known, sizeof(known)) != 0;
  if (remembered ? started && strcmp(known, patch_path) : started || patch_ok)
    (void)snes_fixed_content_patch_cache_write(patch_path);
}

/* Resolve the enabled mods against this ROM. A plan that cannot run is a
 * refusal with the runtime's own reason, not a silent fallback. */
static inline int SnesHostCommitMods(const SnesDesktopHostGame *game, const SnesFixedContent *content,
                                     int (*commit)(const char *rom_path), const char *(*last_error)(void),
                                     const char *rom_path, char *message, size_t cap) {
  if (commit(rom_path)) return 1;
  const char *why = last_error();
  fprintf(stderr, "mods: plan rejected: %s\n", why && why[0] ? why : "(no reason given)");
  snprintf(message, cap, "Cannot start %s.\n\nThe enabled mods were refused: %s",
           SnesHostStartName(game, content), why && why[0] ? why : "no reason was given");
  return 0;
}

static inline void SnesHostRomOwnership(const SnesDesktopHostGame *game, char *out, size_t cap) {
  snprintf(out, cap, "You must legally own a copy of %s.", SnesHostRomName(game));
}

/* The original ROM file, read again when a feature group's check first needs
 * its bytes (snes_mod_group_set_reference_loader), and registered only when
 * its SHA-256 is the title's identity. */
typedef struct SnesHostReference {
  char path[SNESRECOMP_HOST_ARGS_PATH_MAX];
  uint8_t sha256[32];
} SnesHostReference;
static SnesHostReference g_host_reference;
static void SnesHostLoadReference(void) {
  const SnesHostReference *reference = &g_host_reference;
  size_t size = 0;
  uint8_t *rom = reference->path[0] ? ReadWholeFile(reference->path, &size) : NULL;
  if (!rom) { host_report_breadcrumb("mod reference image: ROM unreadable"); return; }
  const uint8_t *body = rom;
  size_t body_size = size;
  if (body_size % 0x8000u == 0x200u) { body += 0x200; body_size -= 0x200; }
  uint8_t digest[32];
  sha256_compute(body, body_size, digest);
  if (memcmp(digest, reference->sha256, 32))
    host_report_breadcrumb("mod reference image: the ROM file changed since boot");
  else if (!snes_mod_group_set_reference_image(body, body_size))
    host_report_breadcrumb("mod reference image: out of memory");
  free(rom);
}

static void SnesHostRomUnreadable(const SnesDesktopHostGame *game, const SnesFixedContent *content,
                                  const char *rom_path, char *message, size_t cap) {
  snprintf(message, cap, "Cannot start %s.\n\nThe ROM file is missing or could not be read:\n%s",
           SnesHostStartName(game, content),
           rom_path && rom_path[0] ? rom_path : "(no ROM selected)");
}

/* The patch of a fixed-content run: --patch, else the remembered one (read
 * into `buffer`), else "" (none yet: the launcher asks for it). */
static const char *SnesHostPatchChoice(const char *given, char *buffer, size_t cap) {
  if (given) return given;
  return snes_fixed_content_patch_cache_read(buffer, cap) ? buffer : "";
}

/* Step 0. `original_sha256` is the title's ROM identity (NULL when it has
 * none). On success *rom (freed) is replaced by the built image; on failure
 * *rom is left as it was and `reason` says why: a ROM that is not the
 * original, or a missing, incomplete or different patch. */
static int SnesHostBuildFixedContent(const SnesFixedContent *content, uint8_t **rom,
                                     uint32_t *size, const uint8_t *original_sha256,
                                     const char *original_name, const char *patch_path,
                                     char *reason, size_t reason_cap) {
  uint8_t *image = NULL;
  size_t image_size = 0;
  if (!snes_fixed_content_build(content, *rom, *size, original_sha256, original_name,
                                patch_path, &image, &image_size, reason, reason_cap))
    return 0;
  if (image_size > INT_MAX) {
    free(image);
    if (reason && reason_cap) snprintf(reason, reason_cap, "the built image is too large");
    return 0;
  }
  free(*rom);
  *rom = image;
  *size = (uint32_t)image_size;
  return 1;
}

/* Steps 1 and 2. On failure *rom has been freed and set to NULL and `reason`
 * (may be NULL) says why: the title's own words when it gave any. */
static int SnesHostPrepareRomImage(const SnesDesktopHostGame *game,
                                   uint8_t **rom, uint32_t *size,
                                   const char *path, char *reason,
                                   size_t reason_cap) {
  if (reason && reason_cap) reason[0] = 0;
  if (game->prepare_rom_with_reason || game->prepare_rom) {
    size_t prepared = *size;
    int ok = game->prepare_rom_with_reason
        ? game->prepare_rom_with_reason(rom, &prepared, path, reason, reason_cap)
        : game->prepare_rom(rom, &prepared, path);
    if (!ok || !*rom || prepared == 0 || prepared > INT_MAX) {
      if (ok && reason && reason_cap)
        snprintf(reason, reason_cap, "the prepared cartridge image is empty or too large");
      else if (reason && reason_cap && !reason[0])
        snprintf(reason, reason_cap, "the game could not prepare the cartridge");
      free(*rom);
      *rom = NULL;
      return 0;
    }
    *size = (uint32_t)prepared;
  }
  if (game->on_rom_loaded) game->on_rom_loaded(*rom, *size);
  return 1;
}

/* Steps 0 to 2, as the host runs them: `content` is NULL for a title that
 * plays the original (step 0 is then skipped and costs nothing: no copy, no
 * hash). `rom_sha256` is the title's ROM identity or NULL. On failure *rom has
 * been freed and set to NULL and `message` is what the player is shown. */
static int SnesHostPrepareCartridge(const SnesDesktopHostGame *game, const SnesFixedContent *content,
                                    uint8_t **rom, uint32_t *size, const char *rom_path,
                                    const uint8_t *rom_sha256, const char *patch_path,
                                    char *message, size_t cap) {
  char reason[SNES_HOST_REFUSAL_MAX - 256];
  if (!*rom) {
    SnesHostRomUnreadable(game, content, rom_path, message, cap);
    return 0;
  }
  if (rom_sha256 && rom_path) {
    snprintf(g_host_reference.path, sizeof(g_host_reference.path), "%s", rom_path);
    memcpy(g_host_reference.sha256, rom_sha256, 32);
    snes_mod_group_set_reference_loader(SnesHostLoadReference, rom_sha256);
  }
  if (content) {
    if (!SnesHostBuildFixedContent(content, rom, size, rom_sha256, SnesHostRomName(game),
                                   patch_path, reason, sizeof(reason))) {
      free(*rom);
      *rom = NULL;
      snprintf(message, cap, "Cannot start %s.\n\n%s", content->name, reason);
      return 0;
    }
    fprintf(stderr, "[content] %s: image built in memory from the verified ROM and %s (%u bytes)\n",
            content->name, patch_path, (unsigned)*size);
  }
  if (!SnesHostPrepareRomImage(game, rom, size, rom_path, reason, sizeof(reason))) {
    snprintf(message, cap, "Unable to prepare the selected cartridge content: %s", reason);
    return 0;
  }
  return 1;
}
