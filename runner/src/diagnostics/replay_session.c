/* Shared Gameplay Diagnostics recorder and playback; see replay_session.h.
 * Generalized from Super Metroid's sm_replay.c (itself adapted from the MMX
 * recorder). The replay writer owns disk I/O and hashes immutable frame
 * copies; checkpoint serialization happens here, on the simulation thread,
 * at a frame boundary. */
#include "diagnostics/replay_session.h"
#include "diagnostics/replay_writer.h"
#include "common_rtl.h"
#include "host_paths.h"
#include "snes_runahead.h"
#include "netplay/snes_netplay.h"
#if SNESRECOMP_ENABLE_MODS
#include "mod_runtime.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "desktop/sdl_compat.h"
#ifdef _WIN32
#include <direct.h>
#include <process.h>
#define session_mkdir(p) _mkdir(p)
#define session_pid() _getpid()
#else
#include <sys/stat.h>
#include <unistd.h>
#define session_mkdir(p) mkdir(p, 0755)
#define session_pid() getpid()
#endif
/* Unsigned subtraction also handles SDL2's 32-bit millisecond wrap. */
static uint32_t session_ms(void) { return (uint32_t)SDL_GetTicks(); }

/* Up to one hour of executions (360 x 600) per session, 16 MiB of checkpoints
 * per segment and a 256 MiB checkpoint budget across the history. */
enum { SEGMENT_FRAMES = 600, SEGMENTS = 360, STATE_LIMIT = 16*1024*1024,
       HISTORY_LIMIT = 256*1024*1024, DEFAULT_SNAPSHOT_LIMIT = 8*1024*1024,
       LINE = 512, HEADER = 512 /* writer bound */ };
static const char *const kSidecars[] = {"", ".sav", ".config.ini", ".mods.toml", ".mods.txt"};

static const SnesReplaySessionGame *game;
static bool playing, finished, failed, pending, recording, loaded, last_enabled;
static bool awaiting_render, incomplete_render;
static int env_record = -1;              /* -1 unread, 0 off, 1 force, 2 visible */
static SnesReplayWriter *writer;
static FILE *stream, *states;
static char stem[1200], path[1280], config_path[1200] = "config.ini";
static unsigned segment, oldest = 1, rows, next_frame, playback_rows;
static uint64_t generation, load_sequence, recorded_load_sequence;
static size_t segment_bytes, history_bytes, history_sizes[SEGMENTS];
static void *snapshot;
static size_t snapshot_capacity;
static uint32_t rom_identity;

uint32_t SnesReplayHash(const void *data, size_t size) {
  uint32_t h = 2166136261u;
  const uint8_t *p = data;
  while (size--) h = (h ^ *p++) * 16777619u;
  return h;
}
static const char *tag(void) { return game && game->tag ? game->tag : "snes"; }
static size_t snapshot_limit(void) {
  return game && game->snapshot_limit ? game->snapshot_limit : DEFAULT_SNAPSHOT_LIMIT;
}
static const char *env(const char *suffix) {
  char name[96];
  snprintf(name, sizeof(name), "%s_REPLAY_%s", game && game->env_prefix ? game->env_prefix : "SNESRECOMP", suffix);
  return getenv(name);
}
static int env_choice(void) {
  if (env_record < 0) {
    /* SNESRECOMP_REPLAY_RECORD=0|1 (or <port prefix>_REPLAY_RECORD): force replay recording
     * off or on; unset follows the game's Gameplay Diagnostics setting. */
    const char *v = env("RECORD");
    env_record = !v || !*v ? 2 : *v == '0' ? 0 : 1;
  }
  return env_record;
}
/* Off until the mod runtime activates the feature: a runtime that fails to
 * start must not leave recording on. */
static bool feature_recording = false;
static void recording_reset(void) { feature_recording = false; }
static void recording_activate(void) { feature_recording = true; }
static bool requested(void) {
  if (!game) return false;
  int choice = env_choice();
  if (choice != 2) return choice == 1;
  return game->recording_enabled ? game->recording_enabled()
      : game->recording_feature_id && feature_recording;
}

void SnesReplaySessionRegister(const SnesReplaySessionGame *g) {
  game = g; env_record = -1;
#if SNESRECOMP_ENABLE_MODS
  static const char *registered_feature;
  if (g && g->recording_feature_id &&
      (!registered_feature || strcmp(registered_feature, g->recording_feature_id))) {
    if (!snes_mod_register_reset_callback(recording_reset) ||
        !snes_mod_register_presentation_plugin(g->recording_feature_id, recording_activate)) {
      fprintf(stderr, "[replay] unable to register Gameplay Diagnostics feature\n");
      feature_recording = false;
    } else registered_feature = g->recording_feature_id;
  }
#endif
}
const SnesReplaySessionGame *SnesReplaySessionRegistered(void) { return game; }
bool SnesReplaySessionPlaying(void) { return playing; }
bool SnesReplaySessionFinished(void) { return finished; }
bool SnesReplaySessionFailed(void) { return failed; }
const char *SnesReplaySessionPath(void) { return path; }
bool SnesReplaySessionDiagnosticsEnabled(void) { return !playing && !failed && requested(); }
void SnesReplaySessionStateLoaded(void) { ++load_sequence; }
/* Titles register before SnesInit; others never pay for the hash. */
void SnesReplaySessionRomLoaded(const uint8_t *rom, size_t size) {
  rom_identity = game && rom && size ? SnesReplayHash(rom, size) : 0;
}

static void close_segment(void) {
  if (recording) {
    if (!SnesReplayWriterEnd(writer)) failed = true;
    recording = false;
  }
  if (stream) { if (fclose(stream)) failed = true; stream = NULL; }
  if (states) { if (fclose(states)) failed = true; states = NULL; }
  pending = awaiting_render = false; rows = 0;
}
static void error(const char *why) {
  fprintf(stderr, "[%s-replay] %s: %s\n", tag(), path[0] ? path : "(no segment)",
          why ? why : "recording stopped");
  failed = true;
  close_segment();
  fflush(stderr);
}
void SnesReplaySessionShutdown(void) {
  close_segment();
  const char *why = SnesReplayWriterDestroy(writer); writer = NULL;
  if (why) { fprintf(stderr, "[%s-replay] %s; capture stopped\n", tag(), why); failed = true; }
  free(snapshot); snapshot = NULL; snapshot_capacity = 0;
}
void SnesReplaySessionSetConfigPath(const char *name) {
  if (!snesrecomp_abspath(name, config_path, sizeof(config_path)))
    fprintf(stderr, "[%s-replay] cannot resolve configuration path %s\n", tag(), name);
}

static bool open_directory(const char *folder) {
  session_mkdir(folder);
  char probe[1200];
  if (snprintf(probe, sizeof(probe), "%s/.%s-replay-%ld", folder, tag(), (long)session_pid()) >= (int)sizeof(probe))
    return false;
  FILE *f = fopen(probe, "wb"); if (!f) return false;
  bool ok = fclose(f) == 0; remove(probe); return ok;
}
static bool init_stem(void) {
  if (stem[0]) return true;
  char folder[1024], stamp[32], absolute[1024];
  /* SNESRECOMP_REPLAY_DIR=<dir> (or <port prefix>_REPLAY_DIR): folder for replay recordings;
   * default is the logs folder beside the executable. */
  const char *override = env("DIR");
  if (override && *override) {
    if (snprintf(folder, sizeof(folder), "%s", override) >= (int)sizeof(folder) || !open_directory(folder)) return false;
  } else if (!(snesrecomp_exe_dir_path("logs", folder, sizeof(folder)) && open_directory(folder))) {
    /* TEMP, then TMPDIR: base for <tmp>/<game folder>/logs when the executable's logs folder
     * is not writable and no replay dir is set; '.' if neither is set. */
    const char *tmp = getenv("TEMP"); if (!tmp || !*tmp) tmp = getenv("TMPDIR"); if (!tmp || !*tmp) tmp = ".";
    const char *leaf = game && game->fallback_folder ? game->fallback_folder : "SNESRecomp";
    if (snprintf(folder, sizeof(folder), "%s/%s", tmp, leaf) >= (int)sizeof(folder)) return false;
    session_mkdir(folder);
    size_t n = strlen(folder);
    if (snprintf(folder + n, sizeof(folder) - n, "/logs") >= (int)(sizeof(folder) - n) || !open_directory(folder)) return false;
  }
  if (!snesrecomp_abspath(folder, absolute, sizeof(absolute))) return false;
  time_t now = time(NULL); struct tm *t = localtime(&now);
  if (!t || !strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", t)) strcpy(stamp, "session");
  if (snprintf(stem, sizeof(stem), "%s/%s-replay-%s-%ld", absolute, tag(), stamp, (long)session_pid()) >= (int)sizeof(stem))
    return false;
  atexit(SnesReplaySessionShutdown);
  return true;
}
static size_t history_limit(void) {
  static size_t limit;
  if (!limit) {
    limit = HISTORY_LIMIT;
    /* SNESRECOMP_REPLAY_HISTORY_MIB=<MiB> (or <port prefix>_REPLAY_HISTORY_MIB): replay
     * history size before the oldest segments are evicted (2..256, default 256). */
    const char *value = env("HISTORY_MIB"); char *end;
    if (value && *value) {
      unsigned long mib = strtoul(value, &end, 10);
      if (!*end && mib >= 2 && mib <= 256) limit = (size_t)mib * 1024 * 1024;
    }
  }
  return limit;
}
static bool evict_segment(void) {
  char old[1400];
  for (unsigned i = 0; i < sizeof(kSidecars) / sizeof(*kSidecars); ++i) {
    snprintf(old, sizeof(old), "%s-%06u.replay%s", stem, oldest, kSidecars[i]);
    if (!SnesReplayWriterRemove(writer, old)) return false;
  }
  history_bytes -= history_sizes[oldest % SEGMENTS];
  history_sizes[oldest % SEGMENTS] = 0; ++oldest;
  return true;
}

/* Gameplay mods change the simulation, so a recording only replays under the
 * same effective set; the .mods.txt sidecar names it and this enforces it. */
static int effective_set(char *out, size_t capacity) {
#if SNESRECOMP_ENABLE_MODS
  int size = snes_mod_runtime_effective_set_c(out, (uint32_t)capacity);
  if (size < 0 || (size_t)size >= capacity) return -1;
  out[size] = 0; return size;
#else
  return snprintf(out, capacity, "(mods unavailable in this build)\n");
#endif
}
static uint32_t mods_identity(void) {
  char set[16384];
  int size = effective_set(set, sizeof(set));
  return size < 0 ? 0xffffffffu : size ? SnesReplayHash(set, (size_t)size) : 0;
}
static void records(char *out, size_t capacity) {
  size_t n = 0;
  if (game->frame_record_tag) out[n++] = game->frame_record_tag;
  if (game->render_record_tag) out[n++] = game->render_record_tag;
  if (!n) out[n++] = '-';
  out[n] = 0; (void)capacity;
}
static int header(char *out, size_t capacity) {
  char tags[4]; records(tags, sizeof(tags));
  return snprintf(out, capacity, "%s %u\nBUILD %s\nROM %08x\nMODS %08x\nRECORDS %s\n%s",
      game->magic, game->format, game->build ? game->build : "dev", rom_identity,
      mods_identity(), tags, game->header_extra ? game->header_extra : "");
}

static bool start_segment(void) {
  close_segment();
  if (failed) return false;
  if (!init_stem()) { error("cannot create replay directory"); return false; }
  if (!writer) writer = SnesReplayWriterCreate();
  if (!writer) { error("cannot start replay worker"); return false; }
  ++segment;
  while (segment - oldest >= SEGMENTS)
    if (!evict_segment()) { error(SnesReplayWriterError(writer)); return false; }
  segment_bytes = 0;
  snprintf(path, sizeof(path), "%s-%06u.replay", stem, segment);
  char head[HEADER], active[16384], mods_path[1200];
  int size = header(head, sizeof(head));
  if (size < 0 || size >= (int)sizeof(head)) { error("replay header too large"); return false; }
  if (effective_set(active, sizeof(active)) < 0) { error("cannot save the active mod selection"); return false; }
  if (!active[0]) snprintf(active, sizeof(active), "(none)\n");
  if (!snesrecomp_abspath("mods/preloaded/state.toml", mods_path, sizeof(mods_path))) mods_path[0] = 0;
  if (!SnesReplayWriterBegin(writer, path, head, config_path, mods_path, active)) {
    error(SnesReplayWriterError(writer)); return false;
  }
  recording = true;
  if (segment == 1)
    fprintf(stderr, "[%s-replay] recording %s (Gameplay Diagnostics; background writer; up to one hour / %u MiB "
            "checkpoints; attach every segment and sidecar of the session)\n",
            tag(), path, (unsigned)(history_limit() >> 20));
  return true;
}
static bool allocate_snapshot(size_t size) {
  if (!size || size > snapshot_limit()) return false;
  if (size > snapshot_capacity) {
    void *data = realloc(snapshot, size); if (!data) return false;
    snapshot = data; snapshot_capacity = size;
  }
  return true;
}
static bool write_snapshot(void) {
  size_t size = RtlSaveSnapshotToMemory(NULL, 0);
  if (!allocate_snapshot(size) || size > STATE_LIMIT - segment_bytes || RtlSaveSnapshotToMemory(snapshot, size) != size) {
    error("cannot serialize machine checkpoint"); return false;
  }
  while (oldest < segment && history_bytes + size > history_limit())
    if (!evict_segment()) { error(SnesReplayWriterError(writer)); return false; }
  if (!SnesReplayWriterSnapshot(writer, snapshot, size)) { error(SnesReplayWriterError(writer)); return false; }
  segment_bytes += size; history_bytes += size; history_sizes[segment % SEGMENTS] += size;
  return true;
}

/* ── Playback ────────────────────────────────────────────────────────────── */

static bool read_line(char *line, size_t capacity) {
  if (!fgets(line, (int)capacity, stream)) return false;
  size_t n = strlen(line);
  if (!n || line[n - 1] != '\n') return false;   /* truncated or oversized */
  line[--n] = 0;
  if (n && line[n - 1] == '\r') line[--n] = 0;    /* tolerate an editor's CRLF */
  return true;
}
/* "<tag> <frame> <fields>": validates the tag and frame, returns the fields. */
static const char *record_fields(const char *line, char want, unsigned frame) {
  unsigned got; int used = 0;
  if (line[0] != want || line[1] != ' ' || sscanf(line + 2, "%u%n", &got, &used) != 1 || got != frame) return NULL;
  const char *rest = line + 2 + used;
  while (*rest == ' ') ++rest;
  return rest;
}
static bool load_playback(void) {
  char expected[HEADER], line[LINE];
  int size = header(expected, sizeof(expected));
  if (size < 0 || size >= (int)sizeof(expected)) { error("replay header too large"); return false; }
  /* Compare line by line so the message names the mismatching identity. */
  const char *cursor = expected;
  static const char *const why[] = {
    "different replay format; use the recording's exact release",
    "different runtime build or target; use the recording's exact release and platform",
    "different source ROM",
    "different gameplay mods; enable the recording's set (its .mods.txt sidecar)",
    "different replay record layout",
  };
  for (unsigned i = 0; *cursor; ++i) {
    const char *end = strchr(cursor, '\n');
    size_t n = (size_t)(end - cursor);
    if (!read_line(line, sizeof(line))) { error("invalid or truncated replay header"); return false; }
    if (strlen(line) != n || memcmp(line, cursor, n)) {
      error(i < sizeof(why) / sizeof(*why) ? why[i] : "different execution mode in replay header"); return false;
    }
    cursor = end + 1;
  }
  if (snes_runahead_active()) { error("replay requires run-ahead disabled"); return false; }
  const char *blocked = game->blocker ? game->blocker() : NULL;
  if (blocked) { error(blocked); return false; }
  char sidecar[1400]; snprintf(sidecar, sizeof(sidecar), "%s.sav", path);
  states = fopen(sidecar, "rb");
  if (!states) { error("missing machine checkpoint sidecar"); return false; }
  loaded = true; return true;
}
bool SnesReplaySessionPlayback(const char *name) {
  SnesReplaySessionShutdown(); playing = true; finished = failed = loaded = false; playback_rows = 0;
  if (!game) { error("this build has no Gameplay Diagnostics replay"); return false; }
  if (!name || !snesrecomp_abspath(name, path, sizeof(path))) { error("invalid replay path"); return false; }
  stream = fopen(path, "rb");
  if (!stream) { error("cannot open replay"); return false; }
  return true;
}
static bool playback_begin(uint32_t *inputs) {
  if (!loaded && !load_playback()) return false;
  char line[LINE];
  if (!read_line(line, sizeof(line))) {
    if (ferror(stream)) error("input read failed");
    else if (!feof(stream)) error("truncated or oversized replay record");
    else if (!playback_rows) error("replay has no completed executions");
    else {
      finished = true; close_segment();
      fprintf(stderr, "[%s-replay] all recorded checkpoints matched (%u executions)\n", tag(), playback_rows);
    }
    return false;
  }
  if (line[0] == 'S') {
    unsigned offset, size, digest; char tail;
    if (sscanf(line, "S %u %u %x %c", &offset, &size, &digest, &tail) != 3 || offset > STATE_LIMIT ||
        size > STATE_LIMIT - offset || !allocate_snapshot(size) || fseek(states, (long)offset, SEEK_SET) ||
        fread(snapshot, 1, size, states) != size || SnesReplayHash(snapshot, size) != digest ||
        !RtlLoadSnapshotFromMemory(snapshot, size) || !read_line(line, sizeof(line))) {
      error("missing, damaged or incompatible machine checkpoint"); return false;
    }
    next_frame = (unsigned)snes_frame_counter;
  } else if (!playback_rows) { error("first input has no machine checkpoint"); return false; }
  unsigned frame, word; int used = 0;
  if (sscanf(line, "I %u %x%n", &frame, &word, &used) != 2 || frame != next_frame) {
    error("invalid input record or discontinuity without checkpoint"); return false;
  }
  const char *fields = line + used;
  while (*fields == ' ') ++fields;
  const char *why = game->apply_settings ? game->apply_settings(fields) : (*fields ? "unexpected settings" : NULL);
  if (why) { error(why); return false; }
  *inputs = word; next_frame = frame + 1; pending = true;
  return true;
}
static void hash_parts(uint32_t out[4]) {
  SnesReplayPart parts[4] = {{0}};
  game->frame_parts(parts);
  for (int i = 0; i < 4; ++i) out[i] = SnesReplayHash(parts[i].data, parts[i].data ? parts[i].size : 0);
}
static void playback_end(void) {
  char line[LINE], tail; unsigned frame, expected[4], actual[4];
  hash_parts(actual);
  if (!read_line(line, sizeof(line)) ||
      sscanf(line, "H %u %x %x %x %x %c", &frame, &expected[0], &expected[1], &expected[2], &expected[3], &tail) != 5 ||
      frame != next_frame) {
    error("incomplete checkpoint after input (the original frame may have hung/crashed)"); return;
  }
  if ((unsigned)snes_frame_counter != next_frame || memcmp(actual, expected, sizeof(actual))) {
    fprintf(stderr, "[%s-replay] FIRST DIVERGENCE execution=%u frame=%u WRAM=%08x/%08x part1=%08x/%08x "
            "part2=%08x/%08x VRAM=%08x/%08x\n", tag(), playback_rows, next_frame - 1,
            actual[0], expected[0], actual[1], expected[1], actual[2], expected[2], actual[3], expected[3]);
    if (RtlSaveSnapshot("replay-divergence.sav")) fprintf(stderr, "[%s-replay] saved replay-divergence.sav\n", tag());
    error("checkpoint mismatch"); return;
  }
  if (game->frame_record_tag) {
    bool present = read_line(line, sizeof(line));
    const char *fields = present ? record_fields(line, game->frame_record_tag, next_frame) : NULL;
    const char *why = !present ? "incomplete per-execution record (the original frame may have hung/crashed)" :
        !fields ? "invalid per-execution record" : game->check_frame_record ? game->check_frame_record(fields) : NULL;
    if (why) { error(why); return; }
  }
  if (!game->render_record_tag) { ++playback_rows; return; }
  /* Render geometry is only known after the recording host draws. Read it
   * ahead so playback uses the same values on this frame's raster. */
  incomplete_render = false;
  if (!read_line(line, sizeof(line))) {
    incomplete_render = true;
  } else {
    const char *fields = record_fields(line, game->render_record_tag, next_frame);
    const char *why = !fields ? "invalid render record" : game->apply_render_record ? game->apply_render_record(fields) : NULL;
    if (why) { error(why); return; }
  }
  awaiting_render = true;
}

/* ── Recording ───────────────────────────────────────────────────────────── */

static void record_begin(const uint32_t *inputs) {
  bool on = requested();
  if (on && !last_enabled && failed) {
    /* Turning the visible choice back on retries with a fresh worker. */
    close_segment();
    SnesReplayWriterDestroy(writer); writer = NULL; failed = false;
  }
  last_enabled = on;
  if (!on || failed) { if (recording) close_segment(); return; }
  const char *why = SnesReplayWriterError(writer);
  if (why) { error(why); return; }
  const char *blocked = snes_runahead_active() || RtlSpeculativeFrame()
      ? "run-ahead or speculative rendering is active" : game->blocker ? game->blocker() : NULL;
  if (blocked) {
    static bool warned;
    if (!warned) fprintf(stderr, "[%s-replay] capture suspended: %s\n", tag(), blocked);
    warned = true; close_segment(); return;
  }
  unsigned frame = (unsigned)snes_frame_counter;
  bool discontinuity = frame != next_frame || generation != RtlStateGeneration() ||
      recorded_load_sequence != load_sequence;
  size_t limit = history_limit() < STATE_LIMIT ? history_limit() : STATE_LIMIT;
  if (!recording || rows >= SEGMENT_FRAMES ||
      (discontinuity && (segment_bytes > limit || limit - segment_bytes < snapshot_limit())))
    if (!start_segment()) return;
  if ((!rows || discontinuity) && !write_snapshot()) return;
  generation = RtlStateGeneration(); recorded_load_sequence = load_sequence;
  char record[LINE], settings[LINE - 32] = "";
  if (game->encode_settings && !game->encode_settings(settings, sizeof(settings))) {
    error("cannot encode replay settings"); return;
  }
  snprintf(record, sizeof(record), "I %u %08x%s%s\n", frame, *inputs, settings[0] ? " " : "", settings);
  if (!SnesReplayWriterLine(writer, record)) { error(SnesReplayWriterError(writer)); return; }
  next_frame = frame + 1; pending = true;
}
static bool emit(char record_tag, bool (*make)(char *, size_t)) {
  char fields[LINE - 32], record[LINE];
  if (!make(fields, sizeof(fields))) return false;
  snprintf(record, sizeof(record), "%c %u %s\n", record_tag, (unsigned)snes_frame_counter, fields);
  return SnesReplayWriterLine(writer, record);
}
static void record_end(void) {
  SnesReplayPart parts[4] = {{0}};
  game->frame_parts(parts);
  if (!SnesReplayWriterFrame(writer, (unsigned)snes_frame_counter, parts[0].data, parts[0].size,
      parts[1].data, parts[1].size, parts[2].data, parts[2].size, parts[3].data, parts[3].size)) {
    error(SnesReplayWriterError(writer)); return;
  }
  if (game->frame_record_tag && !emit(game->frame_record_tag, game->frame_record)) {
    error(SnesReplayWriterError(writer) ? SnesReplayWriterError(writer) : "cannot write per-execution record");
    return;
  }
  ++rows;
  awaiting_render = game->render_record_tag != 0;
}

/* Netplay resimulates frames; report slow diagnostics to its stall monitor. */
bool SnesReplaySessionBegin(uint32_t *inputs) {
  if (!game) return true;
  if (playing) return !finished && !failed && playback_begin(inputs);
  bool timed = snes_netplay_active();
  uint32_t started = timed ? session_ms() : 0;
  record_begin(inputs);
  if (timed) snes_netplay_note_slow_operation("replay_begin", (uint32_t)(session_ms() - started));
  return true; /* Optional diagnostics never stop gameplay. */
}
void SnesReplaySessionEnd(void) {
  if (!game || !pending || failed || finished) return;
  pending = false;
  if (playing) { playback_end(); return; }
  bool timed = snes_netplay_active();
  uint32_t started = timed ? session_ms() : 0;
  record_end();
  if (timed) snes_netplay_note_slow_operation("replay_end", (uint32_t)(session_ms() - started));
}
void SnesReplaySessionRendered(void) {
  if (!game || !awaiting_render || failed || finished) return;
  awaiting_render = false;
  if (playing) {
    const char *why = game->check_rendered ? game->check_rendered() : NULL;
    if (why) error(why);
    else if (incomplete_render) error("incomplete render record (the original raster may have hung/crashed)");
    else ++playback_rows;
  } else if (!emit(game->render_record_tag, game->render_record)) {
    error(SnesReplayWriterError(writer) ? SnesReplayWriterError(writer) : "cannot write render record");
  }
}

/* ── Host plumbing ───────────────────────────────────────────────────────── */

bool SnesReplaySessionParseArgs(int *argc, char **argv) {
  for (int i = 1; i < *argc; ++i) {
    if (!strcmp(argv[i], "--config") && i + 1 < *argc) SnesReplaySessionSetConfigPath(argv[i + 1]);
    if (strcmp(argv[i], "--replay-diagnostic")) continue;
    if (i + 1 >= *argc || !SnesReplaySessionPlayback(argv[i + 1])) return false;
    memmove(argv + i, argv + i + 2, (size_t)(*argc - i - 1) * sizeof(*argv));
    *argc -= 2; --i;
  }
  if (!playing) {
    /* Prepare the destination during startup, before gameplay. */
    if (game && env_choice() != 0) init_stem();
    return true;
  }
  for (int i = 1; i < *argc; ++i) {
    if (!strcmp(argv[i], "--resume-state") || !strcmp(argv[i], "--script")) {
      fprintf(stderr, "Replay playback cannot be combined with --resume-state or --script.\n");
      SnesReplaySessionShutdown();
      return false;
    }
  }
  return true;
}
int SnesReplaySessionExitCode(int host_result) {
  return playing && (failed || !finished) ? 2 : host_result;
}
