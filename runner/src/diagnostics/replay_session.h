#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Gameplay Diagnostics: the shared SNES session recorder and its playback.
 *
 * Each process keeps one rolling history of bounded segments beside the
 * executable (logs/<tag>-replay-<stamp>-<pid>-NNNNNN.replay). A segment is a
 * text record stream plus a machine-checkpoint sidecar and copies of the
 * effective config.ini, mod state and active mod set. Recording is the
 * visible, default-on Gameplay Diagnostics mod; it never stops gameplay and
 * suspends itself (with one message) under run-ahead, speculative frames or a
 * game-declared blocker. Playback is an explicit --replay-diagnostic request,
 * restores every checkpoint, checks every execution and exits nonzero at the
 * first divergence. Host-only: never part of guest saves or rollback state.
 *
 * Segment grammar (one execution = I, H, then each RECORDS tag in order):
 *   <MAGIC> <format>          BUILD <game build tokens>     ROM <fnv32>
 *   MODS <fnv32 of the effective gameplay set>  RECORDS <tags or ->
 *   [game header_extra lines]
 *   S <offset> <size> <fnv32>  checkpoint in .sav before a discontinuity
 *   I <frame> <inputs> <game settings...>
 *   H <frame+1> <part0> <part1> <part2> <part3>   FNV-1a of frame_parts
 *   <tag> <frame+1> <game fields...>              per RECORDS, in order
 * The render record (if declared) is written after the raster completes and
 * is read ahead during playback, before that raster runs. */

typedef struct SnesReplayPart { const void *data; size_t size; } SnesReplayPart;

typedef struct SnesReplaySessionGame {
  /* "sm": [sm-replay] messages and sm-replay-* files. */
  const char *tag;
  /* "SM": SM_REPLAY_RECORD (0 off, 1 force on), SM_REPLAY_DIR,
   * SM_REPLAY_HISTORY_MIB (2..256). */
  const char *env_prefix;
  const char *magic;           /* "SMREPLAY" */
  unsigned format;             /* the only version this build reads */
  /* Compared verbatim on playback: release, source revision, engine pin,
   * target. Whitespace-separated, no newline. */
  const char *build;
  /* Writable fallback folder under TEMP/TMPDIR: "SuperMetroidSNESRecomp". */
  const char *fallback_folder;
  /* Optional extra header lines ("MODE lle\n"), compared verbatim. */
  const char *header_extra;
  /* Largest single checkpoint; 0 = 8 MiB. */
  size_t snapshot_limit;

  /* The visible Gameplay Diagnostics choice. NULL: only <PREFIX>_REPLAY_RECORD=1. */
  bool (*recording_enabled)(void);
  /* Optional catalog feature id. With no predicate, the shared recorder
   * follows this visible mod's saved activation instead of a title plugin. */
  const char *recording_feature_id;
  /* Optional: a reason this frame cannot be captured or replayed faithfully
   * (unsupported execution mode); NULL when it can. */
  const char *(*blocker)(void);

  /* Settings that may change mid-session, appended to each I record at the
   * same boundary as the inputs. Playback applies them before executing. */
  bool (*encode_settings)(char *out, size_t capacity);
  const char *(*apply_settings)(const char *fields);   /* NULL or failure text */

  /* The four regions hashed after every execution (WRAM, two game-chosen
   * regions, VRAM). Pointers must stay valid until frame_parts is next called. */
  void (*frame_parts)(SnesReplayPart parts[4]);

  /* Optional per-execution record written after H (SM: resident rooms). */
  char frame_record_tag;
  bool (*frame_record)(char *out, size_t capacity);
  const char *(*check_frame_record)(const char *fields);

  /* Optional record written once the raster finishes (SM: viewport). */
  char render_record_tag;
  bool (*render_record)(char *out, size_t capacity);
  const char *(*apply_render_record)(const char *fields);
  /* Optional playback check after the raster (renderer still matches). */
  const char *(*check_rendered)(void);
} SnesReplaySessionGame;

/* Once, before snesrecomp_desktop_main or the first frame. */
void SnesReplaySessionRegister(const SnesReplaySessionGame *game);
const SnesReplaySessionGame *SnesReplaySessionRegistered(void);

/* Host plumbing: the desktop host calls these for a registered game. */
bool SnesReplaySessionParseArgs(int *argc, char **argv); /* --replay-diagnostic, --config */
void SnesReplaySessionSetConfigPath(const char *path);
void SnesReplaySessionRomLoaded(const uint8_t *rom, size_t size); /* source image */
void SnesReplaySessionStateLoaded(void);  /* every load, rollback included */
void SnesReplaySessionShutdown(void);     /* drains accepted records */
int SnesReplaySessionExitCode(int host_result);

/* Game frame hooks. Begin may replace inputs during playback and returns
 * false to stop before executing; End runs after the guest frame; Rendered
 * after the raster (only needed with a render record). */
bool SnesReplaySessionBegin(uint32_t *inputs);
void SnesReplaySessionEnd(void);
void SnesReplaySessionRendered(void);

bool SnesReplaySessionPlayback(const char *path);
bool SnesReplaySessionPlaying(void);
bool SnesReplaySessionFinished(void);
bool SnesReplaySessionFailed(void);
/* The recording predicate shared with other optional diagnostics (audio
 * report): visible choice and env override, not playing, not failed. */
bool SnesReplaySessionDiagnosticsEnabled(void);
const char *SnesReplaySessionPath(void);
uint32_t SnesReplayHash(const void *data, size_t size);

#ifdef __cplusplus
}
#endif
