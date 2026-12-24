/* Pre-boot cartridge sequence (runner/src/desktop/host_rom_sequence.h), the
 * exact code host_main.c runs, driven with fake title hooks:
 *   - on_rom_loaded runs AFTER prepare_rom and observes the prepared image
 *     (beads-8wg.2.290), and a failed prepare frees the buffer;
 *   - fixed content (step 0) replaces the verified ROM with the built image,
 *     and refuses another ROM as the ROM and a bad patch as the patch,
 *     leaving the caller's buffer to it;
 *   - the whole boot sequence (SnesHostPrepareCartridge): fixed content, then
 *     prepare_rom, then on_rom_loaded, stopping at the first refusal with the
 *     player's message and nothing left allocated;
 *   - which starts are unattended, and that such a refusal opens no window and
 *     still ends the program with an error;
 *   - a title that plays the original costs no digest and no copy at boot: the
 *     feature groups' copy of the original is only read when they ask;
 *   - ROM wording names the original game, never the executable's own title;
 *   - which ROM a start accepts, from the command line to the player's message:
 *     an executable with fixed content refuses any other dump whichever way it
 *     came, and a start that fails never replaces the remembered ROM. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Witness the sequence's own free(): the header is compiled with free()
 * routed here, so a refusal must free exactly the buffer the title left in
 * *rom -- the replacement it allocated, not the stale original. */
static const void *freed[8];
static int freed_count;
static void test_free(void *p) {
  if (p && freed_count < 8) freed[freed_count++] = p;
  free(p);
}
/* And its allocations, with those of the image build it runs. */
static int allocations;
static void *test_malloc(size_t n) { ++allocations; return malloc(n); }
static void *test_calloc(size_t n, size_t size) { ++allocations; return calloc(n, size); }
static void *test_realloc(void *p, size_t n) { ++allocations; return realloc(p, n); }
#define free(p) test_free(p)
#define malloc(n) test_malloc(n)
#define calloc(n, size) test_calloc(n, size)
#define realloc(p, n) test_realloc(p, n)
#include "host_rom_sequence.h"
#include "fixed_content.c"
#undef free
#undef malloc
#undef calloc
#undef realloc
#include <recomp_mod/sha256.h>

/* The one digest function, counted. */
static int digests;
void sha256_compute(const uint8_t *data, size_t len, uint8_t out[32]) {
  ++digests;
  rmod_sha256_compute(data, len, out);
}

static int file_reads;
uint8 *ReadWholeFile(const char *name, size_t *length) {
  ++file_reads;
  FILE *f = fopen(name, "rb");
  if (!f) return NULL;
  uint8 *data = malloc(0x10000);
  *length = data ? fread(data, 1, 0x10000, f) : 0;
  fclose(f);
  return data;
}
void host_report_breadcrumb(const char *fmt, ...) { (void)fmt; }

/* The feature groups' side of the original image (mod_group.c). */
static void (*reference_loader)(void);
static uint8_t reference_digest[32];
static int reference_images;
static uint8_t reference_first;
void snes_mod_group_set_reference_loader(void (*load)(void), const uint8_t sha256[32]) {
  reference_loader = load;
  if (sha256) memcpy(reference_digest, sha256, 32);
}
bool snes_mod_group_set_reference_image(const uint8_t *rom, size_t size) {
  ++reference_images;
  reference_first = size ? rom[0] : 0;
  return true;
}

/* host_args.c hands its coverage switch on at once; not under test. */
void tier2_capture_configure(int exposed, int config_enabled, int launch_enabled) {
  (void)exposed; (void)config_enabled; (void)launch_enabled;
}

static int fails;
static void check(int ok, const char *what) {
  if (!ok) { fprintf(stderr, "FAIL: %s\n", what); fails++; }
}

static int calls;           /* order witness: 1 = prepare, 2 = loaded */
static int prepare_order, loaded_order;
static size_t loaded_size;
static uint8_t loaded_first, loaded_last;

static int grow_rom(uint8_t **rom, size_t *size, const char *path) {
  (void)path;
  prepare_order = ++calls;
  uint8_t *grown = malloc(*size * 2);
  if (!grown) return 0;
  memcpy(grown, *rom, *size);
  memset(grown + *size, 0xA5, *size);
  grown[0] = 0x5A;
  free(*rom);
  *rom = grown;
  *size *= 2;
  return 1;
}
static int refuse_rom(uint8_t **rom, size_t *size, const char *path) {
  (void)rom; (void)size; (void)path; return 0;
}
/* Replaces the buffer (freeing the original itself), then refuses. */
static void *replacement;
static int replace_then_refuse(uint8_t **rom, size_t *size, const char *path) {
  (void)path;
  uint8_t *next = malloc(*size);
  if (!next) return 0;
  free(*rom);
  *rom = next;
  replacement = next;
  return 0;
}
/* Frees and clears the buffer itself, then refuses: nothing left to free. */
static int clear_then_refuse(uint8_t **rom, size_t *size, const char *path) {
  (void)size; (void)path;
  free(*rom);
  *rom = NULL;
  return 0;
}
/* The reason channel: the title's own words reach the player. */
static int refuse_with_reason(uint8_t **rom, size_t *size, const char *path,
                              char *reason, size_t cap) {
  (void)rom; (void)size; (void)path;
  snprintf(reason, cap, "the patch does not produce a valid cartridge");
  return 0;
}
/* What prepare_rom was handed. */
static uint8_t prepare_saw;
static int note_rom(uint8_t **rom, size_t *size, const char *path) {
  (void)path;
  prepare_order = ++calls;
  prepare_saw = *size > 0x123 ? (*rom)[0x123] : 0;
  return 1;
}
static int boxes;
static char box_title[64], box_text[256];
static void show_box(const char *title, const char *error) {
  ++boxes;
  snprintf(box_title, sizeof(box_title), "%s", title);
  snprintf(box_text, sizeof(box_text), "%s", error);
}
/* A parsed command line, as host_main.c has it. */
static SnesrecompHostArgs parse(int argc, const char **line) {
  char *copy[8] = {0};
  for (int i = 0; i < argc; ++i) copy[i] = (char *)(uintptr_t)line[i];
  char **argv = copy;
  SnesrecompHostArgs args;
  check(snesrecomp_host_args_parse(&argc, &argv, &args) != 0, "command line parses");
  return args;
}
static const char *no_env(const char *name) { (void)name; return NULL; }
static const char *env_name, *env_value;
static const char *one_env(const char *name) { return strcmp(name, env_name) ? NULL : env_value; }
/* The picker: hands out these paths, then is closed. */
static const char *picks[4];
static int pickers;
int snesrecomp_pick_rom_file(char *path, size_t capacity) {
  const char *pick = pickers < 4 ? picks[pickers] : NULL;
  ++pickers;
  snprintf(path, capacity, "%s", pick ? pick : "");
  return pick != NULL;
}
static int plan_ok, plan_calls;
static int commit_plan(const char *rom_path) { ++plan_calls; return plan_ok && rom_path[0]; }
static const char *plan_error(void) { return "the plan's own reason"; }
static int remembers(const char *path) {
  char known[1024];
  return snesrecomp_rom_cache_read(known, sizeof(known)) ? !strcmp(known, path) : !path[0];
}
static int remembers_patch(const char *path) {
  char known[1024];
  return snes_fixed_content_patch_cache_read(known, sizeof(known)) ? !strcmp(known, path) : !path[0];
}
static int unused_plain(uint8_t **rom, size_t *size, const char *path) {
  (void)rom; (void)size; (void)path; return 0;
}
static void observe(const uint8_t *rom, size_t size) {
  loaded_order = ++calls;
  loaded_size = size;
  loaded_first = rom[0];
  loaded_last = rom[size - 1];
}


static uint8_t *stock(uint32_t *size) {
  *size = 0x8000;
  uint8_t *rom = malloc(*size);
  memset(rom, 0x11, *size);
  return rom;
}

int main(void) {
  char reason[256];
  {
    SnesDesktopHostGame game = {0};
    game.display_name = "Fixture";
    game.prepare_rom = grow_rom;
    game.on_rom_loaded = observe;
    uint32_t size; uint8_t *rom = stock(&size);
    calls = 0;
    check(SnesHostPrepareRomImage(&game, &rom, &size, "fixture.sfc", reason, sizeof(reason)), "prepare succeeds");
    check(prepare_order == 1 && loaded_order == 2, "on_rom_loaded runs after prepare_rom");
    check(size == 0x10000 && loaded_size == 0x10000, "observer sees the grown size");
    check(loaded_first == 0x5A && loaded_last == 0xA5, "observer sees the prepared bytes");
    free(rom);
  }
  {
    SnesDesktopHostGame game = {0};
    game.on_rom_loaded = observe;
    uint32_t size; uint8_t *rom = stock(&size);
    calls = 0; loaded_order = 0;
    check(SnesHostPrepareRomImage(&game, &rom, &size, "fixture.sfc", reason, sizeof(reason)), "no prepare_rom");
    check(loaded_order == 1 && loaded_size == 0x8000 && loaded_first == 0x11,
          "without prepare_rom the file bytes are observed unchanged");
    free(rom);
  }
  {
    SnesDesktopHostGame game = {0};
    game.prepare_rom = refuse_rom;
    game.on_rom_loaded = observe;
    uint32_t size; uint8_t *rom = stock(&size);
    calls = 0; loaded_order = 0;
    void *original = rom;
    freed_count = 0;
    check(!SnesHostPrepareRomImage(&game, &rom, &size, "fixture.sfc", reason, sizeof(reason)), "refused prepare fails");
    check(rom == NULL && loaded_order == 0, "refusal frees the buffer and observes nothing");
    check(freed_count == 1 && freed[0] == original, "refusal frees the untouched buffer once");
  }
  {
    SnesDesktopHostGame game = {0};
    game.prepare_rom = replace_then_refuse;
    game.on_rom_loaded = observe;
    uint32_t size; uint8_t *rom = stock(&size);
    calls = 0; loaded_order = 0; freed_count = 0;
    check(!SnesHostPrepareRomImage(&game, &rom, &size, "fixture.sfc", reason, sizeof(reason)), "replace+refuse fails");
    check(rom == NULL && loaded_order == 0, "replace+refuse clears and observes nothing");
    check(freed_count == 1 && freed[0] == replacement,
          "refusal frees the replacement buffer, not the stale original");
  }
  {
    SnesDesktopHostGame game = {0};
    game.prepare_rom = clear_then_refuse;
    uint32_t size; uint8_t *rom = stock(&size);
    freed_count = 0;
    check(!SnesHostPrepareRomImage(&game, &rom, &size, "fixture.sfc", reason, sizeof(reason)) && rom == NULL &&
          freed_count == 0, "a title that already freed its buffer is not freed again");
  }
  {
    SnesDesktopHostGame game = {0};
    game.prepare_rom = unused_plain;            /* the reason form wins */
    game.prepare_rom_with_reason = refuse_with_reason;
    uint32_t size; uint8_t *rom = stock(&size);
    check(!SnesHostPrepareRomImage(&game, &rom, &size, "fixture.sfc", reason, sizeof(reason)) &&
          rom == NULL && !strcmp(reason, "the patch does not produce a valid cartridge"),
          "a refusal carries the title's reason");
  }
  {
    SnesDesktopHostGame game = {0};
    game.prepare_rom = refuse_rom;
    uint32_t size; uint8_t *rom = stock(&size);
    check(!SnesHostPrepareRomImage(&game, &rom, &size, "fixture.sfc", reason, sizeof(reason)) &&
          reason[0], "a refusal without the reason form still gives a reason");
  }
  {
    /* Step 0: the image built from the original and a one-byte IPS patch. */
    const char *patch_path = "host_rom_sequence_fixture.ips";
    static const uint8_t ips[] = { 'P','A','T','C','H', 0x00,0x01,0x23, 0x00,0x01, 0xAB, 'E','O','F' };
    FILE *f = fopen(patch_path, "wb");
    check(f && fwrite(ips, 1, sizeof(ips), f) == sizeof(ips), "patch fixture written");
    if (f) fclose(f);
    uint32_t size; uint8_t *rom = stock(&size);
    uint8_t original[32], image_digest[32];
    sha256_compute(rom, size, original);
    uint8_t *expected = malloc(size);
    memcpy(expected, rom, size);
    expected[0x123] = 0xAB;
    sha256_compute(expected, size, image_digest);
    free(expected);
    char patch_hex[65], image_hex[65];
    {
      uint8_t patch_digest[32];
      sha256_compute(ips, sizeof(ips), patch_digest);
      for (int i = 0; i < 32; ++i) {
        sprintf(patch_hex + 2 * i, "%02x", patch_digest[i]);
        sprintf(image_hex + 2 * i, "%02x", image_digest[i]);
      }
    }
    SnesFixedContent content;
    check(snes_fixed_content_init(&content, "Fixture Hack", "Fixture patch", "*.ips", sizeof(ips),
                                  patch_hex, image_hex), "fixed content metadata");
    uint8_t *before = rom;
    check(SnesHostBuildFixedContent(&content, &rom, &size, original, "Fixture", patch_path, reason,
                                    sizeof(reason)) &&
          rom != before && rom[0x123] == 0xAB, "the verified ROM is replaced by the built image");
    free(rom);

    /* Another ROM: the ROM is named, the caller's buffer is untouched. */
    rom = stock(&size);
    rom[7] ^= 0xFF;
    before = rom;
    check(!SnesHostBuildFixedContent(&content, &rom, &size, original, "Fixture", patch_path, reason,
                                     sizeof(reason)) && rom == before &&
          strstr(reason, "The ROM is not the original Fixture"), "another ROM is refused as the ROM");
    free(rom);

    /* A missing patch: the patch is named. */
    rom = stock(&size);
    check(!SnesHostBuildFixedContent(&content, &rom, &size, original, "Fixture", "no-such.ips", reason,
                                     sizeof(reason)) && strstr(reason, "was not found"),
          "a missing patch is refused as the patch");
    free(rom);

    /* The boot sequence as the host calls it. */
    SnesDesktopHostGame game = {0};
    game.display_name = "Patched Title";       /* the executable's own name ... */
    game.rom_name = "Original Game";           /* ... and the ROM's */
    game.prepare_rom = note_rom;
    game.on_rom_loaded = observe;
    char message[SNES_HOST_REFUSAL_MAX];
    rom = stock(&size);
    calls = prepare_order = loaded_order = 0;
    check(SnesHostPrepareCartridge(&game, &content, &rom, &size, "fixture.sfc", original, patch_path,
                                   message, sizeof(message)) && rom && rom[0x123] == 0xAB,
          "boot: the built image is what runs");
    check(prepare_order == 1 && prepare_saw == 0xAB, "boot: prepare_rom is handed the built image");
    check(loaded_order == 2, "boot: on_rom_loaded comes last");
    free(rom);

    /* Refusals stop the sequence, name the game and the cause, free the ROM. */
    SnesFixedContent defective;                /* the right files, another image pinned */
    check(snes_fixed_content_init(&defective, "Fixture Hack", "Fixture patch", "*.ips", sizeof(ips),
                                  patch_hex, patch_hex), "defective build metadata");
    struct { const char *patch; int other_rom, no_rom; const char *expect, *never; const SnesFixedContent *pins; }
        refused[] = {
      { "no-such.ips", 0, 0, "was not found: no-such.ips", "ROM", &content },
      { patch_path, 1, 0, "The ROM is not the original Original Game (", "is a different patch", &content },
      { "no-such.ips", 1, 0, "The ROM is not the original Original Game (", "not found", &content },
      { patch_path, 0, 1, "The ROM file is missing or could not be read:\nfixture.sfc", "patch", &content },
      { patch_path, 0, 0, "The ROM and the Fixture patch are the right files, but the image built from them is "
        "not Fixture Hack (", "is a different patch", &defective },
      { patch_path, 0, 0, "This build is defective.", "The ROM is not the original", &defective },
    };
    for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
      rom = stock(&size);
      if (refused[i].other_rom) rom[7] ^= 0xFF;
      if (refused[i].no_rom) { free(rom); rom = NULL; size = 0; }
      const void *owned = rom;
      calls = freed_count = 0;
      check(!SnesHostPrepareCartridge(&game, refused[i].pins, &rom, &size, "fixture.sfc", original,
                                      refused[i].patch, message, sizeof(message)) && rom == NULL,
            "boot refusal");
      check(calls == 0, "boot refusal: no title hook runs");
      int rom_freed = 0;      /* the build also frees its patch and its image */
      for (int j = 0; j < freed_count; ++j) rom_freed += freed[j] == owned;
      check(owned ? rom_freed == 1 && freed[freed_count - 1] == owned : freed_count == 0,
            "boot refusal: the ROM is freed once");
      check(!strncmp(message, "Cannot start Fixture Hack.\n\n", 28), "boot refusal names the game");
      check(strstr(message, refused[i].expect) && !strstr(message, refused[i].never), refused[i].expect);
      check(!strstr(message, "Patched Title"), "a ROM refusal does not call the ROM by the executable's name");
    }

    /* A title that plays the original: no step 0 at all. No digest, no copy
     * and no second read of the file; the buffer is the one that was read, and
     * the feature groups only learn where to get the original. */
    game.rom_name = NULL;
    game.display_name = "Fixture";
    rom = stock(&size);
    before = rom;
    f = fopen("fixture.sfc", "wb");
    check(f && fwrite(rom, 1, size, f) == size, "ROM fixture written");
    if (f) fclose(f);
    freed_count = digests = allocations = file_reads = reference_images = 0;
    reference_loader = NULL;
    check(SnesHostPrepareCartridge(&game, NULL, &rom, &size, "fixture.sfc", original, "no-such.ips",
                                   message, sizeof(message)) && rom == before && freed_count == 0,
          "boot: the original is the buffer that was read");
    check(digests == 0 && allocations == 0 && file_reads == 0 && reference_images == 0,
          "boot: the original is not hashed, copied or read again");
    check(reference_loader && !memcmp(reference_digest, original, 32), "boot: the original's source is registered");
    /* A group's check asks for it: read, verified, registered once. */
    if (reference_loader) reference_loader();
    check(file_reads == 1 && digests == 1 && reference_images == 1 && reference_first == 0x11,
          "the original is loaded when it is asked for");
    /* The file changed since boot: not the original any more. */
    f = fopen("fixture.sfc", "r+b");
    if (f) { fputc(0x22, f); fclose(f); }
    if (reference_loader) reference_loader();
    check(reference_images == 1, "a changed file is not taken for the original");
    remove("fixture.sfc");
    if (reference_loader) reference_loader();
    check(reference_images == 1, "a missing file is not taken for the original");
    /* No identity: nothing could verify it, so nothing is registered. */
    reference_loader = NULL;
    calls = 0;
    check(SnesHostPrepareCartridge(&game, NULL, &rom, &size, "fixture.sfc", NULL, NULL, message, sizeof(message)) &&
          !reference_loader, "boot: no source without an identity");
    free(rom);
    game.prepare_rom = NULL;
    game.prepare_rom_with_reason = refuse_with_reason;
    rom = stock(&size);
    check(!SnesHostPrepareCartridge(&game, NULL, &rom, &size, "fixture.sfc", NULL, NULL, message,
                                    sizeof(message)) && rom == NULL &&
          strstr(message, "the patch does not produce a valid cartridge"), "boot: prepare_rom's reason is shown");
    remove(patch_path);
  }
  {
    /* From "which ROM" to "remembered", in the host's order. The remembered
     * ROM is the right one; other.sfc is readable and is not. */
    char good[1024], other[1024], gone[1024], rom[1024], message[SNES_HOST_REFUSAL_MAX];
    check(snesrecomp_exe_dir_path("good.sfc", good, sizeof(good)) &&
          snesrecomp_exe_dir_path("other.sfc", other, sizeof(other)) &&
          snesrecomp_exe_dir_path("gone.sfc", gone, sizeof(gone)), "fixture paths");
    uint32_t size; uint8_t *bytes = stock(&size);
    uint8_t digest[32];
    char hex[65];
    sha256_compute(bytes, size, digest);
    for (int i = 0; i < 32; ++i) sprintf(hex + 2 * i, "%02x", digest[i]);
    for (int i = 0; i < 2; ++i) {
      if (i) bytes[7] ^= 0xFF;
      FILE *f = fopen(i ? other : good, "wb");
      check(f && fwrite(bytes, 1, size, f) == size, "ROM fixtures written");
      if (f) fclose(f);
    }
    free(bytes);
    const SnesRomRevision own = { "Original Game (USA)", hex, NULL, NULL, NULL };
    SnesDesktopHostGame game = {0};
    game.display_name = "Patched Title";
    game.rom_name = "Original Game";
    game.expected_sha256_hex = hex;
    SnesFixedContent content;
    check(snes_fixed_content_init(&content, "Fixture Hack", "Fixture patch", "*.ips", 1, hex, hex), "content");

    /* `settled`: the launcher's choice, or the remembered ROM with
     * SkipLauncher; `candidate`: --rom, or a file beside the executable. */
    static const struct { const char *what; int settled, cached; } wrong[] = {
      { "--rom or a file beside the executable", 0, 0 },
      { "SkipLauncher with a replaced remembered ROM", 1, 1 },
      { "a replaced remembered ROM without the launcher", 0, 1 },
      { "the launcher handed back another ROM", 1, 0 },
    };
    for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); ++i)
      for (int unattended = 0; unattended < 2; ++unattended) {
        const char *kept = wrong[i].cached ? other : good;
        check(snesrecomp_rom_cache_write(kept), "remembered");
        snesrecomp_notice_configure(unattended != 0, show_box);
        boxes = pickers = 0;
        snprintf(rom, sizeof(rom), "%s", wrong[i].settled ? other : "");
        const SnesRomIdentityPolicy policy = SnesHostRomPolicy(&game, &content, true, &own, 1, unattended != 0);
        check(!SnesHostResolveRom(&game, &content, policy, wrong[i].settled != 0,
                                  wrong[i].settled || wrong[i].cached ? "" : other,
                                  rom, sizeof(rom), message, sizeof(message)), wrong[i].what);
        check(!strncmp(message, "Cannot start Fixture Hack.\n\n", 28) && strstr(message, other) &&
              strstr(message, "Original Game needs Original Game (USA)"), "the refusal names the original and the file");
        check(!strstr(message, "mod") && !strstr(message, "atch file"), "... and neither the mods nor the patch");
        check(pickers == 0 && boxes == 0, "a refused start asks nothing");
        /* What Die() does with it. */
        check(snesrecomp_notice_fatal("Fixture", message) == 1 && boxes == !unattended, "shown once, where someone is");
        check(remembers(kept), "a refused start leaves rom.cfg alone");
      }

    /* No ROM at all is not a refusal of one; a file that has moved, or one
     * just picked, may be answered with the picker. */
    snesrecomp_notice_configure(false, show_box);
    const SnesRomIdentityPolicy strict = SnesHostRomPolicy(&game, &content, true, &own, 1, false);
    boxes = pickers = 0;
    picks[0] = other; picks[1] = good;
    check(snesrecomp_rom_cache_write(gone), "remembered");
    check(SnesHostResolveRom(&game, &content, strict, false, "", rom, sizeof(rom), message, sizeof(message)) &&
          !strcmp(rom, good) && pickers == 2 && boxes == 1, "a wrong pick can be corrected");
    check(remembers(gone), "resolution itself remembers nothing");
    pickers = 0;
    picks[0] = NULL;
    check(!SnesHostResolveRom(&game, &content, strict, false, "", rom, sizeof(rom), message, sizeof(message)) &&
          !message[0] && pickers == 1, "a closed picker is no refusal");

    /* Any title: a ROM named on the command line that is not the known dump is
     * still started with the warning, as before ... */
    const SnesRomIdentityPolicy lenient = SnesHostRomPolicy(&game, NULL, true, &own, 1, false);
    check(!lenient.strict && strict.strict, "only fixed content is strict");
    check(snesrecomp_rom_cache_write(good), "remembered");
    check(SnesHostResolveRom(&game, NULL, lenient, false, other, rom, sizeof(rom), message, sizeof(message)) &&
          !strcmp(rom, other), "another title still starts an unverified ROM");
    /* ... and a mod plan that cannot run on it is said, not a silent exit. */
    boxes = plan_calls = 0;
    plan_ok = 0;
    check(!SnesHostCommitMods(&game, NULL, commit_plan, plan_error, rom, message, sizeof(message)) && plan_calls == 1 &&
          !strcmp(message, "Cannot start Patched Title.\n\nThe enabled mods were refused: the plan's own reason"),
          "a refused plan gives its reason");
    check(snesrecomp_notice_fatal("Fixture", message) == 1 && boxes == 1, "a refused plan is shown");
    check(remembers(good), "a refused plan does not replace the remembered ROM");
    /* A start that fails later does not either; one that succeeds does. */
    plan_ok = 1;
    check(SnesHostCommitMods(&game, NULL, commit_plan, plan_error, rom, message, sizeof(message)), "an accepted plan");
    SnesHostRememberStart(NULL, rom, "C:/a.ips", true, false);
    check(remembers(good), "nothing replaces the remembered ROM before the start succeeds");
    SnesHostRememberStart(NULL, rom, "C:/a.ips", true, true);
    check(remembers(other), "a successful start is remembered");
    check(remembers_patch(""), "a title that plays the original remembers no patch");
    /* The first ROM ever is kept even if this start stops (a cancelled
     * content preparation must not ask for it again). */
    if (snesrecomp_exe_dir_path("rom.cfg", rom, sizeof(rom))) remove(rom);
    check(remembers(""), "nothing remembered");
    SnesHostRememberStart(NULL, good, "", false, false);
    check(remembers(good), "the first ROM is remembered at once");
    if (snesrecomp_exe_dir_path("rom.cfg", rom, sizeof(rom))) remove(rom);
    remove(good);
    remove(other);
  }
  {
    /* --patch wins over the remembered one ... */
    char buffer[256];
    check(snes_fixed_content_patch_cache_write("C:/remembered.ips"), "patch remembered");
    check(!strcmp(SnesHostPatchChoice("C:/given.ips", buffer, sizeof(buffer)), "C:/given.ips"), "--patch wins");
    check(!strcmp(SnesHostPatchChoice(NULL, buffer, sizeof(buffer)), "C:/remembered.ips"), "else the remembered patch");
    check(snes_fixed_content_patch_cache_write(""), "patch forgotten");
    check(!strcmp(SnesHostPatchChoice(NULL, buffer, sizeof(buffer)), ""), "else none");

    /* ... and is itself remembered exactly as --rom is. */
    const SnesFixedContent content = { .name = "Fixture Hack", .patch_label = "Fixture patch" };
    SnesHostRememberStart(&content, "C:/a.sfc", "C:/wrong.ips", false, false);
    check(remembers("C:/a.sfc") && remembers_patch(""), "a refused patch is not remembered, not even as the first");
    SnesHostRememberStart(&content, "C:/a.sfc", "C:/first.ips", true, false);
    check(remembers_patch("C:/first.ips"), "the first verified patch is remembered at once");
    SnesHostRememberStart(&content, "C:/b.sfc", "C:/wrong.ips", false, false);
    SnesHostRememberStart(&content, "C:/b.sfc", "C:/second.ips", true, false);
    check(remembers("C:/a.sfc") && remembers_patch("C:/first.ips"),
          "a start that has not succeeded replaces neither remembered file");
    SnesHostRememberStart(&content, "C:/b.sfc", "C:/second.ips", true, true);
    check(remembers("C:/b.sfc") && remembers_patch("C:/second.ips"), "a start that succeeded replaces both");
    SnesHostRememberStart(&content, "C:/b.sfc", "", false, true);
    check(remembers_patch("C:/second.ips"), "no patch does not forget one");
    check(snes_fixed_content_patch_cache_write(""), "patch forgotten");
    char cfg[1024];
    if (snesrecomp_exe_dir_path("rom.cfg", cfg, sizeof(cfg))) remove(cfg);
  }
  {
    /* Who answers a picker or a box. */
    static const struct { const char *line[4]; int unattended; } starts[] = {
      { { "game" }, 0 },
      { { "game", "--paused" }, 0 },            /* skips the launcher, nothing else */
      { { "game", "--no-launcher" }, 0 },
      { { "game", "--script", "route.txt" }, 1 },
      { { "game", "--input-script", "route.txt" }, 1 },
      { { "game", "--framedump", "dump" }, 1 },
      { { "game", "--capture-out", "frames" }, 1 },
      { { "game", "--capture-wav", "a.wav" }, 1 },
      { { "game", "--exit-at-frame", "60" }, 1 },
    };
    for (unsigned i = 0; i < sizeof(starts) / sizeof(starts[0]); ++i) {
      int argc = 0;
      while (argc < 4 && starts[i].line[argc]) ++argc;
      SnesrecompHostArgs args = parse(argc, (const char **)starts[i].line);
      check(SnesHostUnattended(&args, NULL, NULL, NULL, NULL) == starts[i].unattended,
            argc > 1 ? starts[i].line[1] : "a plain start is attended");
    }
    const char *plain[] = { "game" };
    SnesrecompHostArgs args = parse(1, plain);
    check(!SnesHostUnattended(&args, "windows", "0", "0", "0"), "a visible window is attended");
    check(SnesHostUnattended(&args, "dummy", NULL, NULL, NULL), "the dummy video driver is unattended");
    check(SnesHostUnattended(&args, "offscreen", NULL, NULL, NULL), "the offscreen video driver is unattended");
    check(SnesHostUnattended(&args, NULL, "1", NULL, NULL), "a hidden window is unattended");
    check(SnesHostUnattended(&args, NULL, NULL, "1", NULL), "a hidden launcher test is unattended");
    check(SnesHostUnattended(&args, NULL, NULL, NULL, "120"), "a bounded run is unattended");
    /* The host's own step: once the line is read, the next refusal (here the
     * writable folder's) already follows the verdict -- also of a start that
     * was decided the other way before. */
    SnesDesktopHostGame game = {0};
    game.display_name = "Fixture";
    for (unsigned i = 0; i < sizeof(starts) / sizeof(starts[0]); ++i) {
      char *copy[5] = {0}, **line = copy;
      int argc = 0;
      while (argc < 4 && starts[i].line[argc]) { copy[argc] = (char *)(uintptr_t)starts[i].line[argc]; ++argc; }
      boxes = 0;
      snesrecomp_notice_configure(!starts[i].unattended, show_box);   /* never the platform's own box */
      check(SnesHostReadCommandLine(&game, NULL, "game", &argc, &line, &args, no_env, no_env, show_box) == -1,
            "the start goes on");
      check(snesrecomp_notice_fatal("Fixture", "the writable folder cannot be used") != 0 &&
            boxes == !starts[i].unattended, argc > 1 ? starts[i].line[1] : "a plain start's first refusal is shown");
    }
    for (unsigned i = 0; i < 4; ++i) {
      static const char *const names[] = { "SDL_VIDEODRIVER", "WINDOW_HIDDEN", "LNG_TEST_HIDDEN", "RUN_FRAMES" };
      char name[] = "game", *copy[] = { name, NULL }, **line = copy;
      int argc = 1;
      boxes = 0;
      env_name = names[i];
      env_value = i ? "1" : "dummy";
      check(SnesHostReadCommandLine(&game, NULL, "game", &argc, &line, &args, i & 1 ? one_env : no_env,
                                    i & 1 ? no_env : one_env, show_box) == -1, "the start goes on");
      check(snesrecomp_notice_fatal("Fixture", "refused") != 0 && !boxes, names[i]);
    }
    {
      /* --patch means nothing to a title that plays the original. */
      const SnesFixedContent hack = { .name = "Fixture Hack" };
      char *copy[] = { (char *)(uintptr_t)"game", (char *)(uintptr_t)"--patch", (char *)(uintptr_t)"a.ips", NULL };
      char **line = copy;
      int argc = 3;
      check(SnesHostReadCommandLine(&game, NULL, "game", &argc, &line, &args, no_env, no_env, show_box) == 2,
            "--patch is refused without patched content");
      line = copy; argc = 3;
      copy[1] = (char *)(uintptr_t)"--patch"; copy[2] = (char *)(uintptr_t)"a.ips";
      check(SnesHostReadCommandLine(&game, &hack, "game", &argc, &line, &args, no_env, no_env, show_box) == -1 &&
            args.patch != NULL, "--patch is taken with it");
    }
    boxes = 0;
    snesrecomp_notice_configure(true, show_box);
    check(snesrecomp_notice_fatal("Fixture", "unattended refusal") != 0, "an unattended refusal is an error exit");
    check(boxes == 0, "an unattended refusal opens no window");
    snesrecomp_notice_configure(false, show_box);
    check(snesrecomp_notice_fatal("Fixture", "attended refusal") != 0, "an attended refusal is an error exit");
    check(boxes == 1 && !strcmp(box_title, "Fixture") && !strcmp(box_text, "attended refusal"),
          "an attended refusal is shown");
  }
  {
    /* What the ROM prompts say, for a title under another name than its ROM's. */
    static const uint8_t wrong[0x8000] = { 1 };
    FILE *f = fopen("wrong.sfc", "wb");
    check(f && fwrite(wrong, 1, sizeof(wrong), f) == sizeof(wrong), "wrong ROM written");
    if (f) fclose(f);
    SnesDesktopHostGame game = {0};
    game.display_name = "Patched Title";
    game.rom_name = "Original Game";
    game.region = "JPN";
    game.expected_sha256_hex = "12b77c4bc9c1832cee8881244659065ee1d84c70c3d29e6eaf92e6798cc2ca72";
    char label[160], text[1536];
    int count = 0;
    SnesRomRevision *catalog = SnesHostRomCatalog(&game, label, sizeof(label), &count);
    check(catalog && count == 1 && !strcmp(catalog[0].label, "Original Game (JPN)"), "the ROM entry names the original");
    SnesRomIdentityPolicy policy = SnesHostRomPolicy(&game, NULL, true, catalog, count, true);
    check(snes_rom_identity_check_file("wrong.sfc", policy.catalog, policy.catalog_count, policy.required_sha256_hex,
                                       policy.subject, policy.help, NULL, text, sizeof(text)) == kSnesRom_Unknown,
          "a wrong ROM is refused");
    check(strstr(text, "Original Game needs Original Game (JPN)") && !strstr(text, "Patched Title"),
          "the refusal asks for the original");
    check(policy.non_interactive && !SnesHostRomPolicy(&game, NULL, false, catalog, count, false).required_sha256_hex,
          "the prompt follows the start and the known identity");
    SnesHostRomOwnership(&game, text, sizeof(text));
    check(!strcmp(text, "You must legally own a copy of Original Game."), "ownership names the original");
    free(catalog);
    /* The port's own entry wins, and a title under the ROM's name says that. */
    const SnesRomRevision own = { "Listed (Rev 1)", game.expected_sha256_hex, NULL, NULL, NULL };
    game.rom_revisions = &own;
    game.num_rom_revisions = 1;
    game.rom_name = NULL;
    catalog = SnesHostRomCatalog(&game, label, sizeof(label), &count);
    check(catalog && count == 1 && !strcmp(catalog[0].label, "Listed (Rev 1)"), "a catalogued dump is not repeated");
    check(!strcmp(SnesHostRomName(&game), "Patched Title"), "one name for both without rom_name");
    free(catalog);
    remove("wrong.sfc");
  }
  {
    /* Broken build metadata: every text is printable, every patch refused. */
    static const char digest[] = "12b77c4bc9c1832cee8881244659065ee1d84c70c3d29e6eaf92e6798cc2ca72";
    const struct { const char *name, *label, *patterns; size_t size; const char *patch, *image; } bad[] = {
      { NULL, "p", "*.ips", 1, digest, digest }, { "n", NULL, "*.ips", 1, digest, digest },
      { "n", "p", NULL, 0, digest, digest },     { "n", "p", NULL, 1, "short", digest },
      { "n", "p", "", 1, digest, "short" },      { NULL, NULL, NULL, 0, NULL, NULL },
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
      SnesFixedContent content;
      char text[256], why[256];
      check(!snes_fixed_content_init(&content, bad[i].name, bad[i].label, bad[i].patterns, bad[i].size,
                                     bad[i].patch, bad[i].image), "broken metadata is refused");
      check(content.name && content.patch_label && content.patch_patterns, "its texts are printable");
      if (!content.name || !content.patch_label || !content.patch_patterns) continue;
      snprintf(text, sizeof(text), "%s|%s|%s", content.name, content.patch_label, content.patch_patterns);
      check(text[0] && !strstr(text, "(null)"), "its texts are printed");
      check(!snes_fixed_content_check_patch(&content, "no-such.ips", why, sizeof(why)) && why[0], "it takes no patch");
    }
  }
  if (fails) return 1;
  printf("ok: host_rom_sequence\n");
  return 0;
}
