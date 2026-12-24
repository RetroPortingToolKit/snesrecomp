/* Also: a refused slot load is reported to g_rtl_load_refused_observer (the
 * desktop host shows it as an OSD toast) with the slot and the reason.
 *
 * The host's state-restore observer (g_rtl_state_restored_observer, the mod
 * feature groups' restore step) must run once per restore and LAST: after the
 * game's on_state_loaded and, for a rollback, after its exec_state_load. Both
 * may copy saved host state back (Super Metroid restores its direct-missile
 * bracket in each); an observer that ran earlier would unwind state the game
 * then puts back. Production loader, title callbacks that rewrite host state. */
#include <assert.h>
#include "../../runner/src/common_rtl.c"

static Snes machine;
static Cpu cpu;
static Apu apu;
static Dsp dsp;
static Ppu ppu;
static Dma dma;
static Cart cart;
Snes *g_snes = &machine;
CpuState g_cpu;
int snes_frame_counter;
const RtlGameInfo *g_rtl_game_info;

/* ---- guest stand-ins: the guest is one word after the PPU header --------- */
static uint32_t guest_word;
static uint32_t s_version = RTL_SAV_VERSION;
void cpu_saveload(Cpu *c, SaveLoadInfo *s) { (void)c; (void)s; }
void apu_saveload(Apu *a, SaveLoadInfo *s) { (void)a; (void)s; }
void dma_saveload(Dma *d, SaveLoadInfo *s) { (void)d; (void)s; }
void snes_saveload(Snes *snes, SaveLoadInfo *s) {
  (void)snes;
  uint32_t header[2] = {0x30555050u, PPU_SAVESTATE_REGS_SIZE + PPU_SAVESTATE_MEM_SIZE};
  s->func(s, header, sizeof(header));
  s->func(s, &guest_word, sizeof(guest_word));
}
uint32_t snes_saveload_get_version(void) { return s_version; }
void snes_saveload_set_version(uint32_t v) { s_version = v; }
void snes_rebase_master_clock(Snes *snes, uint64_t clock) { (void)snes; (void)clock; }
void snes_refresh_state_get(uint64_t *phase, uint64_t *upto) { *phase = *upto = 0; }
void snes_refresh_state_set(uint64_t phase, uint64_t upto) { (void)phase; (void)upto; }
void apu_port_sched_save(const Apu *a, ApuPortSched *out) { (void)a; memset(out, 0, sizeof(*out)); }
void apu_port_sched_restore(Apu *a, const ApuPortSched *in) { (void)a; (void)in; }
uint8_t dma_hdma_pending_init_get(const Dma *d) { (void)d; return 0; }
void dma_hdma_pending_init_set(Dma *d, uint8_t mask) { (void)d; (void)mask; }
void dsp_output_ring_save(const Dsp *d, DspOutputRing *out) { (void)d; memset(out, 0, sizeof(*out)); }
void dsp_output_ring_restore(Dsp *d, const DspOutputRing *in) { (void)d; (void)in; }
void ppu_rb_residue_get(const Ppu *p, PpuRollbackResidue *out) { (void)p; memset(out, 0, sizeof(*out)); }
void ppu_rb_residue_set(Ppu *p, const PpuRollbackResidue *in) { (void)p; (void)in; }
size_t interp_bridge_rb_state_size(void) { return 0; }
void interp_bridge_rb_state_save(void *out) { (void)out; }
bool msu1_enabled(void) { return false; }
void msu1_save_state(uint8_t out[MSU1_STATE_SIZE]) { memset(out, 0, MSU1_STATE_SIZE); }
void interp_bridge_rb_state_load(const void *in) { (void)in; }
void InterpExecutionObserveCpu(void) {}
void InterpExecutionRebaseCpu(void) {}
void PpuResetWidescreenOamHistory(Ppu *p) { (void)p; }
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}
void snes_mod_audio_stop_all(void) {}
void SnesReplaySessionStateLoaded(void) {}
bool msu1_state_valid(const uint8_t *state, size_t size) { (void)state; (void)size; return false; }
bool msu1_load_state(const uint8_t *state, size_t size) { (void)state; (void)size; return false; }
void msu1_state_absent(void) {}
void cx4_state_restored(Cx4 *c) { (void)c; }
void superfx_state_restored(SuperFx *f) { (void)f; }
bool superfx_semantic_progress_valid(const SuperFxSemanticProgress *p) { (void)p; return true; }
void host_report_breadcrumb(const char *fmt, ...) { (void)fmt; }

/* ---- a title that restores host state of its own ------------------------ */
static uint32_t host_state;          /* e.g. Super Metroid's direct-missile bracket */
static uint32_t loaded_host_state;   /* staged by state_load_extra */
static char events[16];
static unsigned event_count;
static uint32_t observed;            /* host_state as the observer saw it */
static bool exec_refuses;

static void note(char c) { assert(event_count + 1 < sizeof(events)); events[event_count++] = c; events[event_count] = 0; }
static void save_extra(SaveLoadInfo *s) { s->func(s, &host_state, sizeof(host_state)); }
static void load_extra(SaveLoadInfo *s, uint32_t version) { (void)version; s->func(s, &loaded_host_state, sizeof(loaded_host_state)); }
static void on_state_loaded(uint32_t version) { (void)version; host_state = loaded_host_state; note('L'); }
static size_t exec_bound(void) { return sizeof(uint32_t); }
static size_t exec_save(void *out, size_t cap) {
  if (cap < sizeof(uint32_t)) return 0;
  uint32_t v = host_state + 1000;   /* the rollback carries its own copy */
  memcpy(out, &v, sizeof(v));
  return sizeof(v);
}
static int exec_load(const void *in, size_t size) {
  note('X');
  if (exec_refuses || size != sizeof(uint32_t)) return 0;
  memcpy(&host_state, in, sizeof(host_state));
  return 1;
}
static int observed_foreign = -1;
static void observer(bool from_file) { note('O'); observed = host_state; observed_foreign = from_file; }

static const RtlGameInfo game = {
  .state_save_extra = save_extra, .state_load_extra = load_extra,
  .on_state_loaded = on_state_loaded,
  .exec_state_bound = exec_bound, .exec_state_save = exec_save, .exec_state_load = exec_load,
};

static void reset_events(void) { event_count = 0; events[0] = 0; observed = 0; }

/* ---- a refused slot load reaches the host (on-screen toast) -------------- */
static const char *session_identity = "game-a";
static const char *identity(void) { return session_identity; }
static int refused_slot = -1;
static RtlLoadRefusal refused_why;
static unsigned refusals;
static bool no_states_now;
static bool snapshot_allowed(void) { return !no_states_now; }

static void write_file(const char *path, const void *data, size_t size) {
  FILE *f = fopen(path, "wb");
  assert(f && fwrite(data, 1, size, f) == size);
  fclose(f);
}
static size_t read_file(const char *path, unsigned char *data, size_t cap) {
  FILE *f = fopen(path, "rb");
  assert(f);
  size_t n = fread(data, 1, cap, f);
  fclose(f);
  return n;
}
/* Any whole state of this game with another version number: what an older or
 * newer build wrote. Guarded under `as`, or plain (as == NULL). */
static void write_version(const char *path, uint32_t version, const char *as) {
  static unsigned char file[1 << 16];
  const size_t at = as ? SNES_SNAPSHOT_GUARD_PREFIX : 0;
  const char *keep = session_identity;
  session_identity = NULL;
  size_t n = RtlSaveSnapshotToMemory(file + at, sizeof(file) - at);
  session_identity = keep;
  assert(n > 8);
  memcpy(file + at + 4, &version, 4);
  if (as) assert((n = snes_snapshot_guard_finish(file, sizeof(file), n, as)) != 0);
  write_file(path, file, n);
}
static void load_refused(int slot, RtlLoadRefusal why) { refused_slot = slot; refused_why = why; ++refusals; }

static void test_slot_load_refusals(void) {
  static RtlGameInfo guarded;
  guarded = game;
  guarded.snapshot_guard_identity = identity;
  guarded.save_name_prefix = "refusal-";
  guarded.snapshot_allowed = snapshot_allowed;
  g_rtl_game_info = &guarded;
  g_rtl_load_refused_observer = load_refused;
  RtlSetSaveRoot("restore_observer_saves");
  char path[RTL_SAVE_PATH_MAX], saved_as[32];

  /* Saved by this selection: loads, no refusal. */
  session_identity = "game-a"; guest_word = 21;
  assert(RtlSaveLoad(kSaveLoad_Save, 2));
  guest_word = 0;
  assert(RtlSaveLoad(kSaveLoad_Load, 2) && guest_word == 21 && refusals == 0);

  /* Another game identity (another build, or another game's executable): refused,
   * unchanged, reported with the slot and why. */
  session_identity = "game-b"; guest_word = 5;
  assert(!RtlSaveLoad(kSaveLoad_Load, 2) && guest_word == 5);
  assert(refusals == 1 && refused_slot == 2 && refused_why == kRtlLoadRefusal_OtherSelection);
  RtlSaveSlotPath(2, path, sizeof(path));
  assert(RtlClassifyLoadRefusal(path, saved_as) == kRtlLoadRefusal_OtherSelection &&
         !strcmp(saved_as, "game-a"));

  /* Saved under an identity, loaded by a session that checks none: still
   * another game's state, not a damaged one. */
  session_identity = NULL;
  assert(!RtlSaveLoad(kSaveLoad_Load, 2));
  assert(refusals == 2 && refused_why == kRtlLoadRefusal_OtherSelection);
  assert(RtlClassifyLoadRefusal(path, saved_as) == kRtlLoadRefusal_OtherSelection &&
         !strcmp(saved_as, "game-a"));

  /* A plain state (no identity), loaded where identities are checked: an
   * older build's state, refused as such, not called damaged. Before game
   * identities existed it loaded nowhere that checks them either
   * (snes_snapshot_guard_open). */
  session_identity = NULL;
  assert(RtlSaveLoad(kSaveLoad_Save, 4));
  session_identity = "game-b";
  assert(!RtlSaveLoad(kSaveLoad_Load, 4));
  assert(refusals == 3 && refused_slot == 4 && refused_why == kRtlLoadRefusal_Unguarded);
  session_identity = NULL;
  assert(RtlSaveLoad(kSaveLoad_Load, 4) && refusals == 3);   /* loads where none is checked */
  {
    char plain[RTL_SAVE_PATH_MAX];
    RtlSaveSlotPath(4, plain, sizeof(plain));
    remove(plain);
  }
  session_identity = "game-b";

  /* Damaged: refused as unreadable. */
  FILE *f = fopen(path, "wb");
  assert(f && fwrite("junk", 1, 4, f) == 4);
  fclose(f);
  assert(!RtlSaveLoad(kSaveLoad_Load, 2));
  assert(refusals == 4 && refused_why == kRtlLoadRefusal_Unreadable);
  remove(path);

  /* A whole state in another version of the format is not damaged, whether
   * the title guards its states or not. */
  for (int guard = 0; guard < 2; ++guard) {
    static const struct { uint32_t version; RtlLoadRefusal why; } versions[] = {
      { RTL_SAV_VERSION_MIN - 1, kRtlLoadRefusal_OlderFormat }, { 1, kRtlLoadRefusal_OlderFormat },
      { RTL_SAV_VERSION + 1, kRtlLoadRefusal_NewerFormat },
      { 0, kRtlLoadRefusal_Unreadable },             /* no build ever wrote it */
    };
    session_identity = guard ? "game-b" : NULL;
    for (unsigned i = 0; i < sizeof(versions) / sizeof(versions[0]); ++i) {
      write_version(path, versions[i].version, session_identity);
      unsigned before = refusals;
      guest_word = 5;
      assert(!RtlSaveLoad(kSaveLoad_Load, 2) && guest_word == 5);
      assert(refusals == before + 1 && refused_why == versions[i].why);
    }
    /* The title's own floor (minimum_state_version). */
    write_version(path, RTL_SAV_VERSION, session_identity);
    assert(RtlSaveLoad(kSaveLoad_Load, 2));
    guarded.minimum_state_version = RTL_SAV_VERSION + 1;
    assert(!RtlSaveLoad(kSaveLoad_Load, 2) && refused_why == kRtlLoadRefusal_OlderFormat);
    guarded.minimum_state_version = 0;
    /* A good state while the game takes none. */
    no_states_now = true;
    assert(!RtlSaveLoad(kSaveLoad_Load, 2) && refused_why == kRtlLoadRefusal_Unavailable);
    no_states_now = false;
    assert(RtlSaveLoad(kSaveLoad_Load, 2));
  }
  /* An unguarded state where identities are checked, in whatever format. */
  write_version(path, RTL_SAV_VERSION_MIN - 1, NULL);
  assert(!RtlSaveLoad(kSaveLoad_Load, 2) && refused_why == kRtlLoadRefusal_Unguarded);

  /* Genuinely damaged guarded files stay damaged, whichever game they name
   * and whatever else holds: cut short, one flipped byte, an empty file. */
  {
    static unsigned char whole[1 << 16], broken[1 << 16];
    const char *names[] = {"game-b", "game-a"};
    for (unsigned i = 0; i < 2; ++i) {
      write_version(path, RTL_SAV_VERSION, names[i]);
      size_t n = read_file(path, whole, sizeof(whole));
      write_file(path, whole, n - 5);
      assert(!RtlSaveLoad(kSaveLoad_Load, 2) && refused_why == kRtlLoadRefusal_Unreadable);
      memcpy(broken, whole, n);
      broken[n / 2] ^= 0x40;
      write_file(path, broken, n);
      assert(!RtlSaveLoad(kSaveLoad_Load, 2) && refused_why == kRtlLoadRefusal_Unreadable);
      no_states_now = true;
      assert(RtlClassifyLoadRefusal(path, saved_as) == kRtlLoadRefusal_Unreadable && !saved_as[0]);
      no_states_now = false;
    }
    write_file(path, "", 0);
    assert(!RtlSaveLoad(kSaveLoad_Load, 2) && refused_why == kRtlLoadRefusal_Unreadable);
    session_identity = NULL;                       /* no guard to check a plain file */
    write_version(path, RTL_SAV_VERSION, NULL);
    size_t n = read_file(path, whole, sizeof(whole));
    write_file(path, whole, n - 5);
    assert(!RtlSaveLoad(kSaveLoad_Load, 2) && refused_why == kRtlLoadRefusal_Unreadable);
    session_identity = "game-b";
  }
  remove(path);

  /* Nothing saved there. */
  refusals = 4;
  assert(!RtlSaveLoad(kSaveLoad_Load, 3));
  assert(refusals == 5 && refused_slot == 3 && refused_why == kRtlLoadRefusal_NoState);

  RtlSaveSlotPath(2, path, sizeof(path));
  char thumb[RTL_SAVE_PATH_MAX + 8];
  snprintf(thumb, sizeof(thumb), "%s.thumb", path); remove(thumb);
  g_rtl_load_refused_observer = NULL;
  g_rtl_game_info = &game;
  session_identity = "game-a";
}

int main(void) {
  machine.cpu = &cpu; machine.apu = &apu; machine.dma = &dma; machine.ppu = &ppu;
  machine.cart = &cart; apu.dsp = &dsp;
  g_rtl_game_info = &game;
  g_rtl_state_restored_observer = observer;
  static unsigned char blob[1 << 16];

  /* Memory load of a snapshot from elsewhere (replay, netplay resync):
   * foreign, like a file. */
  guest_word = 11; host_state = 5;
  size_t n = RtlSaveSnapshotToMemory(blob, sizeof(blob));
  assert(n > 0);
  guest_word = 0; host_state = 9; reset_events();
  assert(RtlLoadSnapshotFromMemory(blob, n));
  assert(guest_word == 11 && !strcmp(events, "LO") && observed == 5 && observed_foreign == 1);

  /* This session's own snapshot (rewind): not foreign. */
  guest_word = 0; host_state = 9; reset_events();
  assert(RtlLoadSessionSnapshotFromMemory(blob, n));
  assert(guest_word == 11 && !strcmp(events, "LO") && observed == 5 && observed_foreign == 0);

  /* File load (savestate slot, --load-state, menu). */
  host_state = 6; guest_word = 12;
  assert(RtlSaveSnapshot("restore_observer.sav"));
  host_state = 1; guest_word = 0; reset_events();
  assert(RtlLoadSnapshot("restore_observer.sav"));
  assert(guest_word == 12 && !strcmp(events, "LO") && observed == 6 && observed_foreign == 1);
  remove("restore_observer.sav");

  /* Rollback: once, after exec_state_load, which wins over the chunk. */
  host_state = 7; guest_word = 13;
  n = RtlRollbackSaveToMemory(blob, sizeof(blob));
  assert(n > 0);
  host_state = 2; guest_word = 0; reset_events();
  assert(RtlRollbackLoadFromMemory(blob, n));
  assert(guest_word == 13 && !strcmp(events, "LXO") && observed == 1007 && observed_foreign == 0);

  /* A refused execution state fails the rollback, but the guest and the
   * game's load callbacks already ran: the observer still runs, once. */
  host_state = 3; exec_refuses = true; reset_events();
  assert(!RtlRollbackLoadFromMemory(blob, n));
  assert(!strcmp(events, "LXO") && observed == 7);
  exec_refuses = false;

  /* A rejected snapshot restores nothing and notifies nothing. */
  reset_events();
  assert(!RtlLoadSnapshotFromMemory(blob, 12));
  assert(event_count == 0);

  test_slot_load_refusals();
  puts("restore observer: after on_state_loaded and exec_state_load, once per restore PASS");
  puts("slot load refusals: reported to the host with the slot and why PASS");
  return 0;
}
