#pragma once

/*
 * host_main.h — the framework's desktop host, as a linkable unit.
 *
 * A game repo's main.c is a thin shim: it fills in a SnesDesktopHostGame
 * (identity, and the hooks this particular title needs) and calls
 * snesrecomp_desktop_main(). Everything a port used to carry in its own
 * 2,000-line main.c -- the pre-boot launcher, ROM resolution and digest
 * checks, config.ini and keybinds.ini, the window and the SDL / OpenGL
 * presenters, audio, gamepads, the in-game save-state browser and rewind
 * filmstrip, the OSD, the pacing clock, crash handlers and the post-mortem
 * report, the scripted-input harness -- lives here, and reaches every port
 * by pulling. The same shape as snesrecomp_target_post_mortem() and the
 * other snesrecomp_target_* helpers, one level up: snesrecomp_target_desktop_host().
 *
 * Why a unit and not an include: tools/new_project copies its main.c template
 * into the new repo at scaffold time, so a fix to the template reached no
 * project that already existed. Two ports scaffolded a week apart from the
 * same framework had different hosts, and neither could get the other's
 * fixes without a hand merge. mmx23_host_main.inc solved the same problem
 * for the two Mega Man X hosts by being included into each, parameterized by
 * macros; this is that idea with a struct instead of macros, so a port can be
 * built against it without defining anything at all.
 *
 * Derived from SuperMetroidRecomp's src/main.c (2026-09), itself a descendant
 * of the MMX host, with what the new-project template had that it lacked:
 * mod packages, Generate & rebuild, the netplay barrier, --launcher /
 * --no-launcher, and the ROM-beside-the-exe resolution.
 *
 * The host DEFINES the following symbols the framework leaves to hosts, so a
 * shim must not: Die, RtlApuLock/RtlApuUnlock, g_spc_player, RtlDrawPpuFrame,
 * g_ws_active, g_ws_extra, g_new_ppu, MkDir, ChangeWindowScale. It does NOT
 * define debug_on_* (those belong with the trace build; see
 * host_contract.c in a scaffolded project).
 */

#include <stddef.h>
#include <stdint.h>
#include "display_aspect.h"
#include "local_views.h"
#include "rom_identity.h"
#include "hires_present.h"
#include "frame_views.h"
struct SnesWidescreenMod;

#ifdef __cplusplus
extern "C" {
#endif

struct RtlGameInfo;
struct SpcPlayer;
struct RecompLauncherCModProvider;
struct SnesHdFrame;
struct RecompLauncherCGameInfo;
struct SnesReplaySessionGame;
struct SnesHostLobbyOpts;
struct SnesNetplayConfig;
struct RecompLauncherCSettings;
struct SnesHdGpu;
struct SnesHdGpuImage;
struct SnesHdGpuStats;
struct SDL_Window;
union SDL_Event;


/* Per-frame numbers a game's after_run_frame hook may want. Wall-clock
 * figures are diagnostics only; nothing here samples or changes guest state. */
typedef struct SnesDesktopHostFrameStats {
  unsigned frame;            /* 1-based count of simulated frames so far */
  double run_seconds;        /* since the main loop started */
  double guest_seconds;      /* wall time RtlRunFrame took for this frame */
  int audio_output_rate;     /* device rate, 0 when audio is disabled */
} SnesDesktopHostFrameStats;

/* Optional normal-report audio observations. Pass the exact visible Diagnostics
 * recording predicate on the simulation thread after real frames, and once with NULL/final=1 from
 * on_shutdown, before audio/video teardown. Off performs no queries or output. */
void snesrecomp_desktop_audio_diagnostics(int enabled,
    const SnesDesktopHostFrameStats *frame, int final_snapshot);
#define SNESRECOMP_HAS_AUDIO_REPORT_DIAGNOSTICS 1


/* Read-only notifications for a title's existing visible Diagnostics recorder.
 * Durations are seconds; unavailable backend-specific values stay negative.
 * No observer means no additional timing or CPU-time queries. */
typedef enum SnesHostPhase {
  SNES_HOST_GUEST, SNES_HOST_RASTER, SNES_HOST_ACQUIRE, SNES_HOST_COMPOSE,
  SNES_HOST_PRESENT, SNES_HOST_TRACE, SNES_HOST_GAME_HOOK, SNES_HOST_EVENTS,
  SNES_HOST_WAIT, SNES_HOST_PHASE_COUNT,
  SNES_HOST_TEXTURE_LOCK, SNES_HOST_TEXTURE_UNLOCK, SNES_HOST_CLEAR,
  SNES_HOST_BLIT, SNES_HOST_SWAP, SNES_HOST_INPUT
} SnesHostPhase;
typedef enum SnesHostObservationKind {
  SNES_HOST_SESSION, SNES_HOST_PHASE, SNES_HOST_ITERATION, SNES_HOST_EVENT,
  SNES_HOST_END
} SnesHostObservationKind;
struct SDL_Renderer;
typedef struct SnesHostObservation {
  SnesHostObservationKind kind;
  SnesHostPhase phase;
  unsigned frame;
  uint64_t presentations, missed_presentations;
  double at, seconds, thread_cpu_seconds, wanted_seconds, refresh_hz;
  struct SDL_Window *window;
  struct SDL_Renderer *renderer; /* NULL on the GL backend. */
  int width, height, vsync, paused;
  int shader_loaded;
  int controller_id, controller_x, controller_y, controller_attached;
  uint32_t controller_buttons;
  const char *backend, *event;
  const char *gpu, *gpu_vendor, *driver;
  const struct SnesHdGpuStats *hd_gpu;
} SnesHostObservation;

typedef struct SnesDesktopHostGame {
  /* ── Identity ─────────────────────────────────────────────────────────── */
  const char *display_name;      /* "Super Metroid" (report header, launcher) */
  const char *window_title;      /* NULL: "<display_name> (Recompiled)" */
  const char *launcher_title;    /* NULL: "<display_name> — Launcher" */
  const char *region;            /* "JPN" (launcher subtitle); NULL: none */
  const char *rom_file;          /* SNESRECOMP_ROM_FILE: a copy beside the exe
                                    is picked up without a prompt; NULL: skip */
  const char *expected_sha256_hex; /* 64 hex chars, or NULL/"" = cannot verify */
  const char *expected_crc32_hex;  /* 8 hex chars, or NULL/"" */
  const char *game_id;           /* mod-package target id; NULL: mods off */
  const char *build_version;     /* "dev" or the release stamp */
  const char *env_prefix;        /* "SM": SM_RUN_FRAMES etc. are honoured as
                                    fallbacks for SNESRECOMP_RUN_FRAMES; NULL:
                                    only the SNESRECOMP_ spellings */
  const char *sram_path;         /* "saves/save.srm" shows the launcher's
                                    SAVES panel; NULL: no battery SRAM */
  const char *default_config_ini;/* written when no config.ini exists; NULL:
                                    the framework's default text */
  const struct RtlGameInfo *game_info;  /* required */
  int num_players;               /* 1..8; 0 = 1 */
  int debug_port;                /* TCP debug server; 0 = 4377 */
  int widescreen_supported;      /* legacy launcher controls */
  const struct SnesWidescreenMod *(*widescreen_mod)(void); /* declared Widescreen mod */
  int msu1_supported;            /* launcher: show the MSU-1 panel */
  double simulation_hz;          /* 0 = NTSC (60.0988 Hz) */
  /* Guest-side polling that decides the default frame width. Left at 0 the
   * host presents 256x224. */
  int frame_width, frame_height;
  /* Use the runner's widened PPU field instead of a game-owned compositor. */
  int native_widescreen;
  int display_aspect_supported; /* expose the three SNES pixel-aspect choices */
  int shader_supported;        /* expose GLSL presets (OpenGL presenter) */

  /* ── Hooks. Every one is optional. ────────────────────────────────────── */

  /* Build the title's SPC player (audio upload interception); NULL leaves
   * g_spc_player NULL and the guest's own APU upload path untouched. */
  struct SpcPlayer *(*create_spc_player)(void);

  /* Launcher Mods page. When the project builds with mod packages
   * (SNESRECOMP_ENABLE_MODS) the framework's mod runtime provider is used
   * unless this returns one, in which case this one wins. */
  const struct RecompLauncherCModProvider *(*mods_provider)(void);

  /* Gameplay Diagnostics recorder (diagnostics/replay_session.h). When set,
   * the host registers it and owns --replay-diagnostic, playback save-root
   * isolation, the audio report, quit/exit code 2 on a failed or incomplete
   * replay and shutdown draining. The title still calls
   * SnesReplaySessionBegin/End(/Rendered) from its frame hooks. */
  const struct SnesReplaySessionGame *replay_session;

  /* Optional immutable jobs for a game-owned compositor. Without this hook,
   * the host lazily captures ordinary PPU frames. Native/custom output and
   * adaptive widescreen remain authoritative. */
  const struct SnesHdFrame *(*hd_frame)(void);

  /* After config.ini (+config.local.ini) is parsed and before the launcher
   * opens. Load per-title settings here. */
  void (*after_config)(void);
  /* The cartridge bytes SnesInit is about to load: the file as read, or the
   * image prepare_rom produced when that hook is set (this runs after it).
   * The pointer is the host's pre-boot buffer and is valid for this call
   * only. After SnesInit the ONLY valid image is the machine's: g_rom /
   * g_snes->cart->rom (romImageSize bytes, copier header removed). Guarded
   * image edits (SnesImageEdit, mod plans) write that image and
   * never this buffer, so a title that keeps reading ROM data after boot must
   * read through g_rom, not a pointer cached here. */
  void (*on_rom_loaded)(const uint8_t *rom, size_t size);
  /* The guest's timeline just jumped: reset, save-state load, an overlay
   * closed after freezing it. Presenters drop interpolation history here. */
  void (*on_reset)(void);
  /* Immediately before RtlRunFrame. */
  void (*before_run_frame)(void);
  /* Immediately after RtlRunFrame (guest state is at a frame boundary). */
  void (*after_run_frame)(const SnesDesktopHostFrameStats *stats);
  /* Return nonzero while the guest is in a phase whose wall-time debt the
   * pacing clock should PRESERVE (see host_clock.h). Default: never. */
  int (*keep_pacing_debt)(void);
  /* Return nonzero when the frame just simulated was a guest stall the
   * player should not sit through: the guest spun on a device with
   * interrupts off and drew nothing new (FFMQ's song upload). The host does
   * not present that frame, runs the next one at once instead of waiting
   * for its wall-clock slot, and trims the audio the stall queued (as
   * during turbo). Guest state is untouched: the same frames run with the
   * same inputs. Only consulted in paced real-time play (not netplay, turbo,
   * capture or unpaced runs). Default: never. */
  int (*guest_stall)(void);

  /* ── Presenter. All optional; the defaults present the PPU field as is. ── */

  /* Decide this frame's dimensions from the window's drawable size. */
  void (*prepare_frame)(int drawable_w, int drawable_h, int *frame_w, int *frame_h);
  /* Around the game's draw_ppu_frame (the raster). `field` is the PPU's
   * 256-wide ARGB output, pitch 256*4. */
  void (*begin_sim_frame)(unsigned number);
  void (*end_sim_frame)(const uint8_t *field, unsigned number);
  /* Compose the frame to present. Return nonzero after writing frame_w x
   * frame_h ARGB pixels into dst; return 0 to have the host copy the PPU
   * field. `alpha` interpolates between the last two simulated frames when
   * the presentation clock runs faster than the simulation (else 1). */
  int (*draw_frame)(uint8_t *dst, size_t pitch, const uint8_t *field,
                    int frame_w, int frame_h, double alpha);
  /* Presentation rate. Return 0 to present every simulated frame at the
   * simulation rate (the default). Return a rate to decouple presentation:
   * the host then re-presents the captured frame between simulated ones,
   * calling draw_frame with a fractional alpha. Called with the display's
   * refresh rate, or 0 when the host only asks whether decoupling is wanted
   * (before a window exists). */
  double (*presentation_hz)(double display_refresh);
  /* Window size at scale 1 for a frame of this width (default: 4:3 on 224). */
  int (*window_base_width)(int frame_w);
  int (*window_base_height)(void);
  /* Override presentation geometry in both SDL and OpenGL. Leave NULL to
   * use the configured SNES pixel aspect. Does not change guest geometry. */
  void (*compute_viewport)(int frame_w, int frame_h, int drawable_w, int drawable_h,
                           SnesDisplayViewport *viewport);

  /* ── Appended additively. Every field below is optional and zero means
   *    "exactly what this host did before the field existed". ──────────── */

  /* The launcher's aspect row, when this title's choices are not the three
   * SNES pixel aspects. A port that rasterizes its own field (F-Zero's
   * "Fit to window") owns the list and the meaning of the index; leave NULL
   * and display_aspect_supported keeps drawing 4:3 / 8:7 / 1:1 as before.
   * The chosen index reaches the port through after_config reading its own
   * store, or through g_config.display_aspect when these are NULL. */
  const char *const *aspect_labels;
  int num_aspect_labels;
  const char *aspect_setting_label;   /* NULL: "Display aspect" */
  const char *aspect_setting_help;    /* NULL: the SNES pixel-aspect text */

  /* SHA-1 digests that identify a good dump, for a title catalogued by SHA-1
   * rather than SHA-256. Purely additive to expected_sha256_hex: a port may
   * set either, both, or neither. Lowercase or uppercase hex, 40 chars. */
  const char *const *known_sha1_hex;
  int num_known_sha1;

  /* Offer the launcher's rewind rows (on/off, buffer depth, interval) and
   * persist them to config.ini [Rewind]. The runtime has always had rewind;
   * without this there is no way for a player to configure it, and
   * WriteConfigFile leaves any [Rewind] lines in the file untouched. The ring
   * holds whole-machine snapshots, so a port that wants it off out of the box
   * ships `[Rewind] Enabled = 0` in default_config_ini. */
  int rewind_settings;
  /* Opt in to reopening the launcher mid-game: [KeyMap] OpenLauncher
   * (default Ctrl+L) or [Controller] LauncherGesture (default Select+L3)
   * freezes the guest and opens the full launcher over it. Settings that can
   * change live (display, audio volume, input, hotkeys, rewind, run-ahead)
   * apply on RESUME; a change that cannot (renderer, audio rate, mods, ROM)
   * restarts the game through a temporary save state, so the player resumes
   * exactly where they left off. Zero keeps today's behaviour exactly. */
  int in_game_launcher;

  /* Optional title policy after the shared launcher has been seeded. */
  void (*configure_launcher)(struct RecompLauncherCGameInfo *info);
  /* Title match rules and cosmetic policy; lobby lifecycle stays in the host. */
  const struct SnesHostLobbyOpts *(*lobby_options)(void);
  /* Before a netplay launch commits mods. from_lobby distinguishes an
   * agreed room plan from direct/environment launch. Return 0 to refuse. */
  int (*prepare_netplay)(int from_lobby, char *reason, size_t reason_cap);
  /* Validate that required title plugins actually activated before linking. */
  int (*netplay_ready)(char *reason, size_t reason_cap);
  /* After the gameplay loop ends, before SDL resources are destroyed or a
   * relaunch begins. Stop title-owned workers here. No further frames run. */
  void (*on_shutdown)(void);

  /* Known dumps of this title and the ones players confuse with it: other
   * revisions and regions, collection re-releases, sibling games whose ROMs
   * a mod also asks for. The launcher, the command-line/file-picker path and
   * mod source-ROM pickers name a refused ROM from this list ("This is Mega
   * Man X (USA). Mega Man X needs Mega Man X (USA) (Rev 1) (SHA-256 ...)")
   * instead of only reporting a digest mismatch. The entry whose SHA-256 is
   * expected_sha256_hex (or whose SHA-1 is in known_sha1_hex) is the
   * supported one; with none, the host supplies "<display_name> (<region>)".
   * NULL/0: refusals still give the file's digests and internal header. */
  const SnesRomRevision *rom_revisions;
  int num_rom_revisions;
  /* One line added to every refusal. NULL: a note that headered (.smc) and
   * headerless (.sfc) copies of the right dump both work. */
  const char *rom_help;
  /* Optional native producer publishes the primary 256x224 ARGB field after
   * raster-state capture. The host owns this writable surface. A separate
   * draw_frame may retain a wider image for presentation. */
  void (*publish_native_field)(uint8_t *field, unsigned number);
  /* Controller shortcut shown in Controls, independent of keyboard KeyMap.
   * Default both stick clicks; the player can capture another chord or clear it.
   * Zero retains the established Select+R behavior for existing consumers. */
  int editable_state_menu_controller;
  /* Rewind key this title shipped before F8 ("R"), if it was not F12. An old
   * config.ini that names it is moved to F8. NULL: none. */
  const char *old_rewind_key;
  /* Compose 2*frame_w physical dots per row when the completed PPU field
   * contains hi-res lines. Geometry arguments retain their logical size;
   * the presenter, capture and OSD share the resulting physical surface.
   * Return zero to use SnesHiresPresent's centered authentic field. A custom
   * draw_frame opts in through this hook so its own composition stays under
   * its ownership; a host without draw_frame gets hi-res automatically. */
  int (*draw_hires_frame)(uint8_t *dst, size_t pitch,
                          const SnesHiresField *field,
                          int frame_w, int frame_h, double alpha);
  /* Optional Player 1 title actions, initially unbound. At most three; the
   * canonical word carries them beside both SNES pads (runner_input.h).
   * The title consumes them after recording, before guest controller reads. */
  const char *const *input_action_labels;
  int input_action_count;
  /* An existing visible title mod may request the common coverage bundle. */
  int (*coverage_bundle_enabled)(void);
  void (*attach_window)(struct SDL_Window *window);
  int (*handle_event)(const union SDL_Event *event);
  int (*poll_pause)(int paused);
  int (*present_frame)(const uint8_t *field, int field_width, int field_height,
      int drawable_width, int drawable_height, SnesDesktopPresentSurface *out);
  /* After registration, machine creation and mod activation, before frame 1. */
  void (*on_machine_ready)(void);
  SnesSecondaryViewCallback *secondary_view;
  /* Prepare a writable in-memory cartridge after observing the original input.
   * The title may replace its allocation; the on-disk image remains read-only. */
  int (*prepare_rom)(uint8_t **rom, size_t *size, const char *path);
  /* The same with a reason channel: on failure the title writes why into
   * `reason` (the player sees it in the error dialog). Used instead of
   * prepare_rom when set. */
  int (*prepare_rom_with_reason)(uint8_t **rom, size_t *size, const char *path,
                                 char *reason, size_t reason_cap);
  const struct RtlGameInfo *(*select_game_info)(void);
  /* Bind existing title content/music preferences to the shared launcher. */
  void (*configure_launcher_settings)(struct RecompLauncherCGameInfo *info,
                                      struct RecompLauncherCSettings *settings);
  /* Drain title content workers while the launcher's settings still exist,
   * before the shared host persists the final choices. */
  void (*launcher_closed)(struct RecompLauncherCSettings *settings);
  /* Declare a title simulation profile after the common launch is decoded.
   * Transport creation, admission, replay and shutdown stay in the engine. */
  int (*configure_netplay)(struct SnesNetplayConfig *config, int from_lobby,
                           int session_variant, char *reason, size_t reason_cap);
  /* A title-owned camera layout over the shared immutable HD jobs. The common
   * presenter owns context, sampler, filters, OSD and swap. Zero uses its normal
   * single-frame/portable path. */
  int (*render_hd_surface)(struct SnesHdGpu *gpu, unsigned scale,
      unsigned width, unsigned height, int visible_samples, struct SnesHdGpuImage *out);
  void (*hd_presented)(unsigned requested_scale, unsigned effective_gpu_scale);
  /* Custom compositors may not implement speculative or blended surfaces.
   * These capability declarations hide controls and leave saved choices intact. */
  int run_ahead_unsupported;
  int frame_blend_unsupported;
  /* A custom completed surface explicitly opts into shared HD composition.
   * Zero preserves existing present_frame hosts' portable presentation. */
  int present_hd;
  /* Session/end are delivered once even when per-frame timings are disabled. */
  int (*host_observation_enabled)(void);
  void (*host_observation)(const SnesHostObservation *observation);
  int netplay_peer_timeout_ms; /* 0 keeps the shared admission default. */
  /* NULL-terminated package ids required by this distribution, independent of
   * whether their features are enabled. Refuse a partial extraction early. */
  const char *const *required_mod_packages;
  /* Shutdown runs before final battery write and netplay/rewind teardown,
   * after frame autosave. Keep state needed by that teardown alive. */
  int (*sram_read_allowed)(void);
  int (*sram_write_allowed)(void);
  /* Zero preserves existing hosts; opt in to the selected, verified image. */
  int lobby_rom_fingerprint;
  /* Migrate title-owned settings/resources before validating a launch plan. */
  void (*mods_initialized)(void);
  /* First two existing input actions perform shared quick save/load. */
  int quick_state_actions;
  int (*quick_state_allowed)(void); /* NULL allows it outside netplay. */
  /* Optional content only: report failures through the Mods provider and keep
   * stock playable. Runs on a worker, before prepare_rom, with shared UI. */
  void (*prepare_content)(const char *original_path);
  const char *content_preparation_label;
  /* A reporting callback requests the window only when actual work starts. */
  int content_preparation_reports_progress;
  /* App battery/state base; NULL derives it from sram_path, then saves. */
  const char *save_root;
  /* The original game whose ROM the player supplies, for every message about
   * that ROM, when display_name is not its name: an executable that plays one
   * patched game (title.json "fixed_content") carries the patched game's.
   * SNESRECOMP_ROM_DISPLAY_NAME of the generated rom identity is it. NULL:
   * display_name. */
  const char *rom_name;
  /* Whether this executable can show the shared High-resolution Mode 7
   * feature. Zero from it: the Mods page does not offer the feature (a
   * compositor whose hd_frame never publishes here). NULL: offered. */
  int (*hd_mode7_supported)(void);
} SnesDesktopHostGame;

/* The whole program. Returns the process exit code. */
int snesrecomp_desktop_main(const SnesDesktopHostGame *game, int argc, char **argv);
/* For title setting save hooks; respects an explicitly selected config file. */
const char *snesrecomp_desktop_config_path(void);

/* The last simulated frame's width, as decided by prepare_frame (256 by
 * default). For per-title code that composes against the current frame. */
int snesrecomp_desktop_frame_width(void);
int snesrecomp_desktop_frame_height(void);
void snesrecomp_desktop_set_widescreen(int enabled);
/* Selected PPU renderer, shared by hotkeys and diagnostic playback. Setting
 * this also updates the live config; it does not write the user's file. */
int snesrecomp_desktop_new_renderer(void);
void snesrecomp_desktop_set_new_renderer(int enabled);

/* Ask the host to reset its pacing clock at the next opportunity (a title
 * that just changed its presentation settings). */
void snesrecomp_desktop_request_clock_reset(void);

#ifdef __cplusplus
}
#endif
