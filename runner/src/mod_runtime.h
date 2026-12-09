#pragma once

#include <stdint.h>

#include "rom_identity.h"

#ifdef __cplusplus
#include <filesystem>
#include <string>

#if defined(RECOMP_LAUNCHER)
#include "recomp_launcher.h"
#endif

namespace SNESRecomp {

/*
 * Initialize the package catalog rooted at <exe>/mods for one verified game.
 * The ROM digest is the canonical lowercase SHA-256 used by package targets.
 */
bool mod_runtime_initialize(const std::filesystem::path& root,
                            const std::string& game_id,
                            const std::string& rom_sha256,
                            std::string* error = nullptr);

/*
 * Resolve the staged feature selections, validate the selected ROM, persist
 * state, and prepare the trusted-plugin activation plan.
 */
bool mod_runtime_commit(const std::filesystem::path& rom_path = {},
                        std::string* error = nullptr);

/* Invoke the trusted, statically linked plugins selected by the committed plan. */
void mod_runtime_activate_plugins();

#if defined(RECOMP_LAUNCHER)
const ::RecompLauncherCModProvider* mod_runtime_launcher_provider();
#endif

}  // namespace SNESRecomp
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*SNESModActivationCallback)(void);
typedef void (*SNESModFrameCallback)(void);
typedef int (*SNESModApuWriteCallback)(uint16_t reg, uint8_t value);

struct RecompLauncherCModProvider;

/* The directory the BUILD stages the preloaded catalog into, relative to the
 * executable. Pass this as `root` to snes_mod_runtime_initialize_c rather than
 * spelling it out: the framework moved the layout from "mods" to
 * "mods/preloaded" (see SNESRECOMP_MOD_CATALOG_DEST in runner.cmake), the
 * shared desktop host was updated, and every port that resolved the root for
 * itself kept looking in the old place -- which presents to a player as a Mods
 * page with nothing in it, no error anywhere. */
#define SNES_MOD_CATALOG_ROOT "mods/preloaded"

int snes_mod_runtime_initialize_c(const char* root,
                                  const char* game_id,
                                  const char* rom_sha256);
/* A second, read-only catalog whose packages/ are listed alongside root's,
 * for a host that keeps root (state.toml, installed packages) in a per-user
 * data folder while the packages the build staged stay in the install
 * (--data-dir). Call before snes_mod_runtime_initialize_c; NULL clears it.
 * A package in both is root's copy. A shipped package cannot be removed, and
 * nothing is ever written under this folder. */
void snes_mod_runtime_set_shipped_root_c(const char* shipped_root);
/* The port's catalog of known dumps (borrowed; must outlive the runtime). A
 * file picked for a resource with normalized_sha256 that does not match is
 * then named ("Wrong ROM: this is Mega Man X3 (Japan). Select Mega Man X3
 * (USA) (SHA-256 ...).") rather than reported only as wrong. */
void snes_mod_runtime_set_rom_catalog_c(const SnesRomRevision* catalog,
                                        int count);
int snes_mod_runtime_commit_c(const char* rom_path);
void snes_mod_runtime_activate_plugins_c(void);
const struct RecompLauncherCModProvider*
snes_mod_runtime_launcher_provider_c(void);
const char* snes_mod_runtime_last_error_c(void);
int snes_mod_runtime_feature_enabled_c(const char* package_id,
                                       const char* feature_id);
/* The committed path of an [[external_rom]]/[[resource]] the player selected
 * for a feature, or 0 (and an empty string) when none is selected. This is the
 * engine-owned answer content_variant.c resolves donor ROMs through; a plugin
 * that re-parses state.toml by hand is doing the runtime's job twice. */

/* Verdicts for snes_mod_runtime_check_set_c. Values match the wire codes in
 * the netplay protocol, but are declared here so the mod runtime does not have
 * to know what a packet is -- the netplay layer owns that mapping. */
#define SNES_MODSET_OK      0
#define SNES_MODSET_MISSING 1  /* package absent entirely */
#define SNES_MODSET_VERSION 2  /* present at a different version */
#define SNES_MODSET_OPTION  3  /* option, value, or selection we cannot meet */
#define SNES_MODSET_TOO_BIG 4  /* set too large to compare honestly */

/* Write the host's set into this build's own selection, so a player whose
 * mods differ can join by starting again rather than by reproducing someone
 * else's configuration by hand. Disables everything the host does not run: a
 * set is the whole selection, and an extra mod differs as surely as a missing
 * one. All-or-nothing -- a partially adopted set matches neither side.
 *
 * Cannot take effect in the current launch: mods activate before the netplay
 * session exists, so the contract is "your settings now match, start again". */
int snes_mod_runtime_adopt_set_c(const char* want, char* reason, uint32_t cap);

/* Is `package_id` installed at `version`? 1 yes, 0 present at another version,
 * -1 absent. Writes the package's display name (falling back to its id) so a
 * lobby row can name what a player needs to install. */
int snes_mod_runtime_have_package_c(const char* package_id, const char* version,
                                    char* name_out, uint32_t name_cap);

/* Features of installed `package_id` whose required owner files are not
 * provided (unselected, missing, or the wrong file), comma-separated into
 * `out`. Every feature, enabled or not. Returns how many. */
int snes_mod_runtime_missing_files_c(const char* package_id, char* out,
                                     uint32_t cap);

/* One package row on the lobby wire.
 *
 * The effective-set text below is keyed by FEATURE, which is the right grain
 * for "are we simulating the same thing". The lobby server asks a coarser
 * question -- does this peer have this package at this version, at all -- so
 * these rows are per PACKAGE, and carry the enabled feature ids alongside for
 * the player to read. Both grains describe the same selection; neither
 * replaces the other. */
#define SNES_MOD_ROW_ID_LEN    96
#define SNES_MOD_ROW_VER_LEN   32
#define SNES_MOD_ROW_NAME_LEN  64
#define SNES_MOD_ROW_FEATS_LEN 192

typedef struct SnesModPkgRow {
    char id[SNES_MOD_ROW_ID_LEN];
    char version[SNES_MOD_ROW_VER_LEN];
    char name[SNES_MOD_ROW_NAME_LEN];
    /* Plan rows only: comma-separated ids of the features the host turned on.
     * Empty on an offer row, which says only "I have this package". */
    char features[SNES_MOD_ROW_FEATS_LEN];
} SnesModPkgRow;

/* The host's required plan: one row per package with at least one ENABLED
 * feature, at the version actually selected. Returns the number of rows
 * written (capped at `max`), or 0 when nothing is enabled.
 *
 * A row whose id or version does not fit is DROPPED rather than truncated: a
 * truncated id names a different package, and the server would compare it to
 * a peer's offer and reach a confident wrong answer. */
int snes_mod_runtime_plan_rows_c(SnesModPkgRow* out, int max);

/* Every (package, version) installed on this machine -- what a peer offers so
 * the server can tell what it is missing. Enabled or not: the question is
 * possession, and the host's plan decides what runs. Same drop-don't-truncate
 * rule as above. */
int snes_mod_runtime_installed_rows_c(SnesModPkgRow* out, int max);

/* Where `package_id`@`version` lives on disk (its version directory).
 *
 * A mod's data belongs INSIDE its package, because that is the unit that gets
 * transferred: a package whose files sit elsewhere in the install arrives at a
 * peer as a manifest describing a mod it does not have. Plugins resolve their
 * assets from here rather than from the executable's directory.
 *
 * Pass NULL for `version` to get the selected one. Returns 1 on success. */
int snes_mod_runtime_package_root_c(const char* package_id, const char* version,
                                    char* out, uint32_t cap);

/* ---- peer-to-peer package transfer -------------------------------------
 *
 * The host packs a package it has; the guest verifies and installs it. The
 * bytes travel over a direct ICE connection between the two players, never
 * through the lobby server -- see runner/src/lobby.
 */

/* Pack `package_id`@`version` into a .snesmod archive in memory.
 *
 * Writes the archive's SHA-256 as lowercase hex into `sha256_hex` (needs 65
 * bytes). The digest is computed here, at the source, so the receiver checks
 * the bytes it actually got against a value that never shared a path with
 * them. Returns 1 on success; *out must then be released with
 * snes_mod_runtime_free_blob_c. */
int snes_mod_runtime_export_package_c(const char* package_id,
                                      const char* version,
                                      uint8_t** out, uint32_t* out_len,
                                      char* sha256_hex, uint32_t sha_cap,
                                      char* err, uint32_t err_cap);
void snes_mod_runtime_free_blob_c(uint8_t* blob);

/* Install a received archive.
 *
 * `expect_sha256` is REQUIRED and checked before a single byte is unpacked:
 * this is code from another machine, and the digest is the only thing tying
 * what arrived to what the host said it was sending. A mismatch is refused
 * without touching the mod directory. Returns 1 on success. */
int snes_mod_runtime_install_blob_c(const uint8_t* data, uint32_t len,
                                    const char* expect_sha256,
                                    char* installed_id, uint32_t id_cap,
                                    char* installed_ver, uint32_t ver_cap,
                                    char* err, uint32_t err_cap);

/* Can this build honour the host's mod set? Returns one of the above and
 * writes a player-actionable reason ("missing mod: x", "y needs version z").
 * Empty reason on OK. */
int snes_mod_runtime_check_set_c(const char* want, char* reason, uint32_t cap);

/* The effective mod set as canonical text, one line per ENABLED feature:
 *   "<package>@<version>/<feature> <option>=<value> ...\n"
 * Sorted and using resolved option values, so equal selections produce
 * byte-identical output on any machine. A prepared native plan also carries
 * "native-source=<digest>\n", covering the loaded image and selected native
 * bodies. "(none)\n" when nothing is enabled and no image is prepared.
 * Returns the length that WOULD be written, so truncation is detectable.
 *
 * This is what netplay peers must agree on: a mod that patches guest memory is
 * simulation state, and two peers running different sets cannot stay in sync. */
/*
 * The cosmetic allowlist in force for this session: which packages the
 * AUTHORITY for this match (the automatch ruleset the server published, or
 * the lobby host's caps) has granted the presentation-only exemption to.
 *
 * ';'-separated, each entry `id@version` or `id@version#sha256`, the digest
 * being of the package packed by the runtime's own deterministic zip.
 *
 * NULL or "" revokes every exemption -- the safe default, and the one an
 * older host or a ruleset without the key must produce. A manifest's
 * `presentation_only = true` is only the mod asking; this is the grant.
 */
void snes_mod_runtime_set_cosmetic_allow_c(const char* allow);
int snes_mod_runtime_get_cosmetic_allow_c(char* out, uint32_t cap);

/* Deterministic content digest of an installed package, as 64 lowercase hex
 * characters. Pass NULL/"" for `version` to use the selected one. 1 on
 * success. Use it to WRITE an allowlist entry; matching one is the runtime's
 * job. */
int snes_mod_runtime_package_digest_c(const char* package_id,
                                      const char* version,
                                      char* out, uint32_t cap);

/* The evidence for every exemption this build is actually taking, one
 * `id@version#sha256` per package. Send it with an automatch ticket so the
 * SERVER checks the exemptions against its own allowlist, instead of being
 * handed this client's verdict and having to take it on faith. A package whose
 * digest cannot be computed reports an empty one, which matches no pinned
 * entry and so fails closed. Returns the bytes that WOULD be written. */
int snes_mod_runtime_exempted_packages_c(char* out, uint32_t cap);

/* Enabled features claiming the cosmetic exemption without a grant, one
 * `package@version/feature` per line; empty when there are none. A queue gate
 * must treat these as simulation-affecting -- not because they necessarily
 * are, but because no authority has said they are not. Returns the bytes that
 * WOULD be written, so truncation is distinguishable from emptiness. */
int snes_mod_runtime_unapproved_cosmetics_c(char* out, uint32_t cap);

int snes_mod_runtime_effective_set_c(char* out, uint32_t cap);
  /* Persist local preferences/resources without activating a ROM plan. */
  int snes_mod_runtime_save_preferences_c(void);

/* ---- in-game settings -----------------------------------------------------
 * The features of the selected packages, read the way the launcher's Mods
 * page reads them but without the launcher, for an in-game menu. Packages the
 * player never sees (the engine's own diagnostics) are left out. Indexes are
 * stable for a session: the catalog is fixed once the runtime is up. */
#define SNES_MOD_INFO_ID_LEN    96
#define SNES_MOD_INFO_NAME_LEN  96
#define SNES_MOD_INFO_DESC_LEN  640
#define SNES_MOD_INFO_VALUE_LEN 64

typedef struct SnesModFeatureInfo {
    char package_id[SNES_MOD_INFO_ID_LEN];
    char package_name[SNES_MOD_INFO_NAME_LEN];
    char feature_id[SNES_MOD_INFO_ID_LEN];
    char name[SNES_MOD_INFO_NAME_LEN];
    char group[SNES_MOD_INFO_NAME_LEN];
    char description[SNES_MOD_INFO_DESC_LEN];
    int enabled;        /* the current selection (what state.toml says) */
    int option_count;
} SnesModFeatureInfo;

#define SNES_MOD_OPTION_TYPE_BOOLEAN 0
#define SNES_MOD_OPTION_TYPE_CHOICE  1
#define SNES_MOD_OPTION_TYPE_INTEGER 2

typedef struct SnesModOptionInfo {
    char id[SNES_MOD_INFO_ID_LEN];
    char label[SNES_MOD_INFO_NAME_LEN];
    char description[SNES_MOD_INFO_DESC_LEN];
    char value[SNES_MOD_INFO_VALUE_LEN];          /* current, resolved */
    int type;                                     /* SNES_MOD_OPTION_TYPE_* */
    int64_t min_value, max_value, step;           /* integer */
    int choice_count;                             /* choice */
} SnesModOptionInfo;

int snes_mod_runtime_feature_count_c(void);
int snes_mod_runtime_feature_info_c(int index, SnesModFeatureInfo* out);
int snes_mod_runtime_option_info_c(const char* package_id, const char* feature_id,
                                   int index, SnesModOptionInfo* out);
int snes_mod_runtime_option_choice_c(const char* package_id, const char* feature_id,
                                     const char* option_id, int index,
                                     char* value, uint32_t value_cap,
                                     char* label, uint32_t label_cap);

/* Change a feature's selection (enabled: 0/1, or -1 to leave it) and/or one
 * option, and write state.toml at once, so the launcher and the next launch
 * agree with what the player picked in game. What a RUNNING game does with
 * the change is the caller's business: plugins are not re-activated (the
 * committed plan stays what this session started with), but
 * snes_mod_runtime_feature_enabled_c / _option_value_c report the new
 * selection from here on. Refused while a lobby's temporary selection is
 * staged. Returns nonzero on success. */
int snes_mod_runtime_persist_feature_c(const char* package_id, const char* feature_id,
                                       int enabled, const char* option_id,
                                       const char* value);
  /* A trusted host may negotiate this option's effective value separately.
   * Omit only that option from network selection/identity and never adopt a
   * peer's saved value for it. The feature and all other options still match. */
  int snes_mod_runtime_network_local_option_c(const char* package_id,
                                              const char* feature_id,
                                              const char* option_id);

/* Stage a lobby's selections without replacing the owner's offline plan.
 * Idempotent, not nested. Resources remain local and persist normally.
 * End restores selections/validation; call before activation, never mid-game. */
int snes_mod_runtime_begin_temporary_c(void);
void snes_mod_runtime_end_temporary_c(void);

/* Resolve an admitted feature's configured resource without truncation. */
int snes_mod_runtime_resource_path_c(const char* package_id, const char* feature_id,
                                      const char* resource_id, char* out, uint32_t cap);

int snes_mod_runtime_feature_option_value_c(const char* package_id,
                                            const char* feature_id,
                                            const char* option_id,
                                            char* out,
                                            uint32_t cap);

/*
 * Register a trusted implementation. A .snesmod archive may select only this
 * stable id; archives never provide native code, symbols, or library paths.
 */
/*
 * Register a plugin AND classify it as presentation-only: this callback
 * changes what the machine draws and touches no CPU, WRAM, VRAM, OAM, CGRAM,
 * APU or save state.
 *
 * This is the EXECUTABLE vouching for a function it contains, and it is the
 * only way that classification can be made. A manifest's
 * `presentation_only = true` is the mod vouching for itself, which is worth
 * nothing on its own -- a feature whose plugins were registered the ordinary
 * way is refused the exemption however its manifest is written. So a package
 * can only ever claim the exemption for behaviour this build already ships and
 * has already classified; it cannot describe new cosmetic behaviour into
 * existence, because it cannot introduce code at all.
 *
 * Use it only where that is demonstrably true. It is a security boundary, not
 * a label.
 */
int snes_mod_register_presentation_plugin(const char* id,
                                          SNESModActivationCallback callback);

int snes_mod_register_activation_plugin(const char* id,
                                        SNESModActivationCallback callback);

/*
 * Register game-owned startup policy used to make a mod authoritative over a
 * legacy config flag. The reset callback runs before active plugins, so a
 * disabled feature reliably restores the stock behavior on every launch.
 */
int snes_mod_register_reset_callback(SNESModActivationCallback callback);

/*
 * Register callbacks from an active trusted plugin. APU write callbacks may
 * return nonzero to consume the write before it reaches the stock SPC ports.
 */
int snes_mod_register_frame_callback(SNESModFrameCallback callback);
int snes_mod_register_apu_write_callback(SNESModApuWriteCallback callback);
void snes_mod_runtime_frame_tick_c(void);
int snes_mod_runtime_filter_apu_write_c(uint16_t reg, uint8_t value);

/*
 * Input transforms: controller remaps and macros (a shoulder button that
 * aims diagonally, a held button that arms missiles, a right-stick menu that
 * presses Select for you).
 *
 * The desktop host applies them to each LOCAL seat's 12-bit button word
 * (SNES_PAD_* bit order, snes_overlay_draw.h) before the word reaches
 * anything else: netplay exchange, replay recording, run-ahead and the
 * guest all see the transformed word, so a transform is deterministic
 * everywhere without being part of the simulation. It may keep its own
 * state across calls (one call per seat per real frame). It may read guest
 * WRAM, which is the state the frame is about to start from, and must not
 * write it. Register during activation, like frame callbacks; activating a
 * new plan clears them. Transforms run in registration order.
 */
typedef struct SnesModInputContext {
    int player;                   /* seat, 0-based */
    const uint8_t* wram;          /* guest WRAM ($7E:0000-$7F:FFFF), read-only */
    int16_t right_x, right_y;     /* host right stick, SDL range; 0 without one */
    int16_t left_trigger, right_trigger; /* 0..32767; 0 without analog triggers */
} SnesModInputContext;
typedef uint16_t (*SNESModInputTransform)(uint16_t buttons,
                                          const SnesModInputContext* ctx);
int snes_mod_register_input_transform(SNESModInputTransform transform);
uint16_t snes_mod_runtime_transform_input_c(uint16_t buttons,
                                            const SnesModInputContext* ctx);

/*
 * Request battery-backed SRAM for a stock cart that declares none. This is
 * for enhancement mods that add guest-visible saves to password-only games.
 * Existing cartridge SRAM is never resized by a mod.
 */
int snes_mod_request_synthetic_sram_c(uint32_t bytes);
uint32_t snes_mod_runtime_synthetic_sram_size_c(void);

#if defined(_MSC_VER)
#pragma section(".CRT$XCU", read)
#define SNES_MOD_CONSTRUCTOR(name)                                          \
    static void __cdecl name(void);                                         \
    __declspec(allocate(".CRT$XCU"))                                        \
    static void (__cdecl* name##_constructor)(void) = name;                 \
    static void __cdecl name(void)
#elif defined(__GNUC__) || defined(__clang__)
#define SNES_MOD_CONSTRUCTOR(name)                                          \
    static void name(void) __attribute__((constructor));                    \
    static void name(void)
#else
#error "SNES mod plugin registration needs a supported constructor mechanism"
#endif

#ifdef __cplusplus
}
#endif
