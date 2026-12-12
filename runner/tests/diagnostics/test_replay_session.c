/* Gameplay Diagnostics session: record/playback over a stub machine. Each
 * invocation is one process (the session is process-scoped); run_session_test.py
 * drives the scenarios in an isolated directory. */
#include "diagnostics/replay_session.h"
#include "desktop/sdl_compat.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define test_abspath(p, o, n) (_fullpath((o), (p), (n)) != NULL)
#else
#include <unistd.h>
static int test_abspath(const char *p, char *o, size_t n) {
  if (p[0] == '/') { snprintf(o, n, "%s", p); return 1; }
  char cwd[1024]; if (!getcwd(cwd, sizeof(cwd))) return 0;
  return snprintf(o, n, "%s/%s", cwd, p) < (int)n;
}
#endif

/* ── Stub runtime ───────────────────────────────────────────────────────── */
/* Small regions keep the unpaced loop inside the writer's 16 MiB queue;
 * the padding gives checkpoints a realistic size for the history budget. */
enum { WRAM = 0x4000, VRAM = 0x2000, PAD = 160 * 1024 };
int snes_frame_counter;
static uint8_t wram[WRAM], vram[VRAM];
static uint64_t cpu[4];
static uint64_t generation;
static unsigned setting, width = 256, rendered_width;
static bool speculative, block;

typedef struct Machine { int frame; uint8_t wram[WRAM], vram[VRAM]; uint64_t cpu[4]; uint8_t pad[PAD]; } Machine;
size_t RtlSaveSnapshotToMemory(void *data, size_t capacity) {
  if (!data) return sizeof(Machine);
  if (capacity < sizeof(Machine)) return 0;
  Machine *m = data; m->frame = snes_frame_counter;
  memcpy(m->wram, wram, WRAM); memcpy(m->vram, vram, VRAM); memcpy(m->cpu, cpu, sizeof(cpu));
  memset(m->pad, m->frame & 0xff, PAD);
  return sizeof(Machine);
}
bool RtlLoadSnapshotFromMemory(const void *data, size_t size) {
  if (size != sizeof(Machine)) return false;
  const Machine *m = data; snes_frame_counter = m->frame;
  memcpy(wram, m->wram, WRAM); memcpy(vram, m->vram, VRAM); memcpy(cpu, m->cpu, sizeof(cpu));
  ++generation; SnesReplaySessionStateLoaded();
  return true;
}
bool RtlSaveSnapshot(const char *name) { (void)name; return true; }
uint64_t RtlStateGeneration(void) { return generation; }
bool RtlSpeculativeFrame(void) { return speculative; }
int snes_runahead_active(void) { return 0; }
int snes_netplay_active(void) { return 0; }
void snes_netplay_note_slow_operation(const char *op, uint64_t ms) { (void)op; (void)ms; }
int snesrecomp_abspath(const char *p, char *o, size_t n) { return test_abspath(p, o, n); }
int snesrecomp_exe_dir_path(const char *leaf, char *o, size_t n) { return snesrecomp_abspath(leaf, o, n); }
/* The effective gameplay mod set names the recording's MODS identity. */
int snes_mod_runtime_effective_set_c(char *out, uint32_t cap) {
  /* TEST_MODS=set: replace the stubbed effective gameplay mod set, so a test can play a recording under a different mod identity. */
  const char *set = getenv("TEST_MODS") ? getenv("TEST_MODS") : "test.gameplay@1/feature level=2\n";
  return snprintf(out, cap, "%s", set);
}
/* The session registers its Gameplay Diagnostics feature with the mod runtime. */
int snes_mod_register_reset_callback(void (*callback)(void)) { (void)callback; return 1; }
int snes_mod_register_presentation_plugin(const char *id, void (*callback)(void)) {
  (void)id; (void)callback; return 1;
}

/* ── Game hooks ─────────────────────────────────────────────────────────── */
static bool enabled(void) { return true; }
static const char *blocker(void) { return block ? "test blocker" : NULL; }
static bool encode(char *out, size_t n) { return snprintf(out, n, "%x %u", setting, width) < (int)n; }
static const char *apply(const char *f) {
  return sscanf(f, "%x %u", &setting, &width) == 2 ? NULL : "bad settings";
}
static void parts(SnesReplayPart p[4]) {
  p[0] = (SnesReplayPart){wram, WRAM}; p[1] = (SnesReplayPart){cpu, sizeof(cpu)};
  p[2] = (SnesReplayPart){NULL, 0}; p[3] = (SnesReplayPart){vram, VRAM};
}
static bool room(char *out, size_t n) { return snprintf(out, n, "%08x", SnesReplayHash(wram, 64)) < (int)n; }
static const char *check_room(const char *f) {
  unsigned v; return sscanf(f, "%x", &v) == 1 && v == SnesReplayHash(wram, 64) ? NULL : "room mismatch";
}
static bool view(char *out, size_t n) { return snprintf(out, n, "%u", rendered_width) < (int)n; }
static const char *apply_view(const char *f) { return sscanf(f, "%u", &width) == 1 ? NULL : "bad view"; }

static SnesReplaySessionGame game = {
  .tag = "test", .env_prefix = "TEST", .magic = "TESTREPLAY", .format = 1,
  .build = "1.0 rev engine target", .fallback_folder = "TestRecomp",
  .header_extra = "MODE lle\n", .snapshot_limit = sizeof(Machine) + 16,
  .recording_enabled = enabled, .blocker = blocker,
  .encode_settings = encode, .apply_settings = apply, .frame_parts = parts,
  .frame_record_tag = 'R', .frame_record = room, .check_frame_record = check_room,
  .render_record_tag = 'V', .render_record = view, .apply_render_record = apply_view,
};

/* One deterministic "guest frame": depends only on machine state + inputs. */
static bool step(uint32_t inputs) {
  if (!SnesReplaySessionBegin(&inputs)) return false;
  uint32_t seed = (uint32_t)snes_frame_counter * 2654435761u ^ inputs ^ setting;
  for (unsigned i = 0; i < 256; ++i) wram[(seed + i * 977) % WRAM] += (uint8_t)(seed >> (i & 15));
  cpu[0] += inputs; cpu[1] = seed; cpu[2] += width;
  for (unsigned i = 0; i < 64; ++i) vram[(seed + i) % VRAM] = wram[i];
  ++snes_frame_counter;
  SnesReplaySessionEnd();
  rendered_width = width;
  SnesReplaySessionRendered();
  return true;
}
static void scramble(void) {
  for (unsigned i = 0; i < WRAM; ++i) wram[i] = (uint8_t)(i * 7 + 3);
  memset(vram, 0x11, VRAM); memset(cpu, 0xee, sizeof(cpu)); snes_frame_counter = 99999;
}
static const uint8_t rom[] = "TEST ROM IMAGE";

int main(int argc, char **argv) {
  assert(snesrecomp_sdl_init(0));
  assert(argc >= 2);
  SnesReplaySessionRegister(&game);
  if (!strcmp(argv[1], "rom2")) SnesReplaySessionRomLoaded(rom, sizeof(rom) - 2);
  else SnesReplaySessionRomLoaded(rom, sizeof(rom));
  if (!strcmp(argv[1], "record") || !strcmp(argv[1], "evict") || !strcmp(argv[1], "hang")) {
    bool evict = !strcmp(argv[1], "evict");
    Machine *saved = malloc(sizeof(Machine)); assert(saved);
    unsigned total = evict ? 900 : 1500;
    for (unsigned f = 0; f < total; ++f) {
      if (f == 100) RtlSaveSnapshotToMemory(saved, sizeof(Machine));
      if (f == 700 && !evict) assert(RtlLoadSnapshotFromMemory(saved, sizeof(Machine)));   /* rewind */
      if (evict && f % 40 == 39) assert(RtlLoadSnapshotFromMemory(saved, sizeof(Machine)));
      if (f == 800) setting = 3;
      if (f == 900) width = 342;
      if (f >= 1000 && f < 1010) { speculative = f & 1; }
      else speculative = false;
      assert(step(f * 31u + 7u));
      if (f % 8 == 7) SDL_Delay(1);   /* real titles produce 60 frames/s; never outrun the worker */
    }
    if (!strcmp(argv[1], "hang")) {
      /* Interrupted execution: input recorded, no completion. */
      uint32_t in = 5; assert(SnesReplaySessionBegin(&in));
      SnesReplaySessionShutdown(); printf("%s\n", SnesReplaySessionPath()); return 0;
    }
    assert(!SnesReplaySessionFailed());
    SnesReplaySessionShutdown();
    assert(!SnesReplaySessionFailed());
    printf("%s\n", SnesReplaySessionPath());
    free(saved);
    return 0;
  }
  /* play / rom2 / blocked: argv[2] is the segment. */
  assert(argc >= 3);
  if (!strcmp(argv[1], "blocked")) block = true;
  scramble();
  int args = 3; char *list[] = {argv[0], "--replay-diagnostic", argv[2], NULL};
  if (!SnesReplaySessionParseArgs(&args, list)) return 2;
  assert(args == 1 && SnesReplaySessionPlaying());
  unsigned frames = 0;
  while (step(0xdeadbeef) && frames < 5000) ++frames;
  int code = SnesReplaySessionExitCode(0);
  printf("playback frames=%u finished=%d failed=%d code=%d\n", frames,
         SnesReplaySessionFinished(), SnesReplaySessionFailed(), code);
  SnesReplaySessionShutdown();
  return code;
}
