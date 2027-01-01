#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include "common_rtl.h"
#include "diagnostics/replay_session.h"
#include <recomp_persistence/atomic_file.h>
#include "save_state_slots.h"
#include "apu_frame_clock.h"
#include "audio_capture_cursor.h"
#include "common_cpu_infra.h"
#include "snes/interp_bridge.h"
#include <setjmp.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "recomp_hw.h"
#include "framedump.h"
#include "util.h"
#include "config.h"
#include "snes/snes.h"
#include "snes/apu.h"
#include "snes/joypad.h"
#include "snapshot_guard.h"
#include "snes/dsp.h"
#include "snes/cart.h"
#include "snapshot_identity.h"
#include "snes/dma.h"
#include "snes/cx4.h"
#include "snes/superfx.h"
#include "snes/dsp1.h"
#include "snes/sa1.h"
#include "snes/msu1.h"
#include "mod_audio.h"
#include "snes/ws_shadow.h"
#if SNESRECOMP_ENABLE_MODS
#include "mod_runtime.h"
#endif
#include "cpu_state.h"
#include "cpu_trace.h"
#include "debug_server.h"
#include "audio_trace.h"
#include "ppu_dma_trace.h"
#include "host_report.h"
#include "cosim.h"
#include <recomp_audio.h>
static void rtl_reset_audio_delivery(void);
#include "snes_runahead.h"
#if defined(SNESRECOMP_NET)
#include "snes_netplay.h"
#endif

/* See RtlSetSpeculativeFrame in common_rtl.h. Run-ahead drives this on every
 * build, netplay or not, so it must not sit behind the netplay guard. */
static bool g_rtl_speculative_frame;
static bool s_guest_scope_active;
#if defined(_MSC_VER)
static __declspec(thread) bool s_guest_main_thread;
#else
static _Thread_local bool s_guest_main_thread;
#endif
static RtlStateExtraBoundCallback *s_state_extra_bound;
void RtlSetStateExtraBound(RtlStateExtraBoundCallback *callback) {s_state_extra_bound=callback;}
static uint32_t s_guest_scope_budget;
static jmp_buf s_guest_scope_jump;

bool RtlGuestScopeActive(void) { return s_guest_scope_active; }
void RtlGuestScopeCheckpoint(void) {
  if (s_guest_scope_active && !--s_guest_scope_budget)
    longjmp(s_guest_scope_jump, 1);
}

uint8 g_ram[0x20000];
uint8 *g_sram;
int g_sram_size;
const uint8 *g_rom;
Ppu *g_ppu;
Dma *g_dma;
uint8 g_snesrecomp_last_hdmaen;

/* Guest -> APU port ($2140-$217F) write observers. Trusted host modules
 * (sound replacement, telemetry) see every CPU-side port write in program
 * order before it reaches the SPC; returning nonzero consumes the write so
 * the SPC never hears it. Always compiled (independent of the mod package
 * runtime) so a title can register one from plain C. */
static RtlApuPortObserver s_apu_port_observers[RTL_APU_PORT_OBSERVER_MAX];
static int s_apu_port_observer_count;
static RtlApuPortReadObserver s_apu_read_observers[RTL_APU_PORT_OBSERVER_MAX];
static int s_apu_read_observer_count;

int RtlAddApuPortReadObserver(RtlApuPortReadObserver observer) {
  if (!observer) return 0;
  for (int i = 0; i < s_apu_read_observer_count; i++)
    if (s_apu_read_observers[i] == observer) return 1;
  if (s_apu_read_observer_count >= RTL_APU_PORT_OBSERVER_MAX) return 0;
  s_apu_read_observers[s_apu_read_observer_count++] = observer;
  return 1;
}
void RtlRemoveApuPortReadObserver(RtlApuPortReadObserver observer) {
  for (int i = 0; i < s_apu_read_observer_count; i++) if (s_apu_read_observers[i] == observer) {
    memmove(s_apu_read_observers+i, s_apu_read_observers+i+1,
            (s_apu_read_observer_count-i-1)*sizeof(*s_apu_read_observers));
    s_apu_read_observers[--s_apu_read_observer_count] = NULL; return;
  }
}
uint8 rtl_apu_port_observers_read(uint16 reg, uint8 value) {
  if (s_guest_scope_active) return value;
  for (int i = 0; i < s_apu_read_observer_count; i++)
    if (s_apu_read_observers[i](reg, &value)) break;
  return value;
}

int RtlAddApuPortObserver(RtlApuPortObserver observer) {
  if (!observer) return 0;
  for (int i = 0; i < s_apu_port_observer_count; i++)
    if (s_apu_port_observers[i] == observer) return 1;
  if (s_apu_port_observer_count >= RTL_APU_PORT_OBSERVER_MAX) return 0;
  s_apu_port_observers[s_apu_port_observer_count++] = observer;
  return 1;
}

void RtlRemoveApuPortObserver(RtlApuPortObserver observer) {
  for (int i = 0; i < s_apu_port_observer_count; i++) {
    if (s_apu_port_observers[i] == observer) {
      memmove(s_apu_port_observers + i, s_apu_port_observers + i + 1,
              (s_apu_port_observer_count - i - 1) * sizeof(*s_apu_port_observers));
      s_apu_port_observers[--s_apu_port_observer_count] = NULL;
      return;
    }
  }
}

int rtl_apu_port_observers_filter(uint16 reg, uint8 value) {
  if (s_guest_scope_active) return 1;
  int consumed = 0;
  for (int i = 0; i < s_apu_port_observer_count; i++)
    if (s_apu_port_observers[i] && s_apu_port_observers[i](reg, value))
      consumed = 1;
  return consumed;
}

#include "snes/interp_bridge.h"
#ifdef SNESRECOMP_NET_ROLLBACK
#include "netplay/snes_rb_probe.h"
#endif

/* Netplay suppresses the pre-frame wall-clock fallback below. Once frames
 * begin, every runner uses the same guest-frame/APU coupling, and the audio
 * callback only consumes samples without advancing emulation. */
static int rtl_netplay_locks_audio(void) {
#if defined(SNESRECOMP_NET_ROLLBACK)
  /* An armed rollback probe is held to the same rule: see snes_rb_probe.c. */
  if (snes_rb_probe_armed())
    return 1;
#endif
  /* Run-ahead is held to it too, and for the identical reason: it rewinds.
   * The fallback below charges the SPC by WALL-CLOCK elapsed time, and
   * run-ahead spends roughly twice the wall time per displayed frame because
   * it simulates every frame twice. That made the SPC run at ~2x guest tempo
   * -- measured on the attract sequence, which is music-cued and reached the
   * title screen hundreds of frames early with run-ahead 1. Host time folded
   * into guest state cannot survive a rewind; once the frame loop is running
   * rtl_sync_apu_frame_boundary() is the authoritative clock and is keyed on
   * snes_frame_counter, so suppressing this costs nothing but the no-consumer
   * boot-window baseline. */
  if (snes_runahead_active())
    return 1;
#if defined(SNESRECOMP_NET)
  return snes_netplay_active();
#else
  return 0;
#endif
}

static int rtl_fps_heartbeat_enabled(void) {
  static int s_enabled = -1;
  if (s_enabled < 0) {
    const char *env = getenv("SNESRECOMP_FPS");
    s_enabled = env != NULL;
  }
  return s_enabled;
}

void RtlNetplayAudioReset(void) {
  /* Kept as a stable facade hook for recomp-net hosts. The current runner's
   * audio callback is already consumer-only, so there is no separate
   * wall-clock netplay accumulator to reset. */
}

// Main-CPU cycle estimate, incremented per RDB_BLOCK_HOOK in debug_on_block_enter.
// Used to pace APU catchup realistically: real SNES is ~3.58 MHz main / ~1.024 MHz APU,
// ratio ~3.5:1. Prior code hardcoded apuCatchupCycles=32 per APU port touch regardless
// of elapsed main-CPU time, which let APU stay artificially synchronized -- SMW boot's
// "wait for APU ack" loops resolved instantly, racing through ~200 frames worth of game
// logic in ~95 frames. Tracking real elapsed cycles makes those waits actually wait.
uint64_t g_main_cpu_cycles_estimate = 0;
// APU-port-touch-only estimate (issue #4). Only touches of $2140-$217F
// count toward APU catch-up pacing. The general estimate above counts
// EVERY HW-reg touch, which wildly over-counts during load-heavy phases:
// graphics decompression hammers $2118/$2122 thousands of times per
// frame, and the next APU-port access used to convert that entire
// fictional backlog into SPC cycles at once. Measured on MMX (audio_trace
// rings, 300 s boot→attract): 237,426 native samples — 7.4 s of SPC
// over-advance — dropped at the output ring, clustered at scene
// transitions, audibly skipping the music forward at every stage load.
// Genuine APU handshakes (boot/bank uploads, command acks) self-pace
// through their own port polls — each poll is an APU touch — so they
// still over-clock the SPC and complete fast; that part is required:
// at hardware-real SPC pace MMX's boot upload blocks a single frame
// for >5 s and trips the per-frame watchdog (measured, 2026-06-09).
uint64_t g_apu_pace_cycles_estimate = 0;
uint64_t g_apu_last_sync_cycles = 0;

// Set while the interp816 bridge (interp tier / LLE task scheduler) is driving:
// the bridge advances the SPC itself, per interpreted opcode, by guest master
// cycles (like the faithful oracle) — so the per-touch synthetic catch-up must
// NOT also fire (double-count). Guards rtl_accumulate_apu_catchup below. Only
// the interp path sets it; the compiled steady-state path is unaffected.
int g_interp_apu_driving = 0;

#ifdef SNES_COSIM
/* Shared APU clock knob (common_rtl.h). Cached once; both A/B processes of a
 * same-binary pair must be launched with the same value. */
int cosim_apu_shared_clock(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("SNES_COSIM_APU_SHARED");
    v = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
  return v;
}
#endif

// Axis-5 off-cue: APU pacing now derives from the recompiler's region-weighted
// MASTER-clock accumulator (g_cpu.master_cycles) instead of the +256-per-touch
// synthetic estimate. g_apu_last_sync_master is the master-clock count at the
// last APU sync; rtl_accumulate_apu_catchup() converts the delta to SPC cycles.
uint64_t g_apu_last_sync_master = 0;
/* Production's frame loop is the stable guest-time ruler: one frame is
 * 357368 SNES master cycles and 17088 SPC cycles in this runtime's 60 Hz
 * model. g_cpu.master_cycles supplies only the within-frame position because
 * its total per frame varies with recompilation coverage. */
static uint64_t g_apu_frame_start_master;
static RtlApuFrameClock g_apu_frame_clock;
static bool g_extended_frame_timing;
static bool g_apu_frame_time_valid;

bool rtl_apu_frame_timeline_active(void) {
  return g_apu_frame_time_valid;
}

static bool rtl_driver_owns_master_clock(void) {
  return g_rtl_game_info && g_rtl_game_info->owns_master_clock;
}

double RtlLastFramePeriods(void) {
  return g_extended_frame_timing && (g_apu_frame_clock.last_duration ||
      (g_apu_frame_time_valid && rtl_driver_owns_master_clock()))
      ? (double)g_apu_frame_clock.last_duration / RTL_APU_CYCLES_PER_FRAME : 1.0;
}

static uint64_t rtl_finish_apu_frame_clock(void) {
  return rtl_driver_owns_master_clock()
      ? rtl_apu_clock_finish_elapsed(&g_apu_frame_clock, g_cpu.master_cycles)
      : rtl_apu_clock_finish(&g_apu_frame_clock, g_cpu.master_cycles);
}

void RtlEnableExtendedFrameTiming(void) {
  g_extended_frame_timing = true;
}

bool rtl_apu_extended_frame_timing(void) {
  return g_extended_frame_timing;
}

void rtl_apu_snapshot_pacing(uint64_t *frame_start_master, uint8_t *frame_time_valid) {
  if (frame_start_master) *frame_start_master = g_apu_frame_start_master;
  if (frame_time_valid) *frame_time_valid = g_apu_frame_time_valid ? 1 : 0;
}

void rtl_apu_restore_pacing(uint64_t frame_start_master, uint8_t frame_time_valid) {
  g_apu_frame_start_master = frame_start_master;
  g_apu_frame_time_valid = frame_time_valid != 0;
}

/* Fast-forward advances the real SPC/DSP state faster than the host device can
 * play it. Delivery keeps only the newest PCM that fits the target cushion
 * while it lasts, so buffered audio never becomes A/V latency after it ends. */
static bool g_audio_fast_forward;
static void (*g_audio_producer_wait)(void);
static _Thread_local bool g_audio_producer_wait_active;
static void rtl_sync_apu_frame_boundary(void);

/* Master-clock APU timeline. On by default. SNESRECOMP_APU_MASTER_CLOCK=0 or
 * RtlApuUseMasterClock(false, ...) selects the frame-quantized model; any other
 * env value (including empty) keeps the default. The call overrides the env
 * var and may come at any time; the default is decided on the first query, so
 * it is in effect before the first APU, beam or save-state use. The SPC's time is the CPU's master clock
 * since power-on scaled to the SMP's 2 x 1,025,280 half-cycles per
 * 21,477,272 master clocks, with no per-frame rebasing,
 * relative catch-up or boot path: a CPU write is queued at the SPC cycle that
 * first sees it, a CPU read runs the SPC through the last cycle whose writes
 * it sees. `lead` is the master clocks from the CPU's instruction start to its
 * port access (RtlSetCpuAccessClockHook adds host stalls). Edges measured on
 * MesenCE (Secret of Evermore's sound uploads): an SPC access sees a CPU write
 * from 2 half-cycles on, a CPU read sees SPC writes up to its own half-cycle.
 * SNESRECOMP_APU_KR / _KW (half-cycles) move the two edges for experiments. */
/* The ratio is bsnes': its chips keep integer frequencies, so the master clock
 * (315/88 x 6 MHz = 21,477,272.73 Hz) counts as 21,477,272 against the SMP's
 * 32040 x 768 / 12 = 2,050,560. MesenCE uses 21,477,270, which runs the SPC
 * 9.3e-8 fast against bsnes: over a long TAS that drifts the sound driver by
 * thousands of master clocks until a load's handshake lands a driver tick
 * later (about 18 minutes into one long recording). */
#define RTL_SMP_HALF_PER_SEC 2050560ull
#define RTL_MASTER_PER_SEC 21477272ull
static int s_apu_master = -1;
static uint32_t s_apu_lead;
static int s_apu_kr, s_apu_kw;
static int64_t s_apu_spc_offset;
int64_t rtl_apu_snapshot_spc_offset(void) { return s_apu_spc_offset; }
void rtl_apu_restore_spc_offset(int64_t offset) { s_apu_spc_offset = offset; }
bool rtl_apu_master_clock(void) {
  if (s_apu_master < 0) {
    const char *e = getenv("SNESRECOMP_APU_MASTER_CLOCK");
    s_apu_master = !(e && e[0] == '0');
    if ((e = getenv("SNESRECOMP_APU_LEAD"))) s_apu_lead = (uint32_t)atoi(e);
    s_apu_kr = (e = getenv("SNESRECOMP_APU_KR")) ? atoi(e) : 0;
    s_apu_kw = (e = getenv("SNESRECOMP_APU_KW")) ? atoi(e) : 0;
  }
  return s_apu_master;
}
uint64_t rtl_cpu_master_now(void) { return g_cpu.master_cycles; }
uint8_t rtl_cpu_open_bus(void) { return g_cpu.open_bus; }

void RtlApuUseMasterClock(bool on, uint32_t lead) {
  rtl_apu_master_clock();
  s_apu_master = on;
  if (!getenv("SNESRECOMP_APU_LEAD")) s_apu_lead = lead;
}
static RtlCpuAccessClockHook s_cpu_access_clock;
void RtlSetCpuAccessClockHook(RtlCpuAccessClockHook hook) { s_cpu_access_clock = hook; }
/* The port the access in progress touches ($2140-$2143), 0 for a sync with no
 * access (the interpreter's flushes, frame ends): the interpreter knows that
 * access's own cycle; anything else uses the instruction-wide lead. */
static uint16_t s_apu_access_adr;
static bool s_apu_access_write;
/* Master clocks the access in progress trails the instruction's own port
 * access by: the high byte of a 16-bit store lands one bus access after the
 * low byte. The interpreter already reports each byte's own lead, so this only
 * applies where the lead is the instruction-wide s_apu_lead. */
static uint32_t s_apu_access_after;
/* Native Pace hold: every port access sees this clock. */
static bool s_apu_clock_held;
static uint64_t s_apu_clock_held_at;
void rtl_apu_hold_clock(bool on, uint64_t at) {
  s_apu_clock_held = on;
  s_apu_clock_held_at = at;
}
/* Native Pace changes guest timing, so it stays off where two machines must
 * agree on it, and it needs the master-clock APU: only there is the SPC's time
 * a function of the CPU clock that a hold can pin. */
const char *rtl_native_pace_blocked(void) {
  if (!rtl_apu_master_clock()) return "the frame-quantized APU timeline is in use";
#if defined(SNESRECOMP_NET_ROLLBACK)
  if (snes_rb_probe_armed()) return "a rollback probe is armed";
#endif
#if defined(SNESRECOMP_NET)
  if (snes_netplay_active()) return "netplay is active";
#endif
  return NULL;
}
static uint64_t rtl_apu_access_master(void) {
  extern uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback);
  if (s_apu_clock_held) return s_apu_clock_held_at;
  uint32_t lead = s_apu_lead;
  if (s_apu_access_adr) {
    const uint32_t own = interp_bridge_access_lead(s_apu_access_adr, 0xffffffffu);
    lead = own != 0xffffffffu ? own : s_apu_lead + s_apu_access_after;
  }
  /* A write lands at the end of its 6-clock bus cycle, 4 after the sample point. */
  if (s_apu_access_write) lead += 4;
  const uint64_t start = g_cpu.master_cycles;
  uint64_t m = s_cpu_access_clock ? s_cpu_access_clock(start, lead) : start + lead;
  /* A refresh point from the instruction's start up to its access stalls
   * the access; the clock pays for it at the next charge. */
  m += snes_refresh_stall(g_snes, start, lead);
  return m;
}
static uint64_t rtl_apu_half_of_master(uint64_t m) {
  return (m / RTL_MASTER_PER_SEC) * RTL_SMP_HALF_PER_SEC +
         (m % RTL_MASTER_PER_SEC) * RTL_SMP_HALF_PER_SEC / RTL_MASTER_PER_SEC;
}
static uint64_t rtl_apu_half_ticks(void) {
  return rtl_apu_half_of_master(rtl_apu_access_master());
}
/* Port edges, as bsnes (sfc/cpu/io.cpp, sfc/smp/io.cpp, sfc/smp/memory.cpp):
 * the two chips meet only at port accesses. An SPC port read in cycle c
 * samples half a cycle in (half-cycle 2c+1) and sees CPU writes that ended
 * by then; an SPC port write lands at the end of its cycle (half-cycle 2c+2)
 * and a CPU read sees it only if that is strictly before the read's sample
 * point. Computed from master clocks exactly (no rounding to half-cycles).
 * SNESRECOMP_APU_REFERENCE=mesen keeps the earlier half-cycle edges. */
static bool rtl_apu_edges_mesen(void) { return apu_reference_mesen(); }
/* SPC cycle c starts at half-cycle 2c. A state load or reset leaves portClock
 * elsewhere: re-anchor when the two are far apart. */
static int64_t rtl_apu_spc_cycle(int64_t half) {
  int64_t c = half / 2 - s_apu_spc_offset;
  int64_t d = c - (int64_t)g_snes->apu->portClock;
  if (d > (1 << 22) || d < -4096) {
    s_apu_spc_offset += d;
    c -= d;
  }
  return c;
}
/* The master clock at which SPC cycle c starts on the master-clock timeline (the inverse of rtl_apu_spc_cycle), for
 * the beam trace; 0 without the timeline. */
uint64_t rtl_apu_master_of_spc_cycle(uint64_t c) {
  if (!rtl_apu_master_clock()) return 0;
  const uint64_t half = 2u * (uint64_t)((int64_t)c + s_apu_spc_offset);
  return (half / RTL_SMP_HALF_PER_SEC) * RTL_MASTER_PER_SEC +
         ((half % RTL_SMP_HALF_PER_SEC) * RTL_MASTER_PER_SEC + RTL_SMP_HALF_PER_SEC - 1) / RTL_SMP_HALF_PER_SEC;
}
/* A write at half-cycle h is seen by SPC accesses from half-cycle h + 2 on. */
static int64_t rtl_apu_edge_cycle(uint64_t master, int64_t half_offset,
                                  bool ceiling) {
  /* Divide before multiplying the unbounded clock. The remainder product
   * and signed experimental offset both fit int64_t on portable hosts. */
  const uint64_t denominator = 2u * RTL_MASTER_PER_SEC;
  const int64_t d = (int64_t)denominator;
  const int64_t whole = (int64_t)((master / denominator) * RTL_SMP_HALF_PER_SEC);
  int64_t remainder = (int64_t)((master % denominator) * RTL_SMP_HALF_PER_SEC)
                    + half_offset * (int64_t)RTL_MASTER_PER_SEC;
  if (ceiling)
    remainder = remainder >= 0 ? (remainder + d - 1) / d : remainder / d;
  else {
    --remainder; /* the read edge is strictly earlier than the CPU sample */
    remainder = remainder >= 0 ? remainder / d : (remainder - (d - 1)) / d;
  }
  return whole + remainder;
}

static uint64_t rtl_apu_write_target(void) {
  if (!rtl_apu_edges_mesen()) {
    /* First c with (2c+1) half-cycles >= the write's end, in master clocks:
     * c >= (m*H - M) / 2M, H/M the half-cycle/master ratio. */
    const int64_t cyc = rtl_apu_edge_cycle(rtl_apu_access_master(), (int64_t)s_apu_kr - 1, true);
    int64_t c = rtl_apu_spc_cycle(2 * (cyc > 0 ? cyc : 0));
    return c < 0 ? 0 : (uint64_t)c;
  }
  int64_t c = rtl_apu_spc_cycle((int64_t)rtl_apu_half_ticks() + 3 + s_apu_kr);
  return c < 0 ? 0 : (uint64_t)c;
}
/* A read at half-cycle h sees SPC writes made by half-cycle h. */
static uint64_t rtl_apu_read_last(void) {
  if (!rtl_apu_edges_mesen()) {
    /* Last c with (2c+2) half-cycles < the read's sample point:
     * c < (m*H - 2M) / 2M. */
    const int64_t cyc = rtl_apu_edge_cycle(rtl_apu_access_master(), -2 - (int64_t)s_apu_kw, false);
    if (cyc < 0) return 0;
    int64_t c = rtl_apu_spc_cycle(2 * cyc);
    return c < 0 ? 0 : (uint64_t)c;
  }
  int64_t c = rtl_apu_spc_cycle((int64_t)rtl_apu_half_ticks() - s_apu_kw);
  return c < 0 ? 0 : (uint64_t)c;
}

static uint64_t rtl_apu_guest_cycle(void) {
  const uint64_t now = s_apu_clock_held ? s_apu_clock_held_at : g_cpu.master_cycles;
  if (g_extended_frame_timing)
    return rtl_apu_clock_now(&g_apu_frame_clock, now);
  uint64_t within = now - g_apu_frame_start_master;
  if (within >= RTL_MASTER_CYCLES_PER_FRAME)
    within = RTL_MASTER_CYCLES_PER_FRAME - 1;
  return (uint64_t)snes_frame_counter * RTL_APU_CYCLES_PER_FRAME +
         within * RTL_APU_CYCLES_PER_FRAME /
             RTL_MASTER_CYCLES_PER_FRAME;
}
// $420D bit 0 (FastROM / MEMSEL): 1 => $80-$FF:$8000-$FFFF code runs fast (6
// master clocks/access) instead of slow (8). Tracked here so emitted blocks in
// the WS2 mirror banks weight their master-cycle charge correctly at runtime.
// SlowROM games (e.g. SMW) never set it and run all code from $00-$3F (speed is
// memsel-independent there), so this stays 0 and the emitted charge is constant.
uint8_t g_memsel = 0;

// Axis-7 determinism: diagnostic per-frame WRAM fingerprint ring. FNV-1a of
// the full 128 KiB g_ram each frame, keyed by frame number. Trace and co-sim
// builds retain the forensic history; production omits both the hash and ring.
#ifndef SNESRECOMP_FRAME_FINGERPRINTS
#define SNESRECOMP_FRAME_FINGERPRINTS 1
#endif
#if SNESRECOMP_FRAME_FINGERPRINTS
uint64_t g_fp_ring[FP_RING];
uint64_t g_fp_max_frame;
static uint64_t fp_fnv1a(const uint8_t *p, size_t n) {
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
  return h;
}
#endif

// FILE-backed SaveLoadInfo. snes_saveload calls back into func() once per
// scalar/blob; we route each call to fread/fwrite. Single magic+version
// header lets future format changes be detected.
#define RTL_SAV_MAGIC rtl_snapshot_magic(g_snes && g_snes->cart && g_snes->cart->dsp1)
/* v4: dropped Dma.pad[7] blob tail.
 * v5: optional game-specific chunk appended after the snes_saveload blob
 *     (RtlGameInfo.state_save_extra/state_load_extra) — e.g. MMX task-slot
 *     resume contexts so a load can rebuild its scheduler fibers from any
 *     game mode or a fresh process. v4 files still load (no chunk).
 * v6: beamMasterLast removed from the snes_saveload region (host-only
 *     timing anchor). v5 files still load via an 8-byte compat skip.
 * v7: manual joypad latch/shift state appended after the existing SNES blob.
 *     Older files initialize that transient serial state to idle.
 * v8: multitap chunk (seats, IOBit lines, per-bank shift counters, latched
 *     automatic-read words). Older files load with no multitap configured,
 *     which is the pre-multitap two-pad machine exactly. */
/* v12: the field parity (the short line's field) after the RDNMI latch.
 *      v11 files load with the parity of a fresh reset. */
/* v14: native live-BRR sample index and queued miss record. */
/* v15: per-voice previous effective pitch (hardware BRR fetch position). */
/* v16: combined device timing and port state for this build. */
/* v17: semantic Cx4 graphics completion; execution states are build-specific. */
/* v18: queued Cx4 program-start tuple and dispatch state. */
/* v19: queued Super FX semantic output and logical completion progress. */
/* v20: MDMAEN request awaiting a CPU bus cycle, including its timing. */
#define RTL_SAV_VERSION 20u
/* States are build-specific. Older blobs lack required live DSP phases. */
#define RTL_SAV_VERSION_MIN RTL_SAV_VERSION
/* Independent of sizes supplied by an untrusted snapshot or title payload. */
#define RTL_SAV_MAX_SIZE (16u * 1024u * 1024u)

typedef struct FileSli {
  SaveLoadInfo base;
  FILE *f;
  bool is_save;
  bool error;
} FileSli;

typedef struct MemorySli {
  SaveLoadInfo base;
  uint8 *data;
  size_t capacity;
  size_t position;
  bool is_save;
  bool error;
  const void *locate;
  size_t locate_size;
  size_t *locate_offset;
} MemorySli;

static void file_sli_func(SaveLoadInfo *sli, void *data, size_t n) {
  FileSli *fs = (FileSli *)sli;
  if (fs->error) return;
  size_t got = fs->is_save ? fwrite(data, 1, n, fs->f)
                           : fread(data, 1, n, fs->f);
  if (got != n) fs->error = true;
}

static void memory_sli_func(SaveLoadInfo *sli, void *data, size_t n) {
  MemorySli *memory = (MemorySli *)sli;
  if (memory->error || n > SIZE_MAX - memory->position) {
    memory->error = true;
    return;
  }
  if (memory->data) {
    if (memory->position + n > memory->capacity) {
      memory->error = true;
      return;
    }
    if (memory->is_save)
      memcpy(memory->data + memory->position, data, n);
    else
      memcpy(data, memory->data + memory->position, n);
  } else if (!memory->is_save) {
    memory->error = true;
    return;
  }
  if (memory->locate_offset && memory->locate == data && memory->locate_size == n)
    *memory->locate_offset = memory->position;
  memory->position += n;
}

static bool file_sli_peek(SaveLoadInfo *sli, size_t offset, void *data, size_t n) {
  FileSli *fs = (FileSli *)sli;
  long pos = ftell(fs->f);
  if (fs->is_save || fs->error || pos < 0 || offset > LONG_MAX - (size_t)pos)
    return false;
  if (fseek(fs->f, pos + (long)offset, SEEK_SET)) return false;
  bool ok = fread(data, 1, n, fs->f) == n;
  if (fseek(fs->f, pos, SEEK_SET)) return false;
  return ok;
}
static bool memory_sli_peek(SaveLoadInfo *sli, size_t offset, void *data, size_t n) {
  MemorySli *m = (MemorySli *)sli;
  if (m->is_save || m->error || m->position > m->capacity ||
      offset > m->capacity - m->position || n > m->capacity - m->position - offset)
    return false;
  memcpy(data, m->data + m->position + offset, n);
  return true;
}

void RtlStateStreamFail(SaveLoadInfo *sli) {
  if (!sli) return;
  if (sli->func == memory_sli_func) ((MemorySli *)sli)->error = true;
  else if (sli->func == file_sli_func) ((FileSli *)sli)->error = true;
}

size_t RtlStateBytesRemaining(SaveLoadInfo *sli) {
  if (!sli) return SIZE_MAX;
  if (sli->func == memory_sli_func) {
    MemorySli *m = (MemorySli *)sli;
    return !m->is_save && !m->error && m->position <= m->capacity
        ? m->capacity - m->position : SIZE_MAX;
  }
  if (sli->func == file_sli_func) {
    FileSli *f = (FileSli *)sli;
    if (f->is_save || f->error) return SIZE_MAX;
    long pos = ftell(f->f);
    if (pos < 0 || fseek(f->f, 0, SEEK_END)) return SIZE_MAX;
    long end = ftell(f->f);
    if (fseek(f->f, pos, SEEK_SET) || end < pos) return SIZE_MAX;
    return (size_t)(end - pos);
  }
  return SIZE_MAX;
}

/* Validate the production guest walk without writing its destinations. The
 * legacy layout walker also writes defaults/copies outside func(), so give it
 * private containers for those writes. Peripheral walkers are stream-only. */
static void snapshot_check_func(SaveLoadInfo *sli, void *data, size_t n) {
  MemorySli *m = (MemorySli *)sli;
  if (m->error || m->position > m->capacity || n > m->capacity - m->position) {
    m->error = true;
    return;
  }
  if (g_snes && g_snes->cart && g_snes->cart->superfx &&
      data == &g_snes->cart->superfx->semantic_progress &&
      n == sizeof(SuperFxSemanticProgress)) {
    SuperFxSemanticProgress progress;
    memcpy(&progress, m->data + m->position, sizeof(progress));
    if (!superfx_semantic_progress_valid(&progress)) {
      m->error = true;
      return;
    }
  }
  if (g_snes && g_snes->apu && g_snes->apu->dsp &&
      data == &g_snes->apu->dsp->clk && n == sizeof(DspClock)) {
    DspClock clock;
    memcpy(&clock, m->data + m->position, sizeof(clock));
    if (clock.step >= 32 || clock.echoHistPos >= 8) {
      m->error = true;
      return;
    }
    for (unsigned i = 0; i < 8; ++i) {
      if (clock.v[i].bufPos > 8 || (clock.v[i].bufPos & 3)) {
        m->error = true;
        return;
      }
    }
  }
  m->position += n;
}

static bool snapshot_check_guest(const void *data, size_t size, uint32 version) {
  Snes staged = *g_snes;
  uint8_t request = staged.cpuDmaRequest ? *staged.cpuDmaRequest : 0;
  staged.cpuDmaRequest = &request;
  Cpu cpu = *staged.cpu;
  Dma dma = *staged.dma;
  staged.cpu = &cpu;
  staged.dma = &dma;
  MemorySli probe = {{&snapshot_check_func, &memory_sli_peek},
                     (uint8 *)data, size, sizeof(uint32)*2, false, false};
  /* PPU headers are fixed and must not silently accept a foreign layout.
   * Match snes_saveload's early v6/v7 DMA-layout detection. */
  cpu_saveload(&cpu, &probe.base);
  apu_saveload(staged.apu, &probe.base);
  uint32 header[2];
  const uint32 expected[2] = {0x30555050u, PPU_SAVESTATE_REGS_SIZE + PPU_SAVESTATE_MEM_SIZE};
  bool legacy = version <= 7 && memory_sli_peek(&probe.base, 216, header, sizeof(header)) &&
      !memcmp(header, expected, sizeof(header));
  if (legacy) snapshot_check_func(&probe.base, NULL, 216);
  else dma_saveload(&dma, &probe.base);
  if (!memory_sli_peek(&probe.base, 0, header, sizeof(header)) ||
      memcmp(header, expected, sizeof(header))) return false;
  probe.position = sizeof(uint32)*2;
  snes_saveload_set_version(version);
  snes_saveload(&staged, &probe.base);
  /* This walk validates only the guest prefix. Title chunks are opaque: a
   * legacy loader may accept older/foreign layouts unlike its current save
   * output, and the save callback may capture mutable title state. Never
   * invoke either title serializer here or infer its accepted input lengths.
   * Titles needing pre-write extension rejection use snapshot_preflight;
   * otherwise their existing state_load_extra contract remains unchanged. */
  return !probe.error;
}

/* Host-side state that paces the guest but is not part of it.
 *
 * Shared by the two ways into a fresh machine -- RtlReset (soft reset) and
 * SnesInit (cold boot / rematch). Kept in one place because they diverged:
 * SnesInit reset the guest and left these alone, so a rematch started with the
 * previous session's frame counter and APU anchors and booted to a different
 * state than a first run. */
void rtl_reset_host_pacing(void) {
  snes_frame_counter = 0;
  g_apu_frame_time_valid = false;
  g_apu_frame_clock = (RtlApuFrameClock){0};
  g_apu_frame_start_master = g_cpu.master_cycles;
  g_main_cpu_cycles_estimate = 0;
  g_apu_pace_cycles_estimate = 0;
  g_apu_last_sync_cycles = 0;
  // master_cycles is monotonic across soft reset (RtlReset doesn't re-init
  // g_cpu); anchor the sync pointer to its current value so the first post-reset
  // catch-up sees a zero delta rather than the whole run's accumulated cycles.
  g_apu_last_sync_master = g_cpu.master_cycles;
  /* The reset SPC starts again at cycle 0, which is now. */
  s_apu_spc_offset = (int64_t)(rtl_apu_half_of_master(g_cpu.master_cycles) / 2);
  snes_mod_audio_stop_all();

  /* The DRAM refresh tax carries a SUB-SCANLINE remainder across frames, and
   * that remainder decides where the next refresh boundary falls -- so it
   * decides how many cycles the first block after a boot is charged.
   *
   * It is a static in the runtime, not part of the Snes, so it survived
   * re-creating the machine. A rematch therefore began mid-refresh-line at
   * whatever phase the previous session happened to stop on: the first frame
   * was charged a different number of cycles than on a first boot, the APU
   * catch-up residual came out different (measured: 0.804 vs 0.752), and tick
   * 0 hashed to a different WRAM and APU state. Two peers that had stopped at
   * different phases could not agree on a boot they had both just performed.
   *
   * Anchored to now and zeroed, which is the state a first boot starts from.
   * This same carry has bitten before: it was the rollback replay divergence
   * that had to be found by diffing .data and .bss. */
  snes_refresh_state_set(0u, g_cpu.master_cycles);
}

static uint64_t s_state_generation;
uint64_t RtlStateGeneration(void) { return s_state_generation; }

/* create_spc_player is optional (host_main.h): a title without one leaves
 * g_spc_player NULL and the guest re-uploads its own APU program after
 * snes_reset, so there is no player to re-initialize. */
static void rtl_reset_audio_state(void) {
  RtlApuLock();
  g_audio_fast_forward = false;
  rtl_reset_audio_delivery();
  if (g_spc_player) g_spc_player->initialize(g_spc_player);
  RtlApuUnlock();
}

void RtlReset(int mode) {
  ++s_state_generation;
  rtl_reset_host_pacing();
  /* mode & 2: the console's reset button. Work RAM keeps its contents, as on
   * hardware; without it the reset also clears WRAM, as a power cycle does. */
  snes_reset(g_snes, !(mode & 2));
  snes_rebase_master_clock(g_snes, g_cpu.master_cycles);
  SnesEnterNativeMode();
  ppu_reset(g_ppu);
  if (!(mode & 1))
    memset(g_sram, 0, g_sram_size);

  rtl_reset_audio_state();
  /* After the hardware, so the title reboots against the reset machine. */
  if (g_rtl_game_info && g_rtl_game_info->hardware_reset)
    g_rtl_game_info->hardware_reset();
}

/* Differential first-divergence trace (docs/MULTI_TIER.md §12a). Env-gated,
 * always-compiled, zero cost when off. Emits per-frame changed bytes of low
 * WRAM ($0000-$1FFF) in the EXACT jsonl shape snesref produces, so the two
 * traces diff directly. SNESRECOMP_WRAM_TRACE_HI raises the last traced
 * offset (up to $1FFFF), as SNESREF_WRAM_TRACE_HI does for snesref; set both
 * to the same value. Sampled at end-of-frame (after run_frame), mirroring
 * snesref's post-retro_run trace_tick; frame numbering starts at 1 on the
 * first completed frame, matching snesref, so frames align by construction. */
static void recomp_wram_trace_tick(void) {
    static int enabled = -1;
    static FILE *log = NULL;
    static unsigned char prev[0x20000];
    static int primed = 0;
    static unsigned frame = 0;
    static unsigned hi = 0x1fff;
    if (enabled < 0) {
        const char *p = getenv("SNESRECOMP_WRAM_TRACE_FILE");
        enabled = (p && p[0]) ? 1 : 0;
        const char *h = getenv("SNESRECOMP_WRAM_TRACE_HI");
        if (enabled && h && h[0]) {
            char *end = NULL;
            unsigned long v = strtoul(h, &end, 0);
            if (*end || v > 0x1ffff)
                fprintf(stderr, "invalid SNESRECOMP_WRAM_TRACE_HI '%s' (expected 0..0x1ffff); "
                                "tracing $0000-$1FFF\n", h);
            else
                hi = (unsigned)v;
        }
    }
    if (!enabled) return;
    if (!log) {
        log = fopen(getenv("SNESRECOMP_WRAM_TRACE_FILE"), "a");
        if (!log) { enabled = 0; return; }
    }
    frame++;
    if (!primed) {
        for (unsigned a = 0; a <= hi; a++) {
            prev[a] = g_ram[a];
            fprintf(log, "{\"f\":%u,\"adr\":\"0x%05x\",\"old\":\"0x00\",\"val\":\"0x%02x\"}\n",
                    frame, a, g_ram[a]);
        }
        primed = 1; return;
    }
    for (unsigned a = 0; a <= hi; a++) {
        unsigned char v = g_ram[a];
        if (v != prev[a]) {
            fprintf(log, "{\"f\":%u,\"adr\":\"0x%05x\",\"old\":\"0x%02x\",\"val\":\"0x%02x\"}\n",
                    frame, a, prev[a], v);
            prev[a] = v;
        }
    }
    if ((frame % 30) == 0) fflush(log);
}

/* APU/SPC-RAM variant of the differential trace (co-sim step 1: audio hunt).
 * Emits per-frame changed bytes of the full 64K SPC RAM (g_snes->apu->ram) in
 * the SAME jsonl shape as the WRAM trace, so it aligns 1:1 against snesref's
 * bsnes SPC-RAM trace (retro memory id 0x100) via align_diff.py --size 0x10000.
 * The recomp runs a real SPC700 core (LakeSnes-derived apu/spc/dsp); only the
 * IPL upload handshake is HLE'd, so apu->ram reflects the real uploaded SPC
 * program plus the SPC700's runtime writes -- directly comparable to bsnes's
 * dsp.apuram. Env-gated (SNESRECOMP_APURAM_TRACE_FILE), zero cost when off. */
static void recomp_apuram_trace_tick(void) {
    static int enabled = -1;
    static FILE *log = NULL;
    static unsigned char prev[0x10000];
    static int primed = 0;
    static unsigned frame = 0;
    extern Snes *g_snes;
    if (enabled < 0) {
        const char *p = getenv("SNESRECOMP_APURAM_TRACE_FILE");
        enabled = (p && p[0]) ? 1 : 0;
    }
    if (!enabled) return;
    if (!g_snes || !g_snes->apu) return;
    if (!log) {
        log = fopen(getenv("SNESRECOMP_APURAM_TRACE_FILE"), "a");
        if (!log) { enabled = 0; return; }
    }
    const unsigned char *ram = g_snes->apu->ram;
    frame++;
    if (!primed) {
        for (int a = 0; a <= 0xffff; a++) {
            prev[a] = ram[a];
            fprintf(log, "{\"f\":%u,\"adr\":\"0x%05x\",\"old\":\"0x00\",\"val\":\"0x%02x\"}\n",
                    frame, a, ram[a]);
        }
        primed = 1; return;
    }
    for (int a = 0; a <= 0xffff; a++) {
        unsigned char v = ram[a];
        if (v != prev[a]) {
            fprintf(log, "{\"f\":%u,\"adr\":\"0x%05x\",\"old\":\"0x%02x\",\"val\":\"0x%02x\"}\n",
                    frame, a, prev[a], v);
            prev[a] = v;
        }
    }
    if ((frame % 30) == 0) fflush(log);
}

/* S-DSP register-file variant of the differential trace (co-sim audio hunt).
 * Emits per-frame changed bytes of the 128-byte DSP register file
 * (g_snes->apu->dsp->ram, the $00-$7F mirror incl. VxPITCHL/H, KON/KOFF, ADSR,
 * echo). Same jsonl shape as the WRAM/APU-RAM traces => aligns 1:1 against
 * snesref's bsnes DSP-reg trace (retro memory id 0x101) via align_diff.py
 * --size 0x80. This is the state where "pitch" literally lives, so a persistent
 * divergence here (esp. VxPITCH) localizes an off-pitch bug to driver-writes vs
 * DSP synthesis. Env-gated (SNESRECOMP_DSPREG_TRACE_FILE). */
static void recomp_dspreg_trace_tick(void) {
    static int enabled = -1;
    static FILE *log = NULL;
    static unsigned char prev[0x80];
    static int primed = 0;
    static unsigned frame = 0;
    extern Snes *g_snes;
    if (enabled < 0) {
        const char *p = getenv("SNESRECOMP_DSPREG_TRACE_FILE");
        enabled = (p && p[0]) ? 1 : 0;
    }
    if (!enabled) return;
    if (!g_snes || !g_snes->apu || !g_snes->apu->dsp) return;
    if (!log) {
        log = fopen(getenv("SNESRECOMP_DSPREG_TRACE_FILE"), "a");
        if (!log) { enabled = 0; return; }
    }
    const unsigned char *r = g_snes->apu->dsp->ram;
    frame++;
    if (!primed) {
        for (int a = 0; a < 0x80; a++) {
            prev[a] = r[a];
            fprintf(log, "{\"f\":%u,\"adr\":\"0x%05x\",\"old\":\"0x00\",\"val\":\"0x%02x\"}\n",
                    frame, a, r[a]);
        }
        primed = 1; return;
    }
    for (int a = 0; a < 0x80; a++) {
        unsigned char v = r[a];
        if (v != prev[a]) {
            fprintf(log, "{\"f\":%u,\"adr\":\"0x%05x\",\"old\":\"0x%02x\",\"val\":\"0x%02x\"}\n",
                    frame, a, prev[a], v);
            prev[a] = v;
        }
    }
    if ((frame % 30) == 0) fflush(log);
}

/* Native DSP output-stream capture (co-sim audio hunt). Reads every sample the
 * S-DSP produced from the existing audio-trace history, before playback-FIFO
 * overflow can discard it. Appends raw s16 stereo PCM (~32040 Hz,
 * pre-host-resample), to align against bsnes's
 * BSNES_COSIM_DSPOUT stream. Env-gated (SNESRECOMP_DSPOUT). */
static int s_dspout_enabled = -1;
static uint64_t s_dspout_first, s_dspout_generation;
static bool s_dspout_primed;
static void recomp_dspout_begin_frame(void) {
  if (g_rtl_speculative_frame) return;
  if (s_dspout_enabled < 0) {
    const char *p = getenv("SNESRECOMP_DSPOUT");
    s_dspout_enabled = p && p[0];
  }
  if (s_dspout_enabled && g_snes && g_snes->apu && g_snes->apu->dsp) {
    uint64_t generation = RtlStateGeneration();
    if (!s_dspout_primed || generation != s_dspout_generation) {
      AudioTraceStats stats;
      audio_trace_get_stats(&stats);
      s_dspout_first = stats.produced;
      s_dspout_generation = generation;
      s_dspout_primed = true;
    }
  }
}
static void recomp_dspout_capture(void) {
  static FILE *f;
  if (g_rtl_speculative_frame || !s_dspout_enabled ||
      !g_snes || !g_snes->apu || !g_snes->apu->dsp) return;
  if (!f) {
    f = fopen(getenv("SNESRECOMP_DSPOUT"), "wb");
    if (!f) {
      fprintf(stderr, "[dsp_capture] cannot open requested output\n");
      exit(EXIT_FAILURE);
    }
  }
  AudioTraceStats stats;
  audio_trace_get_stats(&stats);
  uint64_t count = stats.produced - s_dspout_first;
  if (!s_dspout_primed || s_dspout_generation != RtlStateGeneration() ||
      stats.produced < s_dspout_first || count > AUDIO_TRACE_PCM_RING) {
    fprintf(stderr, "[dsp_capture] invalid epoch or overwritten sample span\n");
    exit(EXIT_FAILURE);
  }
  int16 samples[512 * 2];
  while (count) {
    uint32_t chunk = count > 512 ? 512 : (uint32_t)count;
    uint64_t oldest, total;
    uint32_t copied = audio_trace_copy_pcm(s_dspout_first, chunk, samples, &oldest, &total);
    if (copied != chunk || s_dspout_first < oldest || total < stats.produced) {
      fprintf(stderr, "[dsp_capture] unavailable or overwritten sample span\n");
      exit(EXIT_FAILURE);
    }
    for (uint32_t n = 0; n < chunk; ++n) {
      if (fwrite(&samples[n * 2], sizeof(int16), 2, f) != 2) {
        fprintf(stderr, "[dsp_capture] sample write failed\n");
        exit(EXIT_FAILURE);
      }
    }
    s_dspout_first += chunk;
    count -= chunk;
  }
  /* Detect buffered I/O errors before a qualification run can accept a
   * truncated capture. This diagnostic is opt-in; failure is a failed run. */
  if (fflush(f) != 0) {
    fprintf(stderr, "[dsp_capture] sample flush failed\n");
    exit(EXIT_FAILURE);
  }
}

/* ── Multiplayer seats ───────────────────────────────────────────────────
 * See common_rtl.h. The device model lives in snes/joypad.c; this is the
 * host-facing surface plus the launch-time environment override.
 */

/* Opposing directions cannot be held on a real d-pad, and guest code is
 * entitled to assume it. RtlRunFrame has always filtered seats 0 and 1;
 * every other seat gets the same treatment. Recorded input (an input script:
 * a TAS, a recorded session) is delivered verbatim instead, because emulators
 * and modified controllers do send opposing directions and movies rely on it;
 * SNESRECOMP_RAW_DPAD=1 does the same for live play. */
static bool s_rtl_raw_dpad;
void RtlSetRawDpad(bool raw) { s_rtl_raw_dpad = raw; }
static bool rtl_raw_dpad(void) {
  static int env = -1;
  if (env < 0) { const char *e = getenv("SNESRECOMP_RAW_DPAD"); env = (e && e[0] == '1') ? 1 : 0; }
  return s_rtl_raw_dpad || env;
}
static uint16 rtl_filter_dpad(uint16 buttons) {
  if (rtl_raw_dpad()) return (uint16)(buttons & 0x0fffu);
  if ((buttons & 0x30u) == 0x30u) buttons ^= 0x30u;   /* up + down */
  if ((buttons & 0xc0u) == 0xc0u) buttons ^= 0xc0u;   /* left + right */
  return (uint16)(buttons & 0x0fffu);
}

void RtlSetPadState(int slot, uint16 buttons) {
  buttons = rtl_filter_dpad(buttons);
  joypad_set_pad(slot, buttons);
  /* Seats 0 and 1 also live in the two fields the rest of the runtime reads
   * directly, so a game may drive them through either door. */
  if (g_snes && slot == 0) g_snes->input1_currentState = buttons;
  if (g_snes && slot == 1) g_snes->input2_currentState = buttons;
}

uint16 RtlGetPadState(int slot) { return joypad_get_pad(slot); }
void RtlSetPadConnected(int slot, int connected) {
  joypad_set_connected(slot, connected);
}
int RtlGetPadConnected(int slot) { return joypad_get_connected(slot); }
void RtlSetMultitap(int port, int enabled) {
  joypad_set_multitap(port, enabled);
}
int RtlGetMultitap(int port) { return joypad_get_multitap(port); }
int RtlPlayerCount(void) { return joypad_player_count(); }

/* SNES_MULTITAP=port1|port2|both|off. Applied once, before the first frame,
 * so a launcher or a soak script can turn a tap on without a rebuild. It
 * overrides whatever the game asked for — an explicit launch flag outranks a
 * built-in default. */
static void RtlApplyMultitapEnv(void) {
  static int applied = 0;
  const char *v;
  if (applied) return;
  applied = 1;
  v = getenv("SNES_MULTITAP");
  if (!v || !v[0]) return;
  if (!strcmp(v, "off") || !strcmp(v, "none") || !strcmp(v, "0")) {
    RtlSetMultitap(0, 0); RtlSetMultitap(1, 0);
  } else if (!strcmp(v, "port1") || !strcmp(v, "1")) {
    RtlSetMultitap(0, 1); RtlSetMultitap(1, 0);
  } else if (!strcmp(v, "port2") || !strcmp(v, "2")) {
    RtlSetMultitap(0, 0); RtlSetMultitap(1, 1);
  } else if (!strcmp(v, "both") || !strcmp(v, "8")) {
    RtlSetMultitap(0, 1); RtlSetMultitap(1, 1);
  } else {
    fprintf(stderr,
            "SNES_MULTITAP=%s not understood "
            "(expected port1, port2, both, or off) — ignoring\n", v);
    return;
  }
  fprintf(stderr, "snesrecomp: multitap port1=%d port2=%d (%d seats)\n",
          RtlGetMultitap(0), RtlGetMultitap(1), RtlPlayerCount());
}

static bool rtl_host_draws_frame(void) {
  return rtl_apu_master_clock() && !g_snes->ppuBeamState && !rtl_driver_owns_master_clock();
}

static void rtl_frame_time_begin(void) {
  /* A host-drawn raster runs its IRQs and HDMA between two frames: that time is part of this one. */
  if (!g_apu_frame_time_valid || !rtl_host_draws_frame())
    g_apu_frame_start_master = g_cpu.master_cycles;
  g_apu_frame_time_valid = true;
  rtl_apu_clock_begin(&g_apu_frame_clock, g_apu_frame_start_master);
}

static void rtl_frame_time_end(void) {
  if (!rtl_host_draws_frame() || !g_apu_frame_time_valid) return;
  if (g_cpu.master_cycles >= g_apu_frame_start_master &&
      g_cpu.master_cycles - g_apu_frame_start_master < RTL_MASTER_CYCLES_PER_FRAME) {
    g_cpu.master_cycles = g_apu_frame_start_master + RTL_MASTER_CYCLES_PER_FRAME;
    g_cpu.coprocessor_master_cycles = g_cpu.master_cycles;
    snes_refresh_exempt();
    snes_rebase_master_clock(g_snes, g_cpu.master_cycles);
  }
  g_apu_frame_start_master = g_cpu.master_cycles;
}

bool RtlRunFrame(uint32 inputs) {
  s_guest_main_thread = true;
  if (g_rtl_game_info->frame_begin) {
    /* A false frame_begin stops the simulation without the host noticing
     * (callers ignore the result): legitimate at the end of a playback, a
     * silent freeze otherwise. Say so once per stopped stretch. */
    static uint64_t s_stopped;
    if (!g_rtl_game_info->frame_begin(&inputs)) {
      if (s_stopped++ == 0)
        fprintf(stderr, "[rtl] the game's frame_begin hook declined to run "
                "the frame; the simulation is stopped until it accepts one "
                "(end of playback, or a game-side refusal)\n");
      return false;
    }
    if (s_stopped) {
      fprintf(stderr, "[rtl] frame_begin accepted a frame again after %llu "
              "declined frame(s)\n", (unsigned long long)s_stopped);
      s_stopped = 0;
    }
  }
  recomp_dspout_begin_frame();
#ifdef SNES_COSIM
  /* Co-sim (dev/diagnostics only): connect the coordinator once, before the
   * first frame executes. Boot ran deterministically already; the co-sim
   * compares from frame 1 onward. SNES_COSIM_OFF=1 skips the engine entirely
   * (used by the harness standalone mode: no coordinator, free-run). */
  { static int s_cosim_started = 0;
    const char *s_co = getenv("SNES_COSIM_OFF");
    if (!s_cosim_started && !(s_co && s_co[0] && s_co[0] != '0')) {
      s_cosim_started = 1;
      cosim_init();
    } else {
      s_cosim_started = 1;
    }
  }
#endif
  // Avoid up/down and left/right from being pressed at the same time (live input only, see rtl_filter_dpad)
  if (!rtl_raw_dpad()) {
    if ((inputs & 0x30) == 0x30) inputs ^= 0x30;
    if ((inputs & 0xc0) == 0xc0) inputs ^= 0xc0;
    // Player2
    if ((inputs & 0x30000) == 0x30000) inputs ^= 0x30000;
    if ((inputs & 0xc0000) == 0xc0000) inputs ^= 0xc0000;
  }

  RtlApplyMultitapEnv();

  g_snes->input1_currentState = inputs & 0xfff;
  g_snes->input2_currentState = (inputs >> 12) & 0xfff;
  /* Seats 0 and 1 stay owned by the packed word; seats 2..7, when a multitap
   * is configured, keep whatever RtlSetPadState last put there. */
  joypad_set_pad(0, (uint16)(inputs & 0xfff));
  joypad_set_pad(1, (uint16)((inputs >> 12) & 0xfff));
  /* The vblank automatic read already ran, with last frame's pads: redo it with these (a no-op when the game
   * has automatic read disabled, whose registers then keep the stale latch). */
  joypad_input_updated(g_snes);

  /* Establish the guest timestamp origin before any frame code can touch an
   * APU port. Host turbo changes how quickly frames arrive, not their guest
   * duration. */
  rtl_frame_time_begin();
  WatchdogFrameStart();
  // Watchdog guard: WatchdogCheck() (called per-block in v2 gen) longjmps
  // here when a frame exceeds 5s, so an infinite loop in recompiled code
  // doesn't freeze the runtime indefinitely. Without this setjmp the
  // longjmp would dereference an uninitialized jmp_buf and crash.
  if (setjmp(g_watchdog_jmp) == 0) {
    g_rtl_game_info->run_frame();
  }
#ifdef SNES_COSIM
  /* DETERMINISTIC AUDIO CONSUMER (SNES_COSIM_AUDIO=1). Production is paced by the
   * guest frame (rtl_sync_apu_frame_boundary), NOT by the audio device. An
   * earlier design had RtlRenderAudio cycle the SPC for its own shortfall so the
   * consumer set the rate; that is retired — the callback only consumes.
   * Headless has no audio thread, so the SPC starves (~40x slow). Here we MODEL
   * the consumer deterministically: drain one frame of samples at the exact SNES
   * rate (32040 / 60.0988 = 533.12 samples/frame). This paces the SPC to the
   * correct tempo, reproduces the producer(CPU-catchup)/consumer(this) dynamics
   * incl. any ring drops, and stays fully deterministic (no host thread). The
   * dev dump's samples= then reflects real production audio behaviour. */
  {
    static int s_audio = -1;
    if (s_audio < 0) { const char *e = getenv("SNES_COSIM_AUDIO");
                       s_audio = (e && e[0] && e[0] != '0') ? 1 : 0; }
    if (s_audio && !rtl_netplay_locks_audio()) {
      static double s_acc = 0.0;
      static int16 s_buf[1024 * 2];
      s_acc += 32040.0 / 60.0988;           /* SNES native audio samples per frame */
      int want = (int)s_acc; s_acc -= (double)want;
      while (want > 0) {
        int chunk = want > 1024 ? 1024 : want;
        RtlRenderAudio(s_buf, chunk, 2);     /* self-balances SPC production to demand */
        want -= chunk;
      }
    }
  }
#endif
#ifdef SNES_COSIM
  /* Co-sim fidelity (env-gated for A/B): production's main loop calls
   * draw_ppu_frame() AFTER run_frame() every frame — PPU line render + HDMA +
   * raster-IRQ simulation. The headless harness omits it, so the raster IRQ
   * never fires and IRQ-managed guest state diverges from the oracle (e.g. MMX's
   * $0BA0 raster-ack flag stays governed only by the bootstrap clear). Running it
   * here makes the co-sim model the full production frame; the per-frame trace/
   * hash below then capture post-IRQ state, matching bsnes's frame boundary. */
  { static int s_draw = -1;
    if (s_draw < 0) { const char *e = getenv("SNES_COSIM_DRAW_PPU");
                      /* Default ON (faithful full production frame); opt-out with =0. */
                      s_draw = (e && e[0] == '0') ? 0 : 1; }
    if (s_draw && g_rtl_game_info && g_rtl_game_info->draw_ppu_frame)
      g_rtl_game_info->draw_ppu_frame();
  }
#endif
  // If g_watchdog_tripped is set, frame was abandoned mid-execution;
  // continue to the next frame so the user can interrupt cleanly.
  if (g_framedump_callback)
    g_framedump_callback(snes_frame_counter, g_ram);
  {
    extern void debug_server_record_frame(int);
    debug_server_record_frame(snes_frame_counter);
  }

  /* Always-on PPU/DMA observability: snapshot the live PPU once per frame
   * (forced-blank/brightness, screen-enable, CGRAM/VRAM occupancy). */
  ppudma_frame_snapshot(snes_frame_counter);

  recomp_wram_trace_tick();   /* differential first-divergence trace (env-gated) */
  recomp_apuram_trace_tick(); /* APU/SPC-RAM differential trace (audio hunt, env-gated) */
  recomp_dspreg_trace_tick(); /* S-DSP register-file differential trace (env-gated) */

  /* Axis-7 diagnostic determinism fingerprint. */
#if SNESRECOMP_FRAME_FINGERPRINTS
  g_fp_ring[snes_frame_counter & (FP_RING - 1)] = fp_fnv1a(g_ram, sizeof(g_ram));
  g_fp_max_frame = (uint64_t)snes_frame_counter;
#endif

  /* A render-owned host can yield at WaitForNMI without executing the idle
   * tail of the video period. That is elapsed hardware time even though it
   * contains no CPU instructions. Keep the master-clock APU supplied for the
   * whole frame; otherwise light frames produce only a fraction of their PCM.
   * Hardware-clock owners already account for this time independently of
   * raster ownership, and long loaders retain their actual duration. For a
   * render-owned clock the renderer owns raster/HDMA work, so rebase its
   * anchor instead of running that work a second time during the idle tail. */
  rtl_frame_time_end();

  snes_frame_counter++;
  Tier2CoverageTick(snes_frame_counter);
  /* Every runner client gets the same guest-frame/APU coupling. Presentation
   * code may opt into fast-forward PCM recovery separately, but cannot omit
   * the emulation clock.
   *
   * Except on a speculative frame, which the player never hears and which is
   * about to be rewound. The SPC's executed-cycle counter (Apu.portClock and
   * the port anchors beside it) sits AFTER the region apu_saveload
   * serialises, deliberately, because it is host-side lead: a rollback does
   * not put it back. So running the SPC for a frame that gets rewound
   * advances the audio chip PERMANENTLY, and the guest's next real frame
   * finds a handshake further along than it should be. Measured in Super
   * Metroid with run-ahead: the SPC had executed 73% more cycles after 232
   * frames, and the game's sound-effect queue stepped a frame early on 21
   * frames in 1,200. Not running it is both the correct answer and the
   * cheaper one -- the audio from those frames was discarded regardless. */
  if (!g_rtl_speculative_frame)
    rtl_sync_apu_frame_boundary();
  recomp_dspout_capture();    /* include the completed frame's APU boundary */

#if SNESRECOMP_ENABLE_MODS
  /* Not on a speculative frame: the player never sees it, so a mod counting
   * frames must not count it. See RtlSetSpeculativeFrame in common_rtl.h. */
  if (!g_rtl_speculative_frame)
    snes_mod_runtime_frame_tick_c();
#endif

#ifdef SNES_COSIM
  /* Frame-keyed checkpoint: snapshot full state + park for the coordinator. */
  cosim_frame();
#endif

  /* Axis-2 soak instrumentation: env-gated FPS heartbeat to stderr. Counts
   * frames completed per wall-clock second (the frame loop caps at ~60 fps, so
   * ~60 = full speed; a sustained dip = slowdown). When off, only the cached
   * branch remains; no clock or output work runs. Enable by setting
   * SNESRECOMP_FPS. */
  if (rtl_fps_heartbeat_enabled()) {
    static long s_last_sec = 0;
    static int  s_frames = 0;
    long now = (long)time(NULL);
    s_frames++;
    if (s_last_sec == 0) {
      s_last_sec = now;
    } else if (now != s_last_sec) {
      fprintf(stderr, "[fps] %d fps (frame=%d)\n", s_frames, snes_frame_counter);
      s_frames = 0;
      s_last_sec = now;
    }
  }

#ifdef SNESRECOMP_NET_ROLLBACK
  /* Offline rollback self-check. No-op unless SNESRECOMP_RB_PROBE is set;
   * see snes_rb_probe.c for why the runner needs one at all. */
  snes_rb_probe_after_frame(inputs);
#endif

  if (g_rtl_game_info->frame_end) g_rtl_game_info->frame_end();
  return false;
}

/* MSU-1 chunk: an optional trailer at the very end of a user save state,
 *   [msu1 image][u32 image size][u32 'MSUT']
 * after the game's own chunk. At the end, so every offset the guest layout and
 * title chunks rely on is unchanged, and a v15 state without it loads as
 * before. Written only when MSU-1 is on and only to save files (never rewind,
 * rollback, netplay or replay blobs, which must stay deterministic). */
#define RTL_MSU1_TRAILER_MAGIC 0x5455534du /* 'MSUT' */
#define RTL_MSU1_TRAILER_MAX 4096u

static void rtl_write_msu1_trailer(SaveLoadInfo *sli) {
  if (!msu1_enabled()) return;
  uint8 image[MSU1_STATE_SIZE];
  uint32 size = MSU1_STATE_SIZE, magic = RTL_MSU1_TRAILER_MAGIC;
  msu1_save_state(image);
  sli->func(sli, image, sizeof image);
  sli->func(sli, &size, sizeof size);
  sli->func(sli, &magic, sizeof magic);
}

/* Detach a trailer from the end of `*size`; returns its image or NULL. */
static const uint8 *rtl_split_msu1_trailer(const void *data, size_t *size, size_t *image_size) {
  const uint8 *bytes = (const uint8 *)data;
  uint32 magic, n;
  if (*size < sizeof(uint32) * 4) return NULL;
  memcpy(&magic, bytes + *size - 4, 4);
  memcpy(&n, bytes + *size - 8, 4);
  if (magic != RTL_MSU1_TRAILER_MAGIC || n == 0 || n > RTL_MSU1_TRAILER_MAX ||
      n > *size - 8 - sizeof(uint32) * 2)
    return NULL;
  *size -= (size_t)n + 8;
  *image_size = n;
  return bytes + *size;
}

static size_t rtl_save_snapshot_memory(void *data, size_t capacity, bool with_msu1,
                                       bool local);

bool RtlSaveSnapshot(const char *filename) {
  if (g_rtl_game_info && g_rtl_game_info->snapshot_allowed &&
      !g_rtl_game_info->snapshot_allowed()) return false;
  /* Into memory first (counted, as game extensions may hold a runtime-sized
   * actor roster), then onto the disk in one step: a failed or interrupted
   * write leaves the slot's old state whole. */
  const size_t capacity = rtl_save_snapshot_memory(NULL, 0, true, false);
  void *bytes = capacity ? malloc(capacity) : NULL;
  const size_t size = bytes ? rtl_save_snapshot_memory(bytes, capacity, true, false) : 0;
  const bool ok = size && recomp_atomic_file_store(filename, bytes, size);
  if (!ok) printf("Save write error: %s\n", filename);
  free(bytes);
  return ok;
}

static bool rtl_load_snapshot_memory(const void *data, size_t size, bool user_file,
                                     bool local);

bool RtlLoadSnapshot(const char *filename) {
  if (g_rtl_game_info && g_rtl_game_info->snapshot_allowed &&
      !g_rtl_game_info->snapshot_allowed()) return false;
  FILE *f = fopen(filename, "rb");
  if (!f) return false;
  if (fseek(f, 0, SEEK_END)) { fclose(f); return false; }
  long end = ftell(f);
  if (end <= 0 || (uint64_t)end > RTL_SAV_MAX_SIZE || fseek(f, 0, SEEK_SET)) {
    fclose(f); return false;
  }
  void *bytes = malloc((size_t)end);
  if (!bytes) { fclose(f); return false; }
  bool ok = fread(bytes, 1, (size_t)end, f) == (size_t)end;
  if (fclose(f)) ok = false;
  if (ok) ok = rtl_load_snapshot_memory(bytes, (size_t)end, true, false);
  free(bytes);
  return ok;
}

size_t RtlSnapshotGuestLayout(uint32 *version_out, size_t *wram_offset_out) {
  size_t offset = SIZE_MAX;
  MemorySli count = {{&memory_sli_func}, NULL, 0, sizeof(uint32)*2, true, false};
  count.locate = g_snes->ram;
  count.locate_size = 0x20000;
  count.locate_offset = &offset;
  RtlApuLock();
  uint32 previous = snes_saveload_get_version();
  /* snes_saveload normalizes the emulator-only E mirror even when counting.
   * Preserve it: a preflight query must not change the running machine. */
  bool e = g_snes->cpu->e;
  snes_saveload_set_version(RTL_SAV_VERSION);
  snes_saveload(g_snes, &count.base);
  snes_saveload_set_version(previous);
  g_snes->cpu->e = e;
  RtlApuUnlock();
  if (version_out) *version_out = RTL_SAV_VERSION;
  if (wram_offset_out) *wram_offset_out = offset;
  return count.error || offset == SIZE_MAX ? 0 : count.position;
}

size_t RtlSnapshotGuestSize(uint32 *version_out) {
  return RtlSnapshotGuestLayout(version_out, NULL);
}

size_t RtlSaveSnapshotToMemory(void *data, size_t capacity) {
  return rtl_save_snapshot_memory(data, capacity, false, false);
}

/* For a blob that never leaves the process: the guard envelope without its
 * CRC, loadable only by RtlLoadSessionSnapshotFromMemory. */
size_t RtlSaveSessionSnapshotToMemory(void *data, size_t capacity) {
  return rtl_save_snapshot_memory(data, capacity, false, true);
}

static size_t rtl_save_snapshot_memory(void *data, size_t capacity, bool with_msu1,
                                       bool local) {
  if (g_rtl_game_info && g_rtl_game_info->snapshot_allowed &&
      !g_rtl_game_info->snapshot_allowed()) return 0;
  const char *guard=g_rtl_game_info && g_rtl_game_info->snapshot_guard_identity
      ? g_rtl_game_info->snapshot_guard_identity() : NULL;
  size_t prefix=guard?SNES_SNAPSHOT_GUARD_PREFIX:0;
  if (guard && !snes_snapshot_guard_identity_valid(guard)) return 0;
  if (data && capacity<prefix) return 0;
  MemorySli memory = {
    { &memory_sli_func }, (uint8 *)data, capacity, prefix, true, false
  };
  uint32 hdr[2] = { RTL_SAV_MAGIC, RTL_SAV_VERSION };
  memory_sli_func(&memory.base, hdr, sizeof hdr);
  RtlApuLock();
  snes_saveload_set_version(RTL_SAV_VERSION);
  snes_saveload(g_snes, &memory.base);
  if (g_rtl_game_info && g_rtl_game_info->state_save_extra)
    g_rtl_game_info->state_save_extra(&memory.base);
  if (with_msu1) rtl_write_msu1_trailer(&memory.base);
  RtlApuUnlock();
  if (memory.error) return 0;
  if (!guard) return memory.position;
  return local ? snes_snapshot_guard_finish_local(data,capacity,memory.position-prefix,guard)
               : snes_snapshot_guard_finish(data,capacity,memory.position-prefix,guard);
}

static bool s_rollback_load;
bool RtlIsRollbackLoad(void) {return s_rollback_load;}
void (*g_rtl_state_restored_observer)(bool from_file);
static bool s_own_snapshot_load;
/* Set while a rollback load restores: it notifies the observer
 * itself, once the game's execution state is back too. */
static bool s_restore_observer_deferred;
static bool s_rollback_save;
bool RtlIsRollbackSave(void) {return s_rollback_save;}

bool RtlLoadSnapshotFromMemory(const void *data, size_t size) {
  return rtl_load_snapshot_memory(data, size, false, false);
}

/* A snapshot this session made (rewind): the restore observer is told the
 * state is not foreign (s_own_snapshot_load), and the CRC-less envelope of
 * RtlSaveSessionSnapshotToMemory is accepted. */
bool RtlLoadSessionSnapshotFromMemory(const void *data, size_t size) {
  s_own_snapshot_load = true;
  bool ok = rtl_load_snapshot_memory(data, size, false, true);
  s_own_snapshot_load = false;
  return ok;
}

static bool rtl_load_snapshot_memory(const void *data, size_t size, bool user_file,
                                     bool local) {
  if (!data || size > RTL_SAV_MAX_SIZE) return false;
  if (g_rtl_game_info && g_rtl_game_info->snapshot_allowed &&
      !g_rtl_game_info->snapshot_allowed()) return false;
  const char *guard=g_rtl_game_info && g_rtl_game_info->snapshot_guard_identity
      ? g_rtl_game_info->snapshot_guard_identity() : NULL;
  if (local ? !snes_snapshot_guard_open_local(data,size,guard,&data,&size)
            : !snes_snapshot_guard_open(data,size,guard,&data,&size)) return false;
  if (!data || size < sizeof(uint32) * 2) return false;
  uint32 hdr[2];
  memcpy(hdr, data, sizeof hdr);
  if (hdr[0] != RTL_SAV_MAGIC || hdr[1] < RTL_SAV_VERSION_MIN ||
      hdr[1] > RTL_SAV_VERSION ||
      (g_rtl_game_info && hdr[1] < g_rtl_game_info->minimum_state_version))
    return false;
  /* Drop an MSU-1 trailer before anything measures the payload. */
  size_t msu1_size = 0;
  const uint8 *msu1_image = rtl_split_msu1_trailer(data, &size, &msu1_size);
  if (msu1_image && !msu1_state_valid(msu1_image, msu1_size)) return false;

  /* Keep the title preflight outside the APU lock: existing hooks use the
   * public guest-layout query, which acquires that lock itself. */
  if (g_rtl_game_info && g_rtl_game_info->snapshot_preflight &&
      !g_rtl_game_info->snapshot_preflight(data, size)) return false;
  RtlApuLock();
  uint32 previous_version = snes_saveload_get_version();
  bool valid = snapshot_check_guest(data, size, hdr[1]);
  snes_saveload_set_version(previous_version);
  if (!valid) { RtlApuUnlock(); return false; }
  /* A rollback replaces guest DSP state while the output queue remains on
   * the live host timeline. Preserve it under this same lock: lifting it
   * out around the whole loader lets the consumer advance between copies,
   * or observe the snapshot's temporary/blanked queue. */
  DspOutputRing live_audio;
  if (s_rollback_load) dsp_output_ring_save(g_snes->apu->dsp, &live_audio);
  MemorySli memory = {
    { &memory_sli_func, &memory_sli_peek }, (uint8 *)data, size, sizeof hdr, false, false
  };
  snes_saveload_set_version(hdr[1]);
  snes_saveload(g_snes, &memory.base);
  /* Match file load: only consume a game chunk when trailing bytes remain.
   * Always calling state_load_extra at EOF zero-fills the chunk (short-read
   * sets error on MemorySli, but games that memset-then-read still see
   * magic 0 and cold-boot into a hybrid WRAM/RESET state). */
  if (hdr[1] >= 5 && g_rtl_game_info && g_rtl_game_info->state_load_extra &&
      memory.position < size && !memory.error)
    g_rtl_game_info->state_load_extra(&memory.base, hdr[1]);
  if (s_rollback_load)
    dsp_output_ring_restore(g_snes->apu->dsp, &live_audio);
  else if (!memory.error)
    rtl_reset_audio_delivery();
  RtlApuUnlock();
  if (memory.error) return false;
  if (g_snes && g_snes->cart) {
    cx4_state_restored(g_snes->cart->cx4);
    superfx_state_restored(g_snes->cart->superfx);
  }
  snes_rebase_master_clock(g_snes, g_cpu.master_cycles);
  if (user_file && !s_rollback_load) {
    if (msu1_image) {
      if (!msu1_load_state(msu1_image, msu1_size)) msu1_state_absent();
    } else {
      msu1_state_absent();
    }
  }
  if(!s_rollback_load) snes_mod_audio_stop_all();
  PpuResetWidescreenOamHistory(g_snes->ppu);
  /* Every load, rollback corrections included (RtlStateGeneration ignores
   * rollback): the diagnostics recorder checkpoints the restored machine. */
  SnesReplaySessionStateLoaded();
  if (g_rtl_game_info && g_rtl_game_info->on_state_loaded)
    g_rtl_game_info->on_state_loaded(hdr[1]);
  ++s_state_generation;
  /* Last: the game's own restore (on_state_loaded) may copy saved host state
   * back, and the observer must see the machine exactly as it will resume. */
  if (!s_restore_observer_deferred && g_rtl_state_restored_observer)
    g_rtl_state_restored_observer(!s_own_snapshot_load && !s_rollback_load);
  return true;
}

/* ── Rollback snapshots ──────────────────────────────────────────────────
 * See common_rtl.h for why the guest blob alone is not a rollback snapshot.
 */

#define RTL_RB_RESIDUE_MAGIC 0x53524252u /* 'RBRS' */
#define RTL_RB_RESIDUE_VERSION 12u

typedef struct RtlRollbackResidue {
  uint32 magic;
  uint32 version;
  CpuState cpu;              /* ram pointer is preserved, not restored */
  ApuPortSched apu_port;
  uint64_t beam_master_last;
  uint64_t apu_pace_cycles_estimate;
  uint64_t apu_last_sync_cycles;
  uint64_t apu_last_sync_master;
  uint64_t apu_frame_start_master;
  uint64_t main_cpu_cycles_estimate;
  int      frame_counter;
  uint8    apu_frame_time_valid;
  uint8    pad[3];
  /* v2: the interpreter bridge's cross-frame execution state. See
   * interp_bridge.h — without it a replayed frame burns a different number of
   * master cycles than the frame it replaces. */
  uint8    interp[1024];   /* sized against interp_bridge_rb_state_size() */
  /* v3: guest hardware state that lives in host globals rather than in the
   * Snes struct, so snes_saveload never carried it.
   *   memsel        $420D FastROM select. bridge_region_speed charges 6 vs 8
   *                 master clocks per bus access in banks $80-FF off this one
   *                 bit, so a rewind that left it on the discarded timeline
   *                 re-ran the identical code for a different number of
   *                 cycles — which is exactly the observed divergence: hPos,
   *                 apuCatchupCycles and autoJoyTimer move while guest memory
   *                 stays byte-identical.
   *   last_hdmaen   $420C shadow the raster journal reads.
   *   interp_apu_driving  suppresses the per-touch APU catch-up.
   * cosim_state.c already hashes g_memsel as guest state; the rollback path
   * simply never did. */
  uint8    memsel;
  uint8    last_hdmaen;
  uint8    interp_apu_driving;
  uint8    pad_v3;
  /* v4: the DRAM refresh tax's carry. See snes_refresh_state_get. */
  uint64_t refresh_phase;
  uint64_t refresh_charged_upto;
  /* v5: Dma.hdmaPendingInit -- the set of channels the CPU switched on this
   * frame that still owe their one-slot HDMA table initialization.
   *
   * It sits outside dma_saveload's range on purpose (see dma.h), which is
   * correct for a savestate and wrong for a rollback: a rollback snapshot is
   * taken BETWEEN the CPU half of a frame (RtlRunFrame) and the render half
   * that runs dma_doHdma (draw_ppu_frame), so the mask is live across exactly
   * the boundary run-ahead rewinds over. Left out, run-ahead's speculative
   * frame consumed the pending bits, the restore did not put them back, and
   * the real frame's dma_doHdma then skipped the table init for every channel
   * the CPU had just enabled -- wrong tableAdr/repCount/doTransfer for the
   * rest of the frame, i.e. a corrupted raster split. Measured on Gundam
   * Wing's pre-fight screen, the one dma_doHdma's own comment cites. */
  uint8    hdma_pending_init;
  uint8    pad_v5[7];
  /* v6: the PPU's within-frame state -- the OAM write port (oamAdr,
   * oamInHigh, oamSecondWrite, oamBuffer) and the widescreen OBJ motion
   * classifier. Same shape of bug as hdma_pending_init above and found the
   * same way: ppu_saveload's window stops at cgwsel, which is right for a
   * frame-boundary savestate (ppu_handleVblank reloads the OAM port from
   * oamaddl/oamaddh) and wrong for a mid-frame rollback. See ppu.h. */
  PpuRollbackResidue ppu_rb;
  /* v7: the APU guest-time clock. With extended frame timing (the desktop
   * runner) rtl_apu_guest_cycle reads it instead of snes_frame_counter, and
   * the port scheduler's anchors in apu_port above are expressed in its
   * units. Left out, a rewind put the anchors back but not the clock, so
   * every replayed frame added a frame of guest time: the SPC then ran
   * further on whichever peer had rolled back more. Measured on MMX netplay
   * with forced mispredicts: identical port schedules, SPC clock three frames
   * (51,264 cycles) apart at the first APU-partition fork. */
  RtlApuFrameClock apu_frame_clock;
  /* v8 extends ppu_rb with all hardware port/latch state. v9 adds the PPU open-bus latches. */
  /* v12: where the SPC's cycle count sits on the master clock. Left out, a
   * state kept the cycle count but not its anchor: loaded while another
   * anchor was in use, the SPC could run ahead by up to four seconds. */
  int64_t apu_spc_offset;
} RtlRollbackResidue;

/* The guest blob a rollback save writes for the registered game, measured by
 * a counting save (no buffer) and kept until the game or machine changes.
 * The 1 MiB allowance below covers the machine and a small state_save_extra
 * chunk, but a title's chunk can be far larger: the beam-frame driver saves
 * its raster state there (~180 KiB), which put every title on that driver,
 * every scaffolded port included, past the allowance -- each rollback save
 * returned 0, so netplay rollback had no snapshots and run-ahead disabled
 * itself. The guest blob's size is fixed for a game and its cartridge; what
 * grows (the execution chunk, a dynamic world's extra) has its own bound
 * below. Counted the way the save runs (as a rollback save, guard envelope
 * included), and only once: a count runs every save-side hook, and netplay
 * asks for the bound on every tick. A count that fails is not kept. */
static const RtlGameInfo *s_rb_measured_game;
static const Snes *s_rb_measured_snes;
static size_t s_rb_measured_guest;
static size_t rtl_rollback_guest_measured(void) {
  if (!g_snes) return 0;
  if (s_rb_measured_guest && s_rb_measured_game == g_rtl_game_info &&
      s_rb_measured_snes == g_snes)
    return s_rb_measured_guest;
  const bool previous_rollback_save = s_rollback_save;
  s_rollback_save = true;
  const size_t guest = RtlSaveSnapshotToMemory(NULL, 0);
  s_rollback_save = previous_rollback_save;
  if (guest) {
    s_rb_measured_game = g_rtl_game_info;
    s_rb_measured_snes = g_snes;
    s_rb_measured_guest = guest;
  }
  return guest;
}

size_t RtlRollbackSnapshotBound(void) {
  /* Guest blob upper bound + residue. The guest blob is WRAM (128 KiB) +
   * APU RAM (64 KiB) + DSP (incl. the 32 KiB output ring) + PPU VRAM/CGRAM/OAM
   * (~64 KiB) + cart SRAM and coprocessor RAM; 1 MiB clears all of it with
   * room for a small state_save_extra chunk, and a game whose blob measures
   * larger gets its measured size instead. A game that also puts its
   * execution position in (a fiber's live stack) adds its own bound, which
   * grows and shrinks with the guest's call depth. */
  size_t exec = 0;
  if (g_rtl_game_info && g_rtl_game_info->exec_state_bound)
    exec = g_rtl_game_info->exec_state_bound();
  size_t extra=s_state_extra_bound?s_state_extra_bound():0;
  size_t guest=rtl_rollback_guest_measured();
  if(guest<(1u << 20))guest=1u << 20;
  if(guest>SIZE_MAX-sizeof(uint32)-sizeof(RtlRollbackResidue))return SIZE_MAX;
  size_t base=guest+sizeof(uint32)+sizeof(RtlRollbackResidue);
  if(exec>SIZE_MAX-base||extra>SIZE_MAX-base-exec)return SIZE_MAX;
  return base+exec+extra;
}

/* ── resync hooks ─────────────────────────────────────────────────────────
 * Each group of host state that a rollback restore must put back is owned by
 * a named pair, in the file that owns the state. psxrecomp does the same with
 * its *_resync_after_restore() family; the point is that a subsystem author
 * has an obvious place to look, and the roll-call below reads as a list of
 * subsystems rather than a pile of field assignments. */

/* APU pacing: how much guest time the SPC has been credited. Host accounting,
 * so snes_saveload never carried it, but the guest polls APU ports and
 * branches on what it reads. */
static void rtl_apu_pace_resync_get(uint64_t *pace, uint64_t *last_sync,
                                    uint64_t *last_master, uint64_t *frame_start,
                                    uint64_t *main_cycles, uint8 *time_valid) {
  *pace = g_apu_pace_cycles_estimate;
  *last_sync = g_apu_last_sync_cycles;
  *last_master = g_apu_last_sync_master;
  *frame_start = g_apu_frame_start_master;
  *main_cycles = g_main_cpu_cycles_estimate;
  *time_valid = g_apu_frame_time_valid ? 1u : 0u;
}

static void rtl_apu_pace_resync_set(uint64_t pace, uint64_t last_sync,
                                    uint64_t last_master, uint64_t frame_start,
                                    uint64_t main_cycles, uint8 time_valid) {
  g_apu_pace_cycles_estimate = pace;
  g_apu_last_sync_cycles = last_sync;
  g_apu_last_sync_master = last_master;
  g_apu_frame_start_master = frame_start;
  g_main_cpu_cycles_estimate = main_cycles;
  g_apu_frame_time_valid = time_valid != 0;
}

/* MMIO shadows: guest hardware state that happens to live in host globals
 * rather than in the Snes struct, which is exactly why snes_saveload missed
 * it. g_memsel ($420D FastROM) decides 6 vs 8 master clocks per bus access in
 * banks $80-FF, so losing it re-runs identical code for a different number of
 * cycles. cosim_state.c already hashes it as guest state. */
static void rtl_mmio_shadow_resync_get(uint8 *memsel, uint8 *hdmaen,
                                       uint8 *apu_driving) {
  *memsel = g_memsel;
  *hdmaen = g_snesrecomp_last_hdmaen;
  *apu_driving = (uint8)(g_interp_apu_driving ? 1 : 0);
}

static void rtl_mmio_shadow_resync_set(uint8 memsel, uint8 hdmaen,
                                       uint8 apu_driving) {
  g_memsel = memsel;
  g_snesrecomp_last_hdmaen = hdmaen;
  g_interp_apu_driving = apu_driving ? 1 : 0;
}

/*
 * THE CONTRACT. Everything a replayed frame reads must be restored here, or
 * the replay burns different cycles than the frame it replaces and the peers
 * fork. Guest memory is NOT the boundary: the defect that cost the most in
 * this port was s_refresh_phase, a sub-scanline remainder in the DRAM refresh
 * tax, with WRAM byte-identical throughout.
 *
 * Adding host state to the frame path? Add it to a resync pair above (or to
 * the owning subsystem's header, as interp_bridge and common_cpu_infra do),
 * then to BOTH functions below, then bump RTL_RB_RESIDUE_VERSION. The
 * _Static_assert on sizeof exists to stop that being silent.
 *
 * The check is mechanical, not a code review: SNESRECOMP_RB_PROBE=25:3 runs
 * save/replay/restore/replay in one process and reports the first divergence,
 * and SNESRECOMP_RB_PROBE_STATICS=1 names the carrier by address when it
 * finds one. Run it after touching anything in the frame path.
 */
static void rtl_rb_residue_capture(RtlRollbackResidue *r) {
  memset(r, 0, sizeof(*r));
  r->magic = RTL_RB_RESIDUE_MAGIC;
  r->version = RTL_RB_RESIDUE_VERSION;
  r->cpu = g_cpu;
  apu_port_sched_save(g_snes->apu, &r->apu_port);
  r->beam_master_last = g_snes->beamMasterLast;
  r->frame_counter = snes_frame_counter;
  rtl_apu_pace_resync_get(&r->apu_pace_cycles_estimate,
                          &r->apu_last_sync_cycles, &r->apu_last_sync_master,
                          &r->apu_frame_start_master,
                          &r->main_cpu_cycles_estimate,
                          &r->apu_frame_time_valid);
  rtl_mmio_shadow_resync_get(&r->memsel, &r->last_hdmaen,
                             &r->interp_apu_driving);
  snes_refresh_state_get(&r->refresh_phase, &r->refresh_charged_upto);
  assert(interp_bridge_rb_state_size() <= sizeof(r->interp));
  interp_bridge_rb_state_save(r->interp);
  r->hdma_pending_init = dma_hdma_pending_init_get(g_snes->dma);
  ppu_rb_residue_get(g_snes->ppu, &r->ppu_rb);
  r->apu_frame_clock = g_apu_frame_clock;
  r->apu_spc_offset = s_apu_spc_offset;
}

static void rtl_rb_residue_apply(const RtlRollbackResidue *r) {
  InterpExecutionObserveCpu();
  uint8 *ram_ptr = g_cpu.ram;
  g_cpu = r->cpu;
  InterpExecutionRebaseCpu();
  g_cpu.ram = ram_ptr; /* host pointer, not simulation state */
  apu_port_sched_restore(g_snes->apu, &r->apu_port);
  g_snes->beamMasterLast = r->beam_master_last;
  snes_frame_counter = r->frame_counter;
  rtl_apu_pace_resync_set(r->apu_pace_cycles_estimate, r->apu_last_sync_cycles,
                          r->apu_last_sync_master, r->apu_frame_start_master,
                          r->main_cpu_cycles_estimate, r->apu_frame_time_valid);
  rtl_mmio_shadow_resync_set(r->memsel, r->last_hdmaen,
                             r->interp_apu_driving);
  snes_refresh_state_set(r->refresh_phase, r->refresh_charged_upto);
  interp_bridge_rb_state_load(r->interp);
  dma_hdma_pending_init_set(g_snes->dma, r->hdma_pending_init);
  ppu_rb_residue_set(g_snes->ppu, &r->ppu_rb);
  g_apu_frame_clock = r->apu_frame_clock;
  s_apu_spc_offset = r->apu_spc_offset;
}

static RtlRollbackResidue s_loaded_execution;

bool RtlGuestScopeRun(RtlGuestScopeCallback callback, void *context,
                      uint32_t budget) {
  /* Count/save core devices directly. Calling the public save/load API here
   * would serialize the world recursively, reset host audio, and invalidate
   * presentation caches on every neighboring-area tick. */
  if (!callback || !budget || !g_snes || !s_guest_main_thread || s_guest_scope_active ||
      g_recomp_stack_top || cpu_interrupt_context_active() ||
      !interp_bridge_guest_scope_idle()) return false;
  MemorySli memory = {{&memory_sli_func}, NULL, 0, 0, true, false};
  RtlApuLock();
  uint32_t old_version = snes_saveload_get_version();
  snes_saveload_set_version(RTL_SAV_VERSION);
  snes_saveload(g_snes, &memory.base);
  size_t bytes = memory.position;
  uint8_t *saved = malloc(bytes);
  Ppu *ppu = malloc(sizeof(*ppu));
  if (!saved || !ppu || memory.error) {
    free(saved); free(ppu);
    snes_saveload_set_version(old_version);
    RtlApuUnlock(); return false;
  }
  memory.data = saved; memory.capacity = bytes; memory.position = 0;
  snes_saveload(g_snes, &memory.base);
  RtlRollbackResidue residue;
  rtl_rb_residue_capture(&residue);
  Snes snes = *g_snes;
  Dma dma = *g_snes->dma;
  *ppu = *g_ppu;
  const bool speculative = g_rtl_speculative_frame;
  CpuTailcallContextSave tailcall;
  cpu_tailcall_context_save(&tailcall);
  extern const char *g_last_recomp_func;
  const char *last_function = g_last_recomp_func;
  volatile bool ok = false;
  if (!memory.error) {
    s_guest_scope_active = true;
    ppu_setGuestScope(true);
    s_guest_scope_budget = budget;
    g_rtl_speculative_frame = true;
    if (!setjmp(s_guest_scope_jump)) ok = callback(context);
    s_guest_scope_active = false;
    ppu_setGuestScope(false);
    interp_bridge_guest_scope_unwind();
    cpu_guest_scope_unwind();
    g_last_recomp_func = last_function;
    cpu_tailcall_context_restore(&tailcall);
    g_rtl_speculative_frame = speculative;
    memory.position = 0; memory.is_save = false; memory.error = false;
    snes_saveload(g_snes, &memory.base);
    *g_snes = snes;
    *g_snes->dma = dma;
    *g_ppu = *ppu;
    rtl_rb_residue_apply(&residue);
    if (!memory.error && g_snes && g_snes->cart) {
      cx4_state_restored(g_snes->cart->cx4);
      superfx_state_restored(g_snes->cart->superfx);
    }
    if (memory.error) ok = false;
  }
  snes_saveload_set_version(old_version);
  free(ppu); free(saved);
  RtlApuUnlock();
  return ok;
}
/* SNESRECOMP_ORACLE (snes/aot_oracle.c): keep the whole machine around a
 * speculative interpreted re-run of one compiled call, from INSIDE a guest
 * call -- where RtlGuestScopeRun refuses. The same parts as the scope: the
 * device serializer, the Snes/DMA/PPU structs, the rollback residue (g_cpu,
 * clocks, bridge pacing) and the tail-call context. The re-run's PPU writes
 * stay out of the raster journal and host side effects stay speculative. */
typedef struct RtlOracleState {
  uint8_t *saved;
  size_t bytes;
  uint32_t old_version;
  RtlRollbackResidue residue;
  Snes snes;
  Dma dma;
  Ppu ppu;
  CpuTailcallContextSave tailcall;
  const char *last_function;
  bool speculative;
} RtlOracleState;

void *RtlOracleSave(void) {
  if (!g_snes) return NULL;
  RtlOracleState *s = malloc(sizeof(*s));
  if (!s) return NULL;
  MemorySli memory = {{&memory_sli_func}, NULL, 0, 0, true, false};
  RtlApuLock();
  s->old_version = snes_saveload_get_version();
  snes_saveload_set_version(RTL_SAV_VERSION);
  snes_saveload(g_snes, &memory.base);
  s->bytes = memory.position;
  s->saved = malloc(s->bytes);
  if (!s->saved || memory.error) {
    snes_saveload_set_version(s->old_version);
    RtlApuUnlock();
    free(s->saved); free(s);
    return NULL;
  }
  memory.data = s->saved; memory.capacity = s->bytes; memory.position = 0;
  snes_saveload(g_snes, &memory.base);
  snes_saveload_set_version(s->old_version);
  rtl_rb_residue_capture(&s->residue);
  s->snes = *g_snes;
  s->dma = *g_snes->dma;
  s->ppu = *g_ppu;
  cpu_tailcall_context_save(&s->tailcall);
  extern const char *g_last_recomp_func;
  s->last_function = g_last_recomp_func;
  s->speculative = g_rtl_speculative_frame;
  RtlApuUnlock();
  if (memory.error) { free(s->saved); free(s); return NULL; }
  return s;
}

void RtlOracleLoad(const void *state) {
  const RtlOracleState *s = state;
  if (!s) return;
  RtlApuLock();
  extern const char *g_last_recomp_func;
  g_last_recomp_func = s->last_function;
  cpu_tailcall_context_restore(&s->tailcall);
  MemorySli memory = {{&memory_sli_func}, s->saved, s->bytes, 0, false, false};
  uint32_t version = snes_saveload_get_version();
  snes_saveload_set_version(RTL_SAV_VERSION);
  snes_saveload(g_snes, &memory.base);
  snes_saveload_set_version(version);
  *g_snes = s->snes;
  *g_snes->dma = s->dma;
  *g_ppu = s->ppu;
  rtl_rb_residue_apply(&s->residue);
  RtlApuUnlock();
}

/* 0 when two kept machines serialize alike, else 1 + the first differing
 * byte offset of the serialized devices (CPU registers, WRAM, PPU, APU, DMA,
 * cartridge). The out-of-band clocks and host structs are not compared. */
size_t RtlOracleDiff(const void *a, const void *b) {
  const RtlOracleState *x = a, *y = b;
  if (!x || !y) return 0;
  /* The S-DSP output ring (sampleBuffer..sampleRead, the end of Dsp) is host
   * audio: the audio thread drains it on its own schedule, so it is skipped.
   * It sits after the CPU block and the APU's leading fields. */
  static size_t ring_lo = 1, ring_hi = 0;
  if (ring_lo > ring_hi && g_snes) {
    MemorySli count = {{&memory_sli_func}, NULL, 0, 0, true, false};
    cpu_saveload(g_snes->cpu, &count.base);
    const size_t dsp_at = count.position + (offsetof(Apu, pad) + 6 - offsetof(Apu, ram)) +
                          sizeof(g_snes->apu->timerAhead) + sizeof(g_snes->apu->dspAhead);
    ring_lo = dsp_at + offsetof(Dsp, sampleBuffer) - offsetof(Dsp, ram);
    ring_hi = dsp_at + sizeof(Dsp) - offsetof(Dsp, ram);
  }
  size_t n = x->bytes < y->bytes ? x->bytes : y->bytes;
  for (size_t i = 0; i < n; i++) {
    if (i >= ring_lo && i < ring_hi) { i = ring_hi - 1; continue; }
    if (x->saved[i] != y->saved[i]) return i + 1;
  }
  return x->bytes != y->bytes ? n + 1 : 0;
}

void RtlOracleFree(void *state) {
  RtlOracleState *s = state;
  if (!s) return;
  free(s->saved);
  free(s);
}

/* While on, guest work is speculative: PPU writes stay out of the raster
 * journal and host side effects that honor RtlSpeculativeFrame are off. */
void RtlOracleSpeculative(bool on) {
  static bool saved;
  if (on) { saved = g_rtl_speculative_frame; g_rtl_speculative_frame = true; }
  else g_rtl_speculative_frame = saved;
  ppu_setGuestScope(on);
}

static bool s_loaded_execution_valid;

size_t RtlExecutionStateSize(void) {
  return sizeof(uint32) + sizeof(RtlRollbackResidue) +
      (g_snes->cart->cx4 ? sizeof(uint64_t) : 0) +
      (g_snes->cart->dsp1 ? sizeof(uint64_t) : 0);
}

bool RtlExecutionStateValid(const void *data, size_t size) {
  if (!data || size != RtlExecutionStateSize()) return false;
  uint32 stored_size;
  memcpy(&stored_size, data, sizeof stored_size);
  if (stored_size != sizeof(RtlRollbackResidue)) return false;
  RtlRollbackResidue r;
  memcpy(&r, (const uint8 *)data + sizeof stored_size, sizeof r);
  /* Check the bool representation through bytes before reading that member. */
  const uint8 *raw = (const uint8 *)&r.apu_port;
  if (raw[offsetof(ApuPortSched, timeValid)] > 1 ||
      r.magic != RTL_RB_RESIDUE_MAGIC || r.version != RTL_RB_RESIDUE_VERSION ||
      r.cpu.ram != NULL || r.cpu.m_flag > 1 || r.cpu.x_flag > 1 ||
      r.cpu.emulation > 1 || r.cpu._flag_N > 1 || r.cpu._flag_V > 1 ||
      r.cpu._flag_Z > 1 || r.cpu._flag_C > 1 || r.cpu._flag_I > 1 ||
      r.cpu._flag_D > 1 || (r.cpu.host_return_valid != 0 &&
      r.cpu.host_return_valid != 2 && r.cpu.host_return_valid != 3) ||
      r.apu_port.qTail - r.apu_port.qHead > APU_PORT_QUEUE_LEN ||
      r.apu_frame_time_valid > 1 || r.memsel > 1 || r.interp_apu_driving > 1 ||
      r.ppu_rb.oamInHigh > 1 || r.ppu_rb.oamSecondWrite > 1 ||
      r.ppu_rb.vramIncrementOnHigh > 1 || r.ppu_rb.vramRemapMode > 3 ||
      (r.ppu_rb.vramIncrement != 1 && r.ppu_rb.vramIncrement != 32 &&
       r.ppu_rb.vramIncrement != 128) || r.ppu_rb.cgramSecondWrite > 1 ||
      r.ppu_rb.hCountSecond > 1 || r.ppu_rb.vCountSecond > 1 ||
      r.ppu_rb.countersLatched > 1 || r.ppu_rb.timeOver > 1 ||
      r.ppu_rb.rangeOver > 1 || r.ppu_rb.evenFrame > 1 ||
      r.ppu_rb.frameOverscan > 1 || r.ppu_rb.frameInterlace > 1) return false;
  return interp_bridge_rb_state_valid(r.interp, interp_bridge_rb_state_size());
}

void RtlSaveExecutionState(SaveLoadInfo *sli) {
  RtlRollbackResidue r;
  rtl_rb_residue_capture(&r);
  r.cpu.ram = NULL; /* Never persist a process address. */
  uint32 size = sizeof(r);
  sli->func(sli, &size, sizeof(size));
  sli->func(sli, &r, sizeof(r));
  cx4_saveload_clock(g_snes->cart->cx4, sli);
  dsp1_saveload_clock(g_snes->cart->dsp1, sli);
}

bool RtlLoadExecutionState(SaveLoadInfo *sli) {
  uint32 size = 0;
  s_loaded_execution_valid = false;
  sli->func(sli, &size, sizeof(size));
  if (size != sizeof(s_loaded_execution)) return false;
  memset(&s_loaded_execution, 0, sizeof(s_loaded_execution));
  sli->func(sli, &s_loaded_execution, size);
  cx4_saveload_clock(g_snes->cart->cx4, sli);
  dsp1_saveload_clock(g_snes->cart->dsp1, sli);
  return s_loaded_execution_valid =
      s_loaded_execution.magic == RTL_RB_RESIDUE_MAGIC &&
      s_loaded_execution.version == RTL_RB_RESIDUE_VERSION;
}

void RtlApplyExecutionState(void) {
  if (s_loaded_execution_valid) rtl_rb_residue_apply(&s_loaded_execution);
  s_loaded_execution_valid = false;
}

/* Layout: [guest blob][game execution state][its length, u32][residue].
 * The residue stays last so the load can find it without a directory, and the
 * execution chunk carries its own length just before it for the same reason.
 * A game with no exec_state_save writes a zero length, which is what every
 * title that has no fiber to rewind does. `local` picks the guest blob's
 * envelope: the CRC-less one for a blob that never leaves the process. */
static size_t rtl_rollback_save(void *data, size_t capacity, bool local) {
  size_t guest, used;
  uint32 exec_len = 0;
  RtlRollbackResidue residue;

  if (!data || !g_snes)
    return 0;
  const bool previous_rollback_save=s_rollback_save;
  s_rollback_save=true;
  guest = local ? RtlSaveSessionSnapshotToMemory(data, capacity)
                : RtlSaveSnapshotToMemory(data, capacity);
  s_rollback_save=previous_rollback_save;
  if (guest == 0)
    return 0;
  used = guest;
  if (capacity < used + sizeof(exec_len) + sizeof(residue))
    return 0;

  if (g_rtl_game_info && g_rtl_game_info->exec_state_save) {
    size_t room = capacity - used - sizeof(exec_len) - sizeof(residue);
    size_t n = g_rtl_game_info->exec_state_save((uint8 *)data + used, room);
    if (n == 0)
      return 0;   /* the game could not put its position in; no snapshot */
    exec_len = (uint32)n;
    used += n;
  }
  memcpy((uint8 *)data + used, &exec_len, sizeof(exec_len));
  used += sizeof(exec_len);

  RtlApuLock();
  rtl_rb_residue_capture(&residue);
  RtlApuUnlock();
  memcpy((uint8 *)data + used, &residue, sizeof(residue));
  return used + sizeof(residue);
}

size_t RtlRollbackSaveToMemory(void *data, size_t capacity) {
  return rtl_rollback_save(data, capacity, false);
}

/* For a blob that never leaves the process (the netplay rollback ring): the
 * guest blob's envelope without its CRC, loadable only by
 * RtlRollbackLoadFromMemoryLocal. */
size_t RtlRollbackSaveToMemoryLocal(void *data, size_t capacity) {
  return rtl_rollback_save(data, capacity, true);
}

/* The S-DSP output ring is live audio-consumer state: the SDL audio thread
 * advances its read cursor, so two peers in the same guest state write it
 * differently (snes_state_digest leaves it out for the same reason). These
 * blank it while a snapshot is written, so equal states write equal bytes,
 * and put the live ring back afterwards. */
static DspOutputRing s_blank_ring_saved;
static void rtl_ring_blank_begin(void) {
  static const DspOutputRing blank;
  RtlApuLock();
  dsp_output_ring_save(g_snes->apu->dsp, &s_blank_ring_saved);
  dsp_output_ring_restore(g_snes->apu->dsp, &blank);
  RtlApuUnlock();
}
static void rtl_ring_blank_end(void) {
  RtlApuLock();
  dsp_output_ring_restore(g_snes->apu->dsp, &s_blank_ring_saved);
  RtlApuUnlock();
}

size_t RtlNetplaySnapshotToMemory(void *data, size_t capacity) {
  size_t n;
  if (!g_snes) return 0;
  rtl_ring_blank_begin();
  n = RtlRollbackSaveToMemory(data, capacity);
  rtl_ring_blank_end();
  return n;
}

size_t RtlNetplaySnapshotHashedBytes(size_t size) {
  return size > sizeof(RtlRollbackResidue) ? size - sizeof(RtlRollbackResidue) : 0;
}

bool RtlSaveSnapshotRingBlanked(const char *filename) {
  bool ok;
  if (!g_snes) return false;
  rtl_ring_blank_begin();
  ok = RtlSaveSnapshot(filename);
  rtl_ring_blank_end();
  return ok;
}

static bool rtl_rollback_load(const void *data, size_t size, bool local) {
  RtlRollbackResidue residue;
  size_t guest;
  uint32 exec_len = 0;
  bool ok;

  if (!data || !g_snes || size <= sizeof(residue) + sizeof(exec_len))
    return false;
  guest = size - sizeof(residue);
  memcpy(&residue, (const uint8 *)data + guest, sizeof(residue));
  if (residue.magic != RTL_RB_RESIDUE_MAGIC ||
      residue.version != RTL_RB_RESIDUE_VERSION)
    return false;
  guest -= sizeof(exec_len);
  memcpy(&exec_len, (const uint8 *)data + guest, sizeof(exec_len));
  if (exec_len > guest)
    return false;
  guest -= exec_len;

  /* A rollback is not a timeline jump, and must not read as one.
   *
   * RtlStateGeneration() is how a host learns the guest went somewhere the
   * player can see -- a reset, a savestate load -- so it can drop the
   * host-side history it derived from the old timeline: the audio timeline,
   * the rewind ring, a presenter's interpolation frames. A rollback undoes a
   * speculation the player never saw and leaves the guest exactly where it
   * was, so none of that is stale. Run-ahead rolls back sixty times a second:
   * counted as jumps, the desktop host tore down and rebuilt its 17.5 MB
   * rewind ring EVERY FRAME -- rewind kept no history at all while run-ahead
   * was on, and said so once per frame in the log. Netplay rollback had the
   * same shape waiting for it. Keep the counter across the load. */
  const bool previous_deferred = s_restore_observer_deferred;
  s_restore_observer_deferred = true;
  { const uint64_t generation = s_state_generation;
    const bool previous_rollback_load=s_rollback_load;
    s_rollback_load=true;
    ok = rtl_load_snapshot_memory(data, guest, false, local);
    s_rollback_load=previous_rollback_load;
    s_state_generation = generation; }
  const bool guest_restored = ok;

  /* The game's execution position goes back BEFORE the residue is applied and
   * after the guest blob: it is the thing that has to agree with the RAM the
   * blob just restored. A game that saved one must be able to load it, so a
   * refusal fails the whole rollback rather than leaving the two out of step
   * -- which is the exact defect these hooks exist to close. */
  if (ok && exec_len) {
    if (!g_rtl_game_info || !g_rtl_game_info->exec_state_load ||
        !g_rtl_game_info->exec_state_load((const uint8 *)data + guest,
                                          exec_len))
      ok = false;
  }

  RtlApuLock();
  if (ok)
    rtl_rb_residue_apply(&residue);
  RtlApuUnlock();
  s_restore_observer_deferred = previous_deferred;
  /* After the game's execution state (exec_state_load restores host state of
   * its own) -- and even when that failed, since the guest and the game's
   * load callbacks already ran. */
  if (guest_restored && !previous_deferred && g_rtl_state_restored_observer)
    g_rtl_state_restored_observer(false);
  return ok;
}

bool RtlRollbackLoadFromMemory(const void *data, size_t size) {
  return rtl_rollback_load(data, size, false);
}

/* Refusing a CRC-less envelope above is what keeps one from arriving from a
 * peer: only this loader accepts it, and it still checks a CRC that is there. */
bool RtlRollbackLoadFromMemoryLocal(const void *data, size_t size) {
  return rtl_rollback_load(data, size, true);
}

uint32_t RtlAudioProducerCursor(void) {
  uint32_t w;
  if (!g_snes)
    return 0u;
  RtlApuLock();
  w = dsp_output_ring_write(g_snes->apu->dsp);
  RtlApuUnlock();
  return w;
}

void RtlAudioRewindProducer(uint32_t cursor) {
  if (!g_snes)
    return;
  RtlApuLock();
  dsp_output_ring_set_write(g_snes->apu->dsp, cursor);
  RtlApuUnlock();
}

bool RtlSaveLoad(int cmd, int slot) {
  char name[RTL_SAVE_PATH_MAX];
  RtlEnsureSaveDir();
  RtlSaveSlotPath(slot, name, sizeof(name));
  if (!name[0]) {
    fprintf(stderr, "*** %s slot %d FAILED: save path too long\n",
      cmd == kSaveLoad_Save ? "Saving" : "Loading", slot);
    host_report_breadcrumb("savestate %s FAILED: path too long",
      cmd == kSaveLoad_Save ? "save" : "load");
    return false;
  }
  printf("*** %s slot %d: %s\n",
    cmd == kSaveLoad_Save ? "Saving" : "Loading", slot, name);
  /* Breadcrumb the operation: a crash shortly after a state load is a
   * different bug class than a cold-boot crash, and the field report
   * needs to distinguish them without the user remembering. */
  host_report_breadcrumb("savestate %s: %s",
      cmd == kSaveLoad_Save ? "save" : "load", name);
  if (cmd == kSaveLoad_Save) {
    RtlSaveSnapshot(name);
    return true;
  }
  if (RtlLoadSnapshot(name)) return true;
  /* A refused load changes nothing; say so, and why when the file names the
   * game/content identity it was saved under (snapshot_guard.h). */
  char saved_as[32];
  RtlLoadRefusal why = RtlClassifyLoadRefusal(name, saved_as);
  const char *current = g_rtl_game_info && g_rtl_game_info->snapshot_guard_identity
      ? g_rtl_game_info->snapshot_guard_identity() : NULL;
  if (why == kRtlLoadRefusal_NoState)
    fprintf(stderr, "*** Loading slot %d: no state saved in %s\n", slot, name);
  else if (why == kRtlLoadRefusal_OtherSelection)
    fprintf(stderr, "*** Loading slot %d refused: %s was saved by \"%s\", this session is \"%s\" "
            "(another build or game); the running game is unchanged\n",
            slot, name, saved_as, current ? current : "(none)");
  else if (why == kRtlLoadRefusal_Unguarded)
    fprintf(stderr, "*** Loading slot %d refused: %s was saved by an older build, before states "
            "carried a game identity; the running game is unchanged\n", slot, name);
  else if (why == kRtlLoadRefusal_OlderFormat)
    fprintf(stderr, "*** Loading slot %d refused: %s was saved by an older build, in a state format "
            "this build no longer reads; the running game is unchanged\n", slot, name);
  else if (why == kRtlLoadRefusal_NewerFormat)
    fprintf(stderr, "*** Loading slot %d refused: %s was saved by a newer build; "
            "the running game is unchanged\n", slot, name);
  else if (why == kRtlLoadRefusal_Unavailable)
    fprintf(stderr, "*** Loading slot %d refused: the game takes no save states right now; "
            "%s is untouched\n", slot, name);
  else
    fprintf(stderr, "*** Loading slot %d refused: %s is damaged or not a state of this game; "
            "the running game is unchanged\n", slot, name);
  host_report_breadcrumb("savestate load refused: %s", name);
  if (g_rtl_load_refused_observer) g_rtl_load_refused_observer(slot, why);
  return false;
}

void (*g_rtl_load_refused_observer)(int slot, RtlLoadRefusal why);

/* The whole of `path`, malloc-owned; NULL with *found telling a missing file
 * from one that is empty, too large or unreadable. */
static uint8_t *rtl_read_state_file(const char *path, size_t *size, bool *found) {
  FILE *f = path ? fopen(path, "rb") : NULL;
  uint8_t *bytes = NULL;
  *size = 0;
  *found = f != NULL;
  if (!f) return NULL;
  long end = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
  if (end > 0 && (uint64_t)end <= RTL_SAV_MAX_SIZE && !fseek(f, 0, SEEK_SET) &&
      (bytes = malloc((size_t)end)) != NULL) {
    *size = fread(bytes, 1, (size_t)end, f);
    if (*size != (size_t)end) { free(bytes); bytes = NULL; }
  }
  fclose(f);
  return bytes;
}

static RtlLoadRefusal rtl_classify_state(const uint8_t *data, size_t size, char identity[32]) {
  const char *current = g_rtl_game_info && g_rtl_game_info->snapshot_guard_identity
      ? g_rtl_game_info->snapshot_guard_identity() : NULL;
  if (current && !current[0]) current = NULL;
  const void *state = data;
  size_t state_size = size;
  if (snes_snapshot_guard_peek_identity(data, size, identity)) {
    /* The envelope is checked under the identity it names: a file that fails
     * its own length or checksum is damaged, whichever game it names. */
    if (!snes_snapshot_guard_open(data, size, identity, &state, &state_size)) {
      identity[0] = 0;
      return kRtlLoadRefusal_Unreadable;
    }
    if (!current || strcmp(identity, current)) return kRtlLoadRefusal_OtherSelection;
  }
  uint32_t header[2];
  if (state_size < sizeof(header)) return kRtlLoadRefusal_Unreadable;
  memcpy(header, state, sizeof(header));
  if (header[0] != RTL_SAV_MAGIC || !header[1]) return kRtlLoadRefusal_Unreadable;
  if (current && state == data) return kRtlLoadRefusal_Unguarded;
  /* The versions rtl_load_snapshot_memory takes. */
  if (header[1] > RTL_SAV_VERSION) return kRtlLoadRefusal_NewerFormat;
  if (header[1] < RTL_SAV_VERSION_MIN ||
      (g_rtl_game_info && header[1] < g_rtl_game_info->minimum_state_version))
    return kRtlLoadRefusal_OlderFormat;
  /* A state this build would load: refused because the game takes none now,
   * or for its contents (a plain state has no checksum to blame). */
  if (g_rtl_game_info && g_rtl_game_info->snapshot_allowed && !g_rtl_game_info->snapshot_allowed())
    return kRtlLoadRefusal_Unavailable;
  return kRtlLoadRefusal_Unreadable;
}

RtlLoadRefusal RtlClassifyLoadRefusal(const char *path, char *saved_as) {
  char identity[32] = "";
  size_t size;
  bool found;
  uint8_t *data = rtl_read_state_file(path, &size, &found);
  RtlLoadRefusal why = !found ? kRtlLoadRefusal_NoState
      : data ? rtl_classify_state(data, size, identity) : kRtlLoadRefusal_Unreadable;
  free(data);
  if (saved_as) memcpy(saved_as, identity, sizeof(identity));
  return why;
}


void MemCpy(void *dst, const void *src, int size) {
  memcpy(dst, src, size);
}

bool Unreachable(void) {
  printf("Unreachable!\n");
  assert(0);
  g_ram[0x1ffff] = 1;
  return false;
}

uint8 *RomPtr(uint32_t addr) {
  uint8_t bank = (uint8_t)(addr >> 16);
  uint16_t lo = (uint16_t)addr;
  extern Snes *g_snes;
  /* Cx4 working RAM reached through a ROM-shaped pointer. The reachable
   * caller is SimpleHdma_GetPtr (below), which resolves HDMA table pointers
   * through RomPtr -- and Mega Man X2/X3 stage graphics data in Cx4 RAM, so an
   * HDMA table there is plausible. NOT reachable from cpu_read8: that
   * intercepts the Cx4 window itself before its RomPtr fallthrough. Serve it
   * from the coprocessor buffer; cx4_ram_ptr returns NULL for the $7F40-$7F5E
   * MMIO registers, which must go through cart_read and so fall through to the
   * off-rails report below. */
  if (g_snes && cart_is_cx4_window(g_snes->cart, bank, lo)) {
    uint8_t *cx4p = cx4_ram_ptr(g_snes->cart->cx4, lo);
    if (cx4p) return cx4p;
  }
  uint8_t *mapped = g_snes && g_snes->cart
      ? cart_getRomPtr(g_snes->cart, bank, lo) : NULL;
  if (bank == 0x7e || bank == 0x7f || !mapped) {
    if (!g_fail) {
      const char *verbose = getenv("SNESRECOMP_OFFRAILS_STDERR");
      if (verbose && verbose[0] && verbose[0] != '0') {
        extern const char *g_last_recomp_func;
        extern uint32_t g_interp_wlog_pc24;
        fprintf(stderr,
                "[off-rails-romptr] addr=$%06X PB=$%02X DB=$%02X "
                "S=$%04X func=%s interp=$%06X\n",
                (unsigned)(addr & 0xFFFFFFu), g_cpu.PB, g_cpu.DB, g_cpu.S,
                g_last_recomp_func ? g_last_recomp_func : "<none>",
                (unsigned)g_interp_wlog_pc24);
      }
      g_fail = true;
    }
    /* No printf — the ring buffer + cpu_trace_offrails is the
     * channel for backwards investigation. printf'ing every bad
     * read floods stderr with millions of identical lines. */
    cpu_trace_offrails("RomPtr-invalid", addr);
  }
  /* Resolve mapping and actual-size mirroring through Cart. This prevents a
   * valid-looking guest address from becoming an out-of-allocation host read. */
  return mapped ? mapped : (uint8 *)&g_rom[0];
}

// Replay a DMA transfer into g_ppu after the emulator executed it into g_snes->ppu.

/* Pay the DRAM refresh stalls the clock owes before a register access reads
 * it. Compiled code charges its block's cycles ahead of the block's accesses
 * and settles refresh only at the next block, so a refresh point inside the
 * block would otherwise leave the access stamped up to 40 clocks early. The
 * interpreter has settled by then and this adds nothing. Not inside a guest
 * scope, whose clock the ordinary settlement leaves alone too. */
static void rtl_settle_refresh_for_access(void) {
  if (g_snes && !s_guest_scope_active) snes_refresh_charge();
}

static int _writereg_ppu_count = 0;
static int _writereg_dma_count = 0;
/* The S-CPU clock an SA-1 window access ($2200-$23FF, I-RAM $3000-$37FF:
 * 6-clock bus cycles) meets the SA-1 at: a read 2 clocks into its bus cycle,
 * a write at its end, as on hardware (bsnes syncs the coprocessors at those
 * points). The interpreter knows where in the instruction the access falls;
 * elsewhere, and in the hybrid SA-1 model, the CPU's clock as it stands.
 * A DRAM refresh point from the instruction's start up to the access stalls
 * the CPU before the access, so the SA-1 sees it 40 clocks later; the CPU's
 * clock pays for that stall only when the instruction ends. */
static uint64_t sa1_cpu_access_clock(uint16 reg, bool write) {
  extern uint32_t interp_bridge_access_lead(uint16_t adr, uint32_t fallback);
  if (sa1_timing_is_hybrid()) return g_cpu.master_cycles;
  uint32_t lead = interp_bridge_access_lead(reg, 0xffffffffu);
  if (lead == 0xffffffffu) return g_cpu.master_cycles;
  if (write) lead += 4u;
  const uint64_t start = g_cpu.master_cycles;
  return start + lead + snes_refresh_stall(g_snes, start, lead);
}

void WriteReg(uint16 reg, uint8 value) {
  /* Advance emulated beam time before the write lands.
   *
   * AOT-compiled code never advances the PPU beam — only a $2137 read did, in
   * ReadRegOpenBus below — so a compiled routine executes in zero PPU time no
   * matter how many cycles it costs. The interpreter does the opposite: it
   * calls snes_sync_master_clock after every opcode. That asymmetry is what
   * loses raster splits scheduled close together: snes_advance_beam's IRQ
   * comparator is a WINDOW test (target inside [h, h+span)), so a beam that
   * jumps in one lump can step straight over a target and produce no IRQ at
   * all rather than a late one.
   *
   * Measured on Gundam Wing: $00:888E is the line-21 split handler, it writes
   * INIDISP = shadow & $80 (brightness 0, deliberate) and schedules the split
   * that RESTORES brightness only two scanlines later at line 23. That second
   * split was missed in ~85% of frames, leaving the gameplay demo black for
   * ~1100 consecutive frames.
   *
   * Syncing on every hardware touch keeps compiled and interpreted code on the
   * same clock. It is bounded work: register accesses are rare next to RAM, and
   * frequent syncing keeps each delta small. */
  rtl_settle_refresh_for_access();
  if (g_snes)
    snes_sync_master_clock(g_snes, g_cpu.master_cycles);
  // Direct dispatch — bypass emulator bus
  // MSU-1 ($2000-$2007). Inert unless a pack is armed, so the open-bus
  // default (no-op + log) is preserved byte-for-byte when disabled.
  if (g_snes && cart_has_sa1(g_snes->cart) &&
      ((reg >= 0x2200 && reg < 0x2400) ||
       (reg >= 0x3000 && reg < 0x3800))) {
    cart_sync_coprocessors(g_snes->cart, sa1_cpu_access_clock(reg, true));
    cart_write(g_snes->cart, 0, reg, value);
    debug_server_on_reg_write(reg, value);
    return;
  }
  if (reg >= 0x2000 && reg < 0x2008) {
    if (s_guest_scope_active) return;
    if (msu1_enabled()) msu1_write(reg, value);
    debug_server_on_reg_write(reg, value);
    return;
  }
  if (reg >= 0x3000 && reg < 0x3300 && g_snes->cart->type == CART_SUPERFX) {
    /* AOT code reaches the GSU through this direct-register fast path rather
     * than the normal CPU bus.  Bring the coprocessor up to the CPU's current
     * master clock before either side observes or changes its registers. */
    cart_sync_coprocessors(g_snes->cart, g_cpu.master_cycles);
    cart_write(g_snes->cart, 0, reg, value);
  } else if (reg >= 0x2100 && reg < 0x2140) {
    ppu_write(g_ppu, reg & 0xff, value);   /* journals itself */
  } else if (reg >= 0x2140 && reg < 0x2180) {
#if SNESRECOMP_ENABLE_MODS
    if (!s_guest_scope_active && snes_mod_runtime_filter_apu_write_c(reg, value)) {
      debug_server_on_reg_write(reg, value);
      return;
    }
#endif
    RtlApuWrite(reg, value);
  } else if (reg >= 0x2180 && reg < 0x2184) {
    snes_writeBBus(g_snes, reg & 0xff, value);
  } else if (reg >= 0x4200 && reg < 0x4220) {
    if (reg == 0x420C) {
      /* The raster journal records it in snes_writeReg. */
      g_snesrecomp_last_hdmaen = value;
    }
    if (reg == 0x420D)
      g_memsel = (uint8_t)(value & 1);  /* FastROM select; paces $80-FF code */
    recomp_write_internal_reg(reg, value);
  } else if (reg >= 0x4300 && reg < 0x4380) {
    dma_write(g_dma, reg, value);
  } else if (reg >= 0x4800 && reg < 0x4808 &&
             g_snes && g_snes->cart &&
             g_snes->cart->type == CART_SDD1) {
    /* S-DD1 decompression-chip registers ($4800-$4807). The LLE
     * interpreter's cpu_write8 funnels everything in $2000-$5FFF through
     * WriteReg; without this case the game's $4800/$4801 enables and
     * $4804-$4807 MMC selects were silently dropped and the chip could
     * never activate (Star Ocean's boot hung in the SPC700 upload feeding
     * it raw compressed data). */
    cart_sync_coprocessors(g_snes->cart, g_cpu.master_cycles);
    cart_write(g_snes->cart, 0, reg, value);
  }
  debug_server_on_reg_write(reg, value);
}


uint8 ReadRegOpenBus(uint16 reg, uint8 open_bus) {
  rtl_settle_refresh_for_access();
  // Direct dispatch — bypass emulator bus
  // MSU-1 ($2000-$2007). An absent device leaves the data bus undriven.
  if (g_snes && cart_has_sa1(g_snes->cart) &&
      ((reg >= 0x2200 && reg < 0x2400) ||
       (reg >= 0x3000 && reg < 0x3800))) {
    cart_sync_coprocessors(g_snes->cart, sa1_cpu_access_clock(reg, false));
    return sa1_cpu_read(g_snes->cart->sa1, 0, reg, open_bus);
  }
  if (reg >= 0x2000 && reg < 0x2008) {
    return !s_guest_scope_active && msu1_enabled() ? msu1_read(reg) : open_bus;
  }
  /* The beam at the instruction's start, where the interpreter leaves it
   * (it syncs after every opcode): the H/V latch, PPU reads during rendering
   * ($2138/$213B fetch-dependent), $4210-$4212 and the joypad ports all read
   * beam state. Compiled code reaches here at its own clock, which the
   * beam has not walked to yet. */
  if (g_snes && ((reg >= 0x2100 && reg < 0x2140) || reg == 0x4016 || reg == 0x4017 ||
                 (reg >= 0x4200 && reg < 0x4220)))
    snes_sync_master_clock(g_snes, g_cpu.master_cycles);
  if (reg >= 0x3000 && reg < 0x3300 && g_snes->cart->type == CART_SUPERFX) {
    cart_sync_coprocessors(g_snes->cart, g_cpu.master_cycles);
    return cart_read(g_snes->cart, 0, reg);
  }
  if (reg >= 0x2100 && reg < 0x2140) {
    uint8 v = ppu_read(g_ppu, reg & 0xff);
    if (!ppu_reg_drives_bus((uint8_t)reg)) v = open_bus;  /* SLHV and registers with no read path: open bus */
    /* SNESRECOMP_PPU_READ_LOG=1: "[ppur] <reg> <val> <cpu clock>" per PPU register read (a probe). */
    static int ppur_log = -1;
    if (ppur_log < 0) ppur_log = getenv("SNESRECOMP_PPU_READ_LOG") != NULL;
    if (ppur_log) fprintf(stderr, "[ppur] %04X %02X %llu\n", reg, v, (unsigned long long)g_cpu.master_cycles);
    return v;
  } else if (reg >= 0x2140 && reg < 0x2180) {
    // APU read — route through emulator (real SPC700 outPorts).
    return snes_read(g_snes, reg);
  } else if (reg == 0x2180) {
    return snes_readBBus(g_snes, reg & 0xff);
  } else if (reg == 0x4016 || reg == 0x4017) {
    /* JOYSER0 / JOYSER1 — manual joypad-read serial registers.
     * Routed through snes_readReg so the SNES core can return the
     * controller-presence signature (bit 0 set after the implicit
     * "16 reads done" state). Phase B koopa-stomp investigation
     * (2026-04-24) found these reads were falling through to the
     * default `return 0` and breaking SMW's CheckWhichControllers-
     * ArePluggedIn detection. Bits a port does not drive read open bus. */
    return snes_readRegOpenBus(g_snes, reg, open_bus);
  } else if (reg >= 0x4200 && reg < 0x4220) {
    return snes_readRegOpenBus(g_snes, reg, open_bus);
  } else if (reg >= 0x4300 && reg < 0x4380) {
    return dma_read(g_dma, reg);
  } else if (reg >= 0x4800 && reg < 0x4808 &&
             g_snes && g_snes->cart &&
             g_snes->cart->type == CART_SDD1) {
    /* S-DD1 register reads: mirror the write path so ioRead (bsnes)
     * semantics apply under the interpreter instead of returning open bus. */
    cart_sync_coprocessors(g_snes->cart, g_cpu.master_cycles);
    return cart_read(g_snes->cart, 0, reg);
  }
  return open_bus;
}

uint8 ReadReg(uint16 reg) {
  return ReadRegOpenBus(reg, g_cpu.open_bus);
}

uint16 ReadRegWord(uint16 reg) {
  // APU port quirk: 16-bit CMP $2140 must see a CONSISTENT outPorts
  // snapshot. Two separate ReadReg calls would each catch the APU
  // up — between them the SPC could write only the LO byte (port 0)
  // before host has read HI (port 1), so host sees a torn value. Read
  // both ports atomically (single guest-time sync) for the APU-port range.
  if (reg >= 0x2140 && reg <= 0x217F) {
    void RtlApuLock(void); void RtlApuUnlock(void);
    extern Snes *g_snes;
    RtlApuLock();
    void rtl_sync_apu_for_access_locked(uint16_t adr);
    rtl_sync_apu_for_access_locked(reg);
    uint8_t lo = g_snes->apu->outPorts[(reg & 0x3)];
    if (rtl_apu_master_clock()) rtl_sync_apu_for_access_locked((uint16_t)(reg + 1));
    uint8_t hi = g_snes->apu->outPorts[((reg + 1) & 0x3)];
    RtlApuUnlock();
    lo = rtl_apu_port_observers_read(reg, lo);
    hi = rtl_apu_port_observers_read(reg + 1, hi);
    { void rtl_port_log_cpu(uint16 adr, char rw, uint8 v);
      rtl_port_log_cpu(reg, 'R', lo); rtl_port_log_cpu(reg + 1, 'R', hi); }
    g_cpu.open_bus = hi;
    return (uint16_t)lo | ((uint16_t)hi << 8);
  }
  uint8_t lo = ReadReg(reg);
  g_cpu.open_bus = lo;
  uint8_t hi = ReadReg(reg + 1);
  g_cpu.open_bus = hi;
  return (uint16_t)lo | ((uint16_t)hi << 8);
}

void WriteRegWord(uint16 reg, uint16 value) {
  if (reg == 0x2118) {
    /* A 16-bit store to the VRAM data port is two byte writes on the bus,
     * $2118 then $2119, which is how the interpreter performs it. WriteReg
     * syncs the beam, applies VMAIN's increment and address remap, and goes
     * through ppu_write, so both bytes reach the raster journal. A word
     * written straight into VRAM reached live memory but not the field's
     * replay: the picture showed it one field late. */
    WriteReg(0x2118, (uint8)value);
    WriteReg(0x2119, (uint8)(value >> 8));
    return;
  }
  if (reg >= 0x2140 && reg <= 0x217F) {
    if (rtl_apu_master_clock()) {
      /* On hardware the low byte is written first and the high byte one bus
       * access later; each reaches the SPC at its own clock, so the order and
       * the gap are what the timeline sees. */
      WriteReg(reg, (uint8)value);
      s_apu_access_after = cpu_region_speed(reg);
      WriteReg(reg + 1, value >> 8);
      s_apu_access_after = 0;
      return;
    }
    /* Compensation for the legacy APU timing, where both bytes land at the
     * same SPC time and the SPC can run between the two host writes. An
     * upload loop reads $2141 as soon as it sees $2140 change, so $2141 must
     * already be in place: write the high byte first. */
    WriteReg(reg + 1, value >> 8);
    WriteReg(reg, (uint8)value);
    return;
  }
  WriteReg(reg, (uint8)value);
  WriteReg(reg + 1, value >> 8);
}

uint8 *IndirPtr_Slow(LongPtr ptr, uint16 offs) {
  return IndirPtr(ptr, offs);  /* delegates to inline version in header */
}

/* IndirWriteByte is now inline in common_rtl.h */

// Convert the APU-touch cycle delta into APU cycles (ratio ~3.5:1) and
// accumulate into apuCatchupCycles. Caller holds RtlApuLock and is
// responsible for the snes_catchupApu() call. Sets g_apu_last_sync_cycles
// to the current APU-touch estimate so subsequent calls only see
// incremental work. (See g_apu_pace_cycles_estimate's comment for why
// this deliberately ignores non-APU HW touches.)
//
// Public so snes.c's snes_readBBus (the APU read path) can use the same
// pacing -- both reads and writes need to advance APU.
void rtl_accumulate_apu_catchup(void) {
  /* The interp816 bridge advances the SPC per-opcode by guest master cycles
   * (guest-time-anchored, like the ref oracle). Skip the per-touch estimate so
   * an APU-port access inside interpreted code doesn't double-count. */
  if (g_interp_apu_driving) return;
#ifdef SNES_COSIM
  /* Shared APU clock (see common_rtl.h): pure touch-delta pacing, NO wall
   * baseline. The baseline reads the co-sim virtual wall clock, which derives
   * from master_cycles — a per-execution-model quantity (interp charges
   * cyc*8, compiled blocks charge region-weighted static costs), so it would
   * re-introduce the per-side skew this mode exists to remove. Touch credit is
   * deliberately unscaled 256/touch (SNESRECOMP_APU_TOUCH_CYCLES ignored):
   * both sides must use the identical constant. */
  if (cosim_apu_shared_clock()) {
    uint64_t delta = g_apu_pace_cycles_estimate - g_apu_last_sync_cycles;
    g_apu_last_sync_cycles = g_apu_pace_cycles_estimate;
    g_snes->apuCatchupCycles += (double)delta * 2.0 / 7.0;
    g_apu_last_sync_master = g_cpu.master_cycles;
    return;
  }
#endif
#ifdef SNES_COSIM
  /* Co-sim A-vs-B variable-under-test (docs/COSIM.md task 9): with
   * SNES_COSIM_ACCURATE_APU=1, pace the SPC from the region-weighted master
   * clock at the true SPC:master ratio (exactly like the interp816 ref),
   * instead of the +256/APU-touch synthetic estimate. Two recomp instances
   * that boot IDENTICALLY and differ ONLY in this pacing choice stay
   * bit-identical until synthetic pacing first yields a different APU value —
   * the off-cue's first observable effect, cleanly localized. Cached once. */
  static int s_accurate = -1;
  if (s_accurate < 0) { const char *e = getenv("SNES_COSIM_ACCURATE_APU");
                        s_accurate = (e && e[0] && e[0] != '0') ? 1 : 0; }
  if (s_accurate) {
    static const double kApuPerMaster = (32040.0 * 32.0) / (1364.0 * 262.0 * 60.0);
    uint64_t md = g_cpu.master_cycles - g_apu_last_sync_master;
    g_apu_last_sync_master = g_cpu.master_cycles;
    g_apu_last_sync_cycles = g_apu_pace_cycles_estimate;   /* keep sync ptr current */
    g_snes->apuCatchupCycles += (double)md * kApuPerMaster;
    return;
  }
#endif
  // NOTE (Axis-5 off-cue experiment, 2026-06-28): pacing the SPC from the
  // recompiler's region-weighted MASTER-clock accumulator (g_cpu.master_cycles,
  // = sum of CPU cycles x code-region speed) was tried here in place of the
  // +256/touch estimate below. Measured A/B vs the bsnes oracle REGRESSED it:
  // SMW drift -4013 -> -5900 ppm, onset match 53% -> 29%. Root: master_cycles
  // counts every recompiled block executed per wall-frame, but the recomp runs
  // frames host-driven (not by counting 357368 master clocks/frame), so its
  // per-frame execution-cycle total over-counts real elapsed time and the SPC
  // over-advances (music runs fast). The accumulator stays emitted as inert
  // Axis-5 infra (companion to cpu->cycles); a correct off-cue cure must pace by
  // WALL time / consumer rate, not accumulated execution cycles -- see
  // docs/validation/accuracy-history.md. Reverted to the known-good touch estimate:
  uint64_t delta = g_apu_pace_cycles_estimate - g_apu_last_sync_cycles;
  g_apu_last_sync_cycles = g_apu_pace_cycles_estimate;
  // 2/7 is about 1/3.5 (main MHz / APU MHz). Floor of zero is fine -- short deltas
  // (back-to-back APU touches with no block hooks between them) just don't
  // advance APU on this pass; cycles accumulate for the next touch.
  /* DIAGNOSTIC OVERRIDE (audio hunt, env-gated): rescale the per-touch credit.
   * The estimate charges 256 master cycles per HW touch, but a tight APU poll
   * loop's real period is ~15-25 cycles — an over-credit of >10x that balloons
   * SPC time during port-heavy phases (boot/stage-load uploads measured 17-45x
   * realtime, 220s of APU audio discarded at the output ring). Set
   * SNESRECOMP_APU_TOUCH_CYCLES=20 to charge ~20 master cycles per touch. */
  {
    static double s_touch_scale = -1.0;
    if (s_touch_scale < 0.0) {
      const char *e = getenv("SNESRECOMP_APU_TOUCH_CYCLES");
      s_touch_scale = (e && e[0]) ? (atof(e) / 256.0) : 1.0;
      if (s_touch_scale <= 0.0) s_touch_scale = 1.0;
    }
    delta = (uint64_t)((double)delta * s_touch_scale);
  }
  g_snes->apuCatchupCycles += (double)delta * 2.0 / 7.0;
  // Keep the master sync pointer current so the (now inert) accumulator's delta
  // never balloons if a future change re-enables master-clock pacing.
  g_apu_last_sync_master = g_cpu.master_cycles;

  // Real-time baseline when nothing is draining the DSP output ring
  // (EnableAudio=0, headless runs, the pre-callback boot window, a
  // stalled device). With audio on, the audio thread's RtlRenderAudio
  // top-up advances the SPC at the device's real consumption rate; with
  // no consumer that baseline vanishes and the SPC would advance only on
  // the (possibly rare) APU touches. Inject wall-clock time at the SPC's
  // real rate (~1.024 MHz) so engine state keeps tracking real time and
  // handshakes can never freeze. ADDITIVE to the touch credit, never a
  // limit — handshake over-clock must stay possible (see above).
  // Consumer presence is inferred from sampleRead movement, so this is
  // automatic per game and per moment, no config.
  //
  // Netplay skips this: wall time differs per peer and desyncs LLE. Once the
  // frame loop starts, rtl_sync_apu_frame_boundary() is authoritative.
  {
    static uint32_t last_sample_read;
    static uint64_t consume_seen_ms, wall_last_ms;
    Dsp *dsp = g_snes->apu->dsp;
    /* audio_trace_wall_ms() is a deterministic virtual clock under SNES_COSIM
     * (see audio_trace.c) — routes this baseline through the same source as the
     * port-write scheduler, so the whole APU-pacing path is deterministic. */
    uint64_t now_ms = audio_trace_wall_ms();
    if (rtl_netplay_locks_audio()) {
      wall_last_ms = now_ms;
      audio_trace_on_pace(1, 0);
      return;
    }
    uint32_t rd = dsp->sampleRead;
    if (rd != last_sample_read) {
      last_sample_read = rd;
      consume_seen_ms = now_ms;
    }
    int consumer_active = consume_seen_ms != 0 &&
                          now_ms - consume_seen_ms < 250;
    uint32_t baseline = 0;
    if (!consumer_active && wall_last_ms != 0) {
      uint64_t elapsed = now_ms - wall_last_ms;
      if (elapsed > 32) elapsed = 32;  /* burst cap: ~32 ms of SPC time */
      baseline = (uint32_t)(elapsed * 1024);  /* SPC ~1.024 MHz */
      g_snes->apuCatchupCycles += (double)baseline;
    }
    wall_last_ms = now_ms;
    audio_trace_on_pace(consumer_active, baseline);
  }
}

#ifdef SNESRECOMP_INTERP_PROFILE
#include <time.h>
uint64_t apuw_prof_calls = 0;
double apuw_prof_ms = 0.0;
#endif
/* SNESRECOMP_PORT_LOG=1: every CPU access to $2140, "[pl] C<R|W> <val> <master clock>". */
void rtl_port_log_cpu(uint16 adr, char rw, uint8 v) {
  extern int g_apu_port_log;
  if (g_apu_port_log < 0) g_apu_port_log = getenv("SNESRECOMP_PORT_LOG") != NULL;
  if (g_apu_port_log && (adr & 0x3f) < 4) {
    const Apu *a = g_snes->apu;
    uint64_t spc = rtl_apu_master_clock() ? (rw == 'W' ? a->portLastTarget : a->holdTarget)
        : !g_apu_frame_time_valid ? a->portClock
        : rw == 'W' ? a->portLastTarget : a->holdTarget;
    fprintf(stderr, "[pl] C%c %02X %llu %llu %u\n", rw, v, (unsigned long long)g_cpu.master_cycles,
            (unsigned long long)spc, (unsigned)(adr & 3));
  }
}

void RtlApuWrite(uint16 adr, uint8 val) {
  if (s_guest_scope_active) return;
  assert(adr >= 0x2140 && adr <= 0x217f);
  if (rtl_apu_port_observers_filter(adr, val)) return;
  uint8_t port = (uint8_t)(adr & 3);
#ifdef SNESRECOMP_INTERP_PROFILE
  { extern uint64_t apuw_prof_calls; extern double apuw_prof_ms;
    clock_t _t0 = clock();
    apuw_prof_calls++; }
  clock_t _t1 = clock();
#endif

#ifdef SNES_COSIM
  /* The shared-clock co-sim advances the SPC synchronously and compares two
   * execution models instruction-for-instruction. Keep its bus mutation at
   * the already-aligned current clock. */
  if (cosim_apu_shared_clock()) {
    RtlApuLock();
    audio_trace_on_cpu_port_write(port, val);
    apu_writePortNow(g_snes->apu, port, val);
    RtlApuUnlock();
    return;
  }
#endif

  if (rtl_apu_master_clock()) {
    RtlApuLock();
    audio_trace_on_cpu_port_write(port, val);
    s_apu_access_adr = adr;
    s_apu_access_write = true;
    uint64_t target = rtl_apu_write_target();
    s_apu_access_write = false;
    s_apu_access_adr = 0;
    while (!apu_enqueuePortWriteAt(g_snes->apu, port, val, target))
      apu_cycle(g_snes->apu);
    rtl_port_log_cpu(adr, 'W', val);
    RtlApuUnlock();
    return;
  }

  RtlApuLock();
  if (!g_apu_frame_time_valid) {
    rtl_accumulate_apu_catchup();
    snes_catchupApu(g_snes);
  }
  audio_trace_on_cpu_port_write(port, val);

  if (!g_apu_frame_time_valid) {
    /* Reset/IPL handshakes actively advance the SPC through their poll loops;
     * there is no host frame timeline yet, so current-cycle visibility is the
     * faithful model. */
    apu_writePortNow(g_snes->apu, port, val);
  } else {
    uint64_t guest_cycle = rtl_apu_guest_cycle();
    while (!apu_schedulePortWrite(g_snes->apu, port, val, guest_cycle))
      apu_cycle(g_snes->apu);
  }
  rtl_port_log_cpu(adr, 'W', val);
  RtlApuUnlock();
#ifdef SNESRECOMP_INTERP_PROFILE
  { extern uint64_t apuw_prof_calls; extern double apuw_prof_ms;
    apuw_prof_ms += 1000.0 * ((double)(clock() - _t1)) / CLOCKS_PER_SEC; }
#endif
}

#ifdef SNESRECOMP_INTERP_PROFILE
uint64_t apus_prof_calls = 0;
double apus_prof_ms = 0.0;
#endif
/* Caller holds the APU mutex. Only the consumer may run between slices;
 * it drains PCM without advancing the SPC or changing CPU/APU port state.
 * Cover both the final frame sync and the first port touch after a long
 * compiled body, which can precede that boundary by an entire loader. */
static bool rtl_run_apu_to_guest_cycle_locked(uint64_t target) {
  uint32_t remaining = 1u << 20;
  bool synced;
  do {
    uint32_t slice = remaining < RTL_APU_CYCLES_PER_FRAME
        ? remaining : (uint32_t)RTL_APU_CYCLES_PER_FRAME;
    synced = apu_runToGuestCycle(g_snes->apu, target, slice);
    remaining -= slice;
    if (synced || !remaining) break;
    RtlApuUnlock();
    RtlApuLock();
  } while (true);
  return synced;
}

/* Master-clock timeline (RtlApuUseMasterClock): a CPU port access or sync
 * runs the SPC through the last cycle whose writes it sees. */
static void rtl_apu_master_sync_locked(void) {
  { static long long watch = -2;
    if (watch == -2) { const char *e = getenv("SNESRECOMP_SYNC_WATCH"); watch = e ? atoll(e) : -1; }
    if (watch >= 0 && (long long)g_cpu.master_cycles >= watch - 200 && (long long)g_cpu.master_cycles <= watch + 200)
      fprintf(stderr, "[sync] master=%llu portClock=%llu last=%llu out0=%02X pc=%04X\n",
              (unsigned long long)g_cpu.master_cycles, (unsigned long long)g_snes->apu->portClock,
              (unsigned long long)rtl_apu_read_last(), g_snes->apu->outPorts[0], g_snes->apu->spc->pc); }
  g_snes->apu->holdTarget = rtl_apu_read_last();
  if (!apu_runThroughCycle(g_snes->apu, g_snes->apu->holdTarget, 1u << 22))
    fprintf(stderr, "[apu] CPU-port master-clock sync timed out\n");
  g_snes->apu->holdTarget = rtl_apu_read_last();
}

/* The same at a frame end. RtlRunFrame has already included any render-owned
 * idle tail in master time; do not add another frame budget here. */
static void rtl_apu_master_frame_end_locked(void) {
  if (g_extended_frame_timing)
    (void)rtl_finish_apu_frame_clock();
  if (!apu_runThroughCycle(g_snes->apu, rtl_apu_read_last(), 1u << 24))
    fprintf(stderr, "[apu] frame-boundary master-clock sync timed out\n");
}

/* A CPU read of an APU port: sync to that access's own clock. */
void rtl_sync_apu_for_access_locked(uint16_t adr) {
  s_apu_access_adr = adr;
  rtl_sync_apu_to_cpu_locked();
  s_apu_access_adr = 0;
}

void rtl_sync_apu_to_cpu_locked(void) {
#ifdef SNESRECOMP_INTERP_PROFILE
  { extern uint64_t apus_prof_calls; extern double apus_prof_ms;
    clock_t _t0 = clock();
    apus_prof_calls++; }
  clock_t _t1 = clock();
#endif
  if (rtl_apu_master_clock()) {
    rtl_apu_master_sync_locked();
    return;
  }
  if (!g_apu_frame_time_valid) {
    rtl_accumulate_apu_catchup();
    snes_catchupApu(g_snes);
#ifdef SNESRECOMP_INTERP_PROFILE
    { extern uint64_t apus_prof_calls; extern double apus_prof_ms;
      apus_prof_ms += 1000.0 * ((double)(clock() - _t1)) / CLOCKS_PER_SEC; }
#endif
    return;
  }
  audio_trace_set_producer(AUDIO_TRACE_PRODUCER_CPU);
  uint64_t before = g_snes->apu->portClock;
  bool synced = rtl_run_apu_to_guest_cycle_locked(rtl_apu_guest_cycle());
  audio_trace_on_guest_sync(0, g_snes->apu->portClock - before);
  audio_trace_set_producer(AUDIO_TRACE_PRODUCER_UNKNOWN);
  if (!synced)
    fprintf(stderr, "[apu] CPU-port guest-clock sync timed out\n");
#ifdef SNESRECOMP_INTERP_PROFILE
  { extern uint64_t apus_prof_calls; extern double apus_prof_ms;
    apus_prof_ms += 1000.0 * ((double)(clock() - _t1)) / CLOCKS_PER_SEC; }
#endif
}

static bool RtlUploadSpcImageFromDpInternal(CpuState *cpu,
                                            bool update_cpu_result,
                                            bool live_transfer) {
  uint16_t dp = cpu->D;
  uint16_t data_lo = (uint16_t)g_ram[(dp + 0) & 0xffff]
                   | ((uint16_t)g_ram[(dp + 1) & 0xffff] << 8);
  uint8_t data_bank = g_ram[(dp + 2) & 0xffff];
  const uint8_t *p = RomPtr(((uint32_t)data_bank << 16) | data_lo);
  uint16_t final_pc = 0;
  int block_count = 0;

  RtlApuLock();
  bool ipl_phase = g_snes->apu->romReadable;
  /* The HLE routine takes ownership only after all earlier CPU bus events
   * have reached the live SPC. For a running driver, honor its ready
   * handshake before replacing the byte-by-byte payload copy. */
  if (!apu_runUntilPortQueueEmpty(g_snes->apu, 1u << 22)) {
    RtlApuUnlock();
    fprintf(stderr, "[apu] queued port events did not reach upload boundary\n");
    return false;
  }
  uint8_t transfer_request = g_snes->apu->inPorts[1];
  if (live_transfer && !ipl_phase &&
      !apu_waitForTransferReady(g_snes->apu, 1, transfer_request, 1u << 20)) {
    fprintf(stderr,
            "[apu] SPC transfer-ready timeout pc=%04x stopped=%d "
            "in=%02x%02x out=%02x%02x edge=%02x%02x buf=%02x%02x\n",
            g_snes->apu->spc->pc, g_snes->apu->spc->stopped,
            g_snes->apu->inPorts[0], g_snes->apu->inPorts[1],
            g_snes->apu->outPorts[0], g_snes->apu->outPorts[1],
            g_snes->apu->ram[0], g_snes->apu->ram[1],
            g_snes->apu->ram[4], g_snes->apu->ram[5]);
    RtlApuUnlock();
    return false;
  }
  apu_clearPortQueue(g_snes->apu);
  for (;;) {
    uint16_t n = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
    uint16_t target = (uint16_t)p[2] | ((uint16_t)p[3] << 8);
    p += 4;
    if (n == 0) {
      final_pc = target;
      break;
    }
    for (uint16_t i = 0; i < n; i++)
      g_snes->apu->ram[(uint16_t)(target + i)] = p[i];
    p += n;
    if (++block_count > 512) {
      RtlApuUnlock();
      fprintf(stderr, "[apu] bad SPC upload stream at %02X:%04X\n",
              data_bank, data_lo);
      return false;
    }
  }

  /* First-upload vs subsequent-upload semantics differ. The very first
   * upload from CPU after reset goes through the SNES SPC IPL bootROM,
   * which ends with `JMP [$0000+X]` — i.e. the IPL jumps to the entry
   * address provided in the terminator's target field. After that
   * first upload, the IPL is mapped out (romReadable=false) and the
   * loaded SPC engine handles all subsequent CPU upload requests via
   * its own routine (SMW's StandardTransfer at SPC $12F2). That
   * routine just RETs at the end — it does NOT jump to any entry
   * point. The terminator's target field is benign on subsequent
   * uploads.
   *
   * If we unconditionally re-jumped SPC PC to the terminator entry,
   * every music-bank upload would restart APU_Start, zero-clearing
   * the engine's music state ($00-$E7 + ARAM_0386-9) and the
   * just-uploaded music data would never start playing. SFX would
   * still work since they're triggered by inPort writes processed
   * after the restart's re-init, but song state would never persist.
   *
   * Detect "first upload" via apu->romReadable: it's reset to true by
   * apu_reset() and only flipped false here, so on the IPL-phase
   * upload it's still true. */
  if (ipl_phase) {
    /* The boot upload body was replaced wholesale, so this is the logical
     * consumption of the request that selected it. */
    audio_trace_on_spc_port_read(1, transfer_request);
    memset(g_snes->apu->inPorts, 0, 4);
    memset(g_snes->apu->outPorts, 0, sizeof(g_snes->apu->outPorts));
    g_snes->apu->romReadable = false;
    g_snes->apuCatchupCycles = 0;
    g_snes->apu->cpuCyclesLeft = 0;
    if (final_pc != 0) {
      g_snes->apu->spc->a = 0;
      g_snes->apu->spc->x = 0;
      g_snes->apu->spc->y = 0;
      if (g_snes->apu->spc->sp == 0)
        g_snes->apu->spc->sp = 0xef;
      g_snes->apu->spc->pc = final_pc;
    }
  } else if (live_transfer) {
    if (!apu_finishHleTransfer(g_snes->apu, final_pc, 1u << 20)) {
      RtlApuUnlock();
      fprintf(stderr, "[apu] SPC transfer terminator timed out\n");
      return false;
    }
  } else {
    /* Legacy HLE users have not declared a live driver protocol. Preserve
     * their prior behavior instead of guessing that they speak SMW's
     * AA/BB/CC transfer handshake. */
    memset(g_snes->apu->inPorts, 0, 4);
    memset(g_snes->apu->outPorts, 0, sizeof(g_snes->apu->outPorts));
  }
  g_apu_last_sync_cycles = g_apu_pace_cycles_estimate;
  // Resync the master pointer too: an IPL-phase upload zeroes apuCatchupCycles,
  // so the next catch-up must start its delta from here, not replay the master
  // cycles burned during the upload spin.
  g_apu_last_sync_master = g_cpu.master_cycles;
  RtlApuUnlock();

  if (update_cpu_result) {
    cpu->A = (uint16_t)(cpu->A & 0xff00);
    cpu->X = 0;
    cpu->Y = 0;
    cpu->_flag_Z = 1;
    cpu->_flag_N = 0;
    cpu->P = (uint8_t)((cpu->P & ~0x82) | 0x02);
  }
  return true;
}

bool RtlUploadSpcImageFromDp(CpuState *cpu) {
  return RtlUploadSpcImageFromDpInternal(cpu, false, false);
}

bool RtlUploadSpcImageFromDpLive(CpuState *cpu) {
  return RtlUploadSpcImageFromDpInternal(cpu, false, true);
}

bool RtlHandleSpcUpload(CpuState *cpu) {
  return RtlUploadSpcImageFromDpInternal(cpu, true, false);
}

/* Dev perf: accumulated host ns in the per-frame SPC boundary sync. */
static uint64_t s_apu_boundary_ns = 0;
static uint64_t s_apu_boundary_calls = 0;
void rtl_apu_perf_snapshot(uint64_t *ns, uint64_t *calls) {
    if (ns) *ns = s_apu_boundary_ns;
    if (calls) *calls = s_apu_boundary_calls;
}

#ifdef SNESRECOMP_INTERP_PROFILE
#include <time.h>
uint64_t apub_prof_calls = 0;
double apub_prof_ms = 0.0;
#endif
static void rtl_sync_apu_frame_boundary(void) {
#ifdef SNESRECOMP_INTERP_PROFILE
  { extern uint64_t apub_prof_calls; extern double apub_prof_ms;
    clock_t _t0 = clock();
    apub_prof_calls++; }
  clock_t _t1 = clock();
#endif
  /* The game frame is the authoritative guest-time clock. The audio callback
   * may fill a host scheduling shortfall, but CPU->APU events must never wait
   * behind it: advance the real SPC through every event due by this completed
   * frame at normal speed and turbo alike. */
  uint64_t _t0 = 0;
  if (getenv("SNESRECOMP_PHASE_MS")) {
    extern uint64_t snesrecomp_host_now_ns(void);
    _t0 = snesrecomp_host_now_ns();
  }
  RtlApuLock();
  if (rtl_apu_master_clock()) {
    rtl_apu_master_frame_end_locked();
    RtlApuUnlock();
    return;
  }
  audio_trace_set_producer(AUDIO_TRACE_PRODUCER_CPU);
  uint64_t before = g_snes->apu->portClock;
  /* RtlRunFrame has already incremented snes_frame_counter. This is the exact
   * boundary after the completed frame; adding its stale within-frame master
   * offset here would count the frame body twice. */
  uint64_t boundary = g_extended_frame_timing
      ? rtl_finish_apu_frame_clock()
      : (uint64_t)snes_frame_counter * RTL_APU_CYCLES_PER_FRAME;
  /* An NMI-disabled loader can consume many video periods in one host
   * iteration (SM's unpause restoration takes 42-44 on the original ROM).
   * Publishing all of that PCM under one lock overflows the bounded FIFO,
   * then starves it while the presentation clock waits out those periods.
   * Reuse the ordinary producer backpressure between bounded SPC slices.
   * Guest time, event ordering and the total runaway budget are unchanged;
   * the consumer only gets a chance to play each slice before the next. */
  bool synced = rtl_run_apu_to_guest_cycle_locked(boundary);
  audio_trace_on_guest_sync(1, g_snes->apu->portClock - before);
  audio_trace_set_producer(AUDIO_TRACE_PRODUCER_UNKNOWN);
  if (!synced)
    fprintf(stderr, "[apu] frame-boundary guest-clock sync timed out\n");
  RtlApuUnlock();
  if (_t0) {
    extern uint64_t snesrecomp_host_now_ns(void);
    s_apu_boundary_ns += snesrecomp_host_now_ns() - _t0;
    s_apu_boundary_calls++;
  }
#ifdef SNESRECOMP_INTERP_PROFILE
  { extern uint64_t apub_prof_calls; extern double apub_prof_ms;
    apub_prof_ms += 1000.0 * ((double)(clock() - _t1)) / CLOCKS_PER_SEC; }
#endif
}

void RtlSetSpeculativeFrame(bool on) {
  if (!g_snes || !g_snes->apu) {
    g_rtl_speculative_frame = on;
    return;
  }
  RtlApuLock();
  g_rtl_speculative_frame = on;
  dsp_set_output_suppressed(g_snes->apu->dsp, on);
  RtlApuUnlock();
}
bool RtlSpeculativeFrame(void) { return g_rtl_speculative_frame; }

void RtlAudioSetProducerWait(void (*wait_for_consumer)(void)) {
  g_audio_producer_wait = wait_for_consumer;
}

void RtlAudioWaitForConsumer(void) {
  if (!g_audio_producer_wait || g_audio_fast_forward ||
      g_rtl_speculative_frame || g_audio_producer_wait_active)
    return;
  /* A host may inspect its FIFO using RtlApuLock/Unlock in the callback.
   * That unlock must not recursively enter the same wait. */
  g_audio_producer_wait_active = true;
  g_audio_producer_wait();
  g_audio_producer_wait_active = false;
}

void RtlAudioSetFastForward(bool active) {
  if (active == g_audio_fast_forward) return;
  RtlApuLock();
  g_audio_fast_forward = active;
  RtlApuUnlock();
}

/* ---- Host audio delivery ------------------------------------------------
 *
 * Two independent clocks meet here and nowhere else: the guest produces
 * native PCM at 32040 Hz (1.024 MHz / 32), paced by the guest frame, and the
 * host device drains at its own crystal rate. RetroPortingToolKit's
 * recomp-audio-core owns the bridge between them: polyphase resampling to the
 * output rate, the bounded ring, the fill servo, the startup gate and bounded
 * stall concealment (its GBA delivery profile; the host pauses the guest for
 * menus, rewind and netplay admission, and an unbounded loop would repeat the
 * last audio through each pause). Synthesis stays in the S-DSP; MSU-1 and mod
 * audio overlays are mixed at the output rate after delivery, as before.
 *
 * Every render drains the DSP's native FIFO into the bridge, so the FIFO read
 * cursor still marks real consumption: the pre-frame-loop consumer-presence
 * baseline, the producer backpressure and rollback's FIFO save/restore keep
 * their meaning (what the bridge has taken has been delivered). Production is
 * never touched; the guest frame stays the master clock.
 *
 * All bridge state is guarded by the APU lock. */
#define RTL_AUDIO_NATIVE_RATE 32040.0
/* Startup/refill cushion: four 534-native frames (~67 ms). */
#define RTL_AUDIO_TARGET_MS (2136.0 * 1000.0 / RTL_AUDIO_NATIVE_RATE)
/* Holds a full DSP FIFO (8192 natives, 256 ms) without an overflow drop. */
#define RTL_AUDIO_RING_MS 320.0
/* A stall that outlasted the bounded concealment and drained the bridge
 * restarts it behind a full cushion, instead of playing each new frame as it
 * arrives and starving again between frames. */
#define RTL_AUDIO_DRAINED_MS 12.0

static recomp_audio *s_audio_bridge;
static double s_audio_bridge_rate;
/* Host output rate. Defaults to the native rate, so a host that never calls
 * RtlSetAudioOutputRate receives native-rate PCM. */
static double s_render_output_rate = RTL_AUDIO_NATIVE_RATE;
static bool s_audio_bridge_primed;
static bool s_audio_bridge_failed;
static uint64_t s_audio_bridge_underruns;
static uint64_t s_audio_bridge_recoveries;
static uint64_t s_audio_bridge_fast_forward_drops;
static rab_stats s_audio_bridge_past; /* counters from bridge runs before the last reset */
static int16 s_audio_drain[DSP_SAMPLE_RING * 2];

static void rtl_audio_bridge_accumulate(void) {
  if (!s_audio_bridge) return;
  rab_stats now;
  recomp_audio_stats(s_audio_bridge, &now);
  s_audio_bridge_past.pushed_frames += now.pushed_frames;
  s_audio_bridge_past.pulled_frames += now.pulled_frames;
  s_audio_bridge_past.underrun_events += now.underrun_events;
  s_audio_bridge_past.overflow_drops += now.overflow_drops;
  s_audio_bridge_past.stretch_frames += now.stretch_frames;
  s_audio_bridge_past.stretch_events += now.stretch_events;
}

/* Restart delivery behind a fresh startup cushion. Under the APU lock. */
static void rtl_reset_audio_delivery(void) {
  if (s_audio_bridge) {
    rtl_audio_bridge_accumulate();
    recomp_audio_reset(s_audio_bridge);
  }
  s_audio_bridge_primed = false;
  s_audio_bridge_underruns = 0;
}

void RtlAudioResetDelivery(void) {
  RtlApuLock();
  rtl_reset_audio_delivery();
  RtlApuUnlock();
}

static bool rtl_audio_bridge_ready(void) {
  if (s_audio_bridge && s_audio_bridge_rate == s_render_output_rate) return true;
  if (s_audio_bridge) {
    rtl_audio_bridge_accumulate();
    recomp_audio_destroy(s_audio_bridge);
    s_audio_bridge = NULL;
  }
  rab_config config;
  rab_config_defaults(&config);
  config.delivery_profile = RECOMP_AUDIO_GBA;
  config.channels = 2;
  config.source_rate = RTL_AUDIO_NATIVE_RATE;
  config.host_rate = s_render_output_rate;
  config.target_ms = RTL_AUDIO_TARGET_MS;
  config.ring_ms = RTL_AUDIO_RING_MS;
  s_audio_bridge = recomp_audio_create(&config);
  if (!s_audio_bridge) {
    if (!s_audio_bridge_failed)
      fprintf(stderr, "[audio] cannot create the audio bridge for %.0f -> %.0f Hz\n",
              RTL_AUDIO_NATIVE_RATE, s_render_output_rate);
    s_audio_bridge_failed = true;
    return false;
  }
  s_audio_bridge_rate = s_render_output_rate;
  s_audio_bridge_primed = false;
  s_audio_bridge_underruns = 0;
  return true;
}

/* Tell delivery what rate the host actually opened the device at.
 *
 * Every host whose AudioFreq is user-configurable (all the Family A hosts
 * accept 11025-48000) must report the obtained rate here, or a user who sets
 * 44100 gets audio consumed 37% too fast. Called from host audio init before
 * the device is unpaused; the bridge is (re)built under the APU lock on the
 * next render. */
void RtlSetAudioOutputRate(int freq) {
  if (freq >= 8000 && freq <= 192000)
    s_render_output_rate = (double)freq;
}

/* The rate MSU-1 and mod audio overlays mix at (snes/msu1.c). */
double RtlAudioOutputRate(void) {
  return s_render_output_rate;
}

uint32_t RtlAudioQueuedNatives(void) {
  uint32_t queued = g_snes && g_snes->apu ? dsp_available(g_snes->apu->dsp) : 0;
  if (s_audio_bridge)
    queued += (uint32_t)(recomp_audio_fill_ms(s_audio_bridge) *
                         RTL_AUDIO_NATIVE_RATE / 1000.0);
  return queued;
}

/* Move the queued natives into the bridge. During fast-forward only the
 * newest natives that fit the startup cushion enter it, so turbo plays
 * current audio and leaves no stale latency behind when it ends. */
static void rtl_audio_drain_natives(Dsp *dsp) {
  uint32_t available = dsp_available(dsp);
  if (!available) return;
  uint32_t got = dsp_getSamples(dsp, s_audio_drain, (int)available);
  const int16 *first = s_audio_drain;
  if (g_audio_fast_forward) {
    double fill = recomp_audio_fill_ms(s_audio_bridge);
    double room_ms = RTL_AUDIO_TARGET_MS - fill;
    uint32_t room = room_ms > 0 ? (uint32_t)(room_ms * RTL_AUDIO_NATIVE_RATE / 1000.0) : 0;
    if (got > room) {
      uint32_t dropped = got - room;
      audio_trace_on_fast_forward_discard(dropped, room);
      s_audio_bridge_fast_forward_drops += dropped;
      first += (size_t)dropped * 2;
      got = room;
    }
  }
  recomp_audio_push(s_audio_bridge, first, (int)got);
}

static void rtl_audio_deliver(Dsp *dsp, int16 *out, int frames) {
  if (!rtl_audio_bridge_ready()) {
    memset(out, 0, (size_t)frames * 2 * sizeof(int16));
    return;
  }
  rtl_audio_drain_natives(dsp);
  const double fill = recomp_audio_fill_ms(s_audio_bridge);
  const uint32_t occupancy = (uint32_t)(fill * RTL_AUDIO_NATIVE_RATE / 1000.0);
  /* The bridge's startup gate opens once its fill reaches the target. */
  if (!s_audio_bridge_primed) {
    if (fill >= RTL_AUDIO_TARGET_MS) s_audio_bridge_primed = true;
    else audio_trace_on_output_priming(occupancy);
  }
  recomp_audio_pull(s_audio_bridge, out, frames);
  rab_stats stats;
  recomp_audio_stats(s_audio_bridge, &stats);
  if (stats.underrun_events != s_audio_bridge_underruns) {
    audio_trace_on_output_underflow(
        occupancy, (uint32_t)(stats.underrun_events - s_audio_bridge_underruns));
    s_audio_bridge_underruns = stats.underrun_events;
    if (recomp_audio_fill_ms(s_audio_bridge) < RTL_AUDIO_DRAINED_MS) {
      rtl_reset_audio_delivery();
      ++s_audio_bridge_recoveries;
    }
  }
}

void RtlRenderAudio(int16 *audio_buffer, int samples, int channels) {
  assert(channels == 2);
  if (samples <= 0) return;
  /* SPC state is guest-frame driven by RtlAudioSyncFrame. The host callback is
   * a consumer only: allowing it to invent SPC cycles makes its wall-clock
   * schedule a second, competing emulation clock. */
  RtlApuLock();
  rtl_audio_deliver(g_snes->apu->dsp, audio_buffer, samples);
  /* Mix MSU-1 streaming audio on top of the delivered S-DSP block. Inert
   * unless a pack is armed and a track is playing. Runs under the APU lock,
   * which serialises it against MSU register writes on the CPU thread. */
  msu1_mix(audio_buffer, samples);
  snes_mod_audio_mix(audio_buffer, samples,
                      (uint32_t)(RtlAudioOutputRate() + 0.5), channels);
  RtlApuUnlock();
}

int RtlAudioDeliveryStatsJson(char *out, size_t capacity) {
  rab_stats stats = {0};
  double fill = 0;
  RtlApuLock();
  const bool open = s_audio_bridge != NULL;
  if (open) {
    recomp_audio_stats(s_audio_bridge, &stats);
    fill = recomp_audio_fill_ms(s_audio_bridge);
  }
  const rab_stats past = s_audio_bridge_past;
  const uint64_t recoveries = s_audio_bridge_recoveries;
  const uint64_t ff_drops = s_audio_bridge_fast_forward_drops;
  const double rate = s_render_output_rate;
  RtlApuUnlock();
  return snprintf(out, capacity,
      "{\"open\":%s,\"core\":\"recomp-audio-core\",\"profile\":\"gba\","
      "\"source_hz\":%.0f,\"output_hz\":%.0f,\"target_ms\":%.3f,\"fill_ms\":%.3f,"
      "\"correction\":%.6f,\"pushed_frames\":%llu,\"pulled_frames\":%llu,"
      "\"underrun_events\":%llu,\"overflow_drops\":%llu,\"stretch_events\":%llu,"
      "\"stretch_frames\":%llu,\"fast_forward_drops\":%llu,\"recoveries\":%llu}",
      open ? "true" : "false", RTL_AUDIO_NATIVE_RATE, rate, RTL_AUDIO_TARGET_MS, fill,
      stats.last_correction,
      (unsigned long long)(past.pushed_frames + stats.pushed_frames),
      (unsigned long long)(past.pulled_frames + stats.pulled_frames),
      (unsigned long long)(past.underrun_events + stats.underrun_events),
      (unsigned long long)(past.overflow_drops + stats.overflow_drops),
      (unsigned long long)(past.stretch_events + stats.stretch_events),
      (unsigned long long)(past.stretch_frames + stats.stretch_frames),
      (unsigned long long)ff_drops, (unsigned long long)recoveries);
}

/* Battery-backed SRAM + savestate slots live under RtlSaveRoot() (default
 * "saves/"). Netplay guests switch the root to "saves/netplay/" so host sync
 * cannot overwrite personal progress. Older builds named the SRAM after the
 * game's internal title ("smw" for every title); RtlMigrateLegacySram copies
 * that forward the first time the generic name is used under the main root. */
static char s_save_root[RTL_SAVE_ROOT_MAX] = "saves";
static char s_save_base[RTL_SAVE_ROOT_MAX] = "saves";
static char s_save_context[RTL_SAVE_ROOT_MAX] = "saves";
static char s_quick_save_root[RTL_SAVE_ROOT_MAX];

static bool save_path_safe(const char *path) {
  if (!path || !*path) return false;
  for (const char *p=path; *p;) {
    const char *end=p; while (*end && *end!='/' && *end!='\\') ++end;
    if (end-p==2 && p[0]=='.' && p[1]=='.') return false;
    p=*end?end+1:end;
  }
  return true;
}
/* Longest file name appended to a root: "/" + title or prefix + "_save" +
 * an int slot + ".sav" + ".thumb". Covers save.srm and every Quick form. */
static size_t save_suffix_max(void) {
  size_t name=0;
  if (g_rtl_game_info && g_rtl_game_info->save_name_prefix)
    name=strlen(g_rtl_game_info->save_name_prefix);
  if (g_rtl_game_info && g_rtl_game_info->title && strlen(g_rtl_game_info->title)>name)
    name=strlen(g_rtl_game_info->title);
  return 1+name+5+11+4+6;
}
static bool save_root_fits(const char *root, const char *what) {
  size_t n=strlen(root);
  if (n<RTL_SAVE_ROOT_MAX && n+save_suffix_max()<RTL_SAVE_PATH_MAX) return true;
  fprintf(stderr,"[saves] %s folder is too long (%lu bytes); keeping the previous folder\n",
          what,(unsigned long)n);
  return false;
}
static bool save_path_built(int written, char *buf, size_t cap, const char *what) {
  if (written>=0 && (size_t)written<cap) return true;
  fprintf(stderr,"[saves] %s path does not fit %lu bytes; save/load FAILED\n",
          what,(unsigned long)cap);
  if (cap) buf[0]=0;
  return false;
}
static bool save_path_under(const char *path, const char *base) {
  size_t n=strlen(base);
  return !strncmp(path,base,n) && (!path[n] || path[n]=='/' || path[n]=='\\');
}
/* Writes `out` only on success; a refused root leaves the previous one. */
static bool resolve_save_root(const char *input, char *out, size_t cap, const char *what) {
  const char *source=input && *input ? input:s_save_context;
  if (strlen(source)>=RTL_SAVE_ROOT_MAX) return save_root_fits(source,what);
  char requested[RTL_SAVE_ROOT_MAX];
  snprintf(requested,sizeof(requested),"%s",source);
  size_t n=strlen(requested);
  while(n>1 && (requested[n-1]=='/' || requested[n-1]=='\\'))requested[--n]=0;
  const char *suffix=NULL;
  if (!save_path_safe(requested)) {
    fprintf(stderr,"[saves] Invalid save folder; retaining the application scope\n");
    snprintf(out,cap,"%s",s_save_context); return true;
  }
  char resolved[RTL_SAVE_PATH_MAX];
  if (save_path_under(requested,s_save_context)) {
    snprintf(resolved,sizeof(resolved),"%s",requested);
  } else {
    if (save_path_under(requested,s_save_base)) suffix=requested+strlen(s_save_base);
    else if (save_path_under(requested,"saves")) suffix=requested+5;
    if (suffix) snprintf(resolved,sizeof(resolved),"%s%s",s_save_context,suffix);
    else if (strcmp(s_save_context,s_save_base)) {
      fprintf(stderr,"[saves] Save folder kept inside the protected session scope\n");
      snprintf(resolved,sizeof(resolved),"%s",s_save_context);
    } else snprintf(resolved,sizeof(resolved),"%s",requested);
  }
  if (!save_root_fits(resolved,what) || strlen(resolved)>=cap) return false;
  snprintf(out,cap,"%s",resolved);
  return true;
}
int RtlSetSaveBaseRoot(const char *root) {
  if(!root || !*root)root="saves";
  if(!save_path_safe(root) || !save_root_fits(root,"Application save"))return 0;
  snprintf(s_save_base,sizeof(s_save_base),"%s",root);
  size_t n=strlen(s_save_base);
  while(n>1 && (s_save_base[n-1]=='/' || s_save_base[n-1]=='\\'))s_save_base[--n]=0;
  snprintf(s_save_context,sizeof(s_save_context),"%s",s_save_base);
  snprintf(s_save_root,sizeof(s_save_root),"%s",s_save_base);
  s_quick_save_root[0]=0;
  return 1;
}
const char *RtlSaveBaseRoot(void) {return s_save_base;}
const char *RtlSaveContextRoot(void) {return s_save_context;}
int RtlSetSaveContextRoot(const char *root) {
  if(!root || !*root)root=s_save_base;
  if(!save_path_safe(root) || !save_root_fits(root,"Session save"))return 0;
  char copy[RTL_SAVE_ROOT_MAX];snprintf(copy,sizeof(copy),"%s",root);
  snprintf(s_save_context,sizeof(s_save_context),"%s",copy);
  snprintf(s_save_root,sizeof(s_save_root),"%s",copy);
  s_quick_save_root[0]=0;
  return 1;
}
void RtlSetQuickSaveRoot(const char *root) {
  if(!root || !*root)s_quick_save_root[0]=0;
  else resolve_save_root(root,s_quick_save_root,sizeof(s_quick_save_root),"Quick save");
}
void RtlSetSaveRoot(const char *root) {
  resolve_save_root(root,s_save_root,sizeof(s_save_root),"Save");
}
const char *RtlSaveRoot(void) { return s_save_root; }

static void ensure_save_root(const char *root) {
  char directory[RTL_SAVE_ROOT_MAX];snprintf(directory,sizeof(directory),"%s",root);
  for(size_t i=1;;++i) {
    if(directory[i] && directory[i]!='/' && directory[i]!='\\')continue;
    char saved=directory[i];directory[i]=0;
#ifdef _WIN32
    if(!(i==2 && directory[1]==':'))_mkdir(directory);
#else
    mkdir(directory,0755);
#endif
    directory[i]=saved;if(!saved)break;
  }
}

void RtlEnsureSaveDir(void) {
  ensure_save_root(s_save_root);
  if (s_quick_save_root[0] && strcmp(s_quick_save_root, s_save_root))
    ensure_save_root(s_quick_save_root);
}

void RtlSaveSlotPath(int slot, char *buf, size_t buflen) {
  if (!buf || !buflen) return;
  const char *prefix = g_rtl_game_info ? g_rtl_game_info->save_name_prefix : NULL;
  int written;
  if (slot == SNES_SAVESTATE_QUICK_SLOT) {
    const char *root = s_quick_save_root[0] ? s_quick_save_root : s_save_root;
    if (prefix)
      written = snprintf(buf, buflen, "%s/%squick.sav", root, prefix);
    else if (g_rtl_game_info && g_rtl_game_info->title)
      written = snprintf(buf, buflen, "%s/%s_quick.sav", root, g_rtl_game_info->title);
    else
      written = snprintf(buf, buflen, "%s/quick.sav", root);
    save_path_built(written, buf, buflen, "Quick save");
    return;
  }
  if (prefix)
    written = snprintf(buf, buflen, "%s/%s%d.sav", s_save_root, prefix, slot);
  else if (g_rtl_game_info && g_rtl_game_info->title)
    written = snprintf(buf, buflen, "%s/%s_save%d.sav", s_save_root, g_rtl_game_info->title, slot);
  else
    written = snprintf(buf, buflen, "%s/save%d.sav", s_save_root, slot);
  save_path_built(written, buf, buflen, "Save slot");
}

void RtlSramFilePath(char *buf, size_t buflen) {
  if (!buf || !buflen) return;
  save_path_built(snprintf(buf, buflen, "%s/save.srm", s_save_root),
                  buf, buflen, "Battery save");
}

void RtlMigrateLegacySram(const char *legacy_title) {
  /* Only migrate into the main offline root — never into a netplay sandbox. */
  if (!legacy_title || !*legacy_title) return;
  if (strcmp(s_save_root, "saves") != 0) return;
  char cur_path[RTL_SAVE_PATH_MAX];
  RtlSramFilePath(cur_path, sizeof(cur_path));
  if (!cur_path[0]) return;
  FILE *cur = fopen(cur_path, "rb");
  if (cur) { fclose(cur); return; }   /* already on the generic name */
  char legacy[RTL_SAVE_PATH_MAX];
  if (!save_path_built(snprintf(legacy, sizeof(legacy), "saves/%s.srm", legacy_title),
                       legacy, sizeof(legacy), "Legacy battery save")) return;
  if (strcmp(legacy, cur_path) == 0) return;
  FILE *in = fopen(legacy, "rb");
  if (!in) return;
  RtlEnsureSaveDir();
  /* Whole or not at all: from then on save.srm wins, so half a copy would hide
   * the good file. After a failure the next start tries again. */
  long length = -1;
  if (fseek(in, 0, SEEK_END) == 0) length = ftell(in);
  uint8 *bytes = length > 0 && fseek(in, 0, SEEK_SET) == 0 ? malloc((size_t)length) : NULL;
  const int ok = bytes && fread(bytes, 1, (size_t)length, in) == (size_t)length &&
                 RtlWriteSramImage(cur_path, bytes, (size_t)length);
  free(bytes);
  fclose(in);
  fprintf(stderr, "[saves] %s legacy %s -> %s\n", ok ? "migrated" : "could not migrate",
          legacy, cur_path);
}

void RtlReadSram(void) {
  if (!g_sram || g_sram_size <= 0)
    return;
  char path[RTL_SAVE_PATH_MAX];
  RtlMigrateLegacySram(g_rtl_game_info->title);
  RtlSramFilePath(path, sizeof(path));
  if (!path[0]) {
    fprintf(stderr, "[saves] Battery save read FAILED\n");
    return;
  }
  FILE *f = fopen(path, "rb");
  if (f) {
    if (fread(g_sram, 1, g_sram_size, f) != g_sram_size)
      fprintf(stderr, "Error reading %s\n", path);
    fclose(f);
  }
}

int RtlWriteSramImage(const char *path, const uint8 *bytes, size_t size) {
  if (!path || !*path || (!bytes && size))
    return 0;
  size_t length = strlen(path);
  if (length > SIZE_MAX / 2 - 5)
    return 0;
  char *bak = malloc((length + 5) * 2);
  if (!bak)
    return 0;
  char *tmp = bak + length + 5;
  memcpy(bak, path, length); memcpy(bak + length, ".bak", 5);
  memcpy(tmp, path, length); memcpy(tmp + length, ".tmp", 5);
  /* The shared backend owns unique temporary creation, durable writes and
   * staging publication. SNES keeps its one-revision backup/rollback policy. */
  if (!recomp_atomic_file_store(tmp, bytes, size)) {
    fprintf(stderr, "Unable to write %s\n", tmp);
    free(bak);
    return 0;
  }
  /* Keep exactly one previous revision. A missing current file (first save
   * in this namespace) is not an error. */
  remove(bak);
  FILE *cur = fopen(path, "rb");
  if (cur) {
    fclose(cur);
    if (rename(path, bak) != 0) {
      fprintf(stderr, "Unable to rotate %s to %s\n", path, bak);
      remove(tmp);
      free(bak);
      return 0;
    }
  }
  if (rename(tmp, path) != 0) {
    fprintf(stderr, "Unable to publish %s\n", path);
    /* Put the previous revision back so the namespace still has a file. */
    rename(bak, path);
    remove(tmp);
    free(bak);
    return 0;
  }
  free(bak);
  return 1;
}

int RtlTryWriteSram(void) {
  if (!g_sram || g_sram_size <= 0)
    return 1;
  char path[RTL_SAVE_PATH_MAX];
  RtlEnsureSaveDir();
  RtlSramFilePath(path, sizeof(path));
  if (!path[0]) {
    fprintf(stderr, "[saves] Battery save write FAILED\n");
    return 0;
  }
  return RtlWriteSramImage(path, g_sram, (size_t)g_sram_size);
}

int RtlWriteSram(void) { return RtlTryWriteSram(); }

static const uint8 *SimpleHdma_GetPtr(uint32 p) {
  uint8 bank = (uint8)(p >> 16);
  uint16 addr = (uint16)(p & 0xffff);
  if (bank == 0x7E) return g_ram + addr;
  if (bank == 0x7F) return g_ram + 0x10000 + addr;
  if ((bank < 0x40 || (bank >= 0x80 && bank < 0xC0)) && addr < 0x2000)
    return g_ram + addr;
  return RomPtr(p);
}

/* RomPtr() mirrors the initial SNES address into the loaded cartridge, but
 * SimpleHdma_DoLine advances the returned host pointer directly. A malformed
 * or unterminated table can therefore step one byte past WRAM or the ROM
 * allocation. Validate every host-side read and treat the end of either
 * backing store like an HDMA table terminator. Use integer address arithmetic
 * here: relational comparisons between pointers to different C objects are
 * not portable. */
static bool SimpleHdma_PtrRangeValid(const uint8 *p, size_t length) {
  uintptr_t addr = (uintptr_t)p;
  uintptr_t ram_base = (uintptr_t)g_ram;
  if (addr >= ram_base) {
    size_t offset = (size_t)(addr - ram_base);
    if (offset <= sizeof(g_ram) && length <= sizeof(g_ram) - offset)
      return true;
  }

  uint32 rom_size = g_snes && g_snes->cart
                  ? (uint32)g_snes->cart->romSize : 0;
  uintptr_t rom_base = (uintptr_t)g_rom;
  if (g_rom && rom_size != 0 && addr >= rom_base) {
    size_t offset = (size_t)(addr - rom_base);
    if (offset <= rom_size && length <= (size_t)rom_size - offset)
      return true;
  }
  return false;
}

void SimpleHdma_Init(SimpleHdma *c, DmaChannel *dc) {
  /* Calling this IS the declaration that the host walks the HDMA tables in
   * its own raster loop, so the framework's beam must not walk them too:
   * every table would be consumed twice per line, once here and once from
   * snes_advance_beam inside any guest register write that syncs the master
   * clock. Measured in Super Metroid, that second pass re-ran the Ceres
   * shaft's BG-mode split from the wrong table entry and drew one frame in
   * eighty as full-screen garbage. Eight ports drive HDMA this way and none
   * of them had said so; inferring it here is the fix that reaches all of
   * them. A host that wants the beam to own HDMA simply does not call this.
   * Re-asserted per frame, which also survives a save-state load restoring
   * the Snes struct the flag lives in. */
  if (g_snes) snes_set_hdma_beam_enabled(g_snes, false);
  if (!dc->hdmaActive) {
    c->table = 0;
    return;
  }
  c->table = SimpleHdma_GetPtr(dc->aAdr | dc->aBank << 16);
  c->rep_count = 0;
  c->mode = dc->mode | dc->indirect << 6;
  c->ppu_addr = dc->bAdr;
  c->indir_bank = dc->indBank;
}

void SimpleHdma_DoLine(SimpleHdma *c) {
  static const uint8 bAdrOffsets[8][4] = {
    {0, 0, 0, 0},
    {0, 1, 0, 1},
    {0, 0, 0, 0},
    {0, 0, 1, 1},
    {0, 1, 2, 3},
    {0, 1, 0, 1},
    {0, 0, 0, 0},
    {0, 0, 1, 1}
  };
  static const uint8 transferLength[8] = {
    1, 2, 2, 4, 4, 4, 2, 4
  };

  if (c->table == NULL)
    return;
  bool do_transfer = false;
  if ((c->rep_count & 0x7f) == 0) {
    if (!SimpleHdma_PtrRangeValid(c->table, 1)) {
      c->table = NULL;
      return;
    }
    c->rep_count = *c->table++;
    if (c->rep_count == 0) {
      c->table = NULL;
      return;
    }
    if(c->mode & 0x40) {
      if (!SimpleHdma_PtrRangeValid(c->table, 2)) {
        c->table = NULL;
        return;
      }
      c->indir_ptr = SimpleHdma_GetPtr(c->indir_bank << 16 | c->table[0] | c->table[1] * 256);
      c->table += 2;
    }
    do_transfer = true;
  }
  if(do_transfer || c->rep_count & 0x80) {
    for(int j = 0, j_end = transferLength[c->mode & 7]; j < j_end; j++) {
      const uint8 *src = c->mode & 0x40 ? c->indir_ptr : c->table;
      if (!SimpleHdma_PtrRangeValid(src, 1)) {
        c->table = NULL;
        break;
      }
      uint8 v = *src;
      if (c->mode & 0x40)
        c->indir_ptr++;
      else
        c->table++;
      /* ppu_write takes the B-bus offset ($00-$3F), not a $21xx CPU address. */
      uint8 reg = (uint8)(c->ppu_addr + bAdrOffsets[c->mode & 7][j]);
      g_ppu_wlog_src = kPpuWlogHdma;
      ppu_write(g_ppu, reg, v);
      g_ppu_wlog_src = kPpuWlogCpu;
      debug_server_on_reg_write((uint16)(0x2100u + reg), v);
    }
  }
  c->rep_count--;
}
