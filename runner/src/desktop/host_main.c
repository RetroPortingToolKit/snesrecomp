/*
 * host_main.c — the framework's desktop host. See host_main.h.
 *
 * Ported from SuperMetroidRecomp/src/main.c, which was the most complete host
 * in the ecosystem at the time (in-game overlays with a frozen-frame present,
 * the decoupled presentation clock, the scripted-input harness, the crash
 * pipeline), generalized through the SnesDesktopHostGame descriptor, and
 * given what the new-project template had that it lacked (mod packages,
 * Generate & rebuild, the netplay barrier, --launcher / --no-launcher, ROM
 * beside the executable). Behaviour a port relied on is preserved exactly;
 * where this file differs from that main.c the comment says why.
 */
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <stdbool.h>
#include <assert.h>
#include <signal.h>

#include "debug_server.h"
#include "lua_bridge.h"
#include "desktop/sdl_compat.h"
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

#ifndef SYSTEM_VOLUME_MIXER_AVAILABLE
#define SYSTEM_VOLUME_MIXER_AVAILABLE 0
#endif
#if SYSTEM_VOLUME_MIXER_AVAILABLE
#include "platform/win32/volume_control.h"
#endif

#include "host_main.h"
#include "content_prepare.h"
#include "host_api.h"
#include "hd_gpu.h"
#include "startup.h"
#include "program_sources.h"
#include "host_clock.h"
#include "host_pad_binding.h"
#ifdef __ANDROID__
#include "android_host.h"
#endif
#include "runner_input.h"

#include "snes/ppu.h"
#include "snes/hd_jobs.h"
#include "snes/msu1.h"
#include "snes/apu.h"
#include "snes/dsp.h"
#include "snes/snes.h"
#include "snes/cart.h"
#include "snes/cx4.h"
#include "snes/superfx.h"
#include "snes/ws_shadow.h"
#include "audio_trace.h"
#include "audio_report.h"

#include "types.h"
#include "common_rtl.h"
#include "beam_frame_driver.h"
#include "diagnostics/replay_session.h"
#include "cpu_state.h"
#include "cpu_trace.h"
#include "common_cpu_infra.h"
#include "snes/tier2_capture.h"
#include "framedump.h"
#include "state_dump.h"
#include "blur_borders.h"
#include "config.h"
#include "display_aspect.h"
#include "crc32.h"
#include "sha256.h"
#include "util.h"
#include "spc_player.h"
#include "launcher.h"
#include "launcher_cache.h"
#include "host_paths.h"
#include "host_args.h"
#include "headless_capture.h"
#if SNESRECOMP_STANDARD_REVIEW
#include "recomp_diagnostics/review_server.h"
static void StandardReviewPresented(void);
#endif
#include "coverage_bundle.h"
#include "secondary_views.h"
#include "presentation_history.h"
#include "execution_mode.h"
#include "host_relaunch.h"
#include "pad_poller.h"
#include "shader_warmup.h"
#include "keybinds.h"
#include "host_report.h"
#include "post_mortem.h"
#include "widescreen.h"
#include "snes_savestate_menu.h"
#include "snes_settings_menu.h"
#include "snes_rewind.h"
#include "snes_overlay_draw.h"
#include "snes_osd.h"
#include "snes_runahead.h"
#include "snes_ra.h"
#if SNESRECOMP_TRACE
#include "raster_inspector_panel.h"
#endif

#if SNESRECOMP_ENABLE_MODS
#include "mod_runtime.h"
#include "mod_provider_compose.h"
#include "widescreen_mod.h"
#endif

#if defined(RECOMP_LAUNCHER)
#include "recomp_launcher.h"   /* recomp_launcher_run_window() */
#include "hd_host_mod.h"
#include "launcher_video.h"
#include "launcher_profile.h"  /* launcher_profile_apply("snes", &gi) */
/* The shared presentation blend is recomp-ui's (src/recomp_frame_blend.h,
 * master since 2026-09). A project pinned to an older recomp-ui builds
 * without it and simply gets no Frame blending row. */
#if defined(__has_include)
#if __has_include("recomp_frame_blend.h")
#include "recomp_frame_blend.h"
#define SNESRECOMP_HOST_HAS_BLEND 1
#endif
#endif
/* Generate & rebuild is wired when the project compiles the framework's
 * codegen host (the template's launcher block does; see CMakeLists.txt.in).
 * The header lives in snesrecomp/host, which only that block puts on the
 * include path, hence the probe. */
#if defined(__has_include)
#if __has_include("snesrecomp_codegen_host.h")
#include "snesrecomp_codegen_host.h"
#define SNESRECOMP_HOST_HAS_CODEGEN 1
#endif
#endif
#endif

#if defined(SNES_HAS_LOBBY_CLIENT)
/* Delay-sync netplay + lobby. Defined by snesrecomp_enable_recomp_net(); without
 * it every netplay block compiles out and the launcher's netplay button stays
 * hidden. */
#include "snes_netplay.h"
#include "snes_host_lobby.h"
#include "snes_host_app.h"
#include "snes_netplay_identity.h"
#if defined(SNESRECOMP_NET_ROLLBACK)
#include "netplay/snes_netplay_rb.h"
#endif
#endif

/* ─────────────────────────────────────────────────────────────────────────── */

static const SnesDesktopHostGame *g_game;
static SnesHdCapture *g_hd_capture;
static bool g_custom_frame;
static bool g_hd_osd_active;
static uint32_t *g_hd_osd;
static size_t g_hd_osd_capacity;
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
void snesrecomp_opengl_set_hd(const SnesHdFrame *, const uint32_t *, size_t);
#endif
/* Stay true through transport shutdown, so disconnect cannot turn an online
 * match into an offline autosave or enable local state controls. */
static bool g_netplay_session;
static char g_window_title[128];
static char g_launcher_title[160];

typedef struct GamepadInfo {
  uint32 modifiers;
  SDL_JoystickID joystick_id;
  SDL_Joystick *joystick;      /* raw (unmapped) joystick, else NULL */
  bool raw_joystick;
  uint8 index;
  uint8 axis_buttons;
  uint16 last_cmd[kGamepadBtn_Count];
  Sint16 last_axis_x, last_axis_y;
  /* Read by mod input transforms only (SnesModInputContext). */
  Sint16 right_axis_x, right_axis_y, left_trigger, right_trigger;
} GamepadInfo;

#if SNESRECOMP_SDL3
static void SDLCALL AudioStreamCallback(
    void *userdata, SDL_AudioStream *stream, int additional_amount,
    int total_amount);
#else
static void SDLCALL AudioCallback(void *userdata, Uint8 *stream, int len);
#endif
static void SwitchDirectory(void);
static void EnsureConfigIniNextToExe(const char *exe_path);
static void SeedFromInstall(const char *leaf);
static void HostKeybindsInit(const char *program_path);
static const char *DefaultConfigIni(void);
static void OpenOneGamepad(int i);
static void OpenOneJoystick(int i);
static bool SeatHeldForOtherPad(int seat, uint32 joystick_id);
static void RefreshGameCursor(bool force);
static void SetOverlayModal(bool modal);
static uint32 GetActiveControllers(void);
static void HandleVolumeAdjustment(int volume_adjustment);
static void ApplyVolume(void);
/* Set when a config parameter has been changed live this session: the volume
 * or fullscreen hotkeys, any snesrecomp_set_* helper, or dependent code that
 * writes a g_config field directly (a native menu). The shutdown path
 * rewrites config.ini once when it is set, so the change survives the restart
 * and the launcher opens on what the player left. One flag covers every
 * persistable setting; volume used to keep its own copy of the same bit. */
bool g_config_dirty;
static void HandleGamepadAxisInput(GamepadInfo *gi, int axis, Sint16 value);
static int RemapSdlButton(int button);
static void HandleGamepadInput(GamepadInfo *gi, int button, bool pressed);
static void HandleInput(int keyCode, int keyMod, bool pressed);
static void HandleCommand(uint32 j, bool pressed);
static void PollLocalControls(const uint8_t *keys);
static uint16_t PollTitleActions(void);
static void RequestScreenshot(void);
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
void OpenGLRenderer_Create(struct RendererFuncs *funcs);
#include "opengl.h"   /* snesrecomp_opengl_set_vsync */
#include "slang_shader.h"
#endif

/* ── Symbols the framework leaves to the host ─────────────────────────────── */

bool g_new_ppu = true;

/* Shared widescreen contract. This host never activates the PPU's own
 * widescreen (the guest stays at 256); a title that wants a wider picture
 * composes one through the draw_frame hook. */
bool g_ws_active = false;
int g_ws_extra = 0;

struct SpcPlayer *g_spc_player;

/* The PPU rasterizes into this, not straight into the host texture: the
 * texture is only mapped for the instant of the present, while the line
 * renderer needs a stable target for the whole field (and the raster IRQ
 * runs guest code in the middle of it). Sized for the runner's maximum
 * side-space budget. */
static uint8_t g_my_pixels[kPpuMaxFrameWidth * 4 * kSnesDesktopMaxFrameHeight];
static uint32_t g_enhanced_field[kSnesDesktopMaxFrameWidth * kSnesDesktopMaxFrameHeight];
static bool g_enhanced_field_valid;
extern Snes *g_snes;
static uint8_t g_hires_pixels[kPpuMaxFrameWidth * 4 * kSnesDesktopMaxFrameHeight];
static int g_present_horizontal_scale = 1;
static uint8_t *g_hires_preview;
static size_t g_hires_preview_capacity;

static void SetPresenterDotScale(int scale) {
  g_present_horizontal_scale = scale;
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  snesrecomp_opengl_set_horizontal_scale(scale);
#endif
}

extern uint8_t g_ram[0x20000];

enum {
  kDefaultFullscreen = 0,
  kMaxWindowScale = 10,
  kDefaultFreq = 44100,
  kDefaultChannels = 2,
  kDefaultSamples = 2048,
};

static int HexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/* Decode the digests the build generated from rom_identity.txt. Returns 0
 * when the identity carries none, which callers must read as "cannot verify"
 * rather than "verified". */
static int DecodeRomIdentity(uint8_t sha_out[32], uint32_t *crc_out) {
  const char *sha = g_game->expected_sha256_hex;
  const char *crc = g_game->expected_crc32_hex;
  if (!sha || strlen(sha) != 64 || !crc || strlen(crc) != 8)
    return 0;
  for (int i = 0; i < 32; i++) {
    int hi = HexNibble(sha[i * 2]), lo = HexNibble(sha[i * 2 + 1]);
    if (hi < 0 || lo < 0) return 0;
    sha_out[i] = (uint8_t)((hi << 4) | lo);
  }
  uint32_t v = 0;
  for (int i = 0; i < 8; i++) {
    int n = HexNibble(crc[i]);
    if (n < 0) return 0;
    v = (v << 4) | (uint32_t)n;
  }
  *crc_out = v;
  return 1;
}

/* Environment knobs: SNESRECOMP_<name>, then <env_prefix>_<name> so a port's
 * existing scripts and CI keep working after it adopts this host. */
static const char *HostGetenv(const char *name) {
  char buf[96];
  const char *v;
  snprintf(buf, sizeof(buf), "SNESRECOMP_%s", name);
  v = getenv(buf);
  if (v && *v) return v;
  if (g_game->env_prefix && *g_game->env_prefix) {
    snprintf(buf, sizeof(buf), "%s_%s", g_game->env_prefix, name);
    v = getenv(buf);
    if (v && *v) return v;
  }
  return NULL;
}

static uint32 g_win_flags = SDL_WINDOW_RESIZABLE;
SDL_Window *g_window;

static uint8 g_paused, g_turbo, g_cursor = true;
static uint8 g_current_window_scale;
static uint32 g_input_state;
static uint32 g_mouse_buttons;
/* Gamepad-driven SNES controller bits, kept separate from g_input_state
 * (keyboard) so the per-frame keybinds.ini polling at the top of the
 * main loop doesn't clear bits the gamepad just set. OR'd into `inputs`
 * once per frame alongside g_input_state and axis_buttons. */
static uint32 g_pad_buttons;
/* Multitap seats 2.. (players 3..): keyboard (keybinds.ini [player3]..),
 * [KeyMap]-bound and gamepad buttons, in the runner's 12-bit seat layout.
 * Pushed through RtlSetPadState before each frame; seats 0 and 1 keep the
 * packed word above. */
static uint16 g_seat_keys[kSnesHostPadSeats];
static uint16 g_seat_keymap[kSnesHostPadSeats];
static uint16 g_seat_pad[kSnesHostPadSeats];
static int g_ppu_render_flags = 0;
static int g_snes_width = 256, g_snes_height = 224;
static double g_present_alpha = 1;
double snesrecomp_host_present_alpha(void) { return g_present_alpha; }
static bool g_reset_clock;
static double g_simulation_hz = SNES_HOST_NTSC_HZ;
static const SnesHostClock *g_observation_clock;
static const uint64_t *g_observation_presentations;

int snesrecomp_desktop_frame_width(void) { return g_snes_width > 0 ? g_snes_width : 256; }
int snesrecomp_desktop_frame_height(void) { return g_snes_height > 0 ? g_snes_height : 224; }
void snesrecomp_desktop_request_clock_reset(void) { g_reset_clock = true; }

static double MonotonicSeconds(void) {
#if defined(__linux__)
  /* Match the clock used by Linux sleep/audio scheduling. SDL's performance
   * counter uses MONOTONIC_RAW, which excludes frequency corrections: on a
   * drifting VM it can pace the guest slower than the audio device. */
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) == 0)
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
#endif
  return (double)SDL_GetPerformanceCounter() / SDL_GetPerformanceFrequency();
}

/* All-thread process CPU, sampled only at the runtime window boundaries. */
static double ProcessCpuSeconds(void) {
#ifdef _WIN32
  FILETIME created, exited, kernel, user;
  if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
    uint64_t ticks = ((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
    ticks += ((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime;
    return (double)ticks / 1e7;
  }
#elif defined(CLOCK_PROCESS_CPUTIME_ID)
  struct timespec now;
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now) == 0)
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
#endif
  return -1;
}

static double ThreadCpuSeconds(void) {
#ifdef _WIN32
  FILETIME created, exited, kernel, user;
  if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
    uint64_t ticks=((uint64_t)kernel.dwHighDateTime<<32)|kernel.dwLowDateTime;
    ticks+=((uint64_t)user.dwHighDateTime<<32)|user.dwLowDateTime;
    return (double)ticks/1e7;
  }
#elif defined(CLOCK_THREAD_CPUTIME_ID)
  struct timespec now;
  if (!clock_gettime(CLOCK_THREAD_CPUTIME_ID,&now))
    return (double)now.tv_sec+(double)now.tv_nsec/1e9;
#endif
  return -1;
}
static bool HostObservationEnabled(void) {
  return g_game && g_game->host_observation &&
      (!g_game->host_observation_enabled || g_game->host_observation_enabled());
}
static void HostObserve(SnesHostObservationKind kind, unsigned phase,
    double at, double elapsed, double cpu, double wanted, const char *event);
typedef struct HostProfileToken { double wall, cpu; } HostProfileToken;
/* Opt-in wall-time diagnostics (SNESRECOMP_HOST_PROFILE=1). No guest state is
 * sampled or changed here. Values include preemption/lock waits and are not
 * CPU-time measurements. */
enum { kProfileGuest, kProfileRaster, kProfileAcquire,
       kProfileCompose, kProfilePresent, kProfileTrace, kProfileGameHook,
       kProfileEvents, kProfileWait, kProfileCount };
static bool g_profile;
static unsigned g_profile_frame;
static struct { double total, maximum; unsigned count, maximum_frame; } g_timings[kProfileCount];
/* Opt-in presentation trace, retained in memory and written only after play.
 * Per-frame file flushing would itself introduce the stalls this measures. */
enum { kFrameTimingCapacity = 36000 };
typedef struct FrameTiming {
  unsigned frame, field, replay, aggregate;
  double at, present_at, periods, stages[kProfileCount];
  unsigned presentations;
#if SNESRECOMP_PRIVATE_REVIEW
  double present_cpu;
  double audio_producer_wait;
  uint64_t audio_producer_delay_calls;
  int picture_changed;
  Cx4HostFrameCosts cx4;
  SuperFxHostFrameCosts superfx;
#endif
} FrameTiming;
static FrameTiming *g_frame_timings;
static unsigned g_frame_timing_count;
static unsigned g_frame_timing_fields, g_frame_timing_dropped;
static FrameTiming *g_frame_timing_active, *g_frame_timing_picture;
static FrameTiming *g_frame_timing_present_scope;
static double g_frame_timing_pending[kProfileCount];
static double g_frame_timing_unmatched_present[kProfileCount];
static unsigned g_frame_timing_present_depth, g_frame_timing_unmatched_presents;
#if SNESRECOMP_PRIVATE_REVIEW
static uint32_t *g_frame_timing_previous_picture;
static size_t g_frame_timing_picture_size;
static int g_frame_timing_picture_width, g_frame_timing_picture_height;
static uint64_t g_service_clock_pair_ns;
/* Set and cleared on the simulation thread. An audio callback thread never
 * owns a field, even when it runs concurrently with guest work. */
static _Thread_local FrameTiming *g_frame_timing_thread_owner;
static uint64_t HostCostClockNs(void) {
  return (uint64_t)(MonotonicSeconds() * 1e9);
}
#endif

static void BeginFrameTiming(unsigned frame, bool replay) {
#if SNESRECOMP_PRIVATE_REVIEW
  g_frame_timing_thread_owner = NULL;
#endif
  if (!g_profile || !g_frame_timings) return;
  ++g_frame_timing_fields;
  if (g_frame_timing_count == kFrameTimingCapacity) {
    ++g_frame_timing_dropped;
    return;
  }
  FrameTiming *t = &g_frame_timings[g_frame_timing_count++];
  t->frame = frame;
  t->field = g_frame_timing_fields;
  t->replay = replay;
#if SNESRECOMP_PRIVATE_REVIEW
  g_frame_timing_thread_owner = t;
  t->present_cpu = 0;
#endif
  for (unsigned i = 0; i < kProfileCount; ++i) {
    t->stages[i] = g_frame_timing_pending[i];
    g_frame_timing_pending[i] = 0;
  }
  g_frame_timing_active = t;
#if SNESRECOMP_PRIVATE_REVIEW
  t->picture_changed = -1;
#endif
}

/* Exactly one completion per actual guest call. Presents update its existing
 * row; a skipped present cannot lose a field, and interpolation cannot create
 * a second field. A run-ahead wrapper is explicitly an aggregate, not divided
 * into invented physical fields. */
static void RecordFrameTiming(bool aggregate) {
  FrameTiming *t = g_frame_timing_active;
#if SNESRECOMP_PRIVATE_REVIEW
  g_frame_timing_thread_owner = NULL;
#endif
  if (!t) return;
  t->at = MonotonicSeconds();
  t->periods = RtlLastFramePeriods();
  t->aggregate = aggregate;
#if SNESRECOMP_PRIVATE_REVIEW
  cx4_take_host_frame_costs(g_snes && g_snes->cart ? g_snes->cart->cx4 : NULL, &t->cx4);
  superfx_take_host_frame_costs(g_snes && g_snes->cart ? g_snes->cart->superfx : NULL, &t->superfx);
  if (!t->replay && !aggregate && g_snes_width > 0 && g_snes_height > 0) {
    const void *picture = g_enhanced_field_valid ? (const void *)g_enhanced_field : (const void *)g_my_pixels;
    const size_t size = (size_t)g_snes_width * g_snes_height * sizeof(uint32_t);
    const bool shape_changed = g_frame_timing_picture_width != g_snes_width ||
                               g_frame_timing_picture_height != g_snes_height;
    if (size > g_frame_timing_picture_size) {
      uint32_t *p = realloc(g_frame_timing_previous_picture, size);
      if (p) { g_frame_timing_previous_picture = p; g_frame_timing_picture_size = size; }
    }
    if (g_frame_timing_previous_picture && size <= g_frame_timing_picture_size) {
      t->picture_changed = shape_changed ||
          memcmp(g_frame_timing_previous_picture, picture, size) != 0;
      memcpy(g_frame_timing_previous_picture, picture, size);
      g_frame_timing_picture_width = g_snes_width;
      g_frame_timing_picture_height = g_snes_height;
    }
  }
#endif
  if (!t->replay) g_frame_timing_picture = t;
  g_frame_timing_active = NULL;
}

static FrameTiming *BeginFrameTimingPresent(unsigned frame) {
  FrameTiming *prior = g_frame_timing_present_scope;
  if (g_profile && g_frame_timings) ++g_frame_timing_present_depth;
  g_frame_timing_present_scope = g_profile && g_frame_timing_picture &&
      g_frame_timing_picture->frame == frame ? g_frame_timing_picture : NULL;
  return prior;
}

static void EndFrameTimingPresent(FrameTiming *prior) {
  if (g_frame_timing_present_scope) {
    if (!g_frame_timing_present_scope->presentations)
      g_frame_timing_present_scope->present_at = MonotonicSeconds();
    ++g_frame_timing_present_scope->presentations;
  } else if (g_frame_timing_present_depth) ++g_frame_timing_unmatched_presents;
  if (g_frame_timing_present_depth) --g_frame_timing_present_depth;
  g_frame_timing_present_scope = prior;
}
static HostProfileToken ProfileStart(void) {
  bool observe=HostObservationEnabled();
  bool cpu = observe;
#if SNESRECOMP_PRIVATE_REVIEW
  cpu = cpu || g_frame_timing_present_scope;
#endif
  return (HostProfileToken){(g_profile || observe)?MonotonicSeconds():0,
                           cpu?ThreadCpuSeconds():-1};
}
static void ProfileEnd(unsigned stage, HostProfileToken start) {
  if (!g_profile && !HostObservationEnabled()) return;
  double at=MonotonicSeconds(), elapsed=at-start.wall;
  if (HostObservationEnabled()) {
    double cpu=ThreadCpuSeconds();
    HostObserve(SNES_HOST_PHASE,stage,at,elapsed,
        cpu>=0 && start.cpu>=0?cpu-start.cpu:-1,-1,NULL);
  }
  if (!g_profile || stage>=kProfileCount) return;
  g_timings[stage].total += elapsed;
  if (g_frame_timings) {
    FrameTiming *t = g_frame_timing_present_scope ? g_frame_timing_present_scope : g_frame_timing_active;
    if (t) {
      t->stages[stage] += elapsed;
#if SNESRECOMP_PRIVATE_REVIEW
      if (stage == kProfilePresent) {
        const double cpu = start.cpu >= 0 ? ThreadCpuSeconds() : -1;
        if (cpu < 0 || t->present_cpu < 0) t->present_cpu = -1;
        else t->present_cpu += cpu - start.cpu;
      }
#endif
    } else if (g_frame_timing_present_depth) {
      g_frame_timing_unmatched_present[stage] += elapsed;
    } else {
      g_frame_timing_pending[stage] += elapsed;
    }
  }
  if (elapsed > g_timings[stage].maximum) {
    g_timings[stage].maximum = elapsed;
    g_timings[stage].maximum_frame = g_profile_frame;
  }
  ++g_timings[stage].count;
}
/* The main thread owns this timer for its runtime loop. Keep the SDL path
 * available when the Windows API or high-resolution timer is unavailable. */
#ifdef _WIN32
static HANDLE g_deadline_timer;
static bool g_deadline_timer_tried;
static bool WaitUntilNative(double deadline) {
  double remaining = deadline - MonotonicSeconds();
  if (!(remaining > 0)) return true;
  if (!g_deadline_timer_tried) {
    typedef HANDLE (WINAPI *CreateTimer)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    CreateTimer create_timer = kernel
        ? (CreateTimer)GetProcAddress(kernel, "CreateWaitableTimerExW") : NULL;
    g_deadline_timer_tried = true;
    /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, supported since Windows10 1803.
     * Resolve dynamically and let older systems retain the portable waiter. */
    if (create_timer)
      g_deadline_timer = create_timer(NULL, NULL, 0x2, TIMER_MODIFY_STATE | SYNCHRONIZE);
    host_report_breadcrumb("deadline wait: %s", g_deadline_timer
        ? "Windows high-resolution timer" : "portable SDL fallback");
  }
  if (!g_deadline_timer) return false;
  remaining = deadline - MonotonicSeconds();
  if (!(remaining > 0)) return true;
  LARGE_INTEGER due;
  due.QuadPart = -(LONGLONG)ceil(remaining * 10000000.0);
  if (SetWaitableTimer(g_deadline_timer, &due, 0, NULL, NULL, FALSE) &&
      WaitForSingleObject(g_deadline_timer, INFINITE) == WAIT_OBJECT_0)
    return true;
  /* An arm/wait failure must not turn this into an immediate-return loop.
   * Retire the failed timer and use the existing waiter for this invocation. */
  CloseHandle(g_deadline_timer);
  g_deadline_timer = NULL;
  host_report_breadcrumb("deadline wait: timer failed; using portable SDL fallback");
  return false;
}
static void CloseDeadlineTimer(void) {
  if (g_deadline_timer) CloseHandle(g_deadline_timer);
  g_deadline_timer = NULL;
  g_deadline_timer_tried = false;
}
#else
static bool WaitUntilNative(double deadline) { (void)deadline; return false; }
static void CloseDeadlineTimer(void) {}
#endif

static void WaitUntil(double deadline) {
  HostProfileToken profile_start = ProfileStart();
  if (HostObservationEnabled()) HostObserve(SNES_HOST_EVENT,kProfileWait,
      profile_start.wall,0,-1,deadline-profile_start.wall,"pacing request");
  if (WaitUntilNative(deadline)) {
    ProfileEnd(kProfileWait, profile_start);
    return;
  }
  /* Short deadline wait: a fixed 1ms sleep on every presentation-only
   * iteration unnecessarily overshoots near deadlines. */
  double now = MonotonicSeconds();
  while (now < deadline) {
    double remaining_ms = (deadline - now) * 1000;
    if (remaining_ms > 1.5)
      SDL_Delay((Uint32)(remaining_ms - 0.5));
    else
      SDL_Delay(0);
    now = MonotonicSeconds();
  }
  ProfileEnd(kProfileWait, profile_start);
}
static double DisplayRefresh(void) {
  if (!g_window) return 60;
#if SNESRECOMP_SDL3
  const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_window));
  return mode ? mode->refresh_rate : 60;
#else
  SDL_DisplayMode mode;
  return SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(g_window), &mode) == 0
      ? mode.refresh_rate : 60;
#endif
}
/* The presentation rate the title wants right now: 0 = lockstep with the
 * simulation. */
static double WantedPresentationHz(double refresh) {
  if (!g_game->presentation_hz) return 0;
  double hz = g_game->presentation_hz(refresh);
  return hz > 0 ? hz : 0;
}
static bool PresentationDecoupled(void) { return WantedPresentationHz(0) > 0; }

/* The swap interval this host wants: 0 immediate, 1 wait for the panel, -1
 * late-swap-tearing ("adaptive" in the launcher -- sync above the refresh,
 * immediate below, so a dropped frame tears instead of halving the rate).
 * A decoupled presentation or an explicitly disabled frame delay paces
 * elsewhere and must not also wait on the driver. A lockstep game also uses
 * its own timer when the display does not match the simulation rate: waiting
 * on both clocks can otherwise stretch a game frame across two refreshes.
 * Keep the saved Off/On/Adaptive choice for a matching display. */
/* --unpaced: this run only, never written to config.ini. Pacing is host
 * presentation; the guest runs the same frames either way. */
static bool g_unpaced;
/* A scripted run on the dummy or offscreen video driver, not capturing: no one
 * can see the window, so the SDL renderer skips clearing, scaling and
 * presenting frames (SdlRenderer_EndDraw). Set once at startup. */
static bool g_present_unseen;

static int VSyncInterval(void) {
  if (PresentationDecoupled() || g_config.disable_frame_delay || g_turbo || g_unpaced) return 0;
  double refresh = DisplayRefresh();
  if (refresh > 0 && fabs(refresh - g_simulation_hz) > 1.5) return 0;
  switch (g_config.vsync) {
    case kSnesVSync_Off:      return 0;
    case kSnesVSync_Adaptive: return -1;
    default:                  return 1;
  }
}

static int WindowBaseWidth(int frame_w) {
  if (g_game->window_base_width) return g_game->window_base_width(frame_w);
  /* 4:3 on a 240-line window: 256 -> 320. */
  return (frame_w * 5 + 2) / 4;
}
static int WindowBaseHeight(void) {
  if (g_game->window_base_height) return g_game->window_base_height();
  return 240;
}

static int g_last_drawable_width, g_last_drawable_height;
static const char *g_active_config_file;
static uint64_t s_enhanced_fields_produced;
static uint64_t s_enhanced_compositions, s_game_compositions, s_ppu_compositions;
static uint64_t s_external_compositions, s_hires_compositions;
static int g_sdl_audio_mixer_volume = SNESRECOMP_SDL_MIX_MAXVOLUME;

static struct RendererFuncs g_renderer_funcs;

/* Set by the hotkeys; consumed once in the frame loop. */
static int g_savestate_menu_hotkey;
static bool g_state_menu_pad_hotkey;
static bool g_state_menu_pad_armed;
static bool g_state_menu_pad_was_held;
static int g_rewind_hotkey;
static int g_open_launcher_hotkey;   /* in_game_launcher only */
static int g_settings_menu_hotkey;   /* settings_menu only */
static uint64_t g_state_generation;
static bool g_host_replaying_frame;

bool snesrecomp_host_frame_is_live(void) {
  return !RtlSpeculativeFrame() && !g_host_replaying_frame;
}

void snesrecomp_request_exit(void) {
  if (!snesrecomp_host_frame_is_live()) return;
  SDL_Event event;
  memset(&event, 0, sizeof(event));
  event.type = SDL_QUIT;
  if (SDL_PushEvent(&event) <= 0)
    host_report_breadcrumb("host exit request could not be queued: %s", SDL_GetError());
}

/* The last field actually presented, kept so an overlay can freeze the guest
 * and still have something to draw behind itself. Sized like g_my_pixels. */
static uint8_t g_frozen_frame[kSnesDesktopMaxFrameWidth * 8 * kSnesDesktopMaxFrameHeight];
static int g_frozen_w, g_frozen_h;
/* The simulated frame the next present shows. Read by SNESRECOMP_SCREENSHOT
 * and by frame blending, which advances its kept frame once per simulated
 * frame rather than once per present. */
static unsigned g_present_frame;

#ifndef SNESRECOMP_FRAME_STAGING
#define SNESRECOMP_FRAME_STAGING 0
#endif
#if defined(SNESRECOMP_HOST_HAS_BLEND) || SNESRECOMP_FRAME_STAGING
/* Compose where reads are cheap, then upload with a write-only row copy.
 * The frozen overlay snapshot and optional OSD/blend read this frame. */
static uint8 g_frame_stage[kSnesDesktopMaxFrameWidth * 8 * kSnesDesktopMaxFrameHeight];
#endif

static GamepadInfo g_gamepad[kSnesHostPadSeats];

bool snesrecomp_host_pad_trigger_held(int seat, int right) {
  if (seat < 0 || seat >= kSnesHostPadSeats) return false;
  return (g_gamepad[seat].modifiers >> (right ? kGamepadBtn_R2 : kGamepadBtn_L2)) & 1u;
}
/* Device the launcher picked for each gamepad seat (SDL joystick id + 1, 0 =
 * any). Identical controllers - two DualSense - share a GUID, so the launcher
 * names the physical device; seats then follow that choice instead of the
 * order the pads were plugged in. Same SDL session, so the ids agree. */
static uint32 g_seat_instance[kSnesHostPadSeats];


void snesrecomp_desktop_set_widescreen(int enabled) {
  g_config.widescreen = enabled != 0;
  WriteConfigFile(g_active_config_file);
}

void snesrecomp_set_fullscreen(int mode)
{
    if (mode < 0) mode = 0;
    if (mode > 1) mode = 1;
    g_config.fullscreen = (uint8)mode;
    g_config_dirty = true;                // forces config write
    uint32_t want = (mode == 1) ? SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP : 0;
    const uint32_t fs_mask = SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_FULLSCREEN;
    g_win_flags = (g_win_flags & ~fs_mask) | want;
    SDL_SetWindowFullscreen(g_window, want);
    RefreshGameCursor(true);
}

int snesrecomp_get_fullscreen(void)
{
    return (int)g_config.fullscreen;
}

/* Forward declarations: the exported snesrecomp_set_* helpers below call
 * these, and they are defined further down the file. */
static void FrameBlendConfigure(void);
void ChangeWindowScale(int scale_step);

void snesrecomp_set_vsync(int mode)
{
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    g_config.vsync = (uint8)mode;
    g_config_dirty = true; /* forces config write */
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
    snesrecomp_opengl_set_vsync(VSyncInterval());
#endif
    if (g_renderer_funcs.Reconfigure) g_renderer_funcs.Reconfigure();
}

int snesrecomp_get_vsync(void)
{
    return (int)g_config.vsync;
}

/* Follow display changes as well as turbo without replacing the saved setting.
 * Reconfigure only when the effective interval changes. */
static void SyncPresentationVSync(bool capture_mode, bool *last_turbo,
    double *last_turbo_present, int *last_interval, double *next_check)
{
    if (capture_mode) return;
    bool cur = g_turbo != 0;
    bool turbo_changed = cur != *last_turbo;
    double now = MonotonicSeconds();
    if (!turbo_changed && now < *next_check)
        return;
    *next_check = now + 0.25;
    if (turbo_changed) {
        *last_turbo = cur;
        *last_turbo_present = 0.0;
    }
    int interval = VSyncInterval();
    if (!turbo_changed && interval == *last_interval)
        return;
    *last_interval = interval;
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
    snesrecomp_opengl_set_vsync(interval);
#endif
    if (g_renderer_funcs.Reconfigure)
        g_renderer_funcs.Reconfigure();
}

void snesrecomp_set_frame_blend(int enabled)
{
    if (g_game->frame_blend_unsupported) return;
    g_config.frame_blend = enabled != 0;
    g_config_dirty = true; /* forces config write */
    FrameBlendConfigure();
}

int snesrecomp_get_frame_blend(void)
{
    return g_config.frame_blend && !g_game->frame_blend_unsupported;
}

void snesrecomp_set_run_ahead(int frames)
{
    if (g_game->run_ahead_unsupported) return;
    if (frames < 0) frames = 0;
    g_config.run_ahead = frames;
    g_config_dirty = true; /* forces config write */
    snes_runahead_set_frames(snesrecomp_get_run_ahead());
}

int snesrecomp_get_run_ahead(void)
{
    return g_game->run_ahead_unsupported ? 0 : (int)g_config.run_ahead;
}

void snesrecomp_set_window_scale(int scale)
{
    const uint32_t fs_mask = SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_FULLSCREEN;
    if (SDL_GetWindowFlags(g_window) & fs_mask) return;
    if (scale < 1) scale = 1;
    if (scale > kMaxWindowScale) scale = kMaxWindowScale;
    g_current_window_scale = (uint8)scale;
    ChangeWindowScale(0);
    g_config.window_scale = g_current_window_scale;
    g_config_dirty = true; /* forces config write */
}

int snesrecomp_get_window_scale(void)
{
    return (int)g_config.window_scale;
}

int snesrecomp_desktop_new_renderer(void) {
  return PpuSpanRendererEnabled();
}
const char *snesrecomp_desktop_config_path(void) {
  return g_active_config_file ? g_active_config_file : "config.ini";
}

void snesrecomp_desktop_set_new_renderer(int enabled) {
  /* Legacy source API; the named build owns the provider. */
  enabled = PpuSpanRendererEnabled();
  if (enabled) g_ppu_render_flags |= kPpuRenderFlags_NewRenderer;
  else g_ppu_render_flags &= ~kPpuRenderFlags_NewRenderer;
  g_new_ppu = enabled != 0;
}

/* Presentation frame blending (config.ini [Graphics] FrameBlend, the
 * launcher's Display checkbox): each presented frame averaged with the
 * previous one, so alternate-frame flicker "transparency" reads as steady
 * translucency. The module is recomp-ui's, shared by every title. */
#if defined(SNESRECOMP_HOST_HAS_BLEND)
static RecompFrameBlend *g_blend;
/* The simulated frame whose picture the blend is currently keeping. */
static unsigned g_blend_frame;
#endif
static void FrameBlendConfigure(void) {
#if defined(SNESRECOMP_HOST_HAS_BLEND)
  if (snesrecomp_get_frame_blend() && !g_blend) g_blend = recomp_frame_blend_create();
  if (snesrecomp_get_frame_blend() && !g_blend) {
    /* Out of memory for one frame. Say so and present unblended rather
     * than silently leaving a checkbox on that does nothing. */
    fprintf(stderr, "[video] frame blending unavailable (out of memory)\n");
    g_config.frame_blend = false;
  }
  if (g_blend) recomp_frame_blend_reset(g_blend);
  g_blend_frame = 0;
  if (snesrecomp_get_frame_blend())
    host_report_breadcrumb("frame blending on ([Graphics] FrameBlend)");
#endif
}

static void GameReset(void) {
  g_enhanced_field_valid = false;
  SnesPresentationHistoryClear();
  if (g_game->on_reset) g_game->on_reset();
#if defined(SNESRECOMP_HOST_HAS_BLEND)
  if (g_blend) recomp_frame_blend_reset(g_blend);   /* never blend across a jump */
  g_blend_frame = 0;
#endif
  g_reset_clock = true;
}

/* The Reset hotkey, and the script's `reset`: one path, so a test of the
 * script command is a test of what the player presses. */
static void ConsoleReset(void) {
  host_report_breadcrumb("console reset");
  RtlReset(1);
  GameReset();
}

/* The renderer list (config.ini [Graphics] Renderer, the launcher's Renderer
 * cycle). Index 0 is Auto: SDL's own pick of render driver, exactly the
 * behaviour of a build that never had this control. "opengl" is the
 * framework's native GL presenter (GLSL presets, its own vsync switch), not
 * SDL's opengl driver, which is hidden so OpenGL does not appear twice.
 * "software" is SDL's software renderer. Everything else is an SDL render
 * driver this SDL build actually has, named for a player. */
enum { kRendererMax = 12, kRendererNameMax = 32 };
static char g_renderer_id[kRendererMax][kRendererNameMax];
static char g_renderer_label[kRendererMax][kRendererNameMax];
static const char *g_renderer_label_ptr[kRendererMax];
static int g_renderer_count;
static const char *RendererPretty(const char *id) {
  if (!strcmp(id, "direct3d"))   return "Direct3D 9";
  if (!strcmp(id, "direct3d11")) return "Direct3D 11";
  if (!strcmp(id, "direct3d12")) return "Direct3D 12";
  if (!strcmp(id, "vulkan"))     return "Vulkan";
  if (!strcmp(id, "metal"))      return "Metal";
  if (!strcmp(id, "gpu"))        return "SDL3_GPU";
  if (!strcmp(id, "software"))   return "Software";
  return id;
}
static void RendererEnumerate(void) {
  if (g_renderer_count) return;
#if SNESRECOMP_SDL_GLES2_ONLY
  /* This build intentionally exposes only SDL2's native GLES2 renderer. */
  snprintf(g_renderer_id[0], kRendererNameMax, "opengles2");
  snprintf(g_renderer_label[0], kRendererNameMax, "OpenGL ES 2");
  g_renderer_label_ptr[0] = g_renderer_label[0];
  g_renderer_count = 1;
#else
  snprintf(g_renderer_id[0], kRendererNameMax, "auto");
  snprintf(g_renderer_label[0], kRendererNameMax, "Auto");
  g_renderer_count = 1;
#ifndef __ANDROID__
  snprintf(g_renderer_id[1], kRendererNameMax, "opengl");
  snprintf(g_renderer_label[1], kRendererNameMax, "OpenGL");
  g_renderer_count = 2;
#endif
  int n = snesrecomp_sdl_num_render_drivers();
  for (int i = 0; i < n && g_renderer_count < kRendererMax; ++i) {
    const char *id = snesrecomp_sdl_render_driver_name(i);
    if (!id || !id[0]) continue;
    /* opengles2 reaches the same hardware as OpenGL through a smaller API;
     * SDL's opengl driver is the native presenter's twin. Neither is a
     * choice a player should be offered. */
    if (!strcmp(id, "opengl") || !strcmp(id, "opengles2") || !strcmp(id, "opengles"))
      continue;
    snprintf(g_renderer_id[g_renderer_count], kRendererNameMax, "%s", id);
    snprintf(g_renderer_label[g_renderer_count], kRendererNameMax, "%s", RendererPretty(id));
    g_renderer_count++;
  }
  for (int i = 0; i < g_renderer_count; ++i)
    g_renderer_label_ptr[i] = g_renderer_label[i];
#endif
}
/* The current choice as a list index. An empty [Graphics] Renderer follows
 * the older OutputMethod key, so an existing config keeps its presenter. */
static int RendererChoice(void) {
  RendererEnumerate();
  const char *want = g_config.renderer;
  if (!want[0]) {
#if SNESRECOMP_SDL_GLES2_ONLY
    want = "opengles2";
#else
    want = g_config.output_method == kOutputMethod_OpenGL ? "opengl" :
           g_config.output_method == kOutputMethod_SDLSoftware ? "software" : "auto";
#endif
  }
  for (int i = 0; i < g_renderer_count; ++i)
    if (!strcmp(g_renderer_id[i], want)) return i;
  if (strcmp(want, "auto"))
    fprintf(stderr, "[video] Renderer '%s' is not available in this build; using Auto\n", want);
  return 0;
}
/* Turn the choice into the presenter (OutputMethod) and, for the SDL
 * presenter, the render driver hint SDL reads at renderer creation. */
static void RendererApply(int choice) {
  RendererEnumerate();
  if (choice < 0 || choice >= g_renderer_count) choice = 0;
  const char *id = g_renderer_id[choice];
  snprintf(g_config.renderer, sizeof(g_config.renderer), "%s", id);
  if (!strcmp(id, "opengl"))        g_config.output_method = kOutputMethod_OpenGL;
  else if (!strcmp(id, "software")) g_config.output_method = kOutputMethod_SDLSoftware;
  else {
    g_config.output_method = kOutputMethod_SDL;
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
    /* Auto selects the shared GPU presenter, also for a GLSL shader (the
     * SDL presenter cannot run one, so a shader chosen in a launcher that
     * has no renderer setting would otherwise do nothing). Explicit SDL
     * drivers remain explicit; unavailable desktop GL falls back at
     * initialization. */
    if (!strcmp(id, "auto") &&
        (g_config.mode7.enabled || (g_config.shader && g_config.shader[0])))
      g_config.output_method = kOutputMethod_OpenGL;
#endif
    if (strcmp(id, "auto")) {
      SDL_SetHint(SDL_HINT_RENDER_DRIVER, id);
      host_report_breadcrumb("renderer request: %s ([Graphics] Renderer)", id);
    }
  }
}

static void PreparePpuFrame(void) {
  int drawable_width = 0, drawable_height = 0;
  if (g_renderer_funcs.GetOutputSize)
    g_renderer_funcs.GetOutputSize(&drawable_width, &drawable_height);
  if (drawable_width <= 0 || drawable_height <= 0)
    SDL_GetWindowSize(g_window, &drawable_width, &drawable_height);
  if (drawable_width > 0 && drawable_height > 0) {
    g_last_drawable_width = drawable_width;
    g_last_drawable_height = drawable_height;
  } else {
    drawable_width = g_last_drawable_width;
    drawable_height = g_last_drawable_height;
  }

  int fw = g_game->frame_width > 0 ? g_game->frame_width : 256;
  int fh = g_game->frame_height > 0 ? g_game->frame_height : 224;
  if (g_game->prepare_frame)
    g_game->prepare_frame(drawable_width, drawable_height, &fw, &fh);
  int max_width = g_game->native_widescreen ? kPpuMaxFrameWidth : kSnesDesktopMaxFrameWidth;
  if (fw <= 0 || fw > max_width) fw = 256;
  if (fh <= 0 || fh > kSnesDesktopMaxFrameHeight) fh = 224;
  g_snes_width = fw;
  g_snes_height = fh;
  /* Native widescreen ports rasterize directly into the widened field. */
  g_ws_extra = (g_game->native_widescreen ||
      (g_game->game_info && g_game->game_info->enhanced_render_frame)) ? (fw - 256) / 2 : 0;
  g_ws_active = g_ws_extra != 0;
  snesrecomp_desktop_set_new_renderer(PpuSpanRendererEnabled());
  if (g_config.no_sprite_limits)
    g_ppu_render_flags |= kPpuRenderFlags_NoSpriteLimits;
  else
    g_ppu_render_flags &= ~kPpuRenderFlags_NoSpriteLimits;
  /* Sprite limits remain elective; native/reference is fixed by the build.
   * Widescreen geometry is carried by PpuSetExtraSpace and the ws* fields. */
  uint32 flags = g_ppu_render_flags;
  PpuBeginDrawing(g_ppu, g_my_pixels,
                  (g_game->native_widescreen ? fw : 256) * 4, flags);
  PpuSetExtraSpace(g_ppu, g_game->native_widescreen ? (uint16_t)g_ws_extra : 0);
  /* Custom compositors own both columns through the additive hi-res hook. */
  PpuBindHiresSurface(g_ppu,
      !g_game->draw_frame || g_game->draw_hires_frame ? g_hires_pixels : NULL,
      (g_game->native_widescreen ? fw : 256) * 4);
  if (g_config.mode7.enabled && !g_game->hd_frame &&
      g_config.output_method == kOutputMethod_OpenGL) {
    if (!g_hd_capture) g_hd_capture = SnesHdCaptureCreate();
    SnesHdCaptureSetSampling(g_hd_capture,g_config.mode7.supersample);
    SnesHdCaptureBind(g_hd_capture, g_ppu, (unsigned)fh);
  } else if (g_hd_capture) {
    SnesHdCaptureBind(g_hd_capture, NULL, 0);
  }
}

// --- Scripted input ---
typedef struct {
  uint32 mask;      // button bits to hold
  int hold_frames;  // frames to hold mask (0 = release)
  int wait_frames;  // frames to wait after hold ends before next entry
  uint32 poke_addr; // script-only WRAM write address
  uint8 *poke_bytes;
  int poke_count;
  /* until/until16: WRAM condition, checked at each frame boundary. */
  uint8 cond_width;   // 1 or 2 bytes
  uint8 cond_ne;      // 0: ==, 1: !=
  uint16 cond_value;
  int cond_timeout;   // frames
  int cond_waited;
  char *dump_tag;     // dump <tag>
  uint32 host_command; // optional zero-frame presentation command
  bool save_state;   // loadstate entry instead saves, without opening a modal UI
} ScriptEntry;

/* Entry kinds carried in the high bits of ScriptEntry.mask. The zero-frame
 * kinds (until, dump, quit) run at the boundary where their wait ends and
 * then fall straight through to the next command: they consume no frame of
 * their own and leave no release frame behind. */
enum {
  kScriptLoadState = 0x80000000u,
  kScriptPoke      = 0x40000000u,
  kScriptForcePoke = 0x20000000u,
  kScriptReset     = 0x10000000u,
  kScriptUntil     = 0x08000000u,
  kScriptDump      = 0x04000000u,
  kScriptQuit      = 0x02000000u,
  kScriptHostControl = 0x01000000u,
  kScriptZeroFrame = kScriptUntil | kScriptDump | kScriptQuit | kScriptHostControl,
};
static int g_script_quit;        // quit reached: the main loop exits
static int g_script_failed;      // an until timed out: exit code 3

typedef struct {
  uint32 addr;
  uint8 *bytes;
  int count;
} ScriptForcePoke;

static ScriptEntry *g_script_entries;
static int g_script_count;
static int g_script_index;    // current entry
static int g_script_phase;    // 0=holding, 1=waiting
static int g_script_counter;  // frames left in current phase
static uint32 g_script_controllers;  // scripted ports stay connected while idle
static ScriptForcePoke *g_script_force_pokes;
static int g_script_force_poke_count;
static int g_script_force_poke_cap;

static uint32 ParseButtonMask(const char *name) {
  const char *sep = strpbrk(name, "+,|");
  if (sep) {
    uint32 mask = 0;
    const char *p = name;
    while (*p) {
      size_t len = strcspn(p, "+,|");
      char part[32];
      if (len == 0 || len >= sizeof(part))
        return 0;
      memcpy(part, p, len);
      part[len] = 0;
      mask |= ParseButtonMask(part);
      p += len;
      if (*p)
        p++;
    }
    return mask;
  }

  /* Prefix each button independently: right+p2:right+b+p2:b. The default
   * remains P1, preserving existing scripts and the oracle's P1 syntax. */
  if (name[0] == 'p' && (name[1] == '1' || name[1] == '2') && name[2] == ':')
    return (ParseButtonMask(name + 3) & 0x0fffu) << (name[1] == '2' ? 12 : 0);

  if (strcmp(name, "start")  == 0) return 0x0008;
  if (strcmp(name, "select") == 0) return 0x0004;
  if (strcmp(name, "up")     == 0) return 0x0010;
  if (strcmp(name, "down")   == 0) return 0x0020;
  if (strcmp(name, "left")   == 0) return 0x0040;
  if (strcmp(name, "right")  == 0) return 0x0080;
  if (strcmp(name, "a")      == 0) return 0x0100;
  if (strcmp(name, "b")      == 0) return 0x0001;
  if (strcmp(name, "x")      == 0) return 0x0200;
  if (strcmp(name, "y")      == 0) return 0x0002;
  if (strcmp(name, "l")      == 0) return 0x0400;
  if (strcmp(name, "r")      == 0) return 0x0800;
  fprintf(stderr, "script: unknown button '%s'\n", name);
  return 0;
}

static int ParseHexByte(const char *s, uint8 *out) {
  int hi = HexNibble(s[0]), lo = HexNibble(s[1]);
  if (hi < 0 || lo < 0)
    return 0;
  *out = (uint8)((hi << 4) | lo);
  return 1;
}

static uint8 *ParseHexBytes(uint32 addr, const char *hex, int *out_count) {
  size_t hex_len = strlen(hex);
  int byte_count = (int)(hex_len / 2);
  if ((hex_len & 1) || byte_count <= 0 || addr + byte_count > 0x20000u)
    return NULL;

  uint8 *bytes = (uint8 *)malloc((size_t)byte_count);
  if (!bytes)
    return NULL;
  for (int i = 0; i < byte_count; i++) {
    if (!ParseHexByte(hex + i * 2, &bytes[i])) {
      free(bytes);
      return NULL;
    }
  }
  *out_count = byte_count;
  return bytes;
}

static void AddScriptForcePoke(uint32 addr, uint8 *bytes, int count) {
  if (g_script_force_poke_count >= g_script_force_poke_cap) {
    g_script_force_poke_cap = g_script_force_poke_cap
        ? g_script_force_poke_cap * 2 : 8;
    g_script_force_pokes = (ScriptForcePoke *)realloc(
        g_script_force_pokes,
        (size_t)g_script_force_poke_cap * sizeof(ScriptForcePoke));
  }
  ScriptForcePoke *p = &g_script_force_pokes[g_script_force_poke_count++];
  p->addr = addr;
  p->bytes = bytes;
  p->count = count;
}

static void ApplyScriptForcePokes(void) {
  for (int i = 0; i < g_script_force_poke_count; i++) {
    ScriptForcePoke *p = &g_script_force_pokes[i];
    if (p->bytes && p->count > 0 &&
        p->addr + (uint32)p->count <= 0x20000u)
      memcpy(g_ram + p->addr, p->bytes, (size_t)p->count);
  }
}

static ScriptEntry *NewScriptEntry(int *cap) {
  if (g_script_count >= *cap) {
    *cap *= 2;
    g_script_entries = (ScriptEntry *)realloc(g_script_entries, (size_t)*cap * sizeof(ScriptEntry));
  }
  ScriptEntry *e = &g_script_entries[g_script_count++];
  memset(e, 0, sizeof(*e));
  return e;
}

/* Script grammar, one command per line, `#` comments:
 *   wait N                  frames before the next command
 *   press <buttons> [N]     hold a+b+... for N frames (default 1)
 *                           prefix P2 buttons with p2:, e.g. right+p2:right
 *   loadstate N             load save-state slot N
 *   savestate N             save slot N while the game keeps running
 *   reset                   the Reset hotkey's console reset
 *   turbo on|off            change the held-Turbo state at this frame boundary
 *   renderer toggle         invoke the renderer hotkey at this boundary
 *   poke <addr> <hex>       write WRAM bytes for one frame
 *   pokefor <addr> <hex> N  write WRAM bytes for N frames
 *   screenshot            request the ordinary desktop capture action
 *   forcepoke <addr> <hex>  write WRAM bytes every frame from now on
 *   until <addr> <op> <hex> [timeout]    block until the WRAM byte at <addr>
 *   until16 <addr> <op> <hex> [timeout]  (or LE word) compares; op is == or
 *                           !=; timeout in frames (default 36000) exits 3
 *   dump <tag>              write the scene state dump (state_dump.h) for the
 *                           frame just completed into $SNESRECOMP_DUMP_DIR
 *   quit                    exit the process
 *
 * The same file drives the snesref oracle (tools/snesref/README.md), with
 * the same per-frame meaning: every hold-type entry is followed by one idle
 * frame, and until/dump/quit consume no frames. */
static void LoadScript(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) { fprintf(stderr, "script: cannot open '%s'\n", path); return; }

  int cap = 64;
  g_script_entries = (ScriptEntry *)malloc(cap * sizeof(ScriptEntry));
  g_script_count = 0;

  char line[256];
  // pending wait accumulates between press commands
  int pending_wait = 0;
  while (fgets(line, sizeof(line), f)) {
    // strip comment and newline
    char *c = strchr(line, '#'); if (c) *c = 0;
    char cmd[64], arg1[64];
    int n = 0;
    if (sscanf(line, "%63s %63s %d", cmd, arg1, &n) < 1) continue;
    if (strcmp(cmd, "wait") == 0) {
      int frames = (sscanf(line, "%*s %d", &n) == 1) ? n : 0;
      pending_wait += frames;
    } else if (strcmp(cmd, "turbo") == 0) {
      if (sscanf(line, "%*s %63s", arg1) != 1 ||
          (strcmp(arg1, "on") != 0 && strcmp(arg1, "off") != 0)) {
        fprintf(stderr, "script: expected 'turbo on' or 'turbo off': %s", line);
        g_script_failed = g_script_quit = 1;
        continue;
      }
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptHostControl | (strcmp(arg1, "on") == 0 ? 1u : 0u);
      e->wait_frames = pending_wait;
      pending_wait = 0;
    } else if (strcmp(cmd, "screenshot") == 0) {
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptHostControl;
      e->host_command = kKeys_Screenshot;
      e->wait_frames = pending_wait;
      pending_wait = 0;
    } else if (strcmp(cmd, "renderer") == 0) {
      if (sscanf(line, "%*s %63s", arg1) != 1 || strcmp(arg1, "toggle")) {
        fprintf(stderr, "script: expected 'renderer toggle': %s", line);
        g_script_failed = g_script_quit = 1;
        continue;
      }
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptHostControl;
      e->host_command = kKeys_ToggleRenderer;
      e->wait_frames = pending_wait;
      pending_wait = 0;
    } else if (strcmp(cmd, "loadstate") == 0 || strcmp(cmd, "savestate") == 0) {
      int slot = 0;
      sscanf(line, "%*s %d", &slot);
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptLoadState | (slot & 0xF);
      e->save_state = strcmp(cmd, "savestate") == 0;
      e->hold_frames = 1;
      e->wait_frames = pending_wait;
      pending_wait = 0;
    } else if (strcmp(cmd, "reset") == 0) {
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptReset;
      e->hold_frames = 1;
      e->wait_frames = pending_wait;
      pending_wait = 0;
    } else if (strcmp(cmd, "forcepoke") == 0) {
      unsigned addr = 0;
      char hex[256] = {0};
      if (sscanf(line, "%*s %x %255s", &addr, hex) != 2)
        continue;
      int byte_count = 0;
      uint8 *bytes = ParseHexBytes(addr, hex, &byte_count);
      if (!bytes)
        continue;
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptForcePoke;
      e->hold_frames = 1;
      e->wait_frames = pending_wait;
      e->poke_addr = addr;
      e->poke_bytes = bytes;
      e->poke_count = byte_count;
      pending_wait = 0;
    } else if (strcmp(cmd, "poke") == 0 || strcmp(cmd, "pokefor") == 0) {
      unsigned addr = 0;
      char hex[256] = {0};
      int hold = 1;
      int matched = strcmp(cmd, "pokefor") == 0
          ? sscanf(line, "%*s %x %255s %d", &addr, hex, &hold)
          : sscanf(line, "%*s %x %255s", &addr, hex);
      if (matched < 2)
        continue;
      if (hold < 1)
        hold = 1;
      int byte_count = 0;
      uint8 *bytes = ParseHexBytes(addr, hex, &byte_count);
      if (!bytes)
        continue;
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptPoke;
      e->hold_frames = hold;
      e->wait_frames = pending_wait;
      e->poke_addr = addr;
      e->poke_bytes = bytes;
      e->poke_count = byte_count;
      pending_wait = 0;
    } else if (strcmp(cmd, "until") == 0 || strcmp(cmd, "until16") == 0) {
      unsigned addr = 0, value = 0;
      char op[8] = {0};
      int timeout = 36000;
      int matched = sscanf(line, "%*s %x %7s %x %d", &addr, op, &value, &timeout);
      int width = strcmp(cmd, "until16") == 0 ? 2 : 1;
      if (matched < 3 || addr + (unsigned)width > 0x20000u ||
          (strcmp(op, "==") != 0 && strcmp(op, "!=") != 0)) {
        fprintf(stderr, "script: bad %s line: %s", cmd, line);
        continue;
      }
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptUntil;
      e->poke_addr = addr;
      e->cond_width = (uint8)width;
      e->cond_ne = op[0] == '!';
      e->cond_value = (uint16)value;
      e->cond_timeout = timeout;
      e->wait_frames = pending_wait;
      pending_wait = 0;
    } else if (strcmp(cmd, "dump") == 0) {
      if (sscanf(line, "%*s %63s", arg1) != 1) continue;
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptDump;
      e->dump_tag = strdup(arg1);
      e->wait_frames = pending_wait;
      pending_wait = 0;
    } else if (strcmp(cmd, "quit") == 0) {
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = kScriptQuit;
      e->wait_frames = pending_wait;
      pending_wait = 0;
    } else if (strcmp(cmd, "press") == 0) {
      int hold = (sscanf(line, "%*s %*s %d", &n) == 1) ? n : 1;
      ScriptEntry *e = NewScriptEntry(&cap);
      e->mask = ParseButtonMask(arg1);
      if (e->mask & 0x000fffu) g_script_controllers |= 1u;
      if (e->mask & 0xfff000u) g_script_controllers |= 2u;
      e->hold_frames = hold;
      e->wait_frames = pending_wait;
      pending_wait = 0;
    } else {
      fprintf(stderr, "script: unknown command '%s'\n", cmd);
    }
  }
  fclose(f);

  if (g_script_count > 0) {
    g_script_index = 0;
    g_script_phase = 1; // start with the wait_frames of first entry
    g_script_counter = g_script_entries[0].wait_frames;
    fprintf(stderr, "script: loaded %d entries from '%s'\n", g_script_count, path);
  }
}

static bool ScriptCondHolds(const ScriptEntry *e) {
  uint16 v = g_ram[e->poke_addr];
  if (e->cond_width == 2) v |= (uint16)(g_ram[e->poke_addr + 1] << 8);
  return (v == e->cond_value) != (e->cond_ne != 0);
}

static void ScriptDump(const char *tag, unsigned frame) {
  /* SNESRECOMP_DUMP_DIR=<dir>: directory for the files written by the input script's dump
   * <tag> command; unset writes them to the current directory. */
  const char *dir = getenv("SNESRECOMP_DUMP_DIR");
  const int pitch = (g_game->native_widescreen ? g_snes_width : 256) * 4;
  int rc = snes_state_dump(dir ? dir : "", tag, g_my_pixels, pitch, g_ws_extra,
                           g_snes_height, frame);
  fprintf(stderr, "script f=%u dump %s %s\n", frame, tag, rc ? "partial" : "ok");
}

static uint32 TickScript(void) {
  ApplyScriptForcePokes();

  for (;;) {
  if (!g_script_entries || g_script_index >= g_script_count)
    return 0;

  ScriptEntry *e = &g_script_entries[g_script_index];

  if (g_script_phase == 1) {
    // waiting
    if (g_script_counter > 0) { g_script_counter--; return 0; }
    // done waiting — start hold
    g_script_phase = 0;
    g_script_counter = e->hold_frames;
  }

  if (g_script_phase == 0 && (e->mask & kScriptZeroFrame)) {
    const unsigned frame = (unsigned)snes_frame_counter;
    if (e->mask & kScriptUntil) {
      if (!ScriptCondHolds(e)) {
        if (++e->cond_waited > e->cond_timeout) {
          fprintf(stderr, "script f=%u until %05X timed out after %d frames\n",
                  frame, e->poke_addr, e->cond_timeout);
          g_script_failed = 1;
          g_script_quit = 1;
        }
        return 0;
      }
      fprintf(stderr, "script f=%u until %05X ok after %d frames\n", frame,
              e->poke_addr, e->cond_waited);
    } else if (e->mask & kScriptDump) {
      ScriptDump(e->dump_tag, frame);
    } else if (e->mask & kScriptHostControl) {
      if (e->host_command) {
        HandleCommand(e->host_command, true);
        if (e->host_command == kKeys_Screenshot)
          fprintf(stderr, "script f=%u screenshot requested\n", frame);
        else
          fprintf(stderr, "script f=%u renderer=%s\n", frame,
                  snesrecomp_desktop_new_renderer() ? "new" : "reference");
      } else {
        g_turbo = (e->mask & 1u) != 0;
        fprintf(stderr, "script f=%u turbo %s\n", frame, g_turbo ? "on" : "off");
      }
    } else {
      fprintf(stderr, "script f=%u quit\n", frame);
      g_script_quit = 1;
    }
    g_script_index++;
    if (g_script_index < g_script_count) {
      g_script_phase = 1;
      g_script_counter = g_script_entries[g_script_index].wait_frames;
    }
    if (g_script_quit) return 0;
    continue;   // zero-frame: the next command starts at this boundary
  }

  if (g_script_phase == 0) {
    if (g_script_counter > 0) {
      g_script_counter--;
      if (e->mask & kScriptLoadState) {
        if (e->save_state) snes_savestate_menu_write_slot(e->mask & 0xF);
        else RtlSaveLoad(kSaveLoad_Load, e->mask & 0xF);
        if (!e->save_state) GameReset();
        return 0;
      }
      if (e->mask & kScriptReset) {
        ConsoleReset();
        return 0;
      }
      if (e->mask & kScriptPoke) {
        if (e->poke_bytes && e->poke_count > 0 &&
            e->poke_addr + (uint32)e->poke_count <= 0x20000u)
          memcpy(g_ram + e->poke_addr, e->poke_bytes, (size_t)e->poke_count);
        return 0;
      }
      if (e->mask & kScriptForcePoke) {
        if (e->poke_bytes && e->poke_count > 0)
          AddScriptForcePoke(e->poke_addr, e->poke_bytes, e->poke_count);
        return 0;
      }
      return e->mask;
    }
    // hold done — advance
    g_script_index++;
    if (g_script_index < g_script_count) {
      e = &g_script_entries[g_script_index];
      g_script_phase = 1;
      g_script_counter = e->wait_frames;
    }
    return 0;
  }
  return 0;
  }
}

void NORETURN Die(const char *error) {
  /* Record the message before exiting: the atexit post-mortem dump
   * includes it and preserves a timestamped crash copy (see
   * host_report_has_fatal in post_mortem.c). */
  host_report_fatal(error);
  SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, g_window_title, error, NULL);
  fprintf(stderr, "Error: %s\n", error);
  exit(1);
}

static GamepadInfo *GetGamepadInfo(SDL_JoystickID id) {
  for (int i = 0; i < kSnesHostPadSeats; ++i)
    if (g_gamepad[i].joystick_id == id) return &g_gamepad[i];
  return NULL;
}

/* Seats the game declares (GameInfo num_players), 2..kSnesHostPadSeats.
 * Gamepads, config.ini and the launcher follow this count. */
static int HostConfiguredSeats(void) {
  int n = g_game && g_game->num_players > 2 ? g_game->num_players : 2;
  return n > kSnesHostPadSeats ? kSnesHostPadSeats : n;
}

/* Seats routed into the guest this frame: the declared seats the configured
 * multitaps actually reach (RtlPlayerCount). */
static int HostPadSeats(void) {
  int n = HostConfiguredSeats();
  int reach = RtlPlayerCount();
  return n > reach ? (reach < 2 ? 2 : reach) : n;
}

/* Hand seats 2.. to the multitap model. Netplay publishes remote seats
 * through the same door, so a session leaves them to it. */
static void PushExtraSeats(uint32 frame) {
  if (g_netplay_session) return;
  const int seats = HostPadSeats();
  for (int seat = 2; seat < seats; ++seat) {
    const uint16 scripted = HeadlessCapture_HasInput()
        ? HeadlessCapture_Pad((unsigned)seat, frame) : 0;
    RtlSetPadState(seat, (uint16)(g_seat_keys[seat] | g_seat_keymap[seat] |
                                  g_seat_pad[seat] | g_gamepad[seat].axis_buttons |
                                  scripted));
  }
}

void ChangeWindowScale(int scale_step) {
  if ((SDL_GetWindowFlags(g_window) & (SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED)) != 0)
    return;
  int max_scale = kMaxWindowScale;
  SDL_Rect bounds;
  int bt = -1, bl, bb, br;
  /* Both return true-on-success in SDL3 (0-on-success in SDL2); the shims
   * normalise that, and taking the display from the window also matches SDL3's
   * DisplayID model. */
  if (snesrecomp_sdl_get_display_usable_bounds(g_window, &bounds)) {
    // this call may take a while before it is reported by Windows (or not at all in my testing)
    if (!snesrecomp_sdl_get_window_borders_size(g_window, &bt, &bl, &bb, &br)) {
      // guess based on Windows 10/11 defaults
      bl = br = bb = 1;
      bt = 31;
    }
    // Allow a scale level slightly above the max that fits on screen
    int logical_width = WindowBaseWidth(g_snes_width);
    int logical_height = WindowBaseHeight();
    int mw = (bounds.w - bl - br + logical_width / 4) / logical_width;
    int mh = (bounds.h - bt - bb + logical_height / 4) / logical_height;
    max_scale = IntMin(mw, mh);
  }
  int new_scale = IntMax(IntMin(g_current_window_scale + scale_step, max_scale), 1);
  g_current_window_scale = new_scale;
  int w = new_scale * WindowBaseWidth(g_snes_width);
  int h = new_scale * WindowBaseHeight();

  SDL_SetWindowSize(g_window, w, h);
  if (bt >= 0) {
    // Center the window on top of the mouse
    int mx, my;
    snesrecomp_sdl_get_global_mouse_state(&mx, &my);
    int wx = IntMax(IntMin(mx - w / 2, bounds.x + bounds.w - bl - br - w), bounds.x + bl);
    int wy = IntMax(IntMin(my - h / 2, bounds.y + bounds.h - bt - bb - h), bounds.y + bt);
    SDL_SetWindowPosition(g_window, wx, wy);
  } else {
    SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
  }
}

#define RESIZE_BORDER 20
static SDL_HitTestResult HitTestCallback(SDL_Window *win, const SDL_Point *pt, void *data) {
  (void)data;
  uint32 flags = SDL_GetWindowFlags(win);
  if ((flags & SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP) != 0 || (flags & SDL_WINDOW_FULLSCREEN) != 0)
    return SDL_HITTEST_NORMAL;

  if ((SDL_GetModState() & KMOD_CTRL) != 0)
    return SDL_HITTEST_DRAGGABLE;

  int w, h;
  SDL_GetWindowSize(win, &w, &h);

  if (pt->y < RESIZE_BORDER) {
    return (pt->x < RESIZE_BORDER) ? SDL_HITTEST_RESIZE_TOPLEFT :
      (pt->x >= w - RESIZE_BORDER) ? SDL_HITTEST_RESIZE_TOPRIGHT : SDL_HITTEST_RESIZE_TOP;
  } else if (pt->y >= h - RESIZE_BORDER) {
    return (pt->x < RESIZE_BORDER) ? SDL_HITTEST_RESIZE_BOTTOMLEFT :
      (pt->x >= w - RESIZE_BORDER) ? SDL_HITTEST_RESIZE_BOTTOMRIGHT : SDL_HITTEST_RESIZE_BOTTOM;
  } else {
    if (pt->x < RESIZE_BORDER) {
      return SDL_HITTEST_RESIZE_LEFT;
    } else if (pt->x >= w - RESIZE_BORDER) {
      return SDL_HITTEST_RESIZE_RIGHT;
    }
  }
  return SDL_HITTEST_NORMAL;
}

/* Simulation owns this call: HDMA and the raster IRQ execute exactly once per
 * simulated frame even when that frame is not presented, and never for an
 * interpolated present. The game's draw_ppu_frame runs guest code (the
 * raster IRQ), which is why nothing else in this file may call it. */
static void CaptureSimulationFrame(unsigned number) {
  g_enhanced_field_valid = false;
  const bool pixels = PpuPixelsRequested();
  if (pixels) PreparePpuFrame();
  if (pixels && g_game->begin_sim_frame) g_game->begin_sim_frame(number);
  if (g_rtl_game_info && g_rtl_game_info->draw_ppu_frame)
    g_rtl_game_info->draw_ppu_frame();
  if (pixels && g_game->end_sim_frame) g_game->end_sim_frame(g_my_pixels, number);
  if (pixels && g_game->publish_native_field) g_game->publish_native_field(g_my_pixels, number);
  /* Produce a whole-frame output from this completed simulation, before a
   * run-ahead restore can invalidate a title's transient renderer caches.
   * Additional presents consume these pixels without rerunning guest work. */
  if (pixels && snesrecomp_execution_optimized_allowed(snesrecomp_execution_policy()) &&
      g_rtl_game_info && g_rtl_game_info->enhanced_render_frame && !PpuHiresFrame(g_ppu)) {
    const int source_width = g_game->native_widescreen ? g_snes_width : 256;
    const int copy_width = source_width < g_snes_width ? source_width : g_snes_width;
    const int source_x = (source_width - copy_width) / 2;
    const int destination_x = (g_snes_width - copy_width) / 2;
    memset(g_enhanced_field, 0, (size_t)g_snes_width * g_snes_height * 4);
    for (int y = 0; y < g_snes_height; ++y)
      memcpy(g_enhanced_field + (size_t)y * g_snes_width + destination_x,
          g_my_pixels + ((size_t)y * source_width + source_x) * 4, (size_t)copy_width * 4);
    RtlEnhancedRendererFrame frame = {0};
    frame.pixels = (uint8_t *)g_enhanced_field;
    frame.pitch = (size_t)g_snes_width * 4;
    frame.width = g_snes_width; frame.height = g_snes_height;
    frame.render_flags = g_ppu_render_flags; frame.widescreen_extra = (uint16)g_ws_extra;
    frame.default_renderer_done = 1;
    if (g_rtl_game_info->enhanced_render_frame(&frame) == kRtlEnhancedRender_Handled) {
      g_enhanced_field_valid = true;
      s_enhanced_fields_produced++;
    }
  }
}

#if defined(SNESRECOMP_NET_ROLLBACK)
static void NetplayReplayFrame(uint32_t inputs, uint32_t tick) {
  BeginFrameTiming(tick, true);
  HostProfileToken timing_start = ProfileStart();
  bool was_replaying = g_host_replaying_frame;
  g_host_replaying_frame = true;
  bool was_drawing = PpuSetPixelsRequested(false);
  if (g_game->before_run_frame) g_game->before_run_frame();
  RtlRunFrame(inputs);
  /* Raster callbacks may execute guest IRQs/HDMA. Retain those effects, but
   * neither build a native picture nor publish a discarded rollback field. */
  if (g_rtl_game_info && g_rtl_game_info->draw_ppu_frame)
    g_rtl_game_info->draw_ppu_frame();
  PpuSetPixelsRequested(was_drawing);
  g_host_replaying_frame = was_replaying;
  ProfileEnd(kProfileGuest, timing_start);
  RecordFrameTiming(false);
}
#endif

/* Run-ahead's view of the capture above. It calls this after its last
 * speculative frame and before rewinding, so the picture the player sees is
 * the speculated one rather than the frame redrawn from the rewound state.
 * The frame number is the one this iteration is about to become. */
static void RunaheadCapture(void *context, int for_picture) {
  const uint32 *frame_counter = (const uint32 *)context;
  if (for_picture) {
    CaptureSimulationFrame(*frame_counter + 1u);
    return;
  }
  /* The real frame's raster, for the guest code it runs, not for its picture:
   * no prepare, no begin/end sim frame, so a title-owned renderer's per-frame
   * capture still belongs to the speculated frame that follows. */
  if (g_rtl_game_info && g_rtl_game_info->draw_ppu_frame)
  {
    bool was_drawing = PpuSetPixelsRequested(false);
    g_rtl_game_info->draw_ppu_frame();
    PpuSetPixelsRequested(was_drawing);
  }
}

static bool HasHiresField(void) {
  return PpuHiresFrame(g_ppu) &&
      (!g_game->draw_frame || g_game->draw_hires_frame);
}

static int ComposeHiresFrame(uint8_t *dst, size_t pitch) {
  SnesHiresField field = {g_my_pixels, g_hires_pixels, g_ppu->hiresLines,
      g_ppu->renderPitch, g_ppu->hiresPitch,
      g_game->native_widescreen ? g_snes_width : 256, g_snes_height};
  if (g_game->draw_hires_frame &&
      g_game->draw_hires_frame(dst, pitch, &field, g_snes_width,
                               g_snes_height, g_present_alpha)) return 1;
  return SnesHiresPresent(dst, pitch, &field, g_snes_width);
}

static int ReserveHiresPreview(void) {
  size_t bytes = (size_t)g_snes_width * g_snes_height * 12;
  if (bytes > g_hires_preview_capacity) {
    uint8_t *p = realloc(g_hires_preview, bytes);
    if (!p) return 0;
    g_hires_preview = p;
    g_hires_preview_capacity = bytes;
  }
  return 1;
}

/* A slot's thumbnail, composed the way the player sees it. A title-owned
 * compositor (MMX's co-op renderer draws the partner over the PPU frame)
 * draws from the frame it captured, so asking it again while paused yields
 * the saved frame without touching the guest. */
static int ComposeStateThumbnail(uint32_t *dst, size_t cap, int *w, int *h) {
  size_t pixels = (size_t)g_snes_width * g_snes_height;
  if (pixels > cap) return 0;
  if (HasHiresField()) {
    if (!ReserveHiresPreview() ||
        !ComposeHiresFrame(g_hires_preview, (size_t)g_snes_width * 8)) return 0;
    SnesHiresPreview(dst, (const uint32_t *)g_hires_preview, pixels);
    *w = g_snes_width; *h = g_snes_height;
    return 1;
  }
  if (g_enhanced_field_valid) {
    memcpy(dst, g_enhanced_field, pixels * 4);
    *w = g_snes_width; *h = g_snes_height;
    return 1;
  }
  if (!g_game->draw_frame) return 0;
  if (!g_game->draw_frame((uint8 *)dst, (size_t)g_snes_width * 4, g_my_pixels,
                          g_snes_width, g_snes_height, 1.0))
    return 0;
  *w = g_snes_width; *h = g_snes_height;
  return 1;
}

/* Snapshots and their thumbnails share the same completed raster boundary. */
static void NoteStateFrame(void) {
  if (!g_snes->disableRender && g_ppu && g_ppu->renderBuffer) {
    int width = g_game->native_widescreen ? g_snes_width : 256;
    const uint32_t *frame = (const uint32_t *)g_ppu->renderBuffer;
    if (g_enhanced_field_valid) { frame = g_enhanced_field; width = g_snes_width; }
    if (HasHiresField() && ReserveHiresPreview()) {
      size_t pixels = (size_t)g_snes_width * g_snes_height;
      uint32_t *preview = (uint32_t *)(g_hires_preview + pixels * 8);
      int height;
      if (ComposeStateThumbnail(preview, pixels, &width, &height)) frame = preview;
    }
    snes_savestate_menu_note_frame(frame, width, g_snes_height);
    snes_rewind_note_framebuffer(frame, width, g_snes_height);
  }
  snes_rewind_note_frame();
  SnesRa_Frame();   /* real frames only: never called for run-ahead's speculative ones */
}

void RtlDrawPpuFrame(uint8 *pixel_buffer, size_t pitch, uint32 render_flags) {
  (void)render_flags;
  if (!pixel_buffer) return;
  g_custom_frame = false;
  if (g_present_horizontal_scale == 2 && HasHiresField()) {
    if (!ComposeHiresFrame(pixel_buffer, pitch)) Die("Invalid hi-res frame surface");
    s_hires_compositions++;
    g_custom_frame = g_game->draw_hires_frame != NULL;
    debug_server_note_composed_frame(pixel_buffer, (unsigned)pitch,
                                     g_snes_width * 2, g_snes_height);
    return;
  }
  if (g_enhanced_field_valid) {
    for (int y = 0; y < g_snes_height; ++y)
      memcpy(pixel_buffer + (size_t)y * pitch, g_enhanced_field + (size_t)y * g_snes_width,
          (size_t)g_snes_width * 4);
    s_enhanced_compositions++;
    g_custom_frame = true;
    debug_server_note_composed_frame(pixel_buffer, (unsigned)pitch,
        g_snes_width, g_snes_height);
    return;
  }
  if (g_game->draw_frame &&
      g_game->draw_frame(pixel_buffer, pitch, g_my_pixels, g_snes_width,
                         g_snes_height, g_present_alpha)) {
    g_custom_frame = true;
    s_game_compositions++;
    /* Publish what the title actually composed. The debug surface otherwise
     * captures g_ppu->renderBuffer, which for a game-owned compositor is the
     * authentic 256-column raster it composed FROM -- so a wide frame reads
     * as correct in a capture while the player is looking at something the
     * capture never saw. Trace builds only; a no-op stub otherwise. */
    debug_server_note_composed_frame(pixel_buffer, (unsigned)pitch,
                                     g_snes_width, g_snes_height);
    return;
  }
  debug_server_note_composed_frame(NULL, 0, 0, 0);
  s_ppu_compositions++;
  RtlWidescreenPresent(pixel_buffer, pitch, g_my_pixels, g_snes_width, g_snes_height);
}

/* The OSD (FPS readout, turbo, save-slot toasts) composited into the frame.
 * The framework rasterizes it for a ~3x window; the frame is 1x, so it lands
 * at half size here and the SDL/GL scale brings it back. Window-space chrome
 * is not available through the RendererFuncs contract, which is what the GL
 * presenter speaks. */
static void HdOsdRect(const uint32_t *src, int sw, int sh, int dx, int dy,
                      int w, int h, int dw, int dh) {
  if (!g_hd_osd_active || !src || w <= 0 || h <= 0) return;
  for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
    if (x + dx < 0 || x + dx >= dw || y + dy < 0 || y + dy >= dh) continue;
    uint32_t s = src[(size_t)(y * sh / h) * sw + x * sw / w];
    unsigned a = s >> 24, na = 255 - a;
    uint32_t *d = &g_hd_osd[(size_t)(y + dy) * dw + x + dx];
    unsigned oa = a + (*d >> 24) * na / 255;
    uint32_t result = oa << 24;
    for (unsigned b = 0; b < 24; b += 8)
      result |= ((((s >> b) & 255) * a + ((*d >> b) & 255) * na) / 255) << b;
    *d = result;
  }
}
static void ComposeOsd(uint8 *dst, int pitch, int dst_w, int dst_h, int scale_div) {
  const int sx = g_present_horizontal_scale;
  const uint32_t *px = NULL;
  int w = 0, h = 0;
  if (snes_osd_image(&px, &w, &h) && px && w > 0 && h > 0) {
    snes_ovl_blit_panel_rect(dst, pitch, dst_w, dst_h, px, w, h,
                             4 * sx / scale_div, 4 / scale_div, w * sx / scale_div, h / scale_div);
    HdOsdRect(px, w, h, 4 * sx / scale_div, 4 / scale_div, w * sx / scale_div, h / scale_div, dst_w, dst_h);
  }
  /* The volume bar sits at the right edge, vertically centred, while the
   * volume was just changed. */
  if (snes_osd_volume_image(&px, &w, &h) && px && w > 0 && h > 0) {
    const int bw = w * sx / scale_div, bh = h / scale_div;
    snes_ovl_blit_panel_rect(dst, pitch, dst_w, dst_h, px, w, h,
                             dst_w - bw - 4 * sx / scale_div, (dst_h - bh) / 2, bw, bh);
    HdOsdRect(px, w, h, dst_w - bw - 4 * sx / scale_div, (dst_h - bh) / 2, bw, bh, dst_w, dst_h);
  }
  snes_osd_present_done();
}

#ifdef ENABLE_ORACLE_BACKEND
/* Remap the runner's 12-bit per-player input word to the SNES hardware
 * joypad bit order the snes9x bridge expects. */
static uint16_t runner_to_snes_joypad(uint16_t r) {
  uint16_t s = 0;
  if (r & 0x001) s |= 0x8000; /* B      */
  if (r & 0x002) s |= 0x4000; /* Y      */
  if (r & 0x004) s |= 0x2000; /* SELECT */
  if (r & 0x008) s |= 0x1000; /* START  */
  if (r & 0x010) s |= 0x0800; /* UP     */
  if (r & 0x020) s |= 0x0400; /* DOWN   */
  if (r & 0x040) s |= 0x0200; /* LEFT   */
  if (r & 0x080) s |= 0x0100; /* RIGHT  */
  if (r & 0x100) s |= 0x0080; /* A      */
  if (r & 0x200) s |= 0x0040; /* X      */
  if (r & 0x400) s |= 0x0020; /* L      */
  if (r & 0x800) s |= 0x0010; /* R      */
  return s;
}
#endif

/* A presented frame as a binary PPM (see the SCREENSHOT knobs below). */
static void WritePpm(const char *path, const uint8 *pixel_buffer, int pitch,
                     int w, int h, unsigned frame, bool announce) {
  FILE *f = fopen(path, "wb");
  if (!f) {
    host_report_breadcrumb("screenshot: cannot open %s", path);
    return;
  }
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  for (int y = 0; y < h; y++) {
    const uint32_t *row = (const uint32_t *)(pixel_buffer + (size_t)y * (size_t)pitch);
    for (int x = 0; x < w; x++) {
      uint32_t p = row[x];
      fputc((p >> 16) & 0xFF, f); fputc((p >> 8) & 0xFF, f); fputc(p & 0xFF, f);
    }
  }
  fclose(f);
  /* A range dump writes hundreds of files; only the single shot is worth a
   * breadcrumb in the crash report. */
  if (announce)
    host_report_breadcrumb("screenshot: wrote %s (%dx%d) at frame %u", path, w, h, frame);
}

static void PrepareHdOsd(const SnesHdFrame *hd,int width,int height) {
  SnesHdView view;
  g_hd_osd_active = g_config.mode7.enabled && !snesrecomp_get_frame_blend() && hd &&
      SnesHdFrameView(hd,&view) && view.width==(unsigned)width && view.height==(unsigned)height;
  bool atlas = !hd && g_config.mode7.enabled && !snesrecomp_get_frame_blend() && g_game->render_hd_surface;
  if (atlas) { memset(&view,0,sizeof(view)); view.width=width; view.height=height; g_hd_osd_active=true; }
  if(g_hd_osd_active && (size_t)view.width*view.height>g_hd_osd_capacity) {
    size_t count=(size_t)view.width*view.height;
    uint32_t *resized=realloc(g_hd_osd,count*4);
    if(resized) {g_hd_osd=resized;g_hd_osd_capacity=count;}
    else g_hd_osd_active=false;
  }
  if(g_hd_osd_active) {
    if(atlas) memset(g_hd_osd,0,(size_t)view.width*view.height*4);
    else for(unsigned y=0;y<view.height;++y)
      memcpy(g_hd_osd+y*view.width,view.lines[y].overlay,view.width*4);
  }
}

static void DrawPpuFrameWithPerfImpl(void);
/* The first completed presentation gets a breadcrumb, so launch-to-first-
 * frame is one subtraction in any host log (docs/WINDOWS_STARTUP_TIMING.md). */
static void DrawPpuFrameWithPerf(void) {
  static bool presented;
  if (presented) { DrawPpuFrameWithPerfImpl(); return; }
  const double start = MonotonicSeconds();
  DrawPpuFrameWithPerfImpl();
  presented = true;
  host_report_breadcrumb("video first frame presented: frame=%u present_ms=%.3f",
                         g_present_frame, (MonotonicSeconds() - start) * 1000.0);
}
static void DrawPpuFrameWithPerfImpl(void) {
  FrameTiming *timing_prior = BeginFrameTimingPresent(g_present_frame);
  HostProfileToken profile_start = ProfileStart();
  if (g_game->present_frame) {
    int drawable_width, drawable_height;
    SnesDesktopPresentSurface surface = {0};
    g_renderer_funcs.GetOutputSize(&drawable_width, &drawable_height);
    if (g_game->present_frame(g_my_pixels,
        g_game->native_widescreen ? g_snes_width : 256, g_snes_height,
        drawable_width, drawable_height, &surface)) {
      if (!surface.pixels || surface.width <= 0 || surface.height <= 0 ||
          surface.width > 16384 || surface.height > 16384 ||
          surface.pitch < (size_t)surface.width * 4)
        Die("Invalid game presentation surface");
      SetPresenterDotScale(1);
      uint8_t *destination = NULL;
      int pitch;
      g_renderer_funcs.BeginDraw(surface.width, surface.height, &destination, &pitch);
      if (destination) {
        s_external_compositions++;
        for (int y = 0; y < surface.height; ++y)
          memcpy(destination + (size_t)y * pitch,
              (const uint8_t *)surface.pixels + (size_t)y * surface.pitch,
              (size_t)surface.width * 4);
        const SnesHdFrame *hd = g_game->present_hd && g_game->hd_frame ? g_game->hd_frame() : NULL;
        if (g_game->present_hd) PrepareHdOsd(hd, surface.width, surface.height);
        SnesPresentationHistoryRecord(destination, pitch, surface.width, surface.height);
        ComposeOsd(destination, pitch, surface.width, surface.height, 1);
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
        if (g_config.output_method == kOutputMethod_OpenGL && g_hd_osd_active)
          snesrecomp_opengl_set_hd(hd, g_hd_osd, surface.width * 4);
#endif
        g_hd_osd_active = false;
        debug_server_note_composed_frame(destination, (unsigned)pitch,
            surface.width, surface.height);
        FrameDump_Present(g_present_frame, destination, pitch, surface.width, surface.height);
      }
      ProfileEnd(kProfileCompose, profile_start);
      profile_start = ProfileStart();
      g_renderer_funcs.EndDraw();
      if (!SnesSecondaryViewsPresent(g_window, g_my_pixels,
          g_game->native_widescreen ? g_snes_width : 256, g_snes_height, g_game->secondary_view))
        Die("Unable to present a player view");
      ProfileEnd(kProfilePresent, profile_start);
      EndFrameTimingPresent(timing_prior);
#if SNESRECOMP_STANDARD_REVIEW
      StandardReviewPresented();
#endif
      return;
    }
  }
  /* The completed simulation owns raster dimensions and line marks. A
   * present must not rebind its buffers to a newer window size. */
  SetPresenterDotScale(HasHiresField() ? 2 : 1);
  const int present_width = g_snes_width * g_present_horizontal_scale;
  const int render_scale = 1;
  uint8 *present_buffer = 0;
  int present_pitch = 0;

  g_renderer_funcs.BeginDraw(present_width * render_scale,
                             g_snes_height * render_scale,
                             &present_buffer, &present_pitch);
  ProfileEnd(kProfileAcquire, profile_start);
  if (!present_buffer) {
    g_renderer_funcs.EndDraw();
    EndFrameTimingPresent(timing_prior);
    return;
  }

  /* LLE composes directly into the presenter's mapped buffer except while
   * blending. HLE stages every supported frame in cached host memory: even
   * without blending, the frozen overlay snapshot reads the whole frame.
   * Reading a write-combined texture can dominate this service. Preserve the
   * draw/blend/snapshot/OSD order and upload the same bytes once at the end. */
  uint8 *pixel_buffer = present_buffer;
  int pitch = present_pitch;
#if defined(SNESRECOMP_HOST_HAS_BLEND) || SNESRECOMP_FRAME_STAGING
  const size_t frame_bytes = (size_t)(present_width * render_scale) *
                             (size_t)(g_snes_height * render_scale) * 4u;
  bool staged = SNESRECOMP_FRAME_STAGING &&
                frame_bytes <= sizeof(g_frame_stage);
#if defined(SNESRECOMP_HOST_HAS_BLEND)
  const bool blending = snesrecomp_get_frame_blend() && g_blend &&
                        frame_bytes <= sizeof(g_frame_stage);
  staged |= blending;
#endif
  if (staged) {
    pixel_buffer = g_frame_stage;
    pitch = present_width * render_scale * 4;
  }
#endif

  profile_start = ProfileStart();
  RtlDrawPpuFrame(pixel_buffer, pitch, g_ppu_render_flags);
  SnesPresentationHistoryRecord(pixel_buffer, pitch, present_width, g_snes_height);
#if defined(SNESRECOMP_HOST_HAS_BLEND)
  /* The shared blend keeps the UNBLENDED frame, so the mix never feeds back
   * on itself, and the PPU's own renderBuffer stays pure for thumbnails.
   *
   * EVERY present is blended, but the kept frame advances only on the present
   * that carries a new simulated frame. The pairing the effect is about is two
   * consecutive GUEST frames; a host with a decoupled presentation clock shows
   * one guest frame more than once, and letting those extra presents advance
   * the reference would average a frame with an interpolated version of
   * itself. This gate used to read `g_present_alpha >= 1`, which switched the
   * feature off entirely for such a host -- measured on Super Metroid, whose
   * presenter runs at the display rate against a 60.0988 Hz guest: the weight
   * never reached 1 across 2,481 presents, so every frame came out identical
   * with the setting on and off while the launcher reported it on. */
  if (blending) {
    const int w = present_width * render_scale, h = g_snes_height * render_scale;
    if (g_present_frame != g_blend_frame) {
      recomp_frame_blend_apply(g_blend, pixel_buffer, w, h, (size_t)pitch);
      g_blend_frame = g_present_frame;
    } else {
#if defined(RECOMP_FRAME_BLEND_HAS_HOLDING)
      recomp_frame_blend_apply_holding(g_blend, pixel_buffer, w, h,
                                       (size_t)pitch);
#else
      /* An older recomp-ui pin has no holding entry point. Blend anyway --
       * the reference advances on this present too, so a re-presented guest
       * frame is averaged with an interpolated version of itself. Slightly
       * more smear than the effect asks for, and still far better than the
       * checkbox doing nothing. */
      recomp_frame_blend_apply(g_blend, pixel_buffer, w, h, (size_t)pitch);
#endif
    }
  }
#endif
  /* Keep a copy of what was just presented. An overlay freezes the guest, and
   * the backdrop behind it has to come from somewhere that is NOT another
   * call to the game's draw_ppu_frame -- that runs guest code, so calling it
   * from a modal loop pushes an interrupt frame every 8ms into a guest that
   * is not executing. That is what locked Super Metroid up when the
   * save-state browser was opened. */
  {
    const int rows = g_snes_height * render_scale;
    const int row_bytes = present_width * render_scale * 4;
    if (rows > 0 && row_bytes > 0 &&
        (size_t)rows * (size_t)row_bytes <= sizeof(g_frozen_frame)) {
      for (int y = 0; y < rows; y++)
        memcpy(g_frozen_frame + (size_t)y * (size_t)row_bytes,
               pixel_buffer + (size_t)y * (size_t)pitch, (size_t)row_bytes);
      g_frozen_w = present_width * render_scale;
      g_frozen_h = rows;
    }
  }
  const SnesHdFrame *hd = NULL;
  if (g_present_horizontal_scale == 1 && g_config.mode7.enabled && !snesrecomp_get_frame_blend()) {
    hd = g_game->hd_frame ? g_game->hd_frame() :
         !g_custom_frame ? SnesHdCaptureFrame(g_hd_capture) : NULL;
  }
  PrepareHdOsd(hd, present_width * render_scale, g_snes_height * render_scale);
  if (!HeadlessCapture_Enabled())   /* OSD/toasts stay out of captured footage */
    ComposeOsd(pixel_buffer, pitch, present_width * render_scale,
               g_snes_height * render_scale, 2);
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  if (g_config.output_method == kOutputMethod_OpenGL && g_hd_osd_active)
    snesrecomp_opengl_set_hd(hd, g_hd_osd, present_width * render_scale * 4);
#endif
  g_hd_osd_active = false;
  /* Use the same completed simulation index as the common WRAM dumper. */
  const uint32 dump_frame = snes_frame_counter ? snes_frame_counter - 1 : 0;
  FrameDump_Present(dump_frame, pixel_buffer, pitch,
                    present_width * render_scale, g_snes_height * render_scale);
  FrameDump_Ppu(dump_frame, g_ppu);
  debug_server_publish_raster_frame(dump_frame);
  const char *review_picture = SnesReviewTakePicture();
  if (review_picture)
    WritePpm(review_picture, pixel_buffer, pitch, present_width * render_scale,
             g_snes_height * render_scale, g_present_frame, true);
  /* SNESRECOMP_SCREENSHOT=<path.ppm> [SNESRECOMP_SCREENSHOT_FRAME=<n>]: write
   * the frame presented at simulated frame n (default: the first) as a PPM,
   * OSD included: it is what the player sees, not the bare field.
   * The doctrine says screenshot before asserting anything about visible
   * state, and a headless run (SDL_VIDEODRIVER=dummy) has no other way to
   * produce one. A black-frame report is then a file, not a description. */
  {
    static int shot_done;
    static long shot_frame = -2;
    if (shot_frame == -2) {
      const char *v = HostGetenv("SCREENSHOT_FRAME");
      shot_frame = v ? strtol(v, NULL, 0) : 1;
    }
    const char *path = shot_done ? NULL : HostGetenv("SCREENSHOT");
    if (path && (long)g_present_frame >= shot_frame) {
      WritePpm(path, pixel_buffer, pitch, present_width * render_scale,
               g_snes_height * render_scale, g_present_frame, true);
      shot_done = 1;
    }
  }
  /* SNESRECOMP_SCREENSHOT_DIR=<dir> [SNESRECOMP_SCREENSHOT_FROM=<a>]
   * [SNESRECOMP_SCREENSHOT_TO=<b>]: every PRESENT while the simulated frame
   * is in a..b, as <dir>/present_NNNNNN.ppm, plus <dir>/presents.csv listing
   * present, frame and the interpolation weight each one was drawn with.
   *
   * Per present, not per simulated frame, and that is the whole point. A
   * flicker is a claim about the RELATION between consecutive presents; a
   * host with a decoupled presentation clock can present the same simulated
   * frame twice with different weights, and a per-frame dump hides exactly
   * the pair that differs. The frame numbers still index the guest timeline,
   * so a range picks a scene the same way the snesref oracle's
   * SNESREF_FRAME_DUMP_FROM/_TO does.
   *
   * SNESRECOMP_PRESENT_LOG=<path.csv> writes the same table WITHOUT the
   * pictures, so a whole session can be scanned for the one present that is
   * wrong before dumping anything. */
  {
    static const char *dir, *log_path;
    static long from = -1, to = -1;
    static unsigned presents;
    static FILE *csv;
    if (from == -1) {
      dir = HostGetenv("SCREENSHOT_DIR");
      if (dir && !dir[0]) dir = NULL;
      log_path = HostGetenv("PRESENT_LOG");
      if (log_path && !log_path[0]) log_path = NULL;
      const char *v = HostGetenv("SCREENSHOT_FROM");
      from = v ? strtol(v, NULL, 0) : 0;
      v = HostGetenv("SCREENSHOT_TO");
      to = v ? strtol(v, NULL, 0) : LONG_MAX;
    }
    if ((dir || log_path) && (long)g_present_frame >= from &&
        (long)g_present_frame <= to) {
      char path[1024];
      const int w = present_width * render_scale, h = g_snes_height * render_scale;
      if (!csv) {
        if (log_path) snprintf(path, sizeof(path), "%s", log_path);
        else snprintf(path, sizeof(path), "%s/presents.csv", dir);
        csv = fopen(path, "w");
        if (csv) fprintf(csv, "present,frame,alpha,crc32,luma\n");
      }
      if (csv) {
        /* A checksum and a mean over the pixels actually presented. Enough on
         * their own to find a one-frame corruption or a duplicated present in
         * a run too long to dump: scan for a luma outlier against its
         * neighbours, then re-run the range with SCREENSHOT_DIR for pictures. */
        uint32_t crc = 0;
        double sum = 0;
        for (int y = 0; y < h; y++) {
          const uint8_t *row = pixel_buffer + (size_t)y * (size_t)pitch;
          crc = crc32_update(crc, row, (size_t)w * 4);
          const uint32_t *px = (const uint32_t *)row;
          for (int x = 0; x < w; x++)
            sum += ((px[x] >> 16) & 0xFF) + ((px[x] >> 8) & 0xFF) + (px[x] & 0xFF);
        }
        fprintf(csv, "%u,%u,%.4f,%08x,%.3f\n", presents, g_present_frame,
                g_present_alpha, crc, sum / (3.0 * w * h));
        fflush(csv);
      }
      if (dir) {
        snprintf(path, sizeof(path), "%s/present_%06u.ppm", dir, presents);
        WritePpm(path, pixel_buffer, pitch, w, h, g_present_frame, false);
      }
      ++presents;
    }
  }


#if defined(SNESRECOMP_HOST_HAS_BLEND) || SNESRECOMP_FRAME_STAGING
  /* One linear, write-only copy into the presenter's buffer -- the access
   * pattern write-combined memory is good at. */
  if (staged) {
    const int rows = g_snes_height * render_scale;
    const int row_bytes = present_width * render_scale * 4;
    for (int y = 0; y < rows; y++)
      memcpy(present_buffer + (size_t)y * (size_t)present_pitch,
             pixel_buffer + (size_t)y * (size_t)pitch, (size_t)row_bytes);
  }
#endif

  ProfileEnd(kProfileCompose, profile_start);
  profile_start = ProfileStart();
  g_renderer_funcs.EndDraw();
  ProfileEnd(kProfilePresent, profile_start);
  if (!SnesSecondaryViewsPresent(g_window, g_my_pixels,
      g_game->native_widescreen ? g_snes_width : 256, g_snes_height, g_game->secondary_view))
    Die("Unable to present a player view");
  EndFrameTimingPresent(timing_prior);
#if SNESRECOMP_STANDARD_REVIEW
  StandardReviewPresented();
#endif
}

/* Seat-0 input word the overlays navigate with — the same sources the guest
 * gets, minus the script (an overlay is a human facility). */
static uint32 OverlayNavInputs(void) {
  return g_input_state | g_pad_buttons | g_gamepad[0].axis_buttons
#ifdef __ANDROID__
      | snesrecomp_android_buttons()
#endif
      ;
}

/* Controller and joystick events, in ONE place, because the overlays' modal
 * pumps must see them too. They did not: the save-state browser's loop
 * handled quit and keyboard events only, so a pad's d-pad, B and shoulders
 * never reached the panel while it was open. A controller player pressed
 * Select+R, the guest froze as designed, and then nothing they pressed did
 * anything -- which reads as "the save-state menu freezes the game". A
 * keyboard player never saw it, and the headless self-test injects pad words
 * below the event layer, so it never saw it either. Returns true when the
 * event was one of ours. */
static bool HandleDeviceEvent(const SDL_Event *event) {
  if (g_window) {
    g_mouse_buttons = keybinds_mouse_event(g_mouse_buttons, SDL_GetWindowID(g_window), event);
    RefreshGameCursor(false);
  }
  GamepadInfo *gi;
  switch (event->type) {
  case SDL_CONTROLLERDEVICEADDED:
    OpenOneGamepad(event->cdevice.which);
    return true;
  case SDL_CONTROLLERDEVICEREMOVED:
    gi = GetGamepadInfo(SNESRECOMP_SDL_EVENT_DEVICE(*event));
    if (gi) {
      for (int button = 0; button < kGamepadBtn_Count; ++button)
        if ((gi->modifiers & (1u << button)) && gi->last_cmd[button])
          HandleGamepadInput(gi, button, false);
      memset(gi, 0, sizeof(GamepadInfo));
      gi->joystick_id = -1;
    }
    return true;
  case SDL_CONTROLLERAXISMOTION:
    gi = GetGamepadInfo(SNESRECOMP_SDL_EVENT_AXIS_DEVICE(*event));
    if (gi)
      HandleGamepadAxisInput(gi, SNESRECOMP_SDL_EVENT_AXIS(*event),
                             SNESRECOMP_SDL_EVENT_AXIS_VALUE(*event));
    return true;
  case SDL_CONTROLLERBUTTONDOWN:
  case SDL_CONTROLLERBUTTONUP:
    gi = GetGamepadInfo(SNESRECOMP_SDL_EVENT_BUTTON_DEVICE(*event));
    if (gi) {
      int b = RemapSdlButton(SNESRECOMP_SDL_EVENT_BUTTON(*event));
      if (b >= 0)
        HandleGamepadInput(gi, b, event->type == SDL_CONTROLLERBUTTONDOWN);
    }
    return true;
  /* Unmapped joysticks (no SDL_GameController mapping): the raw Steam
   * virtual gamepad layout is the standard Xbox button order. */
  case SDL_JOYDEVICEADDED:
    OpenOneJoystick(event->jdevice.which);
    return true;
  case SDL_JOYDEVICEREMOVED:
    gi = GetGamepadInfo(event->jdevice.which);
    if (gi && gi->raw_joystick) {
      for (int button = 0; button < kGamepadBtn_Count; ++button)
        if ((gi->modifiers & (1u << button)) && gi->last_cmd[button])
          HandleGamepadInput(gi, button, false);
      if (gi->joystick) SDL_JoystickClose(gi->joystick);
      memset(gi, 0, sizeof(GamepadInfo));
      gi->joystick_id = -1;
    }
    return true;
  case SDL_JOYAXISMOTION:
    gi = GetGamepadInfo(event->jaxis.which);
    if (gi && gi->raw_joystick)
      HandleGamepadAxisInput(gi, event->jaxis.axis, event->jaxis.value);
    return true;
  case SDL_JOYBUTTONDOWN:
  case SDL_JOYBUTTONUP:
    gi = GetGamepadInfo(event->jbutton.which);
    if (gi && gi->raw_joystick && event->jbutton.button < 15) {
      static const uint8 raw_buttons[] = {
        kGamepadBtn_A, kGamepadBtn_B, kGamepadBtn_X, kGamepadBtn_Y,
        kGamepadBtn_Back, kGamepadBtn_Guide, kGamepadBtn_Start,
        kGamepadBtn_L3, kGamepadBtn_R3, kGamepadBtn_L1, kGamepadBtn_R1,
        kGamepadBtn_DpadUp, kGamepadBtn_DpadDown,
        kGamepadBtn_DpadLeft, kGamepadBtn_DpadRight
      };
      HandleGamepadInput(gi, raw_buttons[event->jbutton.button],
                         event->type == SDL_JOYBUTTONDOWN);
    }
    return true;
  default:
    return false;
  }
}

/* True while a panel owns the screen. Pad buttons bound to system commands
 * (a state load on a gamepad button, say) are dropped meanwhile: the browser
 * is asking which state to load, and a load behind it is the same class of
 * bug as F1 through HandleInput. Controller bits still flow, so the panel
 * can be navigated. */
static bool g_overlay_modal;

/* The desktop pointer belongs to interactive UI, not the game image. SDL
 * focus keeps it usable outside the game and over other application windows;
 * no capture, relative motion or mouse-button routing changes are needed. */
static void RefreshGameCursor(bool force) {
  if (!g_window) return;
  const bool visible = g_overlay_modal ||
      SDL_GetKeyboardFocus() != g_window || SDL_GetMouseFocus() != g_window;
  if (force || visible != g_cursor) {
    snesrecomp_sdl_show_cursor(visible);
    g_cursor = visible;
  }
}

static void SetOverlayModal(bool modal) {
  g_overlay_modal = modal;
  /* The launcher may have changed SDL's cursor while it owned its window. */
  RefreshGameCursor(true);
}

static void SetAudioPaused(bool paused);
static void ResetAudioTimeline(void);

/* Buttons still held when a panel closed, masked from the guest until each
 * is released. The button that closed the panel must not also act in the
 * game: B closes rewind and B is jump or fire in most titles, so a frame of
 * it leaking is a jump the player did not make. The save-state browser's
 * module carries this guard for itself (snes_savestate_menu_filter_guest_input);
 * the rewind module does not, so the host applies it to both. */
static uint32 g_overlay_release_mask;
static void OverlayNoteClosed(void) {
  g_overlay_release_mask |= OverlayNavInputs();
}
static uint32 OverlayFilterGuestInput(uint32 inputs) {
  g_overlay_release_mask &= inputs;   /* a released button drops out */
  return inputs & ~g_overlay_release_mask;
}

/* The overlays' event pump. Quit ends the run; a key press goes to the panel
 * through `key_down` and never through HandleInput; a key release still
 * reaches HandleInput so a direction held across the close does not stick
 * in the guest afterwards; and every controller event is handled exactly as
 * the main loop handles it. */
static void PadPollerLatch(void);
static void PumpOverlayEvents(bool *running, void (*key_down)(int key, int repeat)) {
  SDL_Event event;
  while (SDL_PollEvent(&event)) {
    if (HandleDeviceEvent(&event))
      continue;
    switch (event.type) {
    case SDL_QUIT:
      *running = false;
      break;
    case SDL_KEYDOWN:
      key_down(SNESRECOMP_SDL_EVENT_KEY(event), SNESRECOMP_SDL_EVENT_REPEAT(event));
      break;
    case SDL_KEYUP:
      HandleInput(SNESRECOMP_SDL_EVENT_KEY(event), SNESRECOMP_SDL_EVENT_MOD(event), false);
      break;
    default:
      break;
    }
  }
  PadPollerLatch();
  /* Both panels consume SNES control bits too (the browser navigates; in
   * rewind A commits and B closes), so a keyboard player's buttons must reach
   * them, from the same physical keys as in the game: keybinds.ini by
   * scancode, read the way the main loop reads it. The [KeyMap] controls this
   * used before name keycodes, not key positions, so on a QWERTZ keyboard the
   * browser took Z for B while the game's B is the key labelled Y, and rewind
   * got no keyboard buttons at all. Only controls: slot/reset hotkeys must not
   * change the guest behind a modal panel. */
  PollLocalControls(snesrecomp_sdl_get_keyboard_state());
}

/* True when `key` is the physical key keybinds.ini gives one of player 1's
 * SNES buttons while the keyboard plays player 1: the pad word then already
 * carries it, and a panel must not act on the key event a second time. */
static bool KeyIsPadControl(int key) {
  uint8_t keys[SDL_SCANCODE_COUNT] = {0};
  const SDL_Scancode sc = snesrecomp_sdl_scancode_from_key(key);
  if (g_config.player_src[0] != 1 || sc <= SDL_SCANCODE_UNKNOWN || sc >= SDL_SCANCODE_COUNT)
    return false;
  keys[sc] = 1;
  return keybinds_read_player_runner(keys, 1) != 0;
}

/* Controller gestures, from config.ini [Controller]: RewindGesture (default
 * Select+R3) and, for a host that offers the in-game launcher,
 * LauncherGesture (default Select+L3); "none" disables either. Pad buttons
 * joined with '+': the SNES names (b y select start up down left right a x l
 * r) come from seat 0's input word, and l3/r3 -- which the SNES pad has no
 * bit for -- from the gamepad's own held-button set. A gesture of fewer than
 * two buttons is refused: one ordinary button pressed in the middle of a
 * fight is not a gesture, which is how a per-game host once opened rewind on
 * a boost dash. */
typedef struct PadGesture {
  uint16 pad;      /* SNES_PAD_* bits, all required */
  uint32 raw;      /* kGamepadBtn_* bits, all required */
  bool ok;
  bool was_held;
} PadGesture;
static PadGesture g_rewind_gesture;
static PadGesture g_launcher_gesture;
static PadGesture g_settings_gesture;   /* settings_menu only */

/* Lower-cased `spec` into bits; returns the number of buttons, or -1 when a
 * name is not a button. */
static int PadGestureParse(const char *spec, uint16 *pad, uint32 *raw,
                           const char *tag, const char *key) {
  static const struct { const char *name; uint16 bit; } kNames[] = {
    { "b", SNES_PAD_B }, { "y", SNES_PAD_Y }, { "select", SNES_PAD_SELECT },
    { "back", SNES_PAD_SELECT }, { "start", SNES_PAD_START },
    { "up", SNES_PAD_UP }, { "down", SNES_PAD_DOWN }, { "left", SNES_PAD_LEFT },
    { "right", SNES_PAD_RIGHT }, { "a", SNES_PAD_A }, { "x", SNES_PAD_X },
    { "l", SNES_PAD_L }, { "r", SNES_PAD_R },
  };
  int bad = 0, held = 0;
  *pad = 0;
  *raw = 0;
  for (const char *p = spec; *p; ) {
    char tok[24];
    size_t n = 0;
    while (*p == ' ' || *p == '+') ++p;
    while (*p && *p != '+' && *p != ' ' && n + 1 < sizeof(tok))
      tok[n++] = *p++;
    tok[n] = '\0';
    while (*p && *p != '+') ++p;
    if (!tok[0]) continue;
    if (!strcmp(tok, "r3")) { *raw |= 1u << kGamepadBtn_R3; held++; continue; }
    if (!strcmp(tok, "l3")) { *raw |= 1u << kGamepadBtn_L3; held++; continue; }
    int hit = 0;
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); ++i) {
      if (strcmp(tok, kNames[i].name)) continue;
      *pad |= kNames[i].bit;
      held++;
      hit = 1;
      break;
    }
    if (!hit) {
      fprintf(stderr, "[%s] unknown button \"%s\" in [Controller] %s\n", tag, tok, key);
      bad = 1;
    }
  }
  return bad ? -1 : held;
}

static void PadGestureConfigure(PadGesture *g, const char *configured,
                                const char *fallback, const char *tag,
                                const char *key) {
  char spec[64];
  memset(g, 0, sizeof(*g));
  snprintf(spec, sizeof(spec), "%s", configured && configured[0] ? configured : fallback);
  for (char *c = spec; *c; c++)
    if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
  if (!strcmp(spec, "none")) {
    fprintf(stderr, "[%s] pad gesture disabled ([Controller] %s = none)\n", tag, key);
    return;
  }
  if (PadGestureParse(spec, &g->pad, &g->raw, tag, key) < 2) {
    fprintf(stderr, "[%s] \"%s\" is not a usable gesture; using %s\n", tag, spec, fallback);
    char def[64];
    snprintf(def, sizeof(def), "%s", fallback);
    for (char *c = def; *c; c++)
      if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
    PadGestureParse(def, &g->pad, &g->raw, tag, key);
  }
  g->ok = true;
}

/* Edge-triggered: true on the frame the whole gesture becomes held. */
static bool PadGesturePressed(PadGesture *g) {
  if (!g->ok) return false;
  const uint32 pad = OverlayNavInputs();
  const uint32 raw = g_gamepad[0].modifiers;
  const bool held = (pad & g->pad) == g->pad && (raw & g->raw) == g->raw;
  const bool pressed = held && !g->was_held;
  g->was_held = held;
  return pressed;
}

/* Opt-in controller polling thread: pad_poller.h. SDL3 desktop only (SDL2
 * documents no thread safety for its joystick update; macOS reads IOKit on the
 * thread's own run loop). The guest's input is still assembled from events
 * drained at the top of each frame; only direct state reads use the snapshot. */
#if SNESRECOMP_SDL3 && !defined(__ANDROID__) && !defined(__APPLE__)
#define SNESRECOMP_PAD_POLLER 1
#else
#define SNESRECOMP_PAD_POLLER 0
#endif
static bool g_pad_poller_active;
static SnesPadPollSnapshot g_pad_latched;   /* main-thread copy, one per drain */
#if SNESRECOMP_PAD_POLLER
static SnesPadPollExchange g_pad_exchange;
static SDL_Thread *g_pad_poller;
static SDL_AtomicInt g_pad_poller_stop;
static uint64_t g_pad_poll_count, g_pad_poll_slow, g_pad_poll_max_ns;

static void PadPollerSnapshot(SnesPadPollSnapshot *out) {
  out->count = 0;
  int count = 0;
  SDL_JoystickID *ids = SDL_GetJoysticks(&count);
  for (int i = 0; ids && i < count && out->count < kSnesPadPollDevices; ++i) {
    SnesPadPollDevice *d = &out->device[out->count];
    memset(d, 0, sizeof(*d));
    d->id = (int32_t)ids[i];
    SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[i]);
    if (pad) {
      d->gamepad = 1;
      for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && b < 32; ++b)
        if (SDL_GetGamepadButton(pad, (SDL_GamepadButton)b)) d->buttons |= 1u << b;
      for (int a = 0; a < kSnesPadPollAxes; ++a)
        d->axes[a] = SDL_GetGamepadAxis(pad, (SDL_GamepadAxis)a);
    } else {
      SDL_Joystick *joy = SDL_GetJoystickFromID(ids[i]);
      if (!joy) continue;   /* not opened by the host */
      const int axes = SDL_GetNumJoystickAxes(joy);
      for (int a = 0; a < axes && a < kSnesPadPollAxes; ++a)
        d->axes[a] = SDL_GetJoystickAxis(joy, a);
    }
    out->count++;
  }
  SDL_free(ids);
}

static int SDLCALL PadPollerMain(void *unused) {
  (void)unused;
  while (!SDL_GetAtomicInt(&g_pad_poller_stop)) {
    const Uint64 start = SDL_GetTicksNS();
    SDL_UpdateJoysticks();
    const Uint64 spent = SDL_GetTicksNS() - start;
    g_pad_poll_count++;
    if (spent > g_pad_poll_max_ns) g_pad_poll_max_ns = spent;
    if (spent > 4000000) g_pad_poll_slow++;
    PadPollerSnapshot(SnesPadPollExchange_Back(&g_pad_exchange));
    SnesPadPollExchange_Publish(&g_pad_exchange);
    SDL_DelayNS(2000000);   /* 500 Hz: at least as fresh as once per frame */
  }
  return 0;
}
#endif

/* Before SDL_Init: the hint must be in place when joysticks start. */
static void PadPollerConfigure(bool capture_mode) {
  const bool wanted = SnesHostSwitch(HostGetenv("CONTROLLER_THREAD"), g_config.controller_thread);
  if (!wanted) return;
#if SNESRECOMP_PAD_POLLER
  if (capture_mode) return;
  SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "0");
  g_pad_poller_active = true;
#else
  (void)capture_mode;
  host_report_breadcrumb("controller thread: not available in this build (SDL3 "
                         "desktop, not macOS); polling on the main thread");
#endif
}

static void PadPollerStart(void) {
#if SNESRECOMP_PAD_POLLER
  if (!g_pad_poller_active) return;
  SnesPadPollExchange_Init(&g_pad_exchange);
  SDL_SetAtomicInt(&g_pad_poller_stop, 0);
  g_pad_poller = SDL_CreateThread(PadPollerMain, "snes-pad-poll", NULL);
  if (!g_pad_poller) {
    /* Without the thread nothing would update controllers: give it back. */
    SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "1");
    g_pad_poller_active = false;
    host_report_breadcrumb("controller thread: SDL_CreateThread failed (%s); "
                           "polling on the main thread", SDL_GetError());
    return;
  }
  host_report_breadcrumb("controller thread: on (SDL_UpdateJoysticks at 500 Hz off "
                         "the main thread)");
#endif
}

static void PadPollerStop(void) {
#if SNESRECOMP_PAD_POLLER
  if (!g_pad_poller) return;
  SDL_SetAtomicInt(&g_pad_poller_stop, 1);
  SDL_WaitThread(g_pad_poller, NULL);
  g_pad_poller = NULL;
  host_report_breadcrumb("controller thread: polls=%llu update_max_ms=%.3f updates_over_4ms=%llu",
      (unsigned long long)g_pad_poll_count, g_pad_poll_max_ns / 1e6,
      (unsigned long long)g_pad_poll_slow);
  g_pad_poller_active = false;
  SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "1");
#endif
}

/* After each event drain: every direct read until the next drain sees this. */
static void PadPollerLatch(void) {
#if SNESRECOMP_PAD_POLLER
  if (g_pad_poller_active) g_pad_latched = *SnesPadPollExchange_Latest(&g_pad_exchange);
#endif
}

/* A seat's current buttons and first six axes, for the host's own bindings
 * (title actions, the state-menu chord). Raw joysticks report modifiers. */
static void SeatPadRead(const GamepadInfo *seat, uint32_t *buttons, int16_t axes[6]) {
  *buttons = 0;
  memset(axes, 0, 6 * sizeof(axes[0]));
  if (seat->joystick_id == (SDL_JoystickID)-1) return;
  if (g_pad_poller_active) {
    const SnesPadPollDevice *d = SnesPadPollSnapshot_Find(&g_pad_latched, (int32_t)seat->joystick_id);
    if (seat->raw_joystick) *buttons = seat->modifiers & 0x7fffu;
    else if (d) *buttons = d->buttons;
    if (d) memcpy(axes, d->axes, 6 * sizeof(axes[0]));
    return;
  }
  if (seat->raw_joystick && seat->joystick) {
    *buttons = seat->modifiers & 0x7fffu;
#if SNESRECOMP_SDL3
    const int count = SDL_GetNumJoystickAxes(seat->joystick);
    for (int a = 0; a < count && a < 6; ++a)
      axes[a] = SDL_GetJoystickAxis(seat->joystick, a);
#else
    const int count = SDL_JoystickNumAxes(seat->joystick);
    for (int a = 0; a < count && a < 6; ++a)
      axes[a] = SDL_JoystickGetAxis(seat->joystick, a);
#endif
  } else {
    /* Query the opened device directly. A missing/disconnected handle is
     * neutral, and the host does not need a second cached axis layout. */
#if SNESRECOMP_SDL3
    SDL_Gamepad *pad = SDL_GetGamepadFromID(seat->joystick_id);
    if (pad) {
      for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && b < 32; ++b)
        if (SDL_GetGamepadButton(pad, (SDL_GamepadButton)b)) *buttons |= 1u << b;
      for (int a = 0; a < 6; ++a) axes[a] = SDL_GetGamepadAxis(pad, (SDL_GamepadAxis)a);
    }
#else
    SDL_GameController *pad = SDL_GameControllerFromInstanceID(seat->joystick_id);
    if (pad) {
      for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX && b < 32; ++b)
        if (SDL_GameControllerGetButton(pad, (SDL_GameControllerButton)b)) *buttons |= 1u << b;
      for (int a = 0; a < 6; ++a) axes[a] = SDL_GameControllerGetAxis(pad, (SDL_GameControllerAxis)a);
    }
#endif
  }
}

static uint16_t PollTitleActions(void) {
  static uint16_t previous_quick;
  if (!g_game->input_action_labels || g_game->input_action_count <= 0 ||
      !(SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS) ||
      snes_savestate_menu_is_open() || snes_rewind_is_open()) return 0;
  GamepadInfo *seat = &g_gamepad[0];
  uint32_t buttons = 0;
  int16_t axes[6] = {0};
  const bool assigned = ConfigHasPlayerSource(0)
      ? g_config.player_src[0] == 2 : g_config.enable_gamepad[0];
  if (assigned) SeatPadRead(seat, &buttons, axes);
  const uint8_t *keys = snesrecomp_sdl_get_keyboard_state();
  uint16_t actions = 0;
  for (int i = 0; i < g_game->input_action_count && i < SNES_INPUT_ACTION_COUNT; ++i) {
    const bool key = (g_game->quick_state_actions || g_config.player_src[0] == 1) && keybinds_binding_down(
        keys, g_mouse_buttons, g_config.input_action_key[i]);
    if (key || SnesHostPadBindingDown(g_config.input_action_pad[i], buttons, axes))
      actions |= (uint16_t)(1u << (12 + i));
  }
  if (g_game->quick_state_actions) {
    uint16_t pressed = actions & ~previous_quick;
    previous_quick = actions;
    if (!g_netplay_session && snesrecomp_host_frame_is_live() &&
        (!g_game->quick_state_allowed || g_game->quick_state_allowed())) {
      if (pressed & (1u << 12)) snes_savestate_menu_write_slot(SNES_SAVESTATE_QUICK_SLOT);
      else if (pressed & (1u << 13)) {
        RtlSaveLoad(kSaveLoad_Load, SNES_SAVESTATE_QUICK_SLOT);
        GameReset();
      }
    }
    /* The first two bits are local quick-state commands, including when
     * unavailable online; all other title actions still reach the title. */
    return actions & ~(uint16_t)0x3000;
  }
  return actions;
}

/* One controller shortcut owner. KeyMap remains the keyboard owner; this
 * binding is captured and cleared in the launcher's existing Controls page. */
static void StateMenuPadPoll(void) {
  /* An edge belongs to this poll, not to the next modal that happens to
   * become available after rewind or the launcher closes. */
  g_state_menu_pad_hotkey = false;
  if (!g_game->editable_state_menu_controller) return;
  GamepadInfo *seat = &g_gamepad[0];
  uint32_t buttons = 0;
  int16_t axes[6] = {0};
  const bool assigned = ConfigHasPlayerSource(0)
      ? g_config.player_src[0] == 2 : g_config.enable_gamepad[0];
  if (assigned) SeatPadRead(seat, &buttons, axes);
  const bool down = SnesHostPadBindingDown(g_config.state_menu_pad_binding, buttons, axes);
  /* Returning from capture with the chosen chord held must not open a menu.
   * Re-arm only after neutral input, including after a device reassignment. */
  if (!down) g_state_menu_pad_armed = true;
  if (down && g_state_menu_pad_armed && !g_state_menu_pad_was_held)
    g_state_menu_pad_hotkey = true;
  g_state_menu_pad_was_held = down;
}

static int StateMenuPollOpen(uint32_t human) {
  if (g_game->editable_state_menu_controller) {
    const bool request = g_savestate_menu_hotkey || g_state_menu_pad_hotkey;
    g_savestate_menu_hotkey = 0;
    g_state_menu_pad_hotkey = false;
    return request ? snes_savestate_menu_open(human) : 0;
  }
  int opened = snes_savestate_menu_poll_open(human);
  if (g_savestate_menu_hotkey) {
    g_savestate_menu_hotkey = 0;
    if (!snes_savestate_menu_is_open())
      opened = snes_savestate_menu_poll_open(SNES_PAD_SELECT | SNES_PAD_R);
  }
  return opened;
}

/* Pad self-test (SNESRECOMP_OVERLAY_SELFTEST_PAD=<frame>, off by default).
 *
 * Attaches a VIRTUAL gamepad and drives the overlays with it, so the whole
 * path from SDL event to panel is exercised: device open, [GamepadMap]
 * mapping, the modal pumps, the gestures. The word-injecting self-test above
 * enters below the event layer and so proved nothing about a controller --
 * the bug this exists for (pad events dropped while a panel was open) passed
 * it. Sequence: at <frame> hold Select+R (the browser gesture); inside the
 * browser release, press Down, then B to close; 60 frames later hold
 * Select+R3 (the rewind gesture); inside rewind release, press Left, then B.
 * Each panel must close from the pad within 40 pumps or the test says FAIL. */
static SDL_Joystick *g_selftest_pad;
static long g_selftest_pad_frame = -2;
static int g_selftest_pad_phase;      /* 0 idle, 1 browser, 2 rewind */
static int g_selftest_pad_failed;
static bool g_selftest_pad_guard_seen;
static int g_selftest_save_opens, g_selftest_rewind_opens;
static int g_selftest_pad_opened;     /* bit 1: browser opened, bit 2: rewind */
/* While the self-test is armed, only the virtual pad is opened: a real
 * controller plugged in would take player 1 and the virtual one would land
 * on seat 2, where no overlay gesture reads -- and a test that then finds
 * nothing to fail inside the panels would report success. */
static bool SelftestPadExcludes(SDL_JoystickID id) {
  return g_selftest_pad && SDL_JoystickInstanceID(g_selftest_pad) != id;
}
static void SelftestPadSet(int button, bool down) {
  if (!g_selftest_pad) return;
#if SNESRECOMP_SDL3
  SDL_SetJoystickVirtualButton(g_selftest_pad, button, down);
#else
  SDL_JoystickSetVirtualButton(g_selftest_pad, button, down ? SDL_PRESSED : SDL_RELEASED);
#endif
}
static void SelftestPadAxis(int axis, Sint16 value) {
  if (!g_selftest_pad) return;
#if SNESRECOMP_SDL3
  SDL_SetJoystickVirtualAxis(g_selftest_pad, axis, value);
#else
  SDL_JoystickSetVirtualAxis(g_selftest_pad, axis, value);
#endif
}
static void SelftestPadReleaseAll(void) {
  for (int b = 0; b < 15; b++) SelftestPadSet(b, false);
  for (int a = 0; a < 6; a++) SelftestPadAxis(a, 0);
}
static void SelftestPadBinding(int binding) {
  if (binding <= 0) return;
  if (binding < 100) SelftestPadSet(binding - 1, true);
  else if (binding < 1000)
    SelftestPadAxis((binding - 100) / 2, (binding - 100) & 1 ? 32767 : -32768);
  else
    for (int b = 0; b < 15; ++b)
      if ((unsigned)(binding - 1000) & (1u << b)) SelftestPadSet(b, true);
}
static void OverlaySelftestPadAttach(void) {
  const char *v = HostGetenv("OVERLAY_SELFTEST_PAD");
  g_selftest_pad_frame = v ? strtol(v, NULL, 0) : -1;
  if (g_selftest_pad_frame < 0) return;
#if SNESRECOMP_SDL3
  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
  desc.nbuttons = 15;
  desc.name = "snesrecomp self-test pad";
  SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
  g_selftest_pad = id ? SDL_OpenJoystick(id) : NULL;
#else
  int index = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER,
                                        SDL_CONTROLLER_AXIS_MAX, 15, 0);
  g_selftest_pad = index >= 0 ? SDL_JoystickOpen(index) : NULL;
#endif
  fprintf(stderr, "[overlay_selftest_pad] virtual gamepad %s\n",
          g_selftest_pad ? "attached" : "FAILED to attach");
  if (!g_selftest_pad) g_selftest_pad_failed = 1;
}
/* Main-loop tick: presses the gestures on their frames, releases otherwise. */
static void OverlaySelftestPadMainTick(unsigned frame) {
  static unsigned last_frame = ~0u;
  if (!g_selftest_pad) return;
  /* The main loop iterates more than once per simulated frame while it
   * paces; act once per frame. */
  if (frame == last_frame) return;
  last_frame = frame;
  if (g_game->editable_state_menu_controller) {
    const long offset = (long)frame - g_selftest_pad_frame;
    if (offset == 0) {
      g_selftest_pad_phase = 4;  /* Select+R is ordinary gameplay now. */
      SelftestPadSet(SDL_CONTROLLER_BUTTON_BACK, true);
      SelftestPadSet(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, true);
    } else if (offset > 0 && offset < 5) {
      /* Keep the ordinary pair held through several real guest frames. */
    } else if (offset == 5) {
      const uint16 ordinary = SNES_PAD_SELECT | SNES_PAD_R;
      if (snes_savestate_menu_is_open() ||
          (RtlGetPadState(0) & ordinary) != ordinary) g_selftest_pad_failed = 1;
      fprintf(stderr, "[state_menu_pad_selftest] ordinary Select+R %s\n",
              g_selftest_pad_failed ? "FAIL" : "reached the guest without opening a menu");
      g_selftest_pad_phase = 0;
      SelftestPadReleaseAll();
    } else if (offset == 12) {
      /* SNESRECOMP_STATE_MENU_PAD_EXPECT_REWIND (any value): the state-menu pad self-test
       * expects the bound pad gesture to open the rewind modal instead of the save-state
       * browser. */
      g_selftest_pad_phase = HostGetenv("STATE_MENU_PAD_EXPECT_REWIND") ? 2 : 1;
      SelftestPadBinding(g_config.state_menu_pad_binding);
    } else if (offset == 35) {
      const bool expected = g_config.state_menu_pad_binding > 0;
      const bool rewind = HostGetenv("STATE_MENU_PAD_EXPECT_REWIND") != NULL;
      if (rewind) {
        if (g_selftest_save_opens != 0 || g_selftest_rewind_opens != 1)
          g_selftest_pad_failed = 1;
      } else if (g_selftest_save_opens != (expected ? 1 : 0) ||
                 g_selftest_rewind_opens != 0 ||
                 (expected && !g_selftest_pad_guard_seen)) {
        g_selftest_pad_failed = 1;
      }
      fprintf(stderr, "[state_menu_pad_selftest] actual modals save=%d rewind=%d\n",
              g_selftest_save_opens, g_selftest_rewind_opens);
      fprintf(stderr, "[state_menu_pad_selftest] binding=%d %s: opened=%d held-navigation-guard=%d\n",
              g_config.state_menu_pad_binding, g_selftest_pad_failed ? "FAIL" : "PASS",
              (g_selftest_pad_opened & 1) != 0, g_selftest_pad_guard_seen);
      g_selftest_pad_phase = 0;
      SelftestPadReleaseAll();
    } else {
      SelftestPadReleaseAll();
    }
    return;
  }
  if ((long)frame == g_selftest_pad_frame) {
    fprintf(stderr, "[overlay_selftest_pad] frame %u: holding Select+R on the pad\n", frame);
    g_selftest_pad_phase = 1;
    SelftestPadSet(SDL_CONTROLLER_BUTTON_BACK, true);
    SelftestPadSet(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, true);
  } else if ((long)frame == g_selftest_pad_frame + 60) {
    fprintf(stderr, "[overlay_selftest_pad] frame %u: holding Select+R3 on the pad\n", frame);
    g_selftest_pad_phase = 2;
    SelftestPadSet(SDL_CONTROLLER_BUTTON_BACK, true);
    SelftestPadSet(SDL_CONTROLLER_BUTTON_RIGHTSTICK, true);
  } else if ((long)frame == g_selftest_pad_frame + 120) {
    if (g_selftest_pad_opened != 3) {
      fprintf(stderr, "[overlay_selftest_pad] FAIL: %s never opened from the pad gesture\n",
              !(g_selftest_pad_opened & 1) ? "the save-state browser" : "rewind");
      g_selftest_pad_failed = 1;
    }
    fprintf(stderr, "[overlay_selftest_pad] %s\n",
            g_selftest_pad_failed ? "FAIL" : "ok: browser and rewind both opened and closed from the pad");
  } else {
    SelftestPadReleaseAll();
  }
}
/* Modal-pump tick, called by both overlay loops. */
static void OverlaySelftestPadTick(unsigned pump) {
  if (!g_selftest_pad || !g_selftest_pad_phase) return;
  if (g_selftest_pad_phase == 4) {
    fputs("[state_menu_pad_selftest] FAIL: ordinary Select+R opened the menu\n", stderr);
    g_selftest_pad_failed = 1;
    snes_savestate_menu_close();
    return;
  }
  if (g_game->editable_state_menu_controller && pump == 1)
    g_selftest_pad_guard_seen = snes_savestate_menu_is_open() != 0;
  const int nav = g_selftest_pad_phase == 1 ? SDL_CONTROLLER_BUTTON_DPAD_DOWN
                                            : SDL_CONTROLLER_BUTTON_DPAD_LEFT;
  if (pump == 0) g_selftest_pad_opened |= g_selftest_pad_phase;
  switch (pump) {
  case 2:  SelftestPadReleaseAll(); break;
  case 6:  SelftestPadSet(nav, true); break;
  case 9:  SelftestPadSet(nav, false); break;
  /* SDL's south button: SNES B under the default [GamepadMap] (pad "A"
   * is the SNES B, pad "B" is the SNES A). The east button would be the
   * SNES A -- load in the browser, commit in rewind -- which is exactly the
   * wrong one to test "close" with, and this test first did. */
  case 14: SelftestPadSet(SDL_CONTROLLER_BUTTON_A, true); break;
  case 40:
    fprintf(stderr, "[overlay_selftest_pad] FAIL: %s did not close from the pad within 40 pumps\n",
            g_selftest_pad_phase == 1 ? "save-state browser" : "rewind");
    g_selftest_pad_failed = 1;
    if (g_selftest_pad_phase == 1) snes_savestate_menu_close(); else snes_rewind_close();
    break;
  default: break;
  }
}

/* Present a frozen field with an overlay on top, WITHOUT running guest code.
 *
 * The draw buffer is requested at the panel's own resolution (512x448, twice
 * the SNES field) so the panel lands 1:1 and its text stays crisp, with the
 * frozen game upscaled behind it. Compositing into the 256-wide game buffer
 * instead halved the panel and made it noticeably coarser than the same
 * overlay looks in other ports.
 *
 * Placement is per-overlay, because the two modules draw for different
 * shapes: the save-state browser is an opaque full-rect panel, the rewind
 * filmstrip belongs across the bottom third of the frame, annotating the
 * moment it describes. */
#if SNESRECOMP_TRACE
static RasterInspectorPanel *g_raster_inspector;
static const char *g_raster_inspector_dump;
#endif

/* The in-game settings' scripted check: write the next composited frame
 * here (RunSettingsMenuLoop sets it for one presentation). */
static const char *g_settings_dump;

static void PresentFrozenWithOverlay(void) {
  const uint32_t *panel = NULL;
  int pw = 0, ph = 0;
  int is_menu = (snes_settings_menu_overlay_image(&panel, &pw, &ph) && panel) ||
                (snes_savestate_menu_overlay_image(&panel, &pw, &ph) && panel);
  if (!is_menu && !(snes_rewind_overlay_image(&panel, &pw, &ph) && panel))
    panel = NULL;
  const char *inspector_dump = NULL;
#if SNESRECOMP_TRACE
  if (g_raster_inspector) {
    panel = g_raster_inspector->pixels;
    pw = kRasterPanelWidth;
    ph = kRasterPanelHeight;
    is_menu = 1;
    inspector_dump = g_raster_inspector_dump;
  }
#endif

  /* The draw buffer is the FROZEN FRAME at twice its size, whichever panel
   * is up. It used to be the panel's own size, which is right for the
   * browser (512x448, exactly twice the field) and wrong for the rewind
   * filmstrip, whose image is a 512x176 strip: the whole frozen game was
   * squashed into a strip-high buffer and presented letterboxed in the
   * middle of the window. */
  const int field_dot_scale = g_present_horizontal_scale;
  const int base_w = g_frozen_w > 0 ? g_frozen_w / field_dot_scale : g_snes_width;
  const int base_h = g_frozen_h > 0 ? g_frozen_h : g_snes_height;
  const int draw_w = base_w * 2;
  const int draw_h = base_h * 2;
  uint8 *pixel_buffer = 0;
  int pitch = 0;

  /* Panels are authored at twice the logical field size. A hi-res backdrop
   * already has that horizontal density: retain all its dots and double only
   * its rows. Panel fonts then keep the ordinary pixel aspect. */
  SetPresenterDotScale(1);
  g_renderer_funcs.BeginDraw(draw_w, draw_h, &pixel_buffer, &pitch);
  if (!pixel_buffer) {
    g_renderer_funcs.EndDraw();
    SetPresenterDotScale(field_dot_scale);
    return;
  }

  if (g_frozen_w > 0 && g_frozen_h > 0)
    snes_ovl_upscale_frame(pixel_buffer, pitch, draw_w, draw_h,
                           (const uint32_t *)g_frozen_frame,
                           g_frozen_w * 4, g_frozen_w, g_frozen_h);
  else
    memset(pixel_buffer, 0, (size_t)draw_h * (size_t)pitch);

  if (panel) {
    if (is_menu) {
      /* EndDraw applies SNES pixel-aspect correction to this buffer. Keep
       * the menu's stock proportions before that presentation step. */
      snes_ovl_blit_panel(pixel_buffer, pitch, draw_w, draw_h, panel, pw, ph);
    } else {
      /* Full width, anchored to the bottom, at the strip's own height when
       * it fits (1:1 on the stock field, so its text stays crisp), else
       * scaled to the bottom third the way the other ports place it. */
      const int strip_h = ph > 0 && ph <= draw_h / 2 ? ph : draw_h / 3;
      snes_ovl_blit_panel_rect(pixel_buffer, pitch, draw_w, draw_h,
                               panel, pw, ph,
                               0, draw_h - strip_h, draw_w, strip_h);
    }
  }
  if (!HeadlessCapture_Enabled())
    ComposeOsd(pixel_buffer, pitch, draw_w, draw_h, draw_w >= 512 ? 1 : 2);
  /* SNESRECOMP_OVERLAY_DUMP=<path> (browser) / SNESRECOMP_REWIND_DUMP=<path>
   * (filmstrip): write the composited overlay frame as a PPM. The overlays can only be driven by a human, so this is the only way
   * to check that a panel actually reaches the screen rather than inferring
   * it from the module reporting itself open. */
  {
    static int dumped_menu = 0, dumped_rewind = 0;
    const char *dump = inspector_dump;
    int *dumped = is_menu ? &dumped_menu : &dumped_rewind;
#if SNESRECOMP_TRACE
    if (!g_raster_inspector)
#endif
      dump = is_menu ? HostGetenv("OVERLAY_DUMP") : HostGetenv("REWIND_DUMP");
    if (g_settings_dump && snes_settings_menu_is_open()) {
      dump = g_settings_dump;
      inspector_dump = g_settings_dump;   /* every request, not only the first */
    }
    if (dump && (inspector_dump || !*dumped) && panel) {
      FILE *f = fopen(dump, "wb");
      if (f) {
        fprintf(f, "P6\n%d %d\n255\n", draw_w, draw_h);
        for (int y = 0; y < draw_h; y++) {
          const uint32_t *row = (const uint32_t *)(pixel_buffer + (size_t)y * (size_t)pitch);
          for (int x = 0; x < draw_w; x++) {
            uint32_t p = row[x];
            fputc((p >> 16) & 0xFF, f); fputc((p >> 8) & 0xFF, f); fputc(p & 0xFF, f);
          }
        }
        fclose(f);
        if (!inspector_dump) *dumped = 1;
        fprintf(stderr, "[overlay_dump] wrote %s (%dx%d, %s)\n", dump, draw_w, draw_h,
                snes_settings_menu_is_open() ? "settings menu"
                : inspector_dump ? "raster inspector" : is_menu ? "save-state browser" : "rewind filmstrip");
      }
    }
  }

  g_renderer_funcs.EndDraw();
  SetPresenterDotScale(field_dot_scale);
}

#if SNESRECOMP_TRACE
static void RasterInspectorKeyDown(int key, int repeat) {
  RasterPanelHandleKey(g_raster_inspector, key, repeat);
}

static void RunRasterInspector(bool *running, bool selftest) {
  RasterInspectorPanel *panel = malloc(sizeof(*panel));
  if (!panel || !RasterPanelOpen(panel)) {
    fprintf(stderr, "[raster_inspector] No completed native frames. Enable capture with "
                    "SNESRECOMP_RASTER_INSPECTION=1 and turn off run-ahead.\n");
    free(panel);
    return;
  }
  const uint8 was_paused = g_paused;
  g_raster_inspector = panel;
  SetOverlayModal(true);
  g_paused = true;
  SetAudioPaused(true);
  unsigned presentation = 0;
  while (panel->open && *running) {
    PumpOverlayEvents(running, &RasterInspectorKeyDown);
    if (!panel->open || !*running) break;
    if (selftest) {
      if (presentation == 1) RasterInspectorKeyDown(SDLK_HOME, 0);
      if (presentation == 2) RasterInspectorKeyDown(SDLK_END, 0);
      if (presentation == 3) {
        RasterInspectorKeyDown(SDLK_ESCAPE, 0);
        break;
      }
      static const char *const dump_paths[] = {
        "raster-inspector-latest.ppm", "raster-inspector-oldest.ppm",
        "raster-inspector-return.ppm",
      };
      g_raster_inspector_dump = dump_paths[presentation];
    }
    if (panel->dirty) RasterPanelDraw(panel);
    PresentFrozenWithOverlay();
    if (!selftest) SDL_Delay(16);
    ++presentation;
  }
  g_raster_inspector_dump = NULL;
  g_raster_inspector = NULL;
  free(panel);
  SetOverlayModal(false);
  g_paused = was_paused;
  SetAudioPaused(g_paused);
  OverlayNoteClosed();
}
#endif

/* Save-state browser's modal pump. The guest is FROZEN throughout: this loop
 * never calls RtlRunFrame and never calls the game's draw_ppu_frame, which is
 * what makes "save right here" a definite point in time. */
static void RunSavestateMenuLoop(bool *running) {
  if (g_selftest_pad) ++g_selftest_save_opens;
  /* Always on, and deliberately so: the guest is about to stop, and from the
   * outside a deliberate freeze and a hang look identical. Whoever reads the
   * log next should not have to guess which one they got -- and the player
   * needs to be told which button leaves, because the answer is not Escape
   * on a pad. */
  unsigned frames = 0;
  host_report_breadcrumb("save-state browser OPEN - guest frozen until it "
                         "closes (pad B, or Escape/Backspace on the keyboard)");
  SetOverlayModal(true);
  SetAudioPaused(true);
  while (snes_savestate_menu_is_open() && *running) {
    /* Key presses go straight to the overlay, NOT through HandleInput: the
     * game's own hotkeys must not fire while a panel owns the screen (F1
     * would load a state behind the browser that is asking which state to
     * load). */
    PumpOverlayEvents(running, &snes_savestate_menu_handle_key);
    SnesRa_Idle();
    if (!*running)
      snes_savestate_menu_close();
    OverlaySelftestPadTick(frames);
    StateMenuPadPoll();
    if (g_state_menu_pad_hotkey) {
      g_state_menu_pad_hotkey = false;
      snes_savestate_menu_close();
    }
    snes_savestate_menu_poll_nav(OverlayNavInputs(), SDL_GetTicks());
    PresentFrozenWithOverlay();
    SDL_Delay(8);
    frames++;
  }
  SetOverlayModal(false);
  ResetAudioTimeline();
  SetAudioPaused(g_paused);
  OverlayNoteClosed();
  host_report_breadcrumb("save-state browser CLOSED after %u pumps - guest resuming",
                         frames);
}

/* ---- in-game settings (SnesDesktopHostGame.settings_menu) ------------------
 * A modal panel over the frozen guest, the save-state browser's shape: the
 * loop never runs a frame. Items apply their own changes as they happen (the
 * module holds no settings); what the host keeps in config.ini is written
 * once, on the way out. */
static bool g_settings_quit, g_settings_reset;

static void SettingsKeyDown(int key, int repeat) {
  /* A key that is one of player 1's SNES buttons already reaches the menu
   * through the pad word; acting on its key event as well would move or
   * toggle twice. */
  if (KeyIsPadControl(key)) return;
  /* The key that opened the menu closes it. Escape and Backspace go to the
   * menu, which first cancels a pending "press A again". */
  if (!repeat && key != (int)SDLK_ESCAPE && key != (int)SDLK_BACKSPACE &&
      FindCmdForSdlKey((SDL_Keycode)key, SDL_GetModState()) == kKeys_SettingsMenu) {
    snes_settings_menu_close();
    return;
  }
  snes_settings_menu_handle_key(key, repeat);
}

/* SNESRECOMP_SETTINGS_SCRIPT="D,D,R,A,P,B": pad presses for a headless
 * check, one every six pumps: U D L R A B; P writes the next frame to
 * SNESRECOMP_SETTINGS_DUMP-<n>.ppm (n from 0); W waits a step. A scripted
 * run whose script ends with the menu still open closes it, so a headless
 * run cannot hang in the modal loop. */
static uint32_t SettingsScriptStep(bool *script_done) {
  static const char *script = (const char *)1;
  static unsigned pump, pictures;
  static char dump_path[1024];
  if (script == (const char *)1) script = HostGetenv("SETTINGS_SCRIPT");
  *script_done = script && !*script;
  if (!script || !*script || (++pump % 6) != 3) return 0;
  const char c = *script++;
  if (*script == ',') script++;
  if (c == 'P') {
    const char *prefix = HostGetenv("SETTINGS_DUMP");
    if (prefix) {
      snprintf(dump_path, sizeof(dump_path), "%s-%u.ppm", prefix, pictures++);
      g_settings_dump = dump_path;
    }
    return 0;
  }
  return c == 'U' ? SNES_PAD_UP : c == 'D' ? SNES_PAD_DOWN : c == 'L' ? SNES_PAD_LEFT :
         c == 'R' ? SNES_PAD_RIGHT : c == 'A' ? SNES_PAD_A : c == 'B' ? SNES_PAD_B : 0;
}

static void RunSettingsMenuLoop(bool *running) {
  unsigned frames = 0, after_script = 0;
  host_report_breadcrumb("settings menu OPEN - guest frozen until it closes "
                         "(pad B, or Escape on the keyboard)");
  SetOverlayModal(true);
  SetAudioPaused(true);
  while (snes_settings_menu_is_open() && *running) {
    PumpOverlayEvents(running, &SettingsKeyDown);
    SnesRa_Idle();
    if (!*running) {
      snes_settings_menu_close();
      break;
    }
    /* The opening gesture, pressed again, closes it. */
    if (PadGesturePressed(&g_settings_gesture)) {
      snes_settings_menu_close();
      break;
    }
    bool script_done = false;
    const uint32_t scripted = SettingsScriptStep(&script_done);
    if (script_done && ++after_script > 60) {
      fprintf(stderr, "[settings] script finished with the menu open; closing it\n");
      snes_settings_menu_close();
      break;
    }
    snes_settings_menu_poll_nav(OverlayNavInputs() | scripted, SDL_GetTicks());
    if (!snes_settings_menu_is_open()) break;
    PresentFrozenWithOverlay();
    g_settings_dump = NULL;
    SDL_Delay(8);
    frames++;
  }
  g_settings_dump = NULL;
  SetOverlayModal(false);
  if (snes_settings_menu_take_dirty()) {
    g_config_dirty = true;
    if (g_active_config_file) WriteConfigFile(g_active_config_file);
  }
  ResetAudioTimeline();
  SetAudioPaused(g_paused);
  OverlayNoteClosed();
  host_report_breadcrumb("settings menu CLOSED after %u pumps - guest resuming", frames);
}

/* The main loop's settings request: [KeyMap] SettingsMenu, the pad gesture,
 * or SNESRECOMP_SETTINGS_OPEN_AT=<frame>[,<frame>...] (headless checks; the
 * script runs on across the openings). True when the menu opened and ran to
 * its close; the caller then skips the frame. */
static bool RunSettingsRequest(bool *running, unsigned frame) {
  bool requested = g_settings_menu_hotkey != 0;
  g_settings_menu_hotkey = 0;
  if (!g_game->settings_menu) return false;
  requested |= PadGesturePressed(&g_settings_gesture);
  {
    static const char *open_at = (const char *)1;
    if (open_at == (const char *)1) open_at = HostGetenv("SETTINGS_OPEN_AT");
    if (open_at && *open_at) {
      char *end = NULL;
      const long at = strtol(open_at, &end, 0);
      if (end == open_at) {
        open_at = NULL;
      } else if ((long)frame >= at) {
        open_at = *end == ',' ? end + 1 : end;
        requested = true;
      }
    }
  }
  if (!requested || snes_rewind_is_open() || snes_savestate_menu_is_open())
    return false;
  if (g_netplay_session) {
    /* A frozen guest would stall the match, and a mod change mid-match
     * would desync it. */
    snes_osd_push("Settings are not available during netplay", 3000);
    return false;
  }
  snes_settings_menu_open();
  if (!snes_settings_menu_is_open()) return false;
  RunSettingsMenuLoop(running);
  GameReset();
  if (g_settings_reset) {
    g_settings_reset = false;
    ConsoleReset();
  }
  if (g_settings_quit) {
    g_settings_quit = false;
    *running = false;
  }
  return true;
}

/* The host's own items. */
static int SetFullscreenGet(void *ud) {
  (void)ud;
  return (g_win_flags & SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
}
static void SetFullscreenSet(void *ud, int v) { (void)ud; snesrecomp_set_fullscreen(v ? 1 : 0); }
static void SetWideRead(SnesWidescreenSettings *s) {
  memset(s, 0, sizeof(*s));
  const SnesWidescreenMod *mod = g_game->widescreen_mod ? g_game->widescreen_mod() : NULL;
  if (mod && mod->get) mod->get(mod->context, s);
}
static void SetWideWrite(const SnesWidescreenSettings *s) {
  const SnesWidescreenMod *mod = g_game->widescreen_mod ? g_game->widescreen_mod() : NULL;
  if (!mod || !mod->apply || !mod->apply(mod->context, s)) return;
  /* The next frame is laid out at the new width (PreparePpuFrame asks the
   * title every frame); save() writes config.ini and the title's own file. */
  if (mod->save && !mod->save(mod->context))
    fprintf(stderr, "[settings] %s\n", mod->last_error ? mod->last_error(mod->context) : "widescreen not saved");
}
static int SetWideGet(void *ud) { (void)ud; SnesWidescreenSettings s; SetWideRead(&s); return s.enabled != 0; }
static void SetWideSet(void *ud, int v) {
  (void)ud;
  SnesWidescreenSettings s;
  SetWideRead(&s);
  s.enabled = v != 0;
  SetWideWrite(&s);
}
static int SetAspectGet(void *ud) {
  (void)ud;
  SnesWidescreenSettings s;
  SetWideRead(&s);
  return s.aspect >= 0 && s.aspect < 4 ? s.aspect : 0;
}
static void SetAspectSet(void *ud, int v) {
  (void)ud;
  SnesWidescreenSettings s;
  SetWideRead(&s);
  s.aspect = v;
  SetWideWrite(&s);
}
static int SetAspectDimmed(void *ud) { return !SetWideGet(ud); }

/* Pixel shape and shader: both read by the presenter on every frame, so a
 * change shows at once; config.ini keeps them (written as the menu closes). */
static int SetPixelShapeGet(void *ud) { (void)ud; return SnesDisplayAspect_Clamp(g_config.display_aspect); }
static void SetPixelShapeSet(void *ud, int v) {
  (void)ud;
  g_config.display_aspect = (uint8)SnesDisplayAspect_Clamp(v);
  g_config_dirty = true;
}
static int SetBlurBordersGet(void *ud) { (void)ud; return g_config.blur_borders; }
static void SetBlurBordersSet(void *ud, int v) { (void)ud; g_config.blur_borders = v != 0; g_config_dirty = true; }
static int SetBlurBordersDimmed(void *ud) { (void)ud; return 0; }   /* every presenter draws it */

/* "NONE" then every assets/shaders/<name>.glslp (and .slangp, which run
 * through librashader: slang_shader.c) beside the exe (the host runs from
 * the exe's folder), sorted by name; paths stay relative so the game folder
 * can move. */
enum { kMaxShaderChoices = 32 };
static const char *g_shader_labels[kMaxShaderChoices];
static char g_shader_label_buf[kMaxShaderChoices][40];
static char g_shader_paths[kMaxShaderChoices][96];
static int g_shader_count;

static void ShaderAdd(const char *file) {
  size_t n = strlen(file), ext = 6;
  if (g_shader_count >= kMaxShaderChoices || n < 6 || n > 60) return;
  if (n >= 7 && (!strcmp(file + n - 7, ".slangp") || !strcmp(file + n - 7, ".SLANGP"))) ext = 7;
  else if (strcmp(file + n - 6, ".glslp") != 0 && strcmp(file + n - 6, ".GLSLP") != 0) return;
  int i = g_shader_count++;
  snprintf(g_shader_paths[i], sizeof(g_shader_paths[i]), "assets/shaders/%s", file);
  size_t k = 0;
  for (; k < n - ext && k + 1 < sizeof(g_shader_label_buf[i]); k++) {
    char c = file[k];
    g_shader_label_buf[i][k] = (c == '_') ? ' ' : (char)((c >= 'a' && c <= 'z') ? c - 32 : c);
  }
  g_shader_label_buf[i][k] = 0;
  g_shader_labels[i] = g_shader_label_buf[i];
}

static void ShaderScan(void) {
  g_shader_count = 0;
  snprintf(g_shader_label_buf[0], sizeof(g_shader_label_buf[0]), "NONE");
  g_shader_paths[0][0] = 0;
  g_shader_labels[0] = g_shader_label_buf[0];
  g_shader_count = 1;
#ifdef _WIN32
  WIN32_FIND_DATAA fd;
  static const char *const kPatterns[] = {"assets\\shaders\\*.glslp", "assets\\shaders\\*.slangp"};
  for (size_t pi = 0; pi < sizeof(kPatterns) / sizeof(kPatterns[0]); pi++) {
    HANDLE h = FindFirstFileA(kPatterns[pi], &fd);
    if (h == INVALID_HANDLE_VALUE) continue;
    do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ShaderAdd(fd.cFileName); }
    while (FindNextFileA(h, &fd));
    FindClose(h);
  }
#else
  DIR *d = opendir("assets/shaders");
  if (d) {
    struct dirent *e;
    while ((e = readdir(d)) != NULL) ShaderAdd(e->d_name);
    closedir(d);
  }
#endif
  /* Sort the presets (not NONE) by label. */
  for (int a = 1; a < g_shader_count; a++)
    for (int b = a + 1; b < g_shader_count; b++)
      if (strcmp(g_shader_label_buf[a], g_shader_label_buf[b]) > 0) {
        char t[96];
        memcpy(t, g_shader_label_buf[a], sizeof(g_shader_label_buf[a]));
        memcpy(g_shader_label_buf[a], g_shader_label_buf[b], sizeof(g_shader_label_buf[a]));
        memcpy(g_shader_label_buf[b], t, sizeof(g_shader_label_buf[a]));
        memcpy(t, g_shader_paths[a], sizeof(t));
        memcpy(g_shader_paths[a], g_shader_paths[b], sizeof(t));
        memcpy(g_shader_paths[b], t, sizeof(t));
      }
  for (int i = 0; i < g_shader_count; i++) g_shader_labels[i] = g_shader_label_buf[i];
}

static int SetShaderGet(void *ud) {
  (void)ud;
  const char *cur = g_config.shader ? g_config.shader : "";
  if (!cur[0]) return 0;
  for (int i = 1; i < g_shader_count; i++) {
    /* Match by file name, so an older absolute or ./ path still selects. */
    const char *a = strrchr(cur, '/'), *b = strrchr(cur, '\\');
    const char *base = a > b ? a + 1 : b ? b + 1 : cur;
    const char *mine = strrchr(g_shader_paths[i], '/') + 1;
    if (strcmp(base, mine) == 0) return i;
  }
  return 0;
}
static void SetShaderSet(void *ud, int v) {
  (void)ud;
  if (v < 0 || v >= g_shader_count) v = 0;
  g_config.shader = v ? g_shader_paths[v] : NULL;
  g_config_dirty = true;
  /* Build the preset now, while the menu is up, so its compile and first
   * draw land here rather than on whichever frame of play next reconfigured
   * the presenter (a turbo toggle, a VSync change). The menu's own frames
   * then preview it. */
  if (g_config.output_method == kOutputMethod_OpenGL && g_renderer_funcs.Reconfigure)
    g_renderer_funcs.Reconfigure();
  /* The presenter is chosen at start-up; only OpenGL runs shaders. */
  if (v && g_config.output_method != kOutputMethod_OpenGL)
    snes_osd_push(!g_config.renderer[0] || !strcmp(g_config.renderer, "auto")
                      ? "Shader: restart the game to apply"
                      : "Shaders need the OpenGL renderer", 4000);
}
static int SetVolumeGet(void *ud) { (void)ud; return g_config.volume; }
static void SetVolumeSet(void *ud, int v) {
  (void)ud;
  g_config.volume = v;
  ApplyVolume();
  g_config_dirty = true;
}
static void SetPercentText(void *ud, int v, char *out, size_t cap) { (void)ud; snprintf(out, cap, "%d%%", v); }
static void SetRaStatus(void *ud, int v, char *out, size_t cap) {
  (void)ud; (void)v;
  char s[160];
  SnesRa_Status(s, sizeof(s));
  snprintf(out, cap, "%s", s);
}
static void SetRaGame(void *ud, int v, char *out, size_t cap) { (void)ud; (void)v; SnesRa_GameStatus(out, cap); }
static void SetActResume(void *ud) { (void)ud; snes_settings_menu_close(); }
static void SetActSaveStates(void *ud) {
  (void)ud;
  snes_settings_menu_close();
  g_savestate_menu_hotkey = 1;   /* the main loop opens the browser next */
}
static void SetActReset(void *ud) { (void)ud; snes_settings_menu_close(); g_settings_reset = true; }
static void SetActQuit(void *ud) { (void)ud; snes_settings_menu_close(); g_settings_quit = true; }

static void SettingsHeader(const char *label) {
  SnesSettingItem it;
  memset(&it, 0, sizeof(it));
  it.kind = kSnesSetting_Header;
  it.label = label;
  snes_settings_menu_add(&it);
}

/* Before the title's items (on_machine_ready): display and audio. */
static void RegisterHostSettings(void) {
  static const char *const kAspects[] = {"FIT WINDOW", "16:9", "21:9", "32:9"};
  SnesSettingItem it;
  SettingsHeader("DISPLAY");
#if !defined(__ANDROID__) && !defined(__SWITCH__) && !defined(__3DS__) && !defined(__vita__)
  memset(&it, 0, sizeof(it));
  it.kind = kSnesSetting_Toggle; it.label = "FULLSCREEN";
  it.get = SetFullscreenGet; it.set = SetFullscreenSet;
  it.help = "A WINDOW OR THE WHOLE SCREEN. ALT+ENTER SWITCHES IT IN GAME TOO.";
  snes_settings_menu_add(&it);
#endif
  if (g_game->widescreen_mod && g_game->widescreen_mod()) {
    memset(&it, 0, sizeof(it));
    it.kind = kSnesSetting_Toggle; it.label = "WIDESCREEN";
    it.get = SetWideGet; it.set = SetWideSet;
    it.help = "SHOWS MORE OF THE GAME AT THE SIDES OF THE PICTURE.";
    snes_settings_menu_add(&it);
    memset(&it, 0, sizeof(it));
    it.kind = kSnesSetting_Choice; it.label = "WIDESCREEN SHAPE"; it.indent = 1;
    it.get = SetAspectGet; it.set = SetAspectSet; it.choices = kAspects; it.count = 4;
    it.dimmed = SetAspectDimmed;
    it.help = "HOW WIDE THE PICTURE GETS. FIT WINDOW FILLS THE WINDOW YOU HAVE.";
    snes_settings_menu_add(&it);
  }
  if (g_game->display_aspect_supported) {
    static const char *const kShapes[] = {"TV (4:3)", "SQUARE (8:7)", "SQUARE FRAME (1:1)"};
    memset(&it, 0, sizeof(it));
    it.kind = kSnesSetting_Choice; it.label = "PIXEL SHAPE";
    it.get = SetPixelShapeGet; it.set = SetPixelShapeSet; it.choices = kShapes; it.count = 3;
    it.help = "TV STRETCHES PIXELS LIKE A CRT DID. SQUARE KEEPS EVERY PIXEL SQUARE.";
    snes_settings_menu_add(&it);
  }
  if (g_game->blur_borders_supported) {
    memset(&it, 0, sizeof(it));
    it.kind = kSnesSetting_Toggle; it.label = "BLURRED BORDERS";
    it.get = SetBlurBordersGet; it.set = SetBlurBordersSet; it.dimmed = SetBlurBordersDimmed;
    it.help = "FILLS THE BLACK BARS BESIDE THE PICTURE WITH A SOFT BLUR OF THE GAME.";
    snes_settings_menu_add(&it);
  }
  if (g_game->shader_supported) {
    ShaderScan();
    memset(&it, 0, sizeof(it));
    it.kind = kSnesSetting_Choice; it.label = "SHADER";
    it.get = SetShaderGet; it.set = SetShaderSet; it.choices = g_shader_labels; it.count = g_shader_count;
    it.help = "A PICTURE FILTER: CRT, LCD, SHARP PIXELS OR SMOOTH UPSCALERS. NEEDS OPENGL OUTPUT.";
    snes_settings_menu_add(&it);
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
    SnesSlang_RegisterSettings();   /* live .slangp parameters */
#endif
  }
  SettingsHeader("AUDIO");
  memset(&it, 0, sizeof(it));
  it.kind = kSnesSetting_Range; it.label = "VOLUME";
  it.get = SetVolumeGet; it.set = SetVolumeSet; it.value_text = SetPercentText;
  it.min = 0; it.max = 100; it.step = 5;
  it.help = "KEYPAD + AND - CHANGE IT IN GAME TOO.";
  snes_settings_menu_add(&it);
}

/* After the title's: achievements, then what to do with the session. */
static void RegisterHostTailSettings(void) {
  SnesSettingItem it;
  SettingsHeader("RETROACHIEVEMENTS");
  memset(&it, 0, sizeof(it));
  it.kind = kSnesSetting_Info; it.label = "ACCOUNT"; it.value_text = SetRaStatus;
  snes_settings_menu_add(&it);
  memset(&it, 0, sizeof(it));
  it.kind = kSnesSetting_Info; it.label = "GAME"; it.value_text = SetRaGame;
  snes_settings_menu_add(&it);
  SettingsHeader("SYSTEM");
  memset(&it, 0, sizeof(it));
  it.kind = kSnesSetting_Action; it.label = "BACK TO GAME"; it.action = SetActResume;
  it.help = "CLOSES THIS MENU. B OR ESCAPE DO THE SAME.";
  snes_settings_menu_add(&it);
  memset(&it, 0, sizeof(it));
  it.kind = kSnesSetting_Action; it.label = "SAVE STATES"; it.action = SetActSaveStates;
  it.help = "OPENS THE SAVE-STATE BROWSER.";
  snes_settings_menu_add(&it);
  memset(&it, 0, sizeof(it));
  it.kind = kSnesSetting_Action; it.label = "RESET GAME"; it.action = SetActReset; it.confirm = 1;
  it.help = "RESTARTS FROM POWER-ON. PROGRESS SINCE YOUR LAST SAVE IS LOST.";
  snes_settings_menu_add(&it);
  memset(&it, 0, sizeof(it));
  it.kind = kSnesSetting_Action; it.label = "QUIT TO DESKTOP"; it.action = SetActQuit; it.confirm = 1;
  it.help = "CLOSES THE GAME AND GOES BACK TO WINDOWS. PROGRESS SINCE YOUR LAST SAVE IS LOST.";
  snes_settings_menu_add(&it);
}

static void RewindKeyDown(int key, int repeat) {
  (void)repeat;
  /* An arrow bound to the d-pad already reaches the pad word, where
   * RunRewindLoop scrubs with hold-to-repeat; stepping here as well would
   * move two snapshots per press. */
  const bool control = KeyIsPadControl(key);
  switch (key) {
  case SDLK_LEFT:   if (!control) snes_rewind_step(-1); break;
  case SDLK_RIGHT:  if (!control) snes_rewind_step(+1); break;
  case SDLK_RETURN:
  case SDLK_SPACE:  snes_rewind_commit(); break;
  case SDLK_ESCAPE: snes_rewind_close();  break;
  default: break;
  }
}

/* Rewind's modal pump. It needs its own: snes_rewind exposes step/commit/close
 * rather than the browser's handle_key/poll_nav. Controls match the other
 * ports: Left/Right scrub (hold to keep scrubbing), Enter or Space commits,
 * Escape cancels, and the pad mirrors them. */
static void RunRewindLoop(bool *running) {
  if (g_selftest_pad) ++g_selftest_rewind_opens;
  /* A or B held when the strip opens (a dash, a jump) is not a press: it
   * would commit or close the strip at once. */
  uint32 prev_pad = OverlayNavInputs();
  uint32 held_dir = 0;
  uint32 held_since = 0, last_repeat = 0;
  unsigned frames = 0;
  host_report_breadcrumb("rewind filmstrip OPEN - guest frozen until it closes "
                         "(pad B, or Escape; Left/Right scrub, A or Enter commits)");
  SetOverlayModal(true);
  SetAudioPaused(true);
  while (snes_rewind_is_open() && *running) {
    PumpOverlayEvents(running, &RewindKeyDown);
    SnesRa_Idle();
    if (!*running)
      snes_rewind_close();
    OverlaySelftestPadTick(frames);
    {
      /* Edge-triggered, with a hold-to-repeat: holding Left must not sprint
       * through the whole ring in a single pass of this loop. */
      const uint32 now = SDL_GetTicks();
      const uint32 pad = OverlayNavInputs();
      const uint32 pressed = pad & ~prev_pad;
      const uint32 dir = pad & (SNES_PAD_LEFT | SNES_PAD_RIGHT);
      if (pressed & SNES_PAD_LEFT)  snes_rewind_step(-1);
      if (pressed & SNES_PAD_RIGHT) snes_rewind_step(+1);
      if (pressed & SNES_PAD_A)     snes_rewind_commit();
      if (pressed & SNES_PAD_B)     snes_rewind_close();
      if (dir && dir != (SNES_PAD_LEFT | SNES_PAD_RIGHT)) {
        if (dir != held_dir) {
          held_dir = dir;
          held_since = now;
          last_repeat = now;
        } else if (now - held_since >= SNES_OVL_REPEAT_DELAY &&
                   now - last_repeat >= SNES_OVL_REPEAT_RATE) {
          snes_rewind_step((dir & SNES_PAD_LEFT) ? -1 : +1);
          last_repeat = now;
        }
      } else {
        held_dir = 0;
      }
      prev_pad = pad;
    }
    PresentFrozenWithOverlay();
    SDL_Delay(8);
    frames++;
  }
  SetOverlayModal(false);
  ResetAudioTimeline();
  SetAudioPaused(g_paused);
  g_state_generation = RtlStateGeneration(); /* keep the trimmed rewind history */
  OverlayNoteClosed();
  host_report_breadcrumb("rewind filmstrip CLOSED after %u pumps - guest resuming",
                         frames);
  GameReset();
}

/* The main loop's rewind request: the hotkey flag or the pad gesture. True
 * when the strip opened and ran to its close; the caller then skips the frame
 * (the guest was frozen). The flag is consumed before the modal loop: the
 * caller leaves through `continue`, and a flag cleared only after this call
 * stayed set and reopened the strip right after commit or close. */
static bool RunRewindRequest(bool *running) {
  const bool requested = g_rewind_hotkey || PadGesturePressed(&g_rewind_gesture);
  g_rewind_hotkey = 0;
  if (!requested || snes_rewind_is_open() || snes_savestate_menu_is_open())
    return false;
  /* Refused during netplay by snes_rewind_open() itself: one machine
   * cannot move its own clock backwards while a peer is watching. */
  if (!snes_rewind_open())
    return false;
  RunRewindLoop(running);
  return true;
}

/* ── Audio ────────────────────────────────────────────────────────────────── */

static SDL_mutex *g_audio_mutex;
static uint8 *g_audiobuffer, *g_audiobuffer_cur, *g_audiobuffer_end;
static int g_frames_per_block;
static uint8 g_audio_channels;
static SDL_AudioDeviceID g_audio_device;
/* Only the thread executing guest work may wait for the audio consumer. */
static _Thread_local bool g_audio_producer_active;
static _Thread_local unsigned g_apu_lock_depth;
static _Thread_local bool g_audio_consumer_stalled;
static _Thread_local uint32_t g_audio_stalled_read;
static bool g_audio_primed;  /* protected by g_audio_mutex */
#define HOST_AUDIO_PREFILL 2136u
#define HOST_AUDIO_HIGH_WATER 4096u
#if SNESRECOMP_SDL3
/* SDL3 replaced the pull callback with an SDL_AudioStream the app pushes into,
 * so the mixer needs a scratch buffer sized to whatever the stream asks for. */
static SDL_AudioStream *g_audio_stream;
static uint8 *g_audio_stream_buffer;
static size_t g_audio_stream_buffer_size;
#endif

static void ResetAudioTimeline(void) {
  RtlApuLock();
  g_audiobuffer_end = g_audiobuffer_cur;
  g_audio_primed = false;
  RtlApuUnlock();
#if SNESRECOMP_SDL3
  /* The stream callback takes the APU mutex: never acquire SDL's stream
   * lock while holding that mutex in the opposite order. */
  if (g_audio_stream) SDL_ClearAudioStream(g_audio_stream);
#endif
}

void RtlApuLock(void) {
  SDL_LockMutex(g_audio_mutex);
  ++g_apu_lock_depth;
}

void RtlApuUnlock(void) {
  --g_apu_lock_depth;
  SDL_UnlockMutex(g_audio_mutex);
  if (g_apu_lock_depth == 0 && g_audio_producer_active)
    RtlAudioWaitForConsumer();
}

static void HostWaitForAudioProducer(void) {
  if (!g_audio_producer_active || !g_snes || !g_snes->apu) return;
  uint32_t start = (uint32_t)SDL_GetTicks();
  for (;;) {
    RtlApuLock();
    uint32_t queued = dsp_available(g_snes->apu->dsp);
    uint32_t read = g_snes->apu->dsp->sampleRead;
    RtlApuUnlock();
    if (queued <= HOST_AUDIO_HIGH_WATER) {
      g_audio_consumer_stalled = false;
      return;
    }
    /* Callbacks may run without consuming native PCM (startup priming or a
     * stopped stream). Only FIFO progress rearms a stalled producer. */
    if (g_audio_consumer_stalled && read == g_audio_stalled_read) return;
    g_audio_consumer_stalled = false;
    if ((uint32_t)((uint32_t)SDL_GetTicks() - start) >= 250u) {
      g_audio_consumer_stalled = true;
      g_audio_stalled_read = read;
      return;
    }
#if SNESRECOMP_PRIVATE_REVIEW
    FrameTiming *timing = g_frame_timing_thread_owner;
    const double wait_start = timing ? MonotonicSeconds() : 0;
#endif
    SDL_Delay(1);
#if SNESRECOMP_PRIVATE_REVIEW
    if (timing) {
      timing->audio_producer_wait += MonotonicSeconds() - wait_start;
      ++timing->audio_producer_delay_calls;
    }
#endif
  }
}

/* Backend-agnostic mixer body. SDL2 calls it from its pull callback; SDL3 calls
 * it to fill a scratch buffer that is then pushed into the audio stream. */
static void FillAudioBuffer(Uint8 *stream, int len) {
  /* Boot-stage marker: proves the audio thread reached the mixer at
   * least once (the "crashed before the first sound" class of report). */
  static SDL_atomic_t first_cb;
  if (SDL_AtomicCAS(&first_cb, 0, 1))
    host_report_breadcrumb("first audio callback (len=%d)", len);
  if (!snesrecomp_sdl_lock_mutex(g_audio_mutex)) Die("Mutex lock failed!");
  while (len != 0) {
    if (g_audiobuffer_end - g_audiobuffer_cur == 0) {
      uint32_t available = dsp_available(g_snes->apu->dsp);
      if (!g_audio_primed && available < HOST_AUDIO_PREFILL) {
        /* Startup/save-load starvation needs a cushion before playback
         * resumes. Retain all native PCM; count the undelivered output just
         * like any other underrun rather than hiding it from diagnostics. */
        memset(g_audiobuffer, 0, g_frames_per_block * g_audio_channels * sizeof(int16));
        audio_trace_on_output_underflow(available, g_frames_per_block);
      } else {
        g_audio_primed = true;
        RtlRenderAudio((int16 *)g_audiobuffer, g_frames_per_block, g_audio_channels);
        if (dsp_available(g_snes->apu->dsp) < 4)
          g_audio_primed = false;
      }
      g_audiobuffer_cur = g_audiobuffer;
      g_audiobuffer_end = g_audiobuffer + g_frames_per_block * g_audio_channels * sizeof(int16);
    }
    int n = IntMin(len, g_audiobuffer_end - g_audiobuffer_cur);
    if (g_sdl_audio_mixer_volume == SNESRECOMP_SDL_MIX_MAXVOLUME) {
      memcpy(stream, g_audiobuffer_cur, n);
    } else {
      SDL_memset(stream, 0, n);
#if SNESRECOMP_SDL3
      /* SDL3 takes a 0..1 float gain instead of a 0..128 integer volume. */
      SDL_MixAudio(stream, g_audiobuffer_cur, SDL_AUDIO_S16, n,
                   (float)g_sdl_audio_mixer_volume /
                       SNESRECOMP_SDL_MIX_MAXVOLUME);
#else
      SDL_MixAudioFormat(stream, g_audiobuffer_cur, AUDIO_S16, n,
                         g_sdl_audio_mixer_volume);
#endif
    }
    g_audiobuffer_cur += n;
    stream += n;
    len -= n;
  }
  SDL_UnlockMutex(g_audio_mutex);
}

#if SNESRECOMP_SDL3
static void SDLCALL AudioStreamCallback(
    void *userdata, SDL_AudioStream *stream, int additional_amount,
    int total_amount) {
  (void)userdata;
  (void)total_amount;
  if (additional_amount <= 0) return;
  if ((size_t)additional_amount > g_audio_stream_buffer_size) {
    uint8 *resized =
        (uint8 *)realloc(g_audio_stream_buffer, additional_amount);
    if (!resized) return;
    g_audio_stream_buffer = resized;
    g_audio_stream_buffer_size = (size_t)additional_amount;
  }
  FillAudioBuffer(g_audio_stream_buffer, additional_amount);
  SDL_PutAudioStreamData(stream, g_audio_stream_buffer, additional_amount);
}
#else
static void SDLCALL AudioCallback(void *userdata, Uint8 *stream, int len) {
  (void)userdata;
  FillAudioBuffer(stream, len);
}
#endif

static void SetAudioPaused(bool paused) {
#if SNESRECOMP_SDL3
  if (g_audio_stream) {
    if (paused) SDL_PauseAudioStreamDevice(g_audio_stream);
    else SDL_ResumeAudioStreamDevice(g_audio_stream);
  }
#else
  if (g_audio_device) SDL_PauseAudioDevice(g_audio_device, paused);
#endif
}

/* ── SDL_Renderer presenter ───────────────────────────────────────────────── */

static SDL_Renderer *g_renderer;
static SDL_Texture *g_texture;
static SDL_Rect g_sdl_renderer_rect;
static SDL_Rect g_sdl_present_rect;
/* Blurred borders on the SDL renderer (Direct3D, Metal, software): the
 * frame's locked pixels, read at EndDraw before the unlock, and a small
 * texture stretched under the picture (blur_borders.h). */
static uint8 *g_sdl_locked_pixels;
static int g_sdl_locked_pitch;
static SDL_Texture *g_blur_sdl_texture;
enum { kBlurSdlW = 128, kBlurSdlH = 96 };

void snesrecomp_desktop_audio_diagnostics(int enabled,
    const SnesDesktopHostFrameStats *frame, int final_snapshot) {
  if (!enabled || !g_audio_mutex) { snes_audio_report_note(0, NULL, 0, 0); return; }
  unsigned flags = snes_audio_report_note(enabled, frame, RtlStateGeneration(), final_snapshot);
  if (!(flags & SNES_AUDIO_REPORT_SAMPLE)) return;
  AudioTraceStats audio;
  audio_trace_get_stats(&audio); /* The existing getter takes its own APU lock. */
  SnesAudioReportContext context = {0};
  if (flags & SNES_AUDIO_REPORT_CONTEXT) {
    const bool video_live = (SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) != 0;
    const bool audio_live = (SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) != 0;
    context.video_driver = video_live ? SDL_GetCurrentVideoDriver() : NULL;
    context.audio_driver = audio_live ? SDL_GetCurrentAudioDriver() : NULL;
    context.requested_renderer = g_config.renderer[0] ? g_config.renderer : "auto";
    context.renderer = video_live && g_renderer ? snesrecomp_sdl_renderer_name(g_renderer) :
        video_live && g_config.output_method == kOutputMethod_OpenGL ? "OpenGL" : "unavailable";
#if SNESRECOMP_SDL3
    context.device = audio_live && g_audio_device ? SDL_GetAudioDeviceName(g_audio_device) : "not open";
#else
    /* This host opens NULL, the default device. SDL2 does not identify the
     * physical endpoint behind an opened playback ID. Do not guess index 0. */
    context.device = audio_live && g_audio_device ? "System default output (SDL2)" : "not open";
#endif
  }
  snes_audio_report_emit(&audio, (flags & SNES_AUDIO_REPORT_CONTEXT) ? &context : NULL);
}

static bool SdlRenderer_Init(SDL_Window *window) {
  (void)window;
  if (g_config.shader)
    fprintf(stderr, "Warning: Shaders are supported only with the OpenGL backend\n");

  /* SDL3 dropped the renderer flags argument (software vs accelerated is
   * chosen by driver name, vsync is set separately) and removed
   * SDL_RendererInfo entirely. snesrecomp_sdl_create_renderer() hides both. */
#if SNESRECOMP_SDL_GLES2_ONLY
  SDL_Renderer *renderer = snesrecomp_sdl_create_renderer_named(
      g_window, "opengles2", /*vsync=*/VSyncInterval());
#else
  bool want_software = g_config.output_method == kOutputMethod_SDLSoftware;
  SDL_Renderer *renderer = snesrecomp_sdl_create_renderer(
      g_window, want_software,
      /*vsync=*/VSyncInterval());
#endif
  if (renderer == NULL) {
    printf("Failed to create renderer: %s\n", SDL_GetError());
    return false;
  }
#if SNESRECOMP_SDL_GLES2_ONLY
  const char *selected_driver = snesrecomp_sdl_renderer_name(renderer);
  if (!selected_driver || strcmp(selected_driver, "opengles2") != 0) {
    fprintf(stderr, "Required SDL2 OpenGL ES 2 renderer unavailable (selected: %s)\n",
            selected_driver ? selected_driver : "(unknown)");
    SDL_DestroyRenderer(renderer);
    return false;
  }
#endif
  if (kDebugFlag || HostGetenv("HOST_PROFILE") || HostGetenv("FRAME_TIMING")) {
    const char *name = snesrecomp_sdl_renderer_name(renderer);
    printf("Renderer: %s (vsync=%d display_hz=%.3f simulation_hz=%.6f)\n",
           name ? name : "(unknown)", snesrecomp_sdl_get_render_vsync(renderer),
           DisplayRefresh(), g_simulation_hz);
  }
  g_renderer = renderer;

  g_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                g_snes_width, g_snes_height);
  if (g_texture == NULL) {
    printf("Failed to create texture: %s\n", SDL_GetError());
    return false;
  }
  /* SNES frames are opaque RGB with a zero alpha byte; SDL3 would blend
   * them away to the black clear colour. */
  snesrecomp_sdl_set_texture_opaque(g_texture);
  /* SDL3 sets filtering per-texture rather than through the global
   * SDL_HINT_RENDER_SCALE_QUALITY hint, so this must follow texture creation. */
  snesrecomp_sdl_set_texture_linear(g_texture, g_config.linear_filtering);
  return true;
}

static void SdlRenderer_Destroy(void) {
  if (g_blur_sdl_texture) SDL_DestroyTexture(g_blur_sdl_texture);
  g_blur_sdl_texture = NULL;
  SDL_DestroyTexture(g_texture);
  SDL_DestroyRenderer(g_renderer);
}

static void SdlRenderer_GetOutputSize(int *width, int *height) {
  if (!snesrecomp_sdl_get_render_output_size(g_renderer, width, height)) {
    *width = 0;
    *height = 0;
  }
}

static void SdlRenderer_BeginDraw(int width, int height, uint8 **pixels, int *pitch) {
  /* SDL_QueryTexture is gone in SDL3; the shim reads w/h either way. */
  int texture_width = 0, texture_height = 0;
  snesrecomp_sdl_get_texture_size(g_texture, &texture_width, &texture_height);
  if (texture_width != width || texture_height != height) {
    SDL_DestroyTexture(g_texture);
    g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ARGB8888,
                                  SDL_TEXTUREACCESS_STREAMING, width, height);
    if (!g_texture)
      Die("SDL texture allocation failed");
    snesrecomp_sdl_set_texture_linear(g_texture, g_config.linear_filtering);
  }
  snesrecomp_sdl_set_texture_opaque(g_texture);
  int output_width = 0, output_height = 0;
  SdlRenderer_GetOutputSize(&output_width, &output_height);
  SnesDisplayViewport viewport;
  SnesDisplayAspect_ComputeViewport(width / g_present_horizontal_scale, height, output_width, output_height,
                                    SnesDisplayAspect_Clamp(g_config.display_aspect),
                                    g_config.ignore_aspect_ratio, false, &viewport);
  if (g_game->compute_viewport)
    g_game->compute_viewport(width / g_present_horizontal_scale, height,
                              output_width, output_height, &viewport);
  if (g_config.integer_scaling)
    SnesDisplayAspect_ApplyIntegerScaling(width / g_present_horizontal_scale,
        height, SnesDisplayAspect_Clamp(g_config.display_aspect), &viewport);
  g_sdl_present_rect.x = viewport.x;
  g_sdl_present_rect.y = viewport.y;
  g_sdl_present_rect.w = viewport.width;
  g_sdl_present_rect.h = viewport.height;
  g_sdl_renderer_rect.w = width;
  g_sdl_renderer_rect.h = height;
  HostProfileToken lock_start=ProfileStart();
  if (!snesrecomp_sdl_lock_texture(g_texture, &g_sdl_renderer_rect,
                                   (void **)pixels, pitch)) {
    printf("Failed to lock texture: %s\n", SDL_GetError());
    *pixels = NULL;
    return;
  }
  g_sdl_locked_pixels = *pixels;
  g_sdl_locked_pitch = *pitch;
  ProfileEnd(SNES_HOST_TEXTURE_LOCK,lock_start);
}

/* Bars around the picture: the whole output is not covered by it. */
static bool SdlBlurWanted(void) {
  if (!g_config.blur_borders || !g_sdl_locked_pixels) return false;
  int ow = 0, oh = 0;
  SdlRenderer_GetOutputSize(&ow, &oh);
  return g_sdl_present_rect.w < ow || g_sdl_present_rect.h < oh;
}

/* Reads the locked frame (call before SDL_UnlockTexture). */
static bool SdlBlurPrepare(uint32 *pixels) {
  const int w = g_sdl_renderer_rect.w, h = g_sdl_renderer_rect.h;
  if (w <= 0 || h <= 0 || g_sdl_locked_pitch < w * 4) return false;
  uint32_t small[kBlurH][kBlurW];
  SnesBlurBorders_Compute((const uint32_t *)g_sdl_locked_pixels, g_sdl_locked_pitch / 4, w, h, small);
  SnesBlurBorders_Upsample(small, pixels, kBlurSdlW, kBlurSdlH);
  return true;
}

static void SdlBlurDraw(const uint32 *pixels) {
  if (!g_blur_sdl_texture) {
    /* SDL2 takes linear filtering from a hint read when a texture is made;
     * SDL3 per texture. Either way the blur is always smooth. */
#if !SNESRECOMP_SDL3
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
#endif
    g_blur_sdl_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ARGB8888,
                                           SDL_TEXTUREACCESS_STATIC, kBlurSdlW, kBlurSdlH);
#if !SNESRECOMP_SDL3
    snesrecomp_sdl_set_texture_linear(g_texture, g_config.linear_filtering);
#endif
    if (!g_blur_sdl_texture) return;
    snesrecomp_sdl_set_texture_linear(g_blur_sdl_texture, true);
    snesrecomp_sdl_set_texture_opaque(g_blur_sdl_texture);
  }
  SDL_UpdateTexture(g_blur_sdl_texture, NULL, pixels, kBlurSdlW * 4);
  snesrecomp_sdl_render_texture(g_renderer, g_blur_sdl_texture, NULL, NULL);
}

static void CaptureSdlFrame(uint32 frame) {
#if SNESRECOMP_SDL3
  SDL_Surface *native_surface = SDL_RenderReadPixels(g_renderer, NULL);
  SDL_Surface *argb = native_surface;
  if (native_surface && native_surface->format != SDL_PIXELFORMAT_ARGB8888) {
    argb = SDL_ConvertSurface(native_surface, SDL_PIXELFORMAT_ARGB8888);
    SDL_DestroySurface(native_surface);
  }
  if (argb) {
    HeadlessCapture_Present(argb->pixels, argb->pitch, argb->w, argb->h,
                           0, 0, argb->w, argb->h, frame);
    SDL_DestroySurface(argb);
    return;
  }
#else
  int width, height;
  SdlRenderer_GetOutputSize(&width, &height);
  if (width > 0 && height > 0) {
    const int pitch = width * 4;
    uint8 *pixels = malloc((size_t)pitch * height);
    if (pixels && SDL_RenderReadPixels(g_renderer, NULL, SDL_PIXELFORMAT_ARGB8888,
                                      pixels, pitch) == 0) {
      HeadlessCapture_Present(pixels, pitch, width, height, 0, 0, width, height, frame);
      free(pixels);
      return;
    }
    free(pixels);
  }
#endif
  HeadlessCapture_Present(NULL, 0, 0, 0, 0, 0, 0, 0, frame);
}

#if SNESRECOMP_STANDARD_REVIEW
static RecompReviewServer *g_standard_review;
static unsigned *g_review_frame;
static bool *g_review_running;
static int g_review_pending, g_review_presented, g_review_ready;
static const char *g_review_scene="none", *g_review_completion="cold_start";
static void StandardReviewPresented(void) {
  g_review_presented=1;
  if(g_review_pending){g_review_pending=0;g_review_scene=g_review_completion;g_review_ready=strcmp(g_review_scene,"failed")!=0;}
}
static bool StandardReviewPrepare(void *unused,const char *key,const char *mode,
    const char *args,char *error,size_t size) {
  (void)unused;(void)key;(void)mode;
  if(g_netplay_session){snprintf(error,size,"Scene preparation is unavailable in netplay");return false;}
  char state[32768];int found=recomp_review_json_string(args,"state",state,sizeof state);
  if(found<0||(found&&!state[0])){snprintf(error,size,"Invalid state path");return false;}
  g_paused=true;g_review_pending=1;g_review_ready=0;g_review_presented=0;g_review_scene="pending";
  g_review_completion="cold_start";
  if(found){
    if(RtlLoadSnapshot(state)){GameReset();g_review_completion="restored";}
    else{g_review_completion="failed";fprintf(stderr,"[review] Native snapshot restore refused\n");}
  }
  return true;
}
static void StandardReviewStatus(void *unused,RecompReviewStatus *status) {
  (void)unused;status->frame=*g_review_frame;status->paused=g_paused;
  status->phase=g_review_pending?"preparing":g_paused?(g_review_ready?"ready":"paused"):"running";
  status->scene=g_review_scene;
  status->scripted_input=(g_script_entries&&g_script_index<g_script_count)||g_script_force_poke_count||
      HeadlessCapture_HasInput()||debug_server_get_controller_active_mask();
}
static bool StandardReviewPause(void *unused,char *error,size_t size) {
  (void)unused;
  if(g_netplay_session){snprintf(error,size,"Local pause is unavailable in netplay");return false;}
  g_paused=true;g_review_ready=0;return true;
}
static bool StandardReviewResume(void *unused,char *error,size_t size) {
  (void)unused;
  if(g_netplay_session||g_review_pending){snprintf(error,size,"Local resume is unavailable during preparation or netplay");return false;}
  g_script_index=g_script_count;g_script_force_poke_count=0;g_script_controllers=0;
  g_script_quit=0;HeadlessCapture_ReleaseInput();debug_server_release_controller_inputs();
  SnesReviewReleaseInput();g_input_state=g_pad_buttons=g_mouse_buttons=0;
  memset(g_seat_keys,0,sizeof g_seat_keys);memset(g_seat_keymap,0,sizeof g_seat_keymap);memset(g_seat_pad,0,sizeof g_seat_pad);
  for(int seat=0;seat<kSnesHostPadSeats;++seat){g_gamepad[seat].axis_buttons=0;RtlSetPadState(seat,0);}
  g_review_ready=0;g_paused=false;return true;
}
static bool StandardReviewCapture(void *unused,const char *path,const char *view,char *error,size_t size) {
  (void)unused;(void)view;
  if(!g_review_presented){snprintf(error,size,"No complete presented picture yet");return false;}
  unsigned w=0,h=0;unsigned char *rgba=NULL;
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  if(g_config.output_method==kOutputMethod_OpenGL)rgba=OpenGLRenderer_ReadPresented(&w,&h);
  else
#endif
  if(g_renderer&&g_texture){
    /* The retained texture and original rectangles re-present the same frame;
     * this never asks the game renderer or guest to execute. */
    SDL_RenderClear(g_renderer);
    snesrecomp_sdl_render_texture(g_renderer,g_texture,&g_sdl_renderer_rect,&g_sdl_present_rect);
#if SNESRECOMP_SDL3
    SDL_Surface *native=SDL_RenderReadPixels(g_renderer,NULL);
    SDL_Surface *surface=native?SDL_ConvertSurface(native,SDL_PIXELFORMAT_RGBA32):NULL;
    if(native)SDL_DestroySurface(native);
    if(surface){
      if(surface->w>0&&surface->h>0&&(uint64_t)surface->w*surface->h<=16000000u){
        w=(unsigned)surface->w;h=(unsigned)surface->h;rgba=malloc((size_t)w*h*4);
        if(rgba)for(unsigned y=0;y<h;++y)memcpy(rgba+(size_t)y*w*4,(unsigned char *)surface->pixels+(size_t)y*surface->pitch,(size_t)w*4);
      }
      SDL_DestroySurface(surface);
    }
#else
    int width=0,height=0;SdlRenderer_GetOutputSize(&width,&height);
    if(width>0&&height>0&&(uint64_t)width*height<=16000000u){
      w=(unsigned)width;h=(unsigned)height;rgba=malloc((size_t)w*h*4);
      if(rgba&&SDL_RenderReadPixels(g_renderer,NULL,SDL_PIXELFORMAT_RGBA32,rgba,(int)w*4)!=0){free(rgba);rgba=NULL;}
    }
#endif
    SDL_RenderPresent(g_renderer);
  }
  if(!rgba){snprintf(error,size,"Presented client readback is unavailable");return false;}
  bool ok=recomp_review_write_png_rgba(path,w,h,rgba,(size_t)w*4,error,size);free(rgba);return ok;
}
static void StandardReviewQuit(void *unused){(void)unused;*g_review_running=false;}
static bool StandardReviewBegin(unsigned *frame,bool *running) {
  g_review_frame=frame;g_review_running=running;
  RecompReviewConfig config={0};config.engine="snesrecomp";
  config.build_json="{\"purpose\":\"developer\",\"source\":\"" SNESRECOMP_REVIEW_SOURCE "\"}";
  config.prepare="in_process";config.restart="relaunch_owner_play";
  config.status=StandardReviewStatus;config.prepare_case=StandardReviewPrepare;
  config.pause=StandardReviewPause;config.resume=StandardReviewResume;
  /* A title with secondary player views must not receive a partial picture
   * advertised as the complete presented composition. Keep capture manual. */
  config.capture_png=g_game->secondary_view?NULL:StandardReviewCapture;
  config.request_quit=StandardReviewQuit;
  char error[1024];g_standard_review=recomp_review_create_from_env(&config,error,sizeof error);
  if(!g_standard_review&&error[0]){fprintf(stderr,"[review] %s\n",error);return false;}
  if(g_standard_review){g_paused=true;g_review_pending=1;g_review_scene="pending";}
  return true;
}
#endif
static void SdlRenderer_EndDraw(void) {
  static uint32 blur[kBlurSdlW * kBlurSdlH];
  const bool blurred = !g_present_unseen && SdlBlurWanted() && SdlBlurPrepare(blur);
  g_sdl_locked_pixels = NULL;
  HostProfileToken phase=ProfileStart();
  SDL_UnlockTexture(g_texture);
  ProfileEnd(SNES_HOST_TEXTURE_UNLOCK,phase);
  /* Nothing on screen to update. On the dummy driver the software renderer
   * still cleared the window and scaled every frame into it: 21.5% of Final
   * Fantasy Mystic Quest's main thread in an unpaced headless run. Frame
   * dumps, the debug server and presentation history read the locked buffer
   * before this; save-state and rewind thumbnails read the PPU's own. */
  if (g_present_unseen) return;
  phase=ProfileStart();
  SDL_RenderClear(g_renderer);
  if (blurred) SdlBlurDraw(blur);
  ProfileEnd(SNES_HOST_CLEAR,phase);phase=ProfileStart();
  /* SDL3's SDL_RenderTexture takes SDL_FRect, not SDL_Rect. */
  snesrecomp_sdl_render_texture(g_renderer, g_texture, &g_sdl_renderer_rect,
                                &g_sdl_present_rect);
  ProfileEnd(SNES_HOST_BLIT,phase);
  if (HeadlessCapture_FrameWanted(g_present_frame))
    CaptureSdlFrame(g_present_frame);
  phase=ProfileStart();SDL_RenderPresent(g_renderer);ProfileEnd(SNES_HOST_SWAP,phase);
}

/* SDL_Renderer re-activates its own context on every call, so only the
 * settings a live renderer holds need re-applying. */
static void SdlRenderer_Reconfigure(void) {
  if (!g_renderer) return;
  if (g_config.output_method != kOutputMethod_SDLSoftware)
    snesrecomp_sdl_set_render_vsync(g_renderer, VSyncInterval());
  if (g_texture)
    snesrecomp_sdl_set_texture_linear(g_texture, g_config.linear_filtering);
}

static void HostObserve(SnesHostObservationKind kind,unsigned phase,
    double at,double elapsed,double cpu,double wanted,const char *event) {
  if (!g_game || !g_game->host_observation ||
      (kind!=SNES_HOST_SESSION && kind!=SNES_HOST_END && !HostObservationEnabled())) return;
  static int width,height;
  static Uint32 window_flags;
  static uint64_t last_missed,total_missed;
  if(g_observation_clock) {
    uint64_t missed=g_observation_clock->missed_presentations;
    total_missed+=missed>=last_missed?missed-last_missed:missed;
    last_missed=missed;
  }
  SnesHostObservation o={.kind=kind,.phase=(SnesHostPhase)phase,
      .frame=kind==SNES_HOST_PHASE && phase!=kProfilePresent?g_profile_frame:g_present_frame,
      .presentations=g_observation_presentations?*g_observation_presentations:0,
      .missed_presentations=total_missed,
      .at=at,.seconds=elapsed,.thread_cpu_seconds=cpu,.wanted_seconds=wanted,
      .window=g_window,.renderer=g_renderer,.vsync=(int)g_config.vsync,
      .paused=g_paused!=0,.event=event,.refresh_hz=DisplayRefresh(),
      .controller_id=(int)g_gamepad[0].joystick_id,
      .controller_attached=g_gamepad[0].joystick_id!=(SDL_JoystickID)-1,
      .controller_x=g_gamepad[0].last_axis_x,.controller_y=g_gamepad[0].last_axis_y,
      .controller_buttons=g_gamepad[0].modifiers,
      .backend=g_config.output_method==kOutputMethod_OpenGL?"OpenGL":
          g_config.output_method==kOutputMethod_SDLSoftware?"SDL software":"SDL"};
  if (g_window && (kind==SNES_HOST_SESSION || kind==SNES_HOST_ITERATION || phase==kProfilePresent)) {
    int w=0,h=0;g_renderer_funcs.GetOutputSize(&w,&h);
    Uint32 flags=(Uint32)SDL_GetWindowFlags(g_window);
    if (kind!=SNES_HOST_SESSION && (w!=width || h!=height || flags!=window_flags))
      o.event="window changed";
    width=w;height=h;window_flags=flags;
  }
  o.width=width;o.height=height;
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  SnesHdGpuStats stats={0};
  if (g_config.output_method==kOutputMethod_OpenGL) {
    o.shader_loaded=snesrecomp_opengl_shader_loaded();
    if (kind==SNES_HOST_SESSION)
      snesrecomp_opengl_video_info(&o.gpu,&o.gpu_vendor,&o.driver,&o.vsync);
    if (kind==SNES_HOST_PHASE && phase==kProfilePresent && snesrecomp_opengl_hd_stats(&stats))
      o.hd_gpu=&stats;
  }
#endif
  g_game->host_observation(&o);
}

static const struct RendererFuncs kSdlRendererFuncs = {
  &SdlRenderer_Init,
  &SdlRenderer_Destroy,
  &SdlRenderer_GetOutputSize,
  &SdlRenderer_BeginDraw,
  &SdlRenderer_EndDraw,
  &SdlRenderer_Reconfigure,
};

void MkDir(const char *s) {
#if defined(_WIN32)
  _mkdir(s);
#else
  mkdir(s, 0755);
#endif
}

/* ── Crash pipeline ───────────────────────────────────────────────────────── */

static void dump_cpu_state(void) {
  fprintf(stderr, "  CpuState: A=%04X X=%04X Y=%04X S=%04X D=%04X DB=%02X PB=%02X "
                  "P=%02X m=%u x=%u e=%u\n",
                  g_cpu.A, g_cpu.X, g_cpu.Y, g_cpu.S, g_cpu.D, g_cpu.DB, g_cpu.PB,
                  g_cpu.P, g_cpu.m_flag, g_cpu.x_flag, g_cpu.emulation);
}
static void crash_handler(int sig) {
  extern const char *g_last_recomp_func;
  extern void RecompStackDump(void);
  fprintf(stderr, "\n*** CRASH (signal %d) in recomp func: %s ***\n",
          sig, g_last_recomp_func ? g_last_recomp_func : "(unknown)");
  dump_cpu_state();
  RecompStackDump();
  cpu_trace_dump_dbpb("CRASH — DB/PB mutations");
  cpu_trace_dump_recent("CRASH — main trace ring", 256);
  fflush(stderr);
  recomp_post_mortem_dump("signal", NULL);
  _exit(128 + sig);
}

#ifdef _WIN32
static LONG WINAPI seh_handler(EXCEPTION_POINTERS* info) {
  extern const char *g_last_recomp_func;
  extern void RecompStackDump(void);
  DWORD code = info->ExceptionRecord->ExceptionCode;
  void* addr = info->ExceptionRecord->ExceptionAddress;
  fprintf(stderr, "\n*** SEH CRASH code=0x%08lX at %p, last recomp func: %s ***\n",
          code, addr, g_last_recomp_func ? g_last_recomp_func : "(unknown)");
  if (code == EXCEPTION_ACCESS_VIOLATION) {
    ULONG_PTR kind = info->ExceptionRecord->ExceptionInformation[0];
    ULONG_PTR fault_addr = info->ExceptionRecord->ExceptionInformation[1];
    fprintf(stderr, "    access violation: %s at 0x%p\n",
            kind == 0 ? "read" : (kind == 1 ? "write" : "execute"),
            (void*)fault_addr);
  }
  dump_cpu_state();
  RecompStackDump();
  cpu_trace_dump_dbpb("SEH CRASH — DB/PB mutations");
  cpu_trace_dump_recent("SEH CRASH — main trace ring", 256);
  fflush(stderr);
  recomp_post_mortem_dump("seh", info);
  return EXCEPTION_EXECUTE_HANDLER;
}
#endif

static void post_mortem_atexit(void) {
  recomp_post_mortem_dump("atexit", NULL);
}

/* ── Mods / launcher / netplay glue ───────────────────────────────────────── */

#if SNESRECOMP_ENABLE_MODS
static int g_mods_ready;

/* Mod input transforms (mod_runtime.h) on one local seat's button word,
 * before netplay, replay recording, run-ahead or the guest see it. */
static uint16 ModTransformSeat(uint16 buttons, int player) {
  const GamepadInfo *pad = &g_gamepad[player & 1];
  SnesModInputContext ctx = {
    .player = player, .wram = g_ram,
    .right_x = pad->right_axis_x, .right_y = pad->right_axis_y,
    .left_trigger = pad->left_trigger, .right_trigger = pad->right_trigger,
  };
  return snes_mod_runtime_transform_input_c(buttons & 0x0fff, &ctx);
}
static uint32 ModTransformInputs(uint32 inputs) {
  if (!g_mods_ready) return inputs;
  uint32 p1 = ModTransformSeat((uint16)(inputs & 0x0fff), 0);
  uint32 p2 = ModTransformSeat((uint16)((inputs >> 12) & 0x0fff), 1);
  return (inputs & ~0xffffffu) | p1 | p2 << 12;
}
#endif

#if defined(SNES_HAS_LOBBY_CLIENT)
static SnesNetplayConfig g_netplay_cfg;
static int g_netplay_pending;    /* launcher armed a session; start after SnesInit */
static int g_netplay_variant;
static int g_netplay_from_lobby; /* admit pump waits for the lobby peer */
static int g_netplay_exit_requested;

static void host_lobby_ensure_init(void) {
  static int once;
  SnesHostLobbyIdentity id;
  SnesHostLobbyOpts opts;
  if (once)
    return;
  once = 1;
  memset(&id, 0, sizeof(id));
  id.game_name = g_game->display_name;
  id.game_version = g_game->build_version ? g_game->build_version : "dev";
  id.lan_registry_path = "netplay_lan_lobby.txt";
  id.default_lobby_name = "Netplay Lobby";
  memset(&opts, 0, sizeof(opts));
  opts.rematch_set_ready = 1;
  opts.max_players = g_game->num_players;
  const SnesHostLobbyOpts *declared = g_game->lobby_options
      ? g_game->lobby_options() : NULL;
  if (declared) {
    opts = *declared;
    if (!opts.max_players) opts.max_players = g_game->num_players;
  }
  if (snes_host_lobby_init(&id, &opts) != 0)
    fprintf(stderr, "netplay: snes_host_lobby_init failed\n");
}

/* Called after validation of the selected image (including a cached initial
 * choice). NULL clears it. Never advertise the build's expected image. */
static void HostVerifiedRomFingerprint(const uint8_t *image, size_t size) {
  snes_lobby_set_disc_fp(NULL);
  if(!image || !size)return;
  size_t header=size%0x8000==512?512:0;
  uint8_t hash[32];char hex[65];
  sha256_compute(image+header,size-header,hash);
  for(unsigned i=0;i<sizeof(hash);++i)snprintf(hex+i*2,sizeof(hex)-i*2,"%02x",hash[i]);
  snes_lobby_set_disc_fp(hex);
}
static int HostVerifiedRomChanged(const char *path) {
  if(!g_game->lobby_rom_fingerprint)return 1;
  if(!path || !*path) {HostVerifiedRomFingerprint(NULL,0);return 1;}
  size_t size=0;uint8_t *image=ReadWholeFile(path,&size);
  if(!image || !size) {free(image);HostVerifiedRomFingerprint(NULL,0);return 0;}
  HostVerifiedRomFingerprint(image,size);free(image);return 1;
}

/* Self-test evidence: the menu panel this peer shows, as a BMP. */
static void NetplayMenuSelftestShot(const char *who, int serial) {
  /* SNES_NET_MENU_SELFTEST_SHOTS=dir: during the netplay menu self-test, save each shown menu panel as a BMP in this directory. */
  const char *dir = getenv("SNES_NET_MENU_SELFTEST_SHOTS");
  const uint32_t *px = NULL;
  int w = 0, h = 0;
  char path[512];
  FILE *f;
  if (!dir || !snes_savestate_menu_overlay_image(&px, &w, &h) || !px) return;
  snprintf(path, sizeof(path), "%s/menu-%s-%d.bmp", dir, who, serial);
  if (!(f = fopen(path, "wb"))) return;
  uint32_t bytes = (uint32_t)(w * h * 4);
  uint32_t hdr[13] = {54 + bytes, 0, 54, 40, (uint32_t)w, (uint32_t)-h, 0x200001, 0, bytes, 0, 0, 0, 0};
  fwrite("BM", 1, 2, f); fwrite(hdr, sizeof(hdr), 1, f); fwrite(px, bytes, 1, f); fclose(f);
}

/* Explicit desktop integration test; the harness uses private installations.
 * Exercises the synchronized menu: save, load and cancel, each opened on one
 * agreed frame, with the guest mirroring the host and refused as a driver. */
static void NetplayMenuSelftest(uint32_t frame) {
  static int enabled = -1, phase, wait, mirror_logged;
  static uint32_t hold_ms = 1000, idle_since, first_open = 60;
  static uint32_t resumed_at;
  if (enabled < 0) {
    const char *hold = getenv("SNES_NET_MENU_SELFTEST_HOLD_MS"); /* time in each menu */
    enabled = getenv("SNES_NET_MENU_SELFTEST") != NULL; /* like every SNES_NET_* knob */
    if (hold && atoi(hold) > 0) hold_ms = (uint32_t)atoi(hold);
    const char *start = getenv("SNES_NET_MENU_SELFTEST_START"); /* first menu's frame */
    if (start && atoi(start) > 0) first_open = (uint32_t)atoi(start);
  }
  if (!enabled) return;
  if (!snes_netplay_is_host()) {
    if (!phase && frame >= 30) {
      if (snes_netplay_menu_open() || snes_netplay_menu_save(11) || snes_netplay_menu_load(11) ||
          snes_netplay_menu_close())
        abort(); /* The harness requires a clean exit and the refusal marker. */
      fprintf(stderr, "[netplay_menu_test] guest actions refused\n");
      phase = 1;
    }
    if (snes_savestate_menu_is_open() && !mirror_logged) {
      fprintf(stderr, "[netplay_menu_test] guest mirror open frame=%u\n", frame);
      mirror_logged = 1;
      wait = 0;
    } else if (mirror_logged == 1 && snes_savestate_menu_is_open() &&
               snes_savestate_menu_selected() == 11) {
      /* The host's cursor has arrived: the mirror shows its slot 12. */
      NetplayMenuSelftestShot("guest", ++phase);
      mirror_logged = 2;
    } else if (!snes_savestate_menu_is_open()) {
      mirror_logged = 0;
    }
    return;
  }
  switch (phase) {
  case 0: case 3: case 6: /* open, 60 frames after the previous resume */
    if (frame < (phase ? resumed_at + 60 : first_open) || snes_netplay_menu_paused()) return;
    (void)snes_savestate_menu_poll_open(0);
    if (snes_savestate_menu_poll_open(SNES_PAD_SELECT | SNES_PAD_R)) {
      ++phase;
      wait = 0;
    }
    return;
  case 1: case 4: case 7:
    /* Stay paused a while: the guest tries inputs, and a long hold proves a
     * paused match stays connected. */
    if (!snes_netplay_menu_idle()) { wait = 0; return; }
    if (!wait++) idle_since = SDL_GetTicks();
    if (SDL_GetTicks() - idle_since < hold_ms) return;
    if (phase == 7) {
      snes_savestate_menu_handle_key(SDLK_ESCAPE, 0);
      fprintf(stderr, "[netplay_menu_test] action=cancel frame=%u\n", frame);
      phase = 8;
      return;
    }
    snes_savestate_menu_handle_key(SDLK_EQUALS, 0); /* slot 12 */
    snes_savestate_menu_poll_nav(0, SDL_GetTicks());
    NetplayMenuSelftestShot("host", phase);
    snes_savestate_menu_poll_nav(phase == 1 ? SNES_PAD_X : SNES_PAD_A, SDL_GetTicks());
    snes_savestate_menu_poll_nav(0, SDL_GetTicks());
    fprintf(stderr, "[netplay_menu_test] action=%s frame=%u\n", phase == 1 ? "save" : "load", frame);
    ++phase;
    return;
  case 2: /* close once every peer has verified the save */
    if (!snes_netplay_menu_idle()) return;
    snes_savestate_menu_poll_nav(SNES_PAD_B, SDL_GetTicks());
    snes_savestate_menu_poll_nav(0, SDL_GetTicks());
    phase = 9;
    return;
  case 5: case 8: case 9: /* wait for the resume */
    if (snes_netplay_menu_paused()) return;
    resumed_at = frame;
    phase = phase == 9 ? 3 : phase == 5 ? 6 : 10;
    return;
  default:
    return;
  }
}

static uint16_t netplay_capture_pad(void *ctx) {
  (void)ctx;
  PollLocalControls(snesrecomp_sdl_get_keyboard_state());
  const unsigned player = snes_netplay_input_player() == 1 ? 1 : 0;
  uint16_t pad = (uint16_t)snes_savestate_menu_filter_guest_input(
      (((g_input_state | g_pad_buttons) >> (player * 12)) |
       g_gamepad[player].axis_buttons) & 0x0fffu);
#if SNESRECOMP_ENABLE_MODS
  if (g_mods_ready) pad = ModTransformSeat(pad, (int)player);
#endif
  /* Local title actions follow the assigned local netplay seat. */
  pad |= PollTitleActions();
  return pad;
}

static void netplay_poll_events(void *ctx, int *want_soft_exit) {
  SDL_Event event;
  (void)ctx;
  if (g_netplay_exit_requested) {
    *want_soft_exit = g_netplay_exit_requested;
    g_netplay_exit_requested = 0;
  }
  while (SDL_PollEvent(&event)) {
    if (HandleDeviceEvent(&event)) continue;
    if (event.type == SDL_QUIT) {
      *want_soft_exit = 2;
      g_netplay_from_lobby = 0; /* Closing the window exits the application. */
    }
    if (event.type == SDL_KEYDOWN && snes_savestate_menu_is_open()) {
      snes_savestate_menu_handle_key(SNESRECOMP_SDL_EVENT_KEY(event),
                                    SNESRECOMP_SDL_EVENT_REPEAT(event));
    } else if (event.type == SDL_KEYDOWN &&
               SNESRECOMP_SDL_EVENT_KEY(event) == SDLK_ESCAPE)
      *want_soft_exit = 1;
    if (event.type == SDL_KEYDOWN)
      HandleInput(SNESRECOMP_SDL_EVENT_KEY(event), SNESRECOMP_SDL_EVENT_MOD(event), true);
    if (event.type == SDL_KEYUP)
      HandleInput(SNESRECOMP_SDL_EVENT_KEY(event), SNESRECOMP_SDL_EVENT_MOD(event), false);
  }
  PadPollerLatch();
}
#endif /* SNES_HAS_LOBBY_CLIENT */

/* The dump this project was generated from, if the player parked a copy next
 * to the executable or in the working directory. Not a requirement — it is
 * the habit tools/regen.sh documents, and skipping the prompt for someone
 * who already followed it is the whole point. */
static int FindRomBesideExe(char *out, size_t cap) {
  const char *name = g_game->rom_file;
  FILE *f;
  if (!name || !name[0])
    return 0;
  if (snesrecomp_exe_dir_path(name, out, cap)) {
    f = fopen(out, "rb");
    if (f) {
      fclose(f);
      return 1;
    }
  }
  f = fopen(name, "rb");
  if (f) {
    fclose(f);
    snprintf(out, cap, "%s", name);
    return 1;
  }
  /* Under --data-dir the lookups above searched the data folder; the
   * executable's own folder is still "beside the exe". */
  if (snesrecomp_data_dir() && snesrecomp_install_dir_path(name, out, cap)) {
    f = fopen(out, "rb");
    if (f) {
      fclose(f);
      return 1;
    }
  }
  out[0] = '\0';
  return 0;
}

/* ── main ─────────────────────────────────────────────────────────────────── */

/* ── The launcher, before boot and mid-game ──────────────────────────────── */

/* The ROM this binary was generated from. File scope because both launcher
 * entries hand it to recomp-ui, and the console resolver checks against it. */
static uint8_t g_rom_sha256[32];
static uint32_t g_rom_crc32;
static int g_rom_identity_ok;
static const char *g_program_path;       /* argv[0]: keybinds.ini sits beside it */
static const char *g_rom_path = "";      /* the running ROM, once resolved */

/* The port's catalog of known dumps, plus a "<display_name> (<region>)" entry
 * for the generated-from ROM when the port's catalog does not list it. Built
 * once per process by HostBuildRomCatalog; every ROM prompt names a refused
 * ROM from it. */
static SnesRomRevision *g_rom_catalog;
static int g_rom_catalog_count;
static char g_rom_fallback_label[160];

static const char *HostRomHelp(void) {
  if (g_game->rom_help && g_game->rom_help[0]) return g_game->rom_help;
  return "Headered (.smc) and headerless (.sfc) copies of the right dump both "
         "work; renaming a file does not change which dump it is.";
}

static int HostHexEqual(const char *a, const char *b) {
  if (!a || !b || !a[0]) return 0;
  for (; *a && *b; ++a, ++b) {
    char x = *a, y = *b;
    if (x >= 'A' && x <= 'F') x = (char)(x - 'A' + 'a');
    if (y >= 'A' && y <= 'F') y = (char)(y - 'A' + 'a');
    if (x != y) return 0;
  }
  return *a == '\0' && *b == '\0';
}

/* Whether a catalog entry is a dump this build runs. With a SHA-256 the
 * console path also enforces, that alone decides; the SHA-1 list only speaks
 * for a port catalogued by SHA-1. */
static int HostRomRevisionSupported(const SnesRomRevision *r) {
  const char *sha = g_game->expected_sha256_hex;
  if (sha && strlen(sha) == 64) return HostHexEqual(r->sha256_hex, sha);
  for (int i = 0; g_game->known_sha1_hex && i < g_game->num_known_sha1; ++i)
    if (HostHexEqual(r->sha1_hex, g_game->known_sha1_hex[i])) return 1;
  return 0;
}

static void HostBuildRomCatalog(void) {
  const SnesDesktopHostGame *game = g_game;
  const int listed = game->rom_revisions && game->num_rom_revisions > 0
                         ? game->num_rom_revisions : 0;
  free(g_rom_catalog);
  g_rom_catalog = (SnesRomRevision *)calloc((size_t)listed + 1, sizeof(*g_rom_catalog));
  g_rom_catalog_count = 0;
  if (!g_rom_catalog) return;
  if (listed) memcpy(g_rom_catalog, game->rom_revisions, (size_t)listed * sizeof(*g_rom_catalog));
  g_rom_catalog_count = listed;
  const char *sha = game->expected_sha256_hex;
  if (sha && strlen(sha) == 64 &&
      snes_rom_revision_find_sha256(g_rom_catalog, listed, sha) < 0) {
    if (game->region && game->region[0])
      snprintf(g_rom_fallback_label, sizeof(g_rom_fallback_label), "%s (%s)",
               game->display_name, game->region);
    else
      snprintf(g_rom_fallback_label, sizeof(g_rom_fallback_label), "%s",
               game->display_name);
    SnesRomRevision *own = &g_rom_catalog[g_rom_catalog_count++];
    own->label = g_rom_fallback_label;
    own->sha256_hex = sha;
    own->crc32_hex = game->expected_crc32_hex;
  }
}
static char g_mod_state_path[1100];      /* <catalog>/state.toml; "" without mods */

static const char *LauncherAssetsRoot(void) {
  static char path[1024];
  return snesrecomp_install_dir_path("assets", path, sizeof(path)) ? path : "assets";
}

/* A restart the in-game launcher asked for, carried out after shutdown. */
static struct {
  bool pending;
  bool with_state;
  bool launcher;
  char rom[1024];
  char state[1024];
} g_relaunch;

/* Every gamepad SDL knows about, seated by OpenOneGamepad's rules. */
bool snesrecomp_request_launcher(void) {
  if (!snesrecomp_host_frame_is_live() || g_netplay_session || !g_rom_path[0])
    return false;
  g_relaunch.pending = g_relaunch.launcher = true;
  g_relaunch.with_state = false;
  snprintf(g_relaunch.rom, sizeof(g_relaunch.rom), "%s", g_rom_path);
  snesrecomp_request_exit();
  return true;
}

static void OpenAllGamepads(void) {
#if SNESRECOMP_SDL3
  int njs = 0;
  SDL_JoystickID *joysticks = SDL_GetJoysticks(&njs);
#else
  int njs = SDL_NumJoysticks();
#endif
  printf("[Gamepad] SDL reports %d joystick(s). enable_gamepad=[%d,%d,%d,%d,%d]\n",
         njs, g_config.enable_gamepad[0], g_config.enable_gamepad[1],
         g_config.enable_gamepad[2], g_config.enable_gamepad[3], g_config.enable_gamepad[4]);
  for (int i = 0; i < njs; i++) {
#if SNESRECOMP_SDL3
    /* SDL3 enumerates by instance ID rather than by index. */
    SDL_JoystickID joystick = joysticks[i];
    const char *name = SDL_GetJoystickNameForID(joystick);
    int is_gc = SDL_IsGamepad(joystick);
#else
    SDL_JoystickID joystick = i;
    const char *name = SDL_JoystickNameForIndex(i);
    int is_gc = SDL_IsGameController(i);
#endif
    printf("[Gamepad]   #%d name=%s is_game_controller=%d\n",
           i, name ? name : "(null)", is_gc);
    OpenOneGamepad(joystick);
  }
#if SNESRECOMP_SDL3
  SDL_free(joysticks);
#endif
  if (njs == 0) {
    printf("[Gamepad] No joysticks detected. "
           "On Windows, plug controller in BEFORE launching, "
           "or check that XInput drivers are installed.\n");
  }
}

/* Re-seat the pads after the launcher changed which player uses one. */
static void ReassignGamepads(void) {
  for (int i = 0; i < kSnesHostPadSeats; i++) {
    if (g_gamepad[i].raw_joystick && g_gamepad[i].joystick)
      SDL_JoystickClose(g_gamepad[i].joystick);
    memset(&g_gamepad[i], 0, sizeof(g_gamepad[i]));
    g_gamepad[i].joystick_id = -1;
  }
  g_pad_buttons = 0;
  memset(g_seat_pad, 0, sizeof(g_seat_pad));
  g_state_menu_pad_hotkey = false;
  g_state_menu_pad_armed = false;
  g_state_menu_pad_was_held = false;
  OpenAllGamepads();
}

#if defined(RECOMP_LAUNCHER) && defined(RECOMP_LAUNCHER_HAS_ROM_REVISIONS)
/* The catalog in recomp-ui's shape, with each entry's support decided here. */
static RecompLauncherCRomRevision *g_launcher_revisions;

static int HostDescribeRom(void *ctx, const uint8_t *image, size_t len,
                           char *out, size_t out_size) {
  (void)ctx;
  return snes_rom_describe_header(image, len, out, out_size);
}

static void LauncherSeedRomCatalog(RecompLauncherCGameInfo *gi) {
  free(g_launcher_revisions);
  g_launcher_revisions = NULL;
  if (g_rom_catalog_count > 0)
    g_launcher_revisions = (RecompLauncherCRomRevision *)calloc(
        (size_t)g_rom_catalog_count, sizeof(*g_launcher_revisions));
  for (int i = 0; g_launcher_revisions && i < g_rom_catalog_count; ++i) {
    const SnesRomRevision *r = &g_rom_catalog[i];
    RecompLauncherCRomRevision *out = &g_launcher_revisions[i];
    out->label = r->label;
    out->sha256_hex = r->sha256_hex;
    out->sha1_hex = r->sha1_hex;
    out->crc32_hex = r->crc32_hex;
    out->note = r->note;
    out->supported = HostRomRevisionSupported(r);
  }
  gi->rom_revisions = g_launcher_revisions;
  gi->num_rom_revisions = g_launcher_revisions ? g_rom_catalog_count : 0;
  gi->rom_help = HostRomHelp();
  gi->rom_describe = HostDescribeRom;
  gi->rom_describe_ctx = NULL;
}
#endif

#if defined(RECOMP_LAUNCHER)

/* What the launcher opens on: the live settings, and what this host offers.
 * In session, netplay and Generate & rebuild are withheld -- the first would
 * replace a session that is still alive, the second the binary running it. */
static void LauncherSeed(RecompLauncherCSettings *ls, RecompLauncherCGameInfo *gi,
                         const char *config_file, int in_session) {
  const SnesDesktopHostGame *game = g_game;
  memset(ls, 0, sizeof(*ls));
  ls->output_method = g_config.output_method;
  ls->window_scale  = g_config.window_scale ? g_config.window_scale : 2;
  ls->fullscreen    = g_config.fullscreen;
  ls->ignore_aspect = g_config.ignore_aspect_ratio;
  ls->linear_filter = g_config.linear_filtering;
  ls->integer_scale = g_config.integer_scaling;
  ls->widescreen    = g_config.widescreen ? 1 : 0;
  ls->aspect_index = SnesDisplayAspect_Clamp(g_config.display_aspect);
  if (g_config.shader)
    snprintf(ls->shader_path, sizeof(ls->shader_path), "%s", g_config.shader);
  ls->enable_audio  = g_config.enable_audio;
  ls->audio_freq    = g_config.audio_freq;
  ls->volume        = g_config.volume;
  /* [Controller] SourceP1/SourceP2 is the real three-way answer (0 none,
   * 1 keyboard, 2 gamepad) and matches the launcher's row exactly.
   * EnableGamepadN is the older, lossier spelling and only decides the
   * seed when the file predates the Source keys -- deriving from it
   * unconditionally is what turned "player 2 on the keyboard" into
   * "player 2 unassigned" on every relaunch. */
  ls->player_src[0] = ConfigHasPlayerSource(0) ? g_config.player_src[0]
                                               : (g_config.enable_gamepad[0] ? 2 : 1);
  ls->player_src[1] = ConfigHasPlayerSource(1) ? g_config.player_src[1]
                                               : (g_config.enable_gamepad[1] ? 2 : 0);
  for (int seat = 2; seat < kSnesHostPadSeats && seat < RECOMP_LAUNCHER_MAX_PLAYERS; ++seat)
    ls->player_src[seat] = ConfigHasPlayerSource(seat) ? g_config.player_src[seat]
                                                       : (g_config.enable_gamepad[seat] ? 2 : 0);
#if defined(RECOMP_LAUNCHER_HAS_PLAYER_GAMEPAD_GUID)
  for (int seat = 0; seat < kSnesHostPadSeats && seat < RECOMP_LAUNCHER_MAX_PLAYERS; ++seat)
    snprintf(ls->player_gamepad_guid[seat], sizeof(ls->player_gamepad_guid[seat]),
             "%s", g_config.player_guid[seat]);
#endif
  /* Config stores deadzone as a raw stick radius; the launcher edits a
   * 0-100%. Convert in both directions, ROUNDING each way: truncating
   * both made the round trip lossy -- 10% saved as 32767/10 = 3276 read
   * back as 9%, so the slider walked down a percent every time the
   * player pressed Play. */
  for (int seat = 0; seat < RECOMP_LAUNCHER_MAX_PLAYERS; ++seat)
    ls->deadzone[seat] = (ConfigPlayerDeadzone(seat) * 100 + 32767 / 2) / 32767;
  ls->skip_launcher = g_config.skip_launcher;
  ls->msu1_enabled  = 0;
  /* Display rows the framework host wires (see FrameBlendConfigure,
   * RendererApply, the vsync flags at presenter creation, and
   * snes_runahead_run_frame in the frame loop). */
  ls->frame_blend   = g_config.frame_blend ? 1 : 0;
  ls->run_ahead     = g_config.run_ahead;
  ls->vsync         = g_config.vsync == kSnesVSync_Adaptive
                          ? RECOMP_LAUNCHER_VSYNC_ADAPTIVE
                          : g_config.vsync == kSnesVSync_Off
                                ? RECOMP_LAUNCHER_VSYNC_OFF
                                : RECOMP_LAUNCHER_VSYNC_ON;
  ls->renderer      = RendererChoice();
  if (game->rewind_settings) {
    ls->rewind_enabled  = g_config.rewind_enabled ? 1 : 0;
    ls->rewind_depth    = g_config.rewind_depth;
    ls->rewind_interval = g_config.rewind_interval;
  }

  memset(gi, 0, sizeof(*gi));
  /* SNES system identity (theme, platform label, ROM noun). One profile
   * call keeps the identity from drifting across SNES titles. */
  launcher_profile_apply("snes", gi);
  gi->has_integer_scale = 1;
#if defined(RECOMP_LAUNCHER_HAS_MOUSE_BUTTON_BINDS)
  gi->has_mouse_button_binds = 1;
#endif
  static char region_buf[64];
  gi->name = game->display_name;
  if (game->region && game->region[0]) {
    snprintf(region_buf, sizeof(region_buf), "(%s)", game->region);
    gi->region = region_buf;
  }
  /* In session the running game holds SRAM in memory and writes it at exit,
   * so the SAVES panel's import/delete would be silently overwritten. */
  gi->sram_path = in_session ? NULL : game->sram_path;
#ifdef SNESRECOMP_TITLE_PLAYERS
  gi->num_players = SNESRECOMP_TITLE_PLAYERS;
#else
  gi->num_players = game->num_players > 0 ? game->num_players : 1;
#endif
  gi->expected_crc = g_rom_crc32;
  gi->has_expected_crc = g_rom_identity_ok;
  gi->known_sha256 = g_rom_identity_ok
      ? (const uint8_t (*)[32])&g_rom_sha256 : NULL;
  gi->num_known_sha256 = g_rom_identity_ok ? 1 : 0;
  /* Additive: a title catalogued by SHA-1 sets these instead of, or as
   * well as, the SHA-256 above. */
  gi->known_sha1_hex = game->known_sha1_hex;
  gi->num_known_sha1 = (size_t)(game->known_sha1_hex
                                    ? game->num_known_sha1 : 0);
#if defined(RECOMP_LAUNCHER_HAS_ROM_REVISIONS)
  /* Name a refused ROM instead of only "not recognized". */
  LauncherSeedRomCatalog(gi);
#endif
  gi->widescreen_supported = game->widescreen_supported;
  gi->msu1_supported = game->msu1_supported;
  /* Capability rows: each is drawn only because this host wires it. A
   * row that does nothing is worse than no row. */
#if defined(SNESRECOMP_HOST_HAS_BLEND)
  gi->has_frame_blend  = !g_game->frame_blend_unsupported;
#endif
  SnesLauncherVideo_Configure(ls, gi,
      game->display_aspect_supported && !game->aspect_labels,
      game->shader_supported, g_config.display_aspect, g_config.shader);
  if (game->aspect_labels && game->num_aspect_labels > 0) {
    /* A port that rasterizes its own field owns the choices and the
     * meaning of the index; this host only carries them to the row. */
    gi->aspect_labels = game->aspect_labels;
    gi->num_aspect_labels = game->num_aspect_labels;
    gi->aspect_setting_label = game->aspect_setting_label
                                   ? game->aspect_setting_label
                                   : "Aspect ratio";
    gi->aspect_setting_help = game->aspect_setting_help;
  }
  /* Rewind rows. The runtime has always had the ring; without this the
   * player has no way to size it or switch it off. */
  gi->has_rewind_depth = game->rewind_settings ? 1 : 0;
  gi->has_run_ahead    = !g_game->run_ahead_unsupported;   /* the runtime snapshots a machine in a frame */
  gi->has_vsync        = 1;
  gi->has_renderer     = 1;
  RendererEnumerate();
  gi->renderer_labels  = g_renderer_label_ptr;
  gi->num_renderers    = g_renderer_count;
  gi->config_path = config_file;  /* hotkey editor targets the live config */
  gi->mods = NULL;
  if (game->mods_provider)
    gi->mods = (const RecompLauncherCModProvider *)game->mods_provider();
#if SNESRECOMP_ENABLE_MODS && (!defined(SNESRECOMP_TITLE_WIDESCREEN) || SNESRECOMP_TITLE_WIDESCREEN)
  if (game->widescreen_mod)
    gi->mods = snes_mod_provider_compose(gi->mods,
        SnesWidescreenModProvider(game->widescreen_mod()));
#endif
#if SNESRECOMP_ENABLE_MODS
  if (g_mods_ready)
    gi->mods = snes_mod_provider_compose(gi->mods, snes_mod_runtime_launcher_provider_c());
#endif
  gi->in_session = in_session;
  gi->mods = HdHostProvider(gi->mods);
  gi->has_open_launcher_hotkey = game->in_game_launcher ? 1 : 0;
#if defined(RECOMP_LAUNCHER_HAS_SCREENSHOT_HOTKEY) && !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  gi->has_screenshot_hotkey = g_config.output_method == kOutputMethod_OpenGL;
#endif
#if defined(RECOMP_LAUNCHER_HAS_PAD_ONLY_SHORTCUTS)
  if (game->editable_state_menu_controller) {
    static const char *const labels[] = {"Save states"};
    static const int keys[RECOMP_LAUNCHER_MAX_ASSIST_BINDINGS] = {0};
    static const int pads[RECOMP_LAUNCHER_MAX_ASSIST_BINDINGS] = {
      SNES_HOST_STATE_MENU_PAD_DEFAULT
    };
    gi->assist_binding_labels = labels;
    gi->assist_binding_count = 1;
    gi->assist_pad_only = 1;
    gi->assist_tools_note = "Uses Player 1's controller. Keyboard shortcuts remain in Hotkeys.";
    gi->assist_default_key_bind = keys;
    gi->assist_default_pad_bind = pads;
    ls->assist_pad_bind[0] = g_config.state_menu_pad_binding;
  }
#endif
#if defined(RECOMP_LAUNCHER_HAS_ASSIST_KEY_MASK)
  if (game->input_action_labels && game->input_action_count > 0 && game->input_action_count <= SNES_INPUT_ACTION_COUNT) {
    static const char *labels[RECOMP_LAUNCHER_MAX_ASSIST_BINDINGS];
    static int keys[RECOMP_LAUNCHER_MAX_ASSIST_BINDINGS], pads[RECOMP_LAUNCHER_MAX_ASSIST_BINDINGS];
    const int first = game->editable_state_menu_controller ? 1 : 0;
    memset(keys, 0, sizeof(keys)); memset(pads, 0, sizeof(pads));
    if (first) { labels[0] = "Save states"; pads[0] = SNES_HOST_STATE_MENU_PAD_DEFAULT; }
    for (int i = 0; i < game->input_action_count; ++i) {
      labels[first+i] = game->input_action_labels[i];
      ls->assist_key_bind[first+i] = g_config.input_action_key[i];
      ls->assist_pad_bind[first+i] = g_config.input_action_pad[i];
    }
    gi->assist_binding_labels = labels;
    gi->assist_binding_count = first + game->input_action_count;
    gi->assist_pad_only = 0;
    gi->assist_key_disabled_mask = first ? 1u : 0u;
    gi->assist_direct_pad_bind_action = first + 1;
    gi->assist_tools_note = "Game actions use Player 1's assigned input device. Save-state keyboard shortcuts are in Hotkeys.";
    gi->assist_default_key_bind = keys; gi->assist_default_pad_bind = pads;
  }
#endif
#if defined(SNES_HAS_LOBBY_CLIENT)
  /* The netplay button is capability-gated: these two fields are what
   * make the launcher show it. */
  if (!in_session) {
    gi->netplay_supported = 1;
    host_lobby_ensure_init();
    gi->netplay = snes_host_lobby_callbacks();
#if defined(RECOMP_LAUNCHER_HAS_VERIFIED_ROM_CHANGED)
    if (game->lobby_rom_fingerprint)
      gi->verified_rom_changed_cb = HostVerifiedRomChanged;
#endif
  }
#endif
#if defined(SNESRECOMP_HOST_HAS_CODEGEN)
  /* Wire "Generate & rebuild…". No-ops when the SDK, CMake or the build
   * tree is absent, which is the normal state of a shipped build. */
  if (!in_session)
    snesrecomp_codegen_host_autowire(gi, gi->name);
#endif
  if (game->configure_launcher) game->configure_launcher(gi);
  if (game->configure_launcher_settings) game->configure_launcher_settings(gi, ls);
}

/* The player's edits, into g_config and the file. Runs on EVERY way out of
 * the launcher but UNAVAILABLE: recomp-ui hands *io back on quit too, and a
 * setting the player changed before closing the window is still a setting
 * they changed -- it used to be dropped on the floor, which read as "the
 * launcher forgets everything". */
static void LauncherCommit(const RecompLauncherCSettings *ls, const char *config_file) {
  const SnesDesktopHostGame *game = g_game;
  g_config.output_method       = (uint8)ls->output_method;
  g_config.window_scale        = (uint8)ls->window_scale;
  g_config.fullscreen          = (uint8)ls->fullscreen;
  g_config.ignore_aspect_ratio = ls->ignore_aspect != 0;
  g_config.linear_filtering    = ls->linear_filter != 0;
  g_config.integer_scaling     = ls->integer_scale != 0;
  if (game->widescreen_supported)
    g_config.widescreen = ls->widescreen != 0;
  if (game->display_aspect_supported)
    g_config.display_aspect = (uint8)SnesDisplayAspect_Clamp(ls->aspect_index);
  if (game->shader_supported) {
    static char shader_path[sizeof(ls->shader_path)];
    snprintf(shader_path, sizeof(shader_path), "%s", ls->shader_path);
    g_config.shader = shader_path[0] ? shader_path : NULL;
  }
  g_config.enable_audio        = true;   /* always on */
  g_config.audio_freq          = (uint16)ls->audio_freq;
  g_config.volume              = ls->volume;
  ApplyVolume();
  for (int seat = 0; seat < kSnesHostPadSeats && seat < RECOMP_LAUNCHER_MAX_PLAYERS; ++seat) {
    /* Seats past the game's count are not on the launcher's page; keep them. */
    if (seat >= 2 && seat >= HostConfiguredSeats()) break;
    g_config.player_src[seat]     = ls->player_src[seat];
    g_config.enable_gamepad[seat] = ls->player_src[seat] == 2;
#if defined(RECOMP_LAUNCHER_HAS_PLAYER_GAMEPAD_GUID)
    ConfigSetPlayerGuid(seat, ls->player_gamepad_guid[seat]);
#endif
#if defined(RECOMP_LAUNCHER_HAS_PLAYER_GAMEPAD_INSTANCE) && SNESRECOMP_SDL3
    g_seat_instance[seat] = ls->player_src[seat] == 2 ? ls->player_gamepad_instance[seat] : 0;
#endif
  }
  g_config.gamepad_deadzone    = (ls->deadzone[0] * 32767 + 50) / 100;
  for (int seat = 0; seat < kSnesHostPadSeats && seat < RECOMP_LAUNCHER_MAX_PLAYERS; ++seat)
    g_config.gamepad_deadzone_player[seat] = (ls->deadzone[seat] * 32767 + 50) / 100;
  g_config.skip_launcher       = ls->skip_launcher != 0;
  g_config.frame_blend         = ls->frame_blend != 0;
  g_config.run_ahead           = ls->run_ahead;
  if (game->rewind_settings) {
    g_config.rewind_enabled  = ls->rewind_enabled != 0;
    if (ls->rewind_depth > 0)    g_config.rewind_depth = ls->rewind_depth;
    if (ls->rewind_interval > 0) g_config.rewind_interval = ls->rewind_interval;
  }
  g_config.vsync               = ls->vsync == RECOMP_LAUNCHER_VSYNC_OFF
                                     ? kSnesVSync_Off
                                     : ls->vsync == RECOMP_LAUNCHER_VSYNC_ADAPTIVE
                                           ? kSnesVSync_Adaptive
                                           : kSnesVSync_On;
  RendererApply(ls->renderer);   /* sets renderer + output_method */
#if defined(SNES_HAS_LOBBY_CLIENT)
  /* The Netplay page persisted the name itself the moment it was
   * typed (snes_netplay_identity_store). g_config still holds what
   * the file said BEFORE the launcher ran, so writing the file now
   * without re-reading would hand the player's new name straight
   * back to the old one. */
  snes_netplay_identity_load(g_config.netplay_player_name,
                             sizeof(g_config.netplay_player_name));
#endif
  if (g_game->editable_state_menu_controller) {
#if defined(RECOMP_LAUNCHER_HAS_PAD_ONLY_SHORTCUTS)
    const int binding = ls->assist_pad_bind[0];
    if (SnesHostPadBindingValid(binding)) {
      g_config.state_menu_pad_binding = binding ? binding : SNES_HOST_STATE_MENU_PAD_DEFAULT;
      g_state_menu_pad_hotkey = false;
      g_state_menu_pad_armed = false;
      g_state_menu_pad_was_held = false;
    }
#endif
  }
  for (int i = 0; i < g_game->input_action_count && i < SNES_INPUT_ACTION_COUNT; ++i) {
    const int row = (g_game->editable_state_menu_controller ? 1 : 0) + i;
    g_config.input_action_key[i] = ls->assist_key_bind[row];
    int pad = ls->assist_pad_bind[row];
    if (SnesHostPadBindingValid(pad)) g_config.input_action_pad[i] = pad > 0 ? pad : 0;
  }
  WriteConfigFile(config_file);
  /* The launcher's Hotkeys and controller editors write [KeyMap] and
   * [GamepadMap] straight into the config file, which was parsed before the
   * launcher ran -- re-apply both so rebinds work now, not on the next run.
   * [GamepadMap] used to be missed here, so a pad rebind made in the
   * launcher did nothing until the game was started again. */
  ConfigReloadKeyMap(config_file);
  ConfigReloadGamepadMap(config_file);
}

/* The launcher's edits that a live session can take, applied to it. The
 * rest (renderer, audio rate, mods, ROM) never reach here: they restart. */
static void ApplyLiveSettings(const Config *before) {
  const uint32 fs_mask = SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_FULLSCREEN;
  if (g_config.fullscreen != before->fullscreen) {
    uint32 want = g_config.fullscreen == 2 ? SDL_WINDOW_FULLSCREEN
                : g_config.fullscreen      ? SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP : 0;
    g_win_flags = (g_win_flags & ~fs_mask) | want;
    SDL_SetWindowFullscreen(g_window, want);
    RefreshGameCursor(true);
  }
  /* The window follows the scale and, through WindowBaseWidth, the pixel
   * aspect -- but only a window that is a window, and only one the player
   * has not sized explicitly in config.ini. */
  bool custom_size = g_config.window_width != 0 && g_config.window_height != 0;
  if (!custom_size && !(g_win_flags & fs_mask) &&
      (g_config.window_scale != before->window_scale ||
       g_config.display_aspect != before->display_aspect ||
       g_config.fullscreen != before->fullscreen)) {
    if (g_config.window_scale)
      g_current_window_scale = IntMin(g_config.window_scale, kMaxWindowScale);
    ChangeWindowScale(0);
  }
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  snesrecomp_opengl_set_vsync(VSyncInterval());
#endif
  if (g_renderer_funcs.Reconfigure) g_renderer_funcs.Reconfigure();
  if (g_config.frame_blend != before->frame_blend)
    FrameBlendConfigure();
  if (g_config.display_perf_title != before->display_perf_title)
    snes_osd_set_fps_visible(g_config.display_perf_title ? 1 : 0);
  if (g_config.run_ahead != before->run_ahead)
    snes_runahead_set_frames(snesrecomp_get_run_ahead());
  if (g_game->rewind_settings &&
      (g_config.rewind_enabled != before->rewind_enabled ||
       g_config.rewind_depth != before->rewind_depth ||
       g_config.rewind_interval != before->rewind_interval)) {
    snes_rewind_set_defaults(g_config.rewind_enabled, g_config.rewind_depth,
                             g_config.rewind_interval);
    snes_rewind_shutdown();
    snes_rewind_configure();
  }
  /* keybinds.ini: the controller page's keyboard half. */
  HostKeybindsInit(g_program_path);
  bool seats_changed = false;
  for (int seat = 0; seat < kSnesHostPadSeats; ++seat)
    seats_changed |= g_config.player_src[seat] != before->player_src[seat] ||
                     g_config.enable_gamepad[seat] != before->enable_gamepad[seat] ||
                     (g_config.enable_gamepad[seat] &&
                      strcmp(g_config.player_guid[seat], before->player_guid[seat]) != 0) ||
                     (g_config.enable_gamepad[seat] &&
                      SeatHeldForOtherPad(seat, (uint32)g_gamepad[seat].joystick_id));
  if (seats_changed)
    ReassignGamepads();
}

/* Why a launcher edit cannot be applied to the live session, or NULL. */
/* The launcher hands back a path. Two paths to the same dump are the same
 * game, and must resume rather than start again from power-on. */
static bool SameRomImage(const char *a, const char *b) {
  if (!a[0] || !b[0] || strcmp(a, b) == 0) return true;
  size_t na = 0, nb = 0;
  uint8 *da = ReadWholeFile(a, &na), *db = ReadWholeFile(b, &nb);
  bool same = da && db && na == nb && memcmp(da, db, na) == 0;
  free(da);
  free(db);
  return same;
}

static const char *RestartReason(const Config *before, const char *rom,
                                 const uint8 *mods_before, size_t mods_before_len) {
  if (!SameRomImage(rom, g_rom_path)) return "a different ROM";
  if (g_config.enable_audio != before->enable_audio) return "audio output";
  if (g_config.output_method != before->output_method ||
      strcmp(g_config.renderer, before->renderer) != 0)
    return "the renderer";
  if (g_config.audio_freq != before->audio_freq) return "the audio rate";
  if (g_mod_state_path[0]) {
    /* The launcher's Mods page commits to state.toml on RESUME. Mod
     * plugins activate once, before the first frame, so any difference in
     * what that file says is a different game from here on. */
    size_t after_len = 0;
    uint8 *after = ReadWholeFile(g_mod_state_path, &after_len);
    bool changed = (after == NULL) != (mods_before == NULL) ||
                   (after && (after_len != mods_before_len ||
                              memcmp(after, mods_before, after_len) != 0));
    free(after);
    if (changed) return "the mods";
  }
  return NULL;
}

#endif /* RECOMP_LAUNCHER */

/* The in-game launcher (SnesDesktopHostGame.in_game_launcher). The guest is
 * FROZEN throughout, exactly like the save-state browser: no RtlRunFrame, no
 * draw_ppu_frame. The game window is hidden rather than covered, so a
 * fullscreen game does not sit on top of the launcher. */
static void RunInGameLauncher(bool *running, const char **exit_reason) {
#if !defined(RECOMP_LAUNCHER)
  (void)running; (void)exit_reason;
  /* Built without recomp-ui: there is no window to open. Tell the player
   * where they are looking instead of ignoring the key; settings live in
   * config.ini, which an external launcher edits between runs. */
  host_report_breadcrumb("in-game launcher: this build has no launcher");
  snes_osd_push("Settings menu not included in this build", 3000);
#else
  host_report_breadcrumb("in-game launcher OPEN - guest frozen until RESUME "
                         "(or closing the launcher window)");
  const Config before = g_config;
  /* Turbo follows a HELD key; the launcher eats the release. */
  g_turbo = false;
  g_mouse_buttons = 0;
  size_t mods_before_len = 0;
  uint8 *mods_before = g_mod_state_path[0]
      ? ReadWholeFile(g_mod_state_path, &mods_before_len) : NULL;
  SetOverlayModal(true);
  SetAudioPaused(true);
  SDL_HideWindow(g_window);
  /* This process keeps running after the launcher's window closes. */
  recomp_launcher_set_preserve_sdl(1);
  if (g_game && g_game->build_version)
    recomp_launcher_set_game_version(g_game->build_version);
  RecompLauncherCSettings ls;
  RecompLauncherCGameInfo gi;
  LauncherSeed(&ls, &gi, g_active_config_file, 1);
  char rom[1024];
  rom[0] = '\0';
  int act = recomp_launcher_run_window(g_launcher_title, &ls, &gi, LauncherAssetsRoot(),
                                       g_rom_path[0] ? g_rom_path : NULL,
                                       rom, sizeof(rom));
  if (g_game->launcher_closed) g_game->launcher_closed(&ls);
  recomp_launcher_set_preserve_sdl(0);
  host_report_breadcrumb("in-game launcher: action=%d rom=%s", act,
                         rom[0] ? rom : "(unchanged)");
  if (act != RECOMP_LAUNCHER_RESULT_UNAVAILABLE)
    LauncherCommit(&ls, g_active_config_file);
  SDL_ShowWindow(g_window);
  SDL_RaiseWindow(g_window);
  /* Closing the launcher's window can queue an application quit (its window
   * was the last visible one). That close meant "back to the game". */
  SDL_FlushEvent(SDL_QUIT);
  /* The launcher's ImGui backend shows the cursor every frame. */
  RefreshGameCursor(true);
  if (g_renderer_funcs.Reconfigure) g_renderer_funcs.Reconfigure();

  if (act == RECOMP_LAUNCHER_RESULT_QUIT) {
    *running = false;
    *exit_reason = "player quit from the in-game launcher";
  } else if (act == RECOMP_LAUNCHER_RESULT_LAUNCH) {
    const char *why = RestartReason(&before, rom, mods_before, mods_before_len);
    /* SNESRECOMP_INGAME_LAUNCHER_SELFTEST_RESTART (non-empty): make Play in the in-game launcher restart the process even when nothing changed; cleared for the child. */
    if (!why && HostGetenv("INGAME_LAUNCHER_SELFTEST_RESTART")) {
      why = "the self-test";
      /* The restarted process inherits this environment; it must resume,
       * not open the launcher and restart again. */
      static const char *const kVars[] = {
        "INGAME_LAUNCHER_SELFTEST", "INGAME_LAUNCHER_SELFTEST_RESTART",
      };
      for (size_t i = 0; i < sizeof(kVars) / sizeof(kVars[0]); i++) {
        const char *prefixes[] = { "SNESRECOMP", g_game->env_prefix };
        for (size_t p = 0; p < 2; p++) {
          char name[96];
          if (!prefixes[p] || !prefixes[p][0]) continue;
          snprintf(name, sizeof(name), "%s_%s", prefixes[p], kVars[i]);
#ifdef _WIN32
          _putenv_s(name, "");
#else
          unsetenv(name);
#endif
        }
      }
    }
    if (why) {
      /* Start again, from here. A different ROM is a different game, so it
       * starts from power-on; anything else resumes this exact frame. */
      bool same_rom = SameRomImage(rom, g_rom_path);
      snprintf(g_relaunch.rom, sizeof(g_relaunch.rom), "%s",
               rom[0] ? rom : g_rom_path);
      g_relaunch.with_state = false;
      if (same_rom &&
          snesrecomp_abspath("saves/resume.sav", g_relaunch.state,
                             sizeof(g_relaunch.state))) {
        g_relaunch.with_state = RtlSaveSnapshot(g_relaunch.state);
      }
      if (same_rom && !g_relaunch.with_state) {
        /* Restarting now would throw the player's progress away. The edit is
         * already in config.ini, so it takes effect on the next start. */
        host_report_breadcrumb("in-game launcher: %s changed but the game could "
                               "not be saved to restart; it applies next time "
                               "the game starts", why);
        ApplyLiveSettings(&before);
      } else {
        g_relaunch.pending = true;
        *running = false;
        *exit_reason = "in-game launcher: restarting to apply a setting";
        host_report_breadcrumb("in-game launcher: %s changed, which a running game "
                               "cannot take; restarting%s", why,
                               g_relaunch.with_state ? " from this moment" : "");
      }
    } else {
      ApplyLiveSettings(&before);
      host_report_breadcrumb("in-game launcher CLOSED - settings applied, "
                             "guest resuming");
      /* The self-test's proof that the presenter came back: a capture of
       * the real framebuffer (OpenGL only), not the CPU-side field. */
      if (HostGetenv("INGAME_LAUNCHER_SELFTEST")) RequestScreenshot();
    }
  }
  free(mods_before);
  SetOverlayModal(false);
  ResetAudioTimeline();
  SetAudioPaused(g_paused);
  OverlayNoteClosed();
  g_reset_clock = true;
#endif
}

static int desktop_main(const SnesDesktopHostGame *game, int argc, char **argv);
/* Shared Gameplay Diagnostics duties, then the title's own hook. */
static void HostAfterRunFrame(const SnesDesktopHostGame *game, const SnesDesktopHostFrameStats *st) {
  if (game->replay_session) {
    snesrecomp_desktop_audio_diagnostics(SnesReplaySessionDiagnosticsEnabled(), st, 0);
    if (SnesReplaySessionPlaying() && (SnesReplaySessionFinished() || SnesReplaySessionFailed())) {
      SDL_Event quit = {0}; quit.type = SDL_QUIT; SDL_PushEvent(&quit);
    }
  }
  if (game->after_run_frame) game->after_run_frame(st);
}
/* A requested --replay-diagnostic exits 2 unless every recorded execution
 * matched, whichever path ended the host. */
#if defined(SNESRECOMP_SETUP_HOST) && defined(_WIN32)
/* A release whose front door is a companion launcher (any *.Companion.exe at
 * the top of the pack): a setup build that was double-clicked opens that
 * instead of showing recomp-ui, so a player only ever meets one launcher.
 * Looks beside this exe and one folder up (packs keep the setup build in a
 * subfolder). SNESRECOMP_NO_HANDOFF=1 keeps the setup host itself. */
static int SetupHostOpenCompanion(void) {
  const char *off = getenv("SNESRECOMP_NO_HANDOFF");
  if (off && off[0] && off[0] != '0') return 0;
  char dir[1100];
  if (!snesrecomp_exe_dir_path(".", dir, sizeof(dir))) return 0;
  for (int up = 0; up < 2; ++up) {
    char pattern[1200];
    snprintf(pattern, sizeof(pattern), "%s\\*.Companion.exe", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
      FindClose(h);
      char exe[1400], cmd[1500];
      snprintf(exe, sizeof(exe), "%s\\%s", dir, fd.cFileName);
      snprintf(cmd, sizeof(cmd), "\"%s\"", exe);
      STARTUPINFOA si;
      PROCESS_INFORMATION pi;
      memset(&si, 0, sizeof(si));
      memset(&pi, 0, sizeof(pi));
      si.cb = sizeof(si);
      if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) return 0;
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
      return 1;
    }
    char *slash = strrchr(dir, '\\');
    char *fslash = strrchr(dir, '/');
    if (fslash && (!slash || fslash > slash)) slash = fslash;
    if (!slash) break;
    *slash = '\0';
  }
  return 0;
}
#endif

int snesrecomp_desktop_main(const SnesDesktopHostGame *game, int argc, char **argv) {
#ifndef SNESRECOMP_APPLICATION_ID
#define SNESRECOMP_APPLICATION_ID "snesrecomp"
#endif
#if defined(SNESRECOMP_SETUP_HOST) && defined(SNESRECOMP_HOST_HAS_CODEGEN)
  /* The companion launcher builds the game through this, with no window:
   * see snesrecomp_codegen_host_companion_build. */
  if (argc >= 2 && strcmp(argv[1], "--companion-build") == 0) {
    const char *rom = NULL;
    for (int i = 2; i + 1 < argc; ++i)
      if (strcmp(argv[i], "--rom") == 0) rom = argv[i + 1];
    return snesrecomp_codegen_host_companion_build(game ? game->display_name : NULL, rom);
  }
#if defined(_WIN32)
  if (argc <= 1 && SetupHostOpenCompanion()) return 0;
#endif
#endif
  /* --data-dir before the session log opens, so the log lands there too. */
  if (!snesrecomp_host_args_apply_data_dir(argc, argv)) return 2;
  SnesDesktopStartupLogging(SNESRECOMP_APPLICATION_ID, game ? game->env_prefix : NULL);
  int result = desktop_main(game, argc, argv);
  if (game && game->replay_session) {
    SnesReplaySessionShutdown();
    result = SnesReplaySessionExitCode(result);
  }
  return result;
}
static int desktop_main(const SnesDesktopHostGame *game, int argc, char **argv) {
  if (!game || !game->game_info || !game->display_name) {
    fprintf(stderr, "snesrecomp_desktop_main: descriptor needs display_name and game_info\n");
    return 2;
  }
  g_game = game;
  snes_runahead_set_supported(!game->run_ahead_unsupported);
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  snesrecomp_opengl_set_hd_surface(game->render_hd_surface);
  snesrecomp_opengl_set_hd_observer(game->hd_presented);
#endif
  ConfigEnableInputActions(game->input_action_count);
  if (game->window_title && game->window_title[0])
    snprintf(g_window_title, sizeof(g_window_title), "%s", game->window_title);
  else
    snprintf(g_window_title, sizeof(g_window_title), "%s (Recompiled)", game->display_name);
  if (game->launcher_title && game->launcher_title[0])
    snprintf(g_launcher_title, sizeof(g_launcher_title), "%s", game->launcher_title);
  else
    snprintf(g_launcher_title, sizeof(g_launcher_title), "%s \xE2\x80\x94 Launcher", game->display_name);
  g_simulation_hz = game->simulation_hz > 0 ? game->simulation_hz : SNES_HOST_NTSC_HZ;
  g_snes_width = game->frame_width > 0 ? game->frame_width : 256;
  g_snes_height = game->frame_height > 0 ? game->frame_height : 224;
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  snesrecomp_opengl_set_viewport(game->compute_viewport);
#endif
  const char *build_version = game->build_version ? game->build_version : "dev";

#ifndef _WIN32
  /* On Windows, do NOT install a SIGSEGV handler: the CRT's signal shim
   * intercepts access violations BEFORE SetUnhandledExceptionFilter, so
   * crashes would reach crash_handler with no EXCEPTION_POINTERS — no
   * exception record in the minidump/report. With SIGSEGV uninstalled,
   * AVs reach the SEH filter below with full fault context. */
  signal(SIGSEGV, crash_handler);
#endif
  signal(SIGABRT, crash_handler);
#ifdef __ANDROID__
  /* Match the Java launcher's private storage and host_paths.c. A consumer
   * can explicitly select a different private root before entering the host. */
  {
    const char *storage = getenv("SNESRECOMP_DATA_DIR");
    if (!storage || !storage[0]) storage = SDL_AndroidGetInternalStoragePath();
    if (storage && storage[0]) {
      setenv("SNESRECOMP_DATA_DIR",storage,1);
      if(chdir(storage)) { fprintf(stderr,"Android data directory unavailable\n"); return 1; }
    }
  }
#endif
#ifdef _WIN32
  SetUnhandledExceptionFilter(seh_handler);
  /* Suppress the Windows error dialog so SEH unwinds straight to our
   * filter and we can write the post-mortem report without the user
   * having to dismiss a popup first. */
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
  atexit(post_mortem_atexit);
  /* MinGW's unbuffered formatted output can issue a write for each character.
   * An inherited Windows write-through log handle then turns a single line
   * into seconds of synchronous disk I/O. Batch the formatting; breadcrumbs
   * explicitly flush at diagnostic boundaries, including startup and fatal
   * reports, and the crash handlers also flush before terminating. */
  static char stdout_buffer[4096], stderr_buffer[4096];
  setvbuf(stdout, stdout_buffer, _IOFBF, sizeof(stdout_buffer));
  setvbuf(stderr, stderr_buffer, _IOFBF, sizeof(stderr_buffer));
  host_report_init(game->display_name, build_version);
  /* ARM the backwards watcher BEFORE any recompiled code runs. Without
   * this, the trace ring records but no tripwires fire. Heap-allocate the
   * cpu trace ring before any tripwire arms (override the size via
   * SNESRECOMP_CPU_TRACE_RING_ENTRIES). */
  cpu_trace_init();
  cpu_trace_arm_default_watches();
  /* Capture program path before argv shift — used to place keybinds.ini
   * next to the executable. */
  const char *program_path = (argc >= 1) ? argv[0] : NULL;
  g_program_path = program_path;
  /* The command line is defined ONCE, in runner/src/host_args.c, and shared by
   * every port whether or not it has its own main(). See host_args.h: the flags
   * used to be re-implemented per port and the implementations disagreed, so
   * --no-launcher silently showed the launcher on one game and was mistaken for
   * the ROM path on another.
   *
   * A positional ROM does NOT suppress the launcher. That was wrong in the case
   * that matters most: Studio always knows the ROM and always passes it, so the
   * launcher never appeared from its Build tab. A ROM says which ROM to use,
   * not whether a human is present. Suppression stays explicit, because
   * scripted harnesses launch as `<exe> <rom>` and expect to boot straight in. */
  /* Gameplay Diagnostics owns --replay-diagnostic and observes --config
   * (recorded as a sidecar) before the generic parser sees the line. */
  if (game->replay_session) {
    SnesReplaySessionRegister(game->replay_session);
    if (!SnesReplaySessionParseArgs(&argc, argv)) return 2;
  }
  SnesrecompHostArgs args;
  if (!snesrecomp_host_args_parse(&argc, &argv, &args)) return 2;
  if (args.help) { snesrecomp_host_args_usage(program_path, NULL); return 0; }
  if (!snesrecomp_host_args_reject_unknown(argc, argv, program_path, NULL))
    return 2;
  argc--, argv++;
  /* Native Pace changes guest timing: a recording made without it does not
   * replay with it. A replay keeps it off unless SNESRECOMP_NATIVE_PACE says
   * otherwise (docs/NATIVE_PACE.md). */
  snes_beam_frame_driver_set_native_pace_replay(args.input_script != NULL ||
                                                SnesReplaySessionPlaying());
  const int force_launcher = args.force_launcher;
  /* Prepare unattended outputs before SDL and skip the launcher. */
  const bool capture_mode = HeadlessCapture_Configure(&args);
  if (HeadlessCapture_Failed()) {
    HeadlessCapture_Finish();
    return 3;
  }
  const int no_launcher = args.no_launcher || capture_mode;
  g_unpaced = args.unpaced != 0;
  const int start_paused = args.start_paused;
  const char *script_file = args.script_file;
  const char *framedump_dir = args.framedump_dir;
  const char *config_file = args.config_file;
#if SNESRECOMP_STANDARD_REVIEW
  char review_profile[RTL_SAVE_PATH_MAX]={0}, review_config[RTL_SAVE_PATH_MAX];
  char review_endpoint[32768];
  int review_env=recomp_review_environment("RECOMP_REVIEW_ENDPOINT_FILE",review_endpoint,sizeof review_endpoint);
  if(review_env<0)Die("Invalid review endpoint environment");
  if(review_env){
    if(recomp_review_environment("RECOMP_REVIEW_PROFILE_DIR",review_profile,sizeof review_profile)!=1)
      Die("An isolated review profile directory is required");
    if(snprintf(review_config,sizeof review_config,"%s/config.ini",review_profile)>=(int)sizeof review_config)
      Die("Review config path is too long");
    config_file=review_config;
    FILE *config=fopen(config_file,"rb");
    if(config)fclose(config);
    else{
      config=fopen(config_file,"wb");if(!config)Die("Cannot create isolated review config");
      int written=fputs(DefaultConfigIni(),config);int closed=fclose(config);
      if(written<0||closed)Die("Cannot write isolated review config");
    }
  }
#endif
  if (args.data_dir) {
    /* --data-dir: everything this run writes (saves, mod state, reports,
     * config.local.ini) lands in the launcher's folder, even beside an
     * explicit --config. Never fall back to the install folder: a launcher
     * that replaces it on update would delete what the player made. */
    if (!snesrecomp_anchor_to_exe_dir()) {
      fprintf(stderr, "--data-dir: could not switch to '%s'\n", args.data_dir);
      return 1;
    }
    if (!config_file) {
      SeedFromInstall("config.ini");
      EnsureConfigIniNextToExe(program_path);
    }
    SeedFromInstall("keybinds.ini");
    host_report_breadcrumb("config dir anchored: %s (--data-dir)", args.data_dir);
  } else if (!config_file) {
    /* Anchor cwd to the binary's own directory FIRST. This is what makes an
     * AppImage work: host_paths.c prefers $APPIMAGE over /proc/self/exe, so
     * "next to the binary" means next to the user-visible .AppImage file
     * rather than inside the read-only squashfs mount. */
    int anchored = snesrecomp_anchor_to_exe_dir();
    if (!anchored) {
      /* Read-only install: fall back to the historical walk-up so a Windows
       * copy in an unwritable directory still finds a config. */
      SwitchDirectory();
    }
    EnsureConfigIniNextToExe(program_path);
    {
      char cwdbuf[1024];
      host_report_breadcrumb("config dir anchored: %s (exe-dir anchor: %s)",
                             getcwd(cwdbuf, sizeof(cwdbuf)) ? cwdbuf : "(unknown)",
                             anchored ? "ok" : "declined");
    }
  }
  if (game->editable_state_menu_controller) ConfigEnableStateMenuPadBinding();
  if (game->state_menu_hotkeys) ConfigUseStateMenuDefaults();
  ConfigUsePresentationDebugDefaults();
  if (game->in_game_launcher) ConfigUseInGameLauncherDefaults();
  if (game->settings_menu) ConfigUseSettingsMenuDefaults();
  /* Before parsing: default [GamepadMap] rows exist for each routed seat. */
  ConfigSetPadSeats(HostConfiguredSeats());
  ParseConfigFile(config_file);
  g_active_config_file = config_file;
  /* Local overrides (gitignored). Last parser to set a key wins. */
  {
    FILE *f_local = fopen("config.local.ini", "rb");
    if (f_local) {
      fclose(f_local);
      ParseConfigFile("config.local.ini");
    }
  }
  if (game->editable_state_menu_controller && !g_config.state_menu_pad_binding)
    g_config.state_menu_pad_binding = SNES_HOST_STATE_MENU_PAD_DEFAULT;
  /* Before after_config, so a port that wants to inspect the parsed rewind
   * settings sees the same opt-in the writer will honour. */
  if (game->native_widescreen && !ConfigHasWidescreen())
    g_config.widescreen = true;
  if (game->rewind_settings) ConfigEnableRewindKeys();
  char app_save_root[RTL_SAVE_PATH_MAX]="saves";
  if(game->save_root)snprintf(app_save_root,sizeof(app_save_root),"%s",game->save_root);
  else if(game->sram_path) {
    const char *last=NULL;
    for(const char *p=game->sram_path;*p;++p)if(*p=='/' || *p=='\\')last=p;
    if(last && last-game->sram_path>0 && (size_t)(last-game->sram_path)<sizeof(app_save_root)) {
      memcpy(app_save_root,game->sram_path,(size_t)(last-game->sram_path));
      app_save_root[last-game->sram_path]=0;
    }
  }
#if SNESRECOMP_STANDARD_REVIEW
  if(review_profile[0]&&snprintf(app_save_root,sizeof app_save_root,"%s/saves",review_profile)>=(int)sizeof app_save_root)
    Die("Review save path is too long");
#endif
  if(!RtlSetSaveBaseRoot(app_save_root))Die("Invalid application save folder");
  if (SnesReplaySessionPlaying()) {
    /* The host writes SRAM on exit even without autosave. Playback must
     * never overwrite the player's progress. */
    g_config.autosave = false;
    char replay_root[RTL_SAVE_PATH_MAX];
    const char *suffix=!strncmp(RtlSaveBaseRoot(),"saves",5)?RtlSaveBaseRoot()+5:"";
    snprintf(replay_root,sizeof(replay_root),"replay-saves%s",suffix);
    if(!RtlSetSaveContextRoot(replay_root))Die("Invalid replay save folder");
  }
  if (game->after_config) game->after_config();
  ApplyVolume();
  /* SNESRECOMP_KEYMAP_DUMP=1: what the system hotkeys resolved to, for a
   * headless check that a binding really is bound (a config.ini beside the
   * executable can say something other than the repository's). */
  if (HostGetenv("KEYMAP_DUMP")) {
    static const struct { const char *name; int cmd; } kProbe[] = {
      { "VolumeUp", kKeys_VolumeUp }, { "VolumeDown", kKeys_VolumeDown },
      { "SaveStateMenu", kKeys_SaveStateMenu }, { "Rewind", kKeys_Rewind },
      { "Screenshot", kKeys_Screenshot }, { "DisplayPerf", kKeys_DisplayPerf },
      { "Pause", kKeys_Pause }, { "Reset", kKeys_Reset },
      { "OpenLauncher", kKeys_OpenLauncher }, { "SettingsMenu", kKeys_SettingsMenu },
    };
    static const SDL_Keycode kKeys[] = {
      SDLK_KP_PLUS, SDLK_KP_MINUS, SDLK_F11, SDLK_F12, SDLK_BACKSPACE, SDLK_f, SDLK_p, SDLK_EQUALS, SDLK_MINUS,
      SDLK_F7, SDLK_F8, SDLK_r, SDLK_l, SDLK_ESCAPE,
    };
    for (size_t i = 0; i < sizeof(kProbe) / sizeof(kProbe[0]); i++) {
      const char *bound = "(unbound among the probed keys)";
      char buf[64];
      for (size_t k = 0; k < sizeof(kKeys) / sizeof(kKeys[0]); k++) {
        static const struct { SDL_Keymod mod; const char *name; } kMods[] = {
          { 0, "" }, { KMOD_SHIFT, "Shift+" }, { KMOD_CTRL, "Ctrl+" },
        };
        for (size_t m = 0; m < sizeof(kMods) / sizeof(kMods[0]); m++) {
          if (FindCmdForSdlKey(kKeys[k], kMods[m].mod) == kProbe[i].cmd) {
            snprintf(buf, sizeof(buf), "%s%s", kMods[m].name, SDL_GetKeyName(kKeys[k]));
            bound = buf;
          }
        }
      }
      fprintf(stderr, "[keymap] %s = %s\n", kProbe[i].name, bound);
    }
  }
  if (ConfigKeyMapMigrated()) {
    /* A [KeyMap] line still spelled a former generated default; the binding
     * is the current one and the file is made to agree, once. */
    host_report_breadcrumb("config: VolumeUp/VolumeDown moved from Shift+= / Shift+- "
                           "to Keypad + / Keypad - (rewriting config.ini)");
    WriteConfigFile(config_file);
  }
  if (ConfigRewindKeyMigrated()) {
    host_report_breadcrumb("config: Rewind moved from F12 (Steam's screenshot key) to Backspace "
                           "(rewriting config.ini)");
    WriteConfigFile(config_file);
  }
  if (ConfigDeadzoneMigrated()) {
    host_report_breadcrumb("config: GamepadDeadzone moved from the former default "
                           "10000 (30%%) to %d (10%%) (rewriting config.ini)",
                           SNES_CONFIG_DEFAULT_DEADZONE);
    WriteConfigFile(config_file);
  }
  host_report_breadcrumb(
      "config parsed: output=%d new_renderer=%d scale=%d fullscreen=%d "
      "audio=%d freq=%d samples=%d",
      g_config.output_method, g_config.new_renderer, g_config.window_scale,
      g_config.fullscreen, g_config.enable_audio, g_config.audio_freq,
      g_config.audio_samples);
#ifdef _WIN32
  /* runner/windows/snesrecomp_utf8.manifest makes narrow paths UTF-8. Windows
   * older than 10 1903 ignores it; say so, because a non-ASCII install path
   * then fails in ways that otherwise look unrelated. */
  if (GetACP() != CP_UTF8)
    host_report_breadcrumb("windows: process code page is %u, not UTF-8; "
                           "paths with non-ASCII characters may fail",
                           (unsigned)GetACP());
#endif
  PadGestureConfigure(&g_rewind_gesture, g_config.rewind_gesture, "Select+R3",
                      "rewind", "RewindGesture");
  if (game->in_game_launcher)
    PadGestureConfigure(&g_launcher_gesture, g_config.launcher_gesture,
                        "Select+L3", "launcher", "LauncherGesture");
  if (game->settings_menu)
    PadGestureConfigure(&g_settings_gesture, g_config.settings_gesture,
                        "Select+L", "settings", "SettingsGesture");
  tier2_capture_configure(args.expose_coverage_mod || g_config.expose_coverage_mod,
                          g_config.coverage_capture, args.coverage_capture);

  HostBuildRomCatalog();
#if SNESRECOMP_ENABLE_MODS
  /* Mod source-ROM pickers name a wrong ROM from the same catalog. */
  snes_mod_runtime_set_rom_catalog_c(g_rom_catalog, g_rom_catalog_count);
  /* Before the launcher, which needs the provider to show the Mods page.
   * The catalog is mods/preloaded beside the executable, staged by the build;
   * an empty one is valid. Under --data-dir, state.toml and installed mods
   * live in the data folder and the staged packages are read where the build
   * put them. */
  if (game->game_id && game->game_id[0]) {
    char mods_dir[1024], shipped_dir[1024];
    int have_root;
    if (snesrecomp_data_dir()) {
      have_root = snesrecomp_exe_dir_path(SNES_MOD_CATALOG_ROOT, mods_dir, sizeof(mods_dir));
      snes_mod_runtime_set_shipped_root_c(
          snesrecomp_install_dir_path(SNES_MOD_CATALOG_ROOT, shipped_dir, sizeof(shipped_dir))
              ? shipped_dir : NULL);
    } else if (config_file) {
      /* Explicit profiles own their catalog and saved mod selections. Review
       * profiles stage the build's declared catalog here before launching. */
      snprintf(mods_dir, sizeof(mods_dir), SNES_MOD_CATALOG_ROOT);
      have_root = 1;
    } else {
      have_root = snesrecomp_exe_dir_path(SNES_MOD_CATALOG_ROOT, mods_dir, sizeof(mods_dir));
    }
    if (have_root) {
      g_mods_ready = snes_mod_runtime_initialize_c(
          mods_dir, game->game_id,
          game->expected_sha256_hex ? game->expected_sha256_hex : "");
      if (!g_mods_ready)
        fprintf(stderr, "mods: unavailable: %s\n", snes_mod_runtime_last_error_c());
      else
        snprintf(g_mod_state_path, sizeof(g_mod_state_path), "%s/state.toml", mods_dir);
    }
  }
  if (game->required_mod_packages) {
    if (!g_mods_ready) {
      char reason[1024];
      snprintf(reason,sizeof(reason),"Unable to start Mods: %s",snes_mod_runtime_last_error_c());
      Die(reason);
    }
    /* Ask the runtime, not recomp-ui's Mods provider: a build without the
     * launcher has no provider (and no provider types), and this check must
     * still refuse a partial extraction there. Installed at any version is
     * the same answer the provider gave, because a manifest without
     * features is rejected when the catalog is scanned. */
    for (const char *const *required = game->required_mod_packages; *required; ++required) {
      if (snes_mod_runtime_have_package_c(*required, NULL, NULL, 0) != 1)
        Die("Required mod files are missing. Extract the complete download into a new folder and try again. Keep your existing saves and settings.");
    }
  }
#endif

  if (game->mods_initialized) game->mods_initialized();

  /* Resolve the SNES ROM path: launcher -> positional -> beside the exe ->
   * rom.cfg cache -> file picker. Every path checks the dump against the
   * digests the code was generated from. A 512-byte SMC copier header is
   * auto-stripped before hashing. */
  static char rom_path_buf[1024];
  {
    g_rom_identity_ok = DecodeRomIdentity(g_rom_sha256, &g_rom_crc32);
    int rom_resolved_by_launcher = 0;
    char beside_exe[1024] = "";
    /* The ROM comes from the shared parser now: positional or --rom,
     * both spellings resolved and absolutized there. */
    const char *arg_rom = (args.rom && args.rom[0]) ? args.rom : NULL;
    int have_positional = (arg_rom != NULL);
    if (!have_positional)
      FindRomBesideExe(beside_exe, sizeof(beside_exe));

    /* A dummy video driver means CI or a screenshot harness: there is no
     * one to answer a GUI, and blocking on one would hang the job. That
     * holds for recomp-ui's window and for the console resolver's native
     * file picker alike -- and a build without recomp-ui reaches the picker
     * on every launch that names no ROM and finds none. */
    const char *vd = getenv("SDL_VIDEODRIVER");
    /* An explicit launcher request keeps its ordinary Play path before a
     * frame-boundary input script. */
    const int headless = start_paused || (script_file != NULL && !force_launcher) ||
                         (framedump_dir != NULL) || capture_mode ||
                         (vd && strcmp(vd, "dummy") == 0);
    snesrecomp_launcher_set_interactive(!headless);

#if defined(RECOMP_LAUNCHER)
    {
      /* SNESRECOMP_NO_LAUNCHER (non-empty): never open the launcher GUI at startup, like the no-launcher command-line option. */
      const char *env_no_launcher = getenv("SNESRECOMP_NO_LAUNCHER");
      int want_launcher = !headless && !no_launcher && !(env_no_launcher && *env_no_launcher) &&
                          (force_launcher || !have_positional);

      /* SkipLauncher: boot straight from the cached ROM. A missing/unreadable
       * cache falls through to the launcher. */
      if (want_launcher && !force_launcher && g_config.skip_launcher) {
        char cached[1024]; cached[0] = '\0';
        if (snesrecomp_rom_cache_read(cached, sizeof(cached)) && cached[0]) {
          FILE *probe = fopen(cached, "rb");
          if (probe) {
            fclose(probe);
            snprintf(rom_path_buf, sizeof(rom_path_buf), "%s", cached);
            rom_resolved_by_launcher = 1;
            want_launcher = 0;
            host_report_breadcrumb("launcher skipped (SkipLauncher=1, cached rom)");
          }
        }
      }

      if (want_launcher) {
        host_report_breadcrumb("launcher: opening GUI");
        RecompLauncherCSettings ls;
        RecompLauncherCGameInfo gi;
        LauncherSeed(&ls, &gi, config_file, 0);

        /* Open on the ROM the player already has, so a second launch is PLAY
         * rather than Change-ROM: an explicit argument first, then the copy
         * beside the executable, then whatever the last run cached. */
        char init_rom[1024]; init_rom[0] = '\0';
        if (have_positional)
          snprintf(init_rom, sizeof(init_rom), "%s", arg_rom);
        else if (beside_exe[0])
          snprintf(init_rom, sizeof(init_rom), "%s", beside_exe);
        if (!init_rom[0] && !snesrecomp_rom_cache_read(init_rom, sizeof(init_rom)))
          init_rom[0] = '\0';

        /* Installed assets are independent of the writable profile directory. */
        if (g_game && g_game->build_version)
          recomp_launcher_set_game_version(g_game->build_version);
        int act = recomp_launcher_run_window(
            g_launcher_title, &ls, &gi, LauncherAssetsRoot(), init_rom[0] ? init_rom : NULL,
            rom_path_buf, sizeof(rom_path_buf));
        if (game->launcher_closed) game->launcher_closed(&ls);
        host_report_breadcrumb("launcher: action=%d rom=%s", act,
                               rom_path_buf[0] ? rom_path_buf : "(none)");
#if defined(RECOMP_LAUNCHER_HAS_NETPLAY_MODE_POLICY)
        if (gi.netplay_mode_changed &&
            (act != RECOMP_LAUNCHER_RESULT_LAUNCH || !ls.netplay_launch.enabled))
          gi.netplay_mode_changed(0);
#endif

        /* UNAVAILABLE: the window never opened, so ls still holds exactly
         * what this host seeded and rewriting the file would be pure noise. */
        if (act != RECOMP_LAUNCHER_RESULT_UNAVAILABLE)
          LauncherCommit(&ls, config_file);

        if (act == RECOMP_LAUNCHER_RESULT_QUIT) {
          host_report_breadcrumb("exit: player quit from the launcher");
          return 0;
        }
#if defined(SNESRECOMP_HOST_HAS_CODEGEN)
        if (act == RECOMP_LAUNCHER_RESULT_RELAUNCH) {
          /* The player generated sources and rebuilt: this binary is stale.
           * Does not return on success. */
          snesrecomp_codegen_host_relaunch_or_exit(rom_path_buf);
          return 0;
        }
#endif
        if (act == RECOMP_LAUNCHER_RESULT_LAUNCH) {
#if defined(SNES_HAS_LOBBY_CLIENT)
          /* A lobby launch arms the session; snes_netplay_start() runs after
           * SnesInit, once the guest exists. */
          if (ls.netplay_launch.enabled) {
            SnesHostLaunchResult res;
            snes_host_app_apply_launch(&ls.netplay_launch, &res);
            g_netplay_cfg = res.net_cfg;
            g_netplay_variant = ls.netplay_launch.session_variant;
            g_netplay_pending = 1;
            g_netplay_from_lobby = 1;
          }
#endif
          if (rom_path_buf[0]) {
            snesrecomp_rom_cache_write(rom_path_buf);
            rom_resolved_by_launcher = 1;
          } else {
            /* PLAY is gated on a verified ROM, so LAUNCH without one is a
             * launcher bug. Never answer it with the console file picker: for
             * a lobby launch the match has already started on the other
             * peers, and a dialog here is a prompt after PLAY. */
            fprintf(stderr, "launcher: LAUNCH returned without a ROM path%s; "
                            "refusing to fall back to a file picker\n",
                    ls.netplay_launch.enabled ? " (netplay match)" : "");
            return 1;
          }
        }
        /* UNAVAILABLE (assets or GL missing) -> console resolver below */
      }
    }
#else
    (void)no_launcher;
    /* An external launcher may pass --launcher by habit. Booting the game is
     * still the right answer, but say why no launcher appeared. */
    if (force_launcher)
      fprintf(stderr, "--launcher: this build has no built-in launcher "
                      "(built without recomp-ui); starting the game\n");
#endif

    if (!rom_resolved_by_launcher) {
      char *la_argv[2] = {
        (char *)(program_path ? program_path : "snesrecomp"),
        (char *)(arg_rom ? arg_rom : (beside_exe[0] ? beside_exe : ""))
      };
      int la_argc = (la_argv[1][0] != '\0') ? 2 : 1;
      const SnesRomIdentityPolicy rom_policy = {
        g_rom_identity_ok ? game->expected_sha256_hex : NULL,
        g_rom_catalog, g_rom_catalog_count, game->display_name, HostRomHelp(),
      };
      if (!snesrecomp_launcher_resolve_rom_identity(la_argc, la_argv, rom_path_buf,
                                                    sizeof(rom_path_buf),
                                                    &rom_policy)) {
        /* A named ROM that could not be opened (the resolver has said which
         * file), a cancelled picker, or no ROM anywhere on a run that cannot
         * show a picker. The usage text only helps when no ROM was named.
         * The breadcrumb puts the reason in last_run_report.json, which an
         * external launcher that did not capture stderr can still read. */
        host_report_breadcrumb("exit: no usable ROM (%s)",
                               arg_rom ? arg_rom : "none named or found");
        if (!arg_rom) {
          snesrecomp_host_args_usage(program_path, NULL);
          fprintf(stderr, "\nYou must legally own a copy of %s.\n",
                  game->display_name);
        }
        return 1;
      }
    }
  }
  static char *resolved_argv[2];
  resolved_argv[0] = rom_path_buf;
  resolved_argv[1] = NULL;
  argv = resolved_argv;
  argc = 1;
  host_report_breadcrumb("rom resolved: %s", rom_path_buf);
  g_rom_path = rom_path_buf;

#if defined(SNES_HAS_LOBBY_CLIENT)
  /* Same direct-IP/environment entry point as the standalone SNES hosts. */
  if (!g_netplay_pending) {
    snes_netplay_config_defaults(&g_netplay_cfg);
    snes_netplay_apply_env(&g_netplay_cfg);
    g_netplay_pending = g_netplay_cfg.enabled;
    g_netplay_from_lobby = 0;
  }
  if (g_netplay_pending && game->prepare_netplay) {
    char reason[512] = {0};
    if (!game->prepare_netplay(g_netplay_from_lobby, reason, sizeof(reason))) {
      fprintf(stderr, "netplay: launch refused: %s\n", reason);
      return 1;
    }
  }
  if (g_netplay_pending && game->configure_netplay) {
    char reason[512] = {0};
    if (!game->configure_netplay(&g_netplay_cfg, g_netplay_from_lobby,
          g_netplay_variant, reason, sizeof(reason))) {
      fprintf(stderr, "netplay: title profile refused: %s\n", reason);
      return 1;
    }
  }
  g_netplay_session = g_netplay_pending != 0;
  if (g_netplay_session && (args.resume_state || start_paused || script_file)) {
    fprintf(stderr, "netplay: launch from a cold boot without local state, pause or input scripts\n");
    return 1;
  }
#endif

#if SNESRECOMP_ENABLE_MODS
  /* Resolve the enabled features against THIS ROM and persist the plan. A
   * rejected plan (wrong ROM for a package, a plugin nothing registered) is a
   * refusal, not a silent fallback. */
  if (g_mods_ready && !snes_mod_runtime_commit_c(rom_path_buf)) {
    fprintf(stderr, "mods: plan rejected: %s\n", snes_mod_runtime_last_error_c());
    return 1;
  }
#endif

  // A local debugger cannot independently mutate an agreed network session.
  if (!g_netplay_session) {
    /* Per-game debug server port so sibling games can run concurrently on
     * the same host without TCP-bind collisions. */
    int debug_port = game->debug_port > 0 ? game->debug_port : 4377;
    const char *debug_port_env = getenv("SNESRECOMP_DEBUG_PORT");
    if (debug_port_env && debug_port_env[0]) {
      char *end = NULL;
      long parsed = strtol(debug_port_env, &end, 0);
      if (end && *end == '\0' && parsed > 0 && parsed <= 65535) {
        debug_port = (int)parsed;
      } else {
        fprintf(stderr, "[main] Ignoring invalid SNESRECOMP_DEBUG_PORT='%s'\n",
                debug_port_env);
      }
    }
    if (debug_server_init(debug_port) == 0) {
#if SNESRECOMP_TRACE
      fprintf(stderr, "[main] Debug server ready on port %d\n", debug_port);
#endif
    } else {
      fprintf(stderr, "[main] Debug server failed to bind port %d\n", debug_port);
    }
    if (start_paused) {
      g_paused = true;
      debug_server_publish_runtime_paused(true);
#if SNESRECOMP_TRACE
      fprintf(stderr, "[main] Started paused; runtime_resume continues playback\n");
#endif
    }
  }

  for (int i = 0; i < kSnesHostPadSeats; ++i) g_gamepad[i].joystick_id = -1;
  g_ws_extra = g_game->native_widescreen ? (g_snes_width - 256) / 2 : 0;
  g_ws_active = g_ws_extra != 0;
  g_ppu_render_flags = g_config.new_renderer * kPpuRenderFlags_NewRenderer |
    g_config.no_sprite_limits * kPpuRenderFlags_NoSpriteLimits;

  /* RecompLauncher's Big Picture mode (a controller on the couch) starts the
   * game full screen for this run; its desktop mode keeps the player's choice. */
  {
    /* RECOMPLAUNCHER_MODE=bigpicture (set by RecompLauncher): start this run in desktop full
     * screen when fullscreen is configured off. */
    const char *rl_mode = getenv("RECOMPLAUNCHER_MODE");
    if (rl_mode && strcmp(rl_mode, "bigpicture") == 0 && g_config.fullscreen == 0)
      g_config.fullscreen = 1;
  }
  if (capture_mode) {
    g_config.fullscreen = 0;
    g_win_flags = SDL_WINDOW_HIDDEN;
  } else if (g_config.fullscreen == 1)
    g_win_flags ^= SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP;
  else if (g_config.fullscreen == 2)
    g_win_flags ^= SDL_WINDOW_FULLSCREEN;
  /* Unattended native checks retain the normal video/audio/controller path. */
  const char *hidden_window = HostGetenv("WINDOW_HIDDEN");
  if (!capture_mode && hidden_window && atoi(hidden_window)) {
    g_config.fullscreen = 0;
    g_win_flags &= ~(SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_FULLSCREEN);
    g_win_flags |= SDL_WINDOW_HIDDEN;
  }

  // Window scale (1=100%, 2=200%, 3=300%, etc.)
  g_current_window_scale = (g_config.window_scale == 0) ? 2 : IntMin(g_config.window_scale, kMaxWindowScale);

  // audio_freq: Use common sampling rates (values higher than 48000 are not supported.)
  if (g_config.audio_freq < 11025 || g_config.audio_freq > 48000)
    g_config.audio_freq = kDefaultFreq;

  // Currently, the SPC/DSP implementation only supports up to stereo.
  if (g_config.audio_channels < 1 || g_config.audio_channels > 2)
    g_config.audio_channels = kDefaultChannels;

  // audio_samples: power of 2
  if (g_config.audio_samples <= 0 || ((g_config.audio_samples & (g_config.audio_samples - 1)) != 0))
    g_config.audio_samples = kDefaultSamples;

  SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
  PadPollerConfigure(capture_mode);

  // set up SDL
  SDL_SetMainReady();
  if (capture_mode) {
    RendererApply(RendererChoice());
    const bool capture_gl = g_config.output_method == kOutputMethod_OpenGL;
    HeadlessCapture_SelectVideoDriver(capture_gl);
    if (!capture_gl) g_config.output_method = kOutputMethod_SDLSoftware;
  }
  /* Return convention flipped in SDL3 (0 == success became true == success),
   * so this MUST go through the shim. */
  const uint32 sdl_flags = capture_mode ? SDL_INIT_VIDEO
      : SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER;
  if (!snesrecomp_sdl_init(sdl_flags)) {
    host_report_breadcrumb("SDL_Init FAILED: %s", SDL_GetError());
    printf("Failed to init SDL: %s\n", SDL_GetError());
    return 1;
  }
  PadPollerStart();
  host_report_breadcrumb("SDL init ok: video=%s audio=%s",
                         SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "(none)",
                         SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "(none)");
  {
    /* A scripted run nobody can watch, still held to real time: the usual
     * reason a test gate takes hours. Say so where its log will show it. */
    const char *video = SDL_GetCurrentVideoDriver();
    const bool unseen = video && (!strcmp(video, "dummy") || !strcmp(video, "offscreen"));
    const bool scripted = args.exit_at_frame >= 0 || args.input_script || script_file;
    if (unseen && scripted && !capture_mode && !g_unpaced && !g_config.disable_frame_delay)
      fprintf(stderr, "[pacing] this headless scripted run is paced to real time. For "
                      "tests and gates pass --unpaced (or DisableFrameDelay = 1): same "
                      "results, several times faster. See snesrecomp "
                      "docs/HEADLESS_GATES.md.\n");
    /* A frame capture reads the rendered window back, so it keeps drawing;
     * SNESRECOMP_HEADLESS_PRESENT=1 keeps it too, for debugging the
     * presenter itself on an offscreen driver. */
    const char *present = getenv("SNESRECOMP_HEADLESS_PRESENT");
    g_present_unseen = unseen && scripted && !capture_mode &&
                       !(present && present[0] && present[0] != '0');
  }

  /* Load (or generate) keybinds.ini next to the executable (--data-dir: in
   * the data folder). */
  HostKeybindsInit(program_path);

  bool custom_size = g_config.window_width != 0 && g_config.window_height != 0;
  int window_width = custom_size ? g_config.window_width :
      g_current_window_scale * WindowBaseWidth(g_snes_width);
  int window_height = custom_size ? g_config.window_height :
      g_current_window_scale * WindowBaseHeight();

  if (capture_mode)
    HeadlessCapture_OutputSize(&window_width, &window_height);
  else
    RendererApply(RendererChoice());
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  if (g_config.output_method == kOutputMethod_OpenGL) {
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    g_win_flags |= SDL_WINDOW_OPENGL;
    snesrecomp_opengl_set_vsync(capture_mode ? 0 : VSyncInterval());
    OpenGLRenderer_Create(&g_renderer_funcs);
  } else
#endif
  {
    /* Android: always SDL_Renderer (GLES-backed); the desktop-GL presenter
     * is not compiled there. */
    g_renderer_funcs = kSdlRendererFuncs;
  }

  /* Load the SNES ROM. argv[0] is the resolved path. */
  uint8 *kRom = NULL;
  uint32 kRom_SIZE = 0;
  if (argv[0]) {
    size_t size;
    kRom = ReadWholeFile(argv[0], &size);
    kRom_SIZE = (uint32)size;
    if (!kRom)
      goto error_reading;
  }
  host_report_breadcrumb("rom loaded: %u bytes", kRom_SIZE);
#if defined(SNES_HAS_LOBBY_CLIENT)
  if (game->lobby_rom_fingerprint)HostVerifiedRomFingerprint(kRom,kRom_SIZE);
#endif
  if (game->prepare_content && !SnesHostPrepareContent(
        game->content_preparation_label, rom_path_buf, game->prepare_content,
        game->content_preparation_reports_progress)) {
    free(kRom);
    return 0;
  }
  if (game->on_rom_loaded) game->on_rom_loaded(kRom, kRom_SIZE);
  if (game->prepare_rom) {
    size_t prepared_size = kRom_SIZE;
    if (!game->prepare_rom(&kRom, &prepared_size, rom_path_buf) || !kRom ||
        prepared_size == 0 || prepared_size > INT_MAX) {
      free(kRom);
      Die("Unable to prepare the selected cartridge content");
      return 1;
    }
    kRom_SIZE = (uint32)prepared_size;
  }
  RtlRegisterGame(game->select_game_info ? game->select_game_info() : game->game_info);
  msu1_set_rom_path(rom_path_buf);
  Snes *snes = SnesInit(kRom, kRom_SIZE);
  host_report_breadcrumb("SnesInit: %s", snes ? "ok" : "FAILED");
  if (snes == NULL) {
error_reading:;
    char buf[256];
    snprintf(buf, sizeof(buf), "unable to load rom");
    Die(buf);
    return 1;
  }
#if SNESRECOMP_ENABLE_MODS
  /* Plugins act on a machine that exists: after SnesInit, before frame 1. */
  if (g_mods_ready)
    snes_mod_runtime_activate_plugins_c();
#endif
  (void)snes_program_sources_apply(snes_program_module_active(), snes->cart->rom,
          snes->cart->romImageSize, "activated mod plan");
  if (game->coverage_bundle_enabled && game->coverage_bundle_enabled() &&
      !SnesCoverageBundleStart(game->game_info->title, game->game_info->save_name_prefix))
    Die("Unable to create the coverage capture folder");
  /* In-game settings: the host's display and audio rows, then whatever the
   * title adds from on_machine_ready (the mods are active by now), then
   * achievements and the session's own actions. */
  if (game->settings_menu) RegisterHostSettings();
  if (game->on_machine_ready) game->on_machine_ready();
  if (game->settings_menu) RegisterHostTailSettings();
#if defined(SNES_HAS_LOBBY_CLIENT)
  if (g_netplay_pending) {
#if defined(SNESRECOMP_NET_ROLLBACK)
    snes_netplay_rb_set_replay_frame(NetplayReplayFrame);
#endif
#if SNESRECOMP_ENABLE_MODS && defined(SNESRECOMP_NET_ROLLBACK)
    /* A mod that patches guest memory is simulation state. The host
     * publishes its effective set and every peer must confirm it before
     * the match may start; two peers on different sets cannot stay in
     * sync, so the netcode refuses with a reason instead of desyncing. */
    if (g_mods_ready) {
      static char s_modset[2048];
      int need = snes_mod_runtime_effective_set_c(s_modset, sizeof(s_modset));
      if (need >= 0 && need < (int)sizeof(s_modset))
        snes_netplay_rb_set_modset(s_modset, &snes_mod_runtime_check_set_c,
                                   &snes_mod_runtime_adopt_set_c);
      else {
        fprintf(stderr, "mods: effective set is %d bytes, too large "
                "to publish -- refusing netplay\n", need);
        return 1;
      }
    }
#endif
    if (game->netplay_ready) {
      char reason[512] = {0};
      if (!game->netplay_ready(reason, sizeof(reason))) {
        fprintf(stderr, "netplay: required mod failed to activate: %s\n", reason);
        return 1;
      }
    }
    snes_netplay_set_sram_permissions(game->sram_read_allowed, game->sram_write_allowed);
    int nrc = snes_netplay_start(&g_netplay_cfg);
    if (nrc != 0) {
      fprintf(stderr, "netplay: snes_netplay_start failed (%d)\n", nrc);
      return 1;
    }
    g_netplay_pending = 0;
  }
#endif

  // Connect debug server to SNES RAM
  debug_server_set_ram(snes->ram, 0x20000);

  FrameBlendConfigure();
  /* Run-ahead (config.ini [General] RunAhead, the launcher's Display cycle):
   * 0 disables; 1 is the useful setting for most titles. Offline only --
   * snes_runahead_run_frame refuses during netplay regardless. The env
   * override wins, for a one-off comparison without editing the file. */
  snes_runahead_set_frames(snesrecomp_get_run_ahead());
  snes_runahead_configure();

#ifdef ENABLE_ORACLE_BACKEND
  if (g_config.enable_snes9x_oracle) {
    extern int snes_oracle_init_default(const char *rom_path);
    int rc = snes_oracle_init_default(argv[0]);
    if (rc != 0)
      fprintf(stderr, "[oracle] init failed rc=%d (rom=%s)\n", rc, argv[0]);
    else
      fprintf(stderr, "[oracle] backend ready (rom=%s)\n", argv[0]);
  } else {
    extern void snes_oracle_set_disabled_by_game(const char *reason);
    static const char *kReason =
        "EnableSnes9xOracle is off in config.ini. The snes9x oracle starts "
        "from boot and cannot follow save-state loads, so a comparison that "
        "begins from a state diffs two unrelated moments.";
    snes_oracle_set_disabled_by_game(kReason);
  }
#endif

  /* SDL3 dropped the x/y arguments from SDL_CreateWindow. */
  SDL_Window *window = snesrecomp_sdl_create_window(
      g_window_title, window_width, window_height, g_win_flags);
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  if (!window && !capture_mode && g_config.output_method == kOutputMethod_OpenGL) {
    g_win_flags &= ~SDL_WINDOW_OPENGL;
    g_config.output_method = kOutputMethod_SDL;
    g_renderer_funcs = kSdlRendererFuncs;
    window = snesrecomp_sdl_create_window(g_window_title, window_width, window_height, g_win_flags);
  }
#endif
  if(window == NULL) {
    host_report_breadcrumb("SDL_CreateWindow FAILED: %s", SDL_GetError());
    printf("Failed to create window: %s\n", SDL_GetError());
    return 1;
  }
  g_window = window;
  if (game->attach_window) game->attach_window(window);
  SDL_SetWindowHitTest(window, HitTestCallback, NULL);
  host_report_breadcrumb("window created: %dx%d flags=0x%x",
                         window_width, window_height, g_win_flags);

  if (!g_renderer_funcs.Initialize(window)) {
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
    if (!capture_mode && g_config.output_method == kOutputMethod_OpenGL) {
      host_report_breadcrumb("desktop GL unavailable; native SDL presentation");
      SDL_DestroyWindow(window);
      g_win_flags &= ~SDL_WINDOW_OPENGL;
      window = snesrecomp_sdl_create_window(g_window_title, window_width, window_height, g_win_flags);
      g_window = window;
      g_config.output_method = kOutputMethod_SDL;
      g_renderer_funcs = kSdlRendererFuncs;
      if (!window || !g_renderer_funcs.Initialize(window)) return 1;
      SDL_SetWindowHitTest(window, HitTestCallback, NULL);
    } else
#endif
    {
    host_report_breadcrumb("renderer init FAILED (output_method=%d)",
                           g_config.output_method);
    return 1;
    }
  }
  host_report_breadcrumb("renderer initialized: %s",
      g_config.output_method == kOutputMethod_OpenGL ? "opengl" :
      g_config.output_method == kOutputMethod_SDLSoftware ? "sdl-software" : "sdl");

  g_audio_mutex = SDL_CreateMutex();
  if (!g_audio_mutex) Die("No mutex");

  if (game->create_spc_player) {
    g_spc_player = game->create_spc_player();
    if (g_spc_player) {
      g_spc_player->initialize(g_spc_player);
      host_report_breadcrumb("SPC player initialized");
    }
  }

  int audio_output_rate = 0;
  if (capture_mode) {
    /* No audio device: the mixer is pulled once per simulated frame instead,
     * so the capture is deterministic, unpaced and sample-aligned. */
    g_audio_channels = 2;
    RtlSetAudioOutputRate(HeadlessCapture_AudioRate());
    audio_output_rate = HeadlessCapture_AudioRate();
    host_report_breadcrumb("capture mode: audio mixed per frame at %d Hz",
                           audio_output_rate);
  } else if (g_config.enable_audio) {
    /* Enumerate output devices into the breadcrumb ring: which device
     * SDL picks (and what else was available) is exactly the per-machine
     * variable a non-reproducible audio/boot crash report needs. */
    {
#if SNESRECOMP_SDL3
      int ndev = 0;
      SDL_AudioDeviceID *devices = SDL_GetAudioPlaybackDevices(&ndev);
      host_report_breadcrumb("audio outputs: %d device(s)", ndev);
      for (int i = 0; i < ndev && i < 8; i++)
        host_report_breadcrumb("audio output[%d]: %s", i,
                               SDL_GetAudioDeviceName(devices[i]));
      SDL_free(devices);
#else
      int ndev = SDL_GetNumAudioDevices(0);
      host_report_breadcrumb("audio outputs: %d device(s)", ndev);
      for (int i = 0; i < ndev && i < 8; i++)
        host_report_breadcrumb("audio output[%d]: %s", i,
                               SDL_GetAudioDeviceName(i, 0));
#endif
    }
    SDL_AudioSpec want = { 0 }, have;
    want.freq = g_config.audio_freq;
    want.format = AUDIO_S16;
    want.channels = 2;
#if SNESRECOMP_SDL3
    /* SDL3 has no `samples`/`callback` in SDL_AudioSpec: the device is opened
     * as a stream and the callback is supplied separately. */
    have = want;
    g_audio_stream = SDL_OpenAudioDeviceStream(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want, AudioStreamCallback, NULL);
    if (g_audio_stream) {
      g_audio_device = SDL_GetAudioStreamDevice(g_audio_stream);
      SDL_GetAudioStreamFormat(g_audio_stream, &have, NULL);
    }
#else
    want.samples = g_config.audio_samples;
    want.callback = &AudioCallback;
    g_audio_device = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
#endif
    if (g_audio_device == 0) {
      host_report_breadcrumb("audio device open FAILED: %s", SDL_GetError());
      printf("Failed to open audio device: %s\n", SDL_GetError());
      return 1;
    }
    g_audio_channels = 2;
    RtlAudioSetProducerWait(HostWaitForAudioProducer);
    /* The SPC's native rate is 32040 Hz (1.024 MHz / 32), not 32000. The
     * consumer converts onto the device rate and cannot infer it. */
    RtlSetAudioOutputRate(have.freq);
    audio_output_rate = have.freq;
    g_frames_per_block = (534 * have.freq + 32040 / 2) / 32040;
    g_audiobuffer = (uint8 *)calloc(g_frames_per_block * have.channels * sizeof(int16), 1);
    host_report_breadcrumb(
        "audio device opened: freq=%d (want %d) ch=%d samples=%d frames_per_block=%d",
        have.freq, want.freq, have.channels,
#if SNESRECOMP_SDL3
        g_config.audio_samples,
#else
        have.samples,
#endif
        g_frames_per_block);
  } else {
    host_report_breadcrumb("audio disabled in config");
  }

  PreparePpuFrame();

  MkDir("saves");
  if (!g_netplay_session && (!game->sram_read_allowed || game->sram_read_allowed()))
    RtlReadSram();

  OverlaySelftestPadAttach();
  OpenAllGamepads();

  if (g_config.autosave && !g_netplay_session)
    HandleCommand(kKeys_Load + 0, true);

  /* --resume-state: the in-game launcher restarted this game to apply a
   * setting a live session cannot take, and saved the moment it left. The
   * file is one-shot -- a later plain launch must not resume it again. */
  if (args.resume_state) {
    bool resumed = RtlLoadSnapshot(args.resume_state);
    if (resumed) GameReset();
    host_report_breadcrumb("resume state %s: %s", resumed ? "loaded" : "FAILED to load (kept)",
                           args.resume_state);
    if (resumed) remove(args.resume_state);
  }

  if (args.load_state) {
    bool loaded = RtlLoadSnapshot(args.load_state);
    if (loaded) GameReset();
    host_report_breadcrumb("load state %s: %s", loaded ? "loaded" : "FAILED to load",
                           args.load_state);
    if (!loaded && capture_mode) {
      HeadlessCapture_Finish();
      return 3;
    }
  }

  const char *lua_port_text = HostGetenv("LUA_PORT");
  if (lua_port_text && lua_port_text[0]) {
#if SNESRECOMP_ENABLE_LUA
    char *end;
    long port = strtol(lua_port_text, &end, 10);
    if (*end || port < 1 || port > 65535 || g_netplay_session ||
        lua_bridge_init(g_ram, 0x20000, g_snes->cart->rom,
                        g_snes->cart->romImageSize, (int)port) != 0) {
      fprintf(stderr,"[lua] Could not start requested local scripting control\n");
      return 1;
    }
#else
    fprintf(stderr,"[lua] This build does not include local scripting control\n");
    return 1;
#endif
  }

  if (script_file)
    LoadScript(script_file);

  if (framedump_dir)
    FrameDump_Init(framedump_dir);

  /* The player's rewind choices, before snes_rewind_configure() sizes the
   * ring. A port that does not offer the rows never calls this, so the ring
   * keeps the built-in defaults exactly as it always has. */
  if (game->rewind_settings)
    snes_rewind_set_defaults(g_config.rewind_enabled, g_config.rewind_depth,
                             g_config.rewind_interval);

  RtlEnableExtendedFrameTiming();
  bool running = true;
  const char *exit_reason = "loop ended";
  uint32 frameCtr = 0;
  /* Run-ahead rasterises the speculated frame itself; it needs the number the
   * iteration is about to reach, which is this counter plus one. */
  snes_runahead_set_capture(&RunaheadCapture, &frameCtr);
  /* SNESRECOMP_RUN_FRAMES=<n>: exit after n frames (headless gates); unset or 0 runs until
   * quit. */
  const char *run_frames_env = HostGetenv("RUN_FRAMES");
  unsigned run_frames = run_frames_env ? (unsigned)strtoul(run_frames_env, NULL, 10) : 0;
  if (HeadlessCapture_ExitFrame()) run_frames = HeadlessCapture_ExitFrame();
  /* SNESRECOMP_STATE_TRACE=<path>: write one CSV line per frame (frame, WRAM CRC32, CPU
   * registers) to this file. */
  const char *trace_path = HostGetenv("STATE_TRACE");
  FILE *state_trace = trace_path ? fopen(trace_path, "w") : NULL;
  /* Keep a final-state correctness check without timing a full-WRAM CRC
   * every frame. The default retains existing per-frame diagnostic traces. */
  const char *trace_first_env = HostGetenv("STATE_TRACE_START_FRAME");
  unsigned trace_first = trace_first_env ? (unsigned)strtoul(trace_first_env, NULL, 10) : 1;
  uint64_t presentations = 0;
  g_observation_presentations=&presentations;
  const char *frame_timing_path = HostGetenv("FRAME_TIMING");
  if (frame_timing_path) g_frame_timings = calloc(kFrameTimingCapacity, sizeof(*g_frame_timings));
  bool profile_requested = g_frame_timings ||
      (HostGetenv("HOST_PROFILE") && atoi(HostGetenv("HOST_PROFILE")) != 0);
  unsigned profile_first = HostGetenv("HOST_PROFILE_START_FRAME")
      ? (unsigned)strtoul(HostGetenv("HOST_PROFILE_START_FRAME"), NULL, 10) : 1;
  if (!profile_first) profile_first = 1;
  double profile_window_start = 0;
  double run_start = MonotonicSeconds();
  const double run_cpu_start = ProcessCpuSeconds();
  uint8 audiopaused = true;
  SnesHostClock video_clock;
  g_observation_clock=&video_clock;
  double presentation_hz = WantedPresentationHz(DisplayRefresh());
  if (presentation_hz <= 0) presentation_hz = g_simulation_hz;
  snes_host_clock_reset(&video_clock, MonotonicSeconds(), g_simulation_hz, presentation_hz);
  double next_display_check = 0;
  bool last_turbo = false;
  double last_turbo_present = 0.0;
  int last_vsync_interval = -2;
  double next_vsync_check = 0.0;

  /* Rewind ring: reads the env overrides and reserves slot headers; the
   * buffer itself is allocated lazily on the first capture. */
  snes_rewind_configure();
  /* SNESRECOMP_OSD_FPS=1 (or [General] DisplayPerfInTitle): start with the
   * FPS readout up. */
  {
    const char *v = HostGetenv("OSD_FPS");
    if ((v && atoi(v)) || g_config.display_perf_title) snes_osd_set_fps_visible(1);
  }
  g_state_generation = RtlStateGeneration();

  /* RetroAchievements: after the mods are active (the game may have blocked
   * it for this session), before the first frame. Only with a stored
   * sign-in token: without one there is no client and no network at all. */
  SnesRa_SetEnabled(g_config.retroachievements && SnesRa_HasToken());
  if (SnesRa_Enabled()) {
    SnesRa_Init(g_window_title, game->build_version ? game->build_version : "dev");
    SnesRa_LoadGameFromFile(g_rom_path);
  }

  snes_savestate_menu_set_compose(ComposeStateThumbnail);
  host_report_breadcrumb("entering main loop");
  RefreshGameCursor(true);

  SnesReviewBegin();
  if (SnesReviewStartPaused()) g_paused = true;
#if SNESRECOMP_STANDARD_REVIEW
  if(!StandardReviewBegin(&frameCtr,&running))return 3;
#endif
  int review_refresh = 0;
  HostObserve(SNES_HOST_SESSION,0,MonotonicSeconds(),0,-1,-1,NULL);
  double observation_iteration=0, observation_cpu=-1;
  while (running && !HeadlessCapture_Failed()) {
    if (HostObservationEnabled()) {
      double now=MonotonicSeconds(),cpu=ThreadCpuSeconds();
      if (observation_iteration) HostObserve(SNES_HOST_ITERATION,0,now,
          now-observation_iteration,cpu>=0 && observation_cpu>=0?cpu-observation_cpu:-1,-1,NULL);
      observation_iteration=now;observation_cpu=cpu;
    }
    SnesReviewPoll(MonotonicSeconds(), frameCtr, g_netplay_session != 0);
#if SNESRECOMP_STANDARD_REVIEW
    recomp_review_poll(g_standard_review);
    if(!running){exit_reason="standard review quit";break;}
#endif
    if (!g_netplay_session) {
      int control = debug_server_consume_runtime_control();
      if (control == 3) { SnesReviewPublish(frameCtr, g_paused); exit_reason = "runtime quit request"; break; }
      if (control == 1 || control == 2) { g_paused = control == 1; review_refresh = 0; }
      if (control == 4) { g_paused = false; review_refresh = 1; }
      debug_server_publish_runtime_paused(g_paused);
    }
    g_profile_frame = frameCtr + 1;
    if (profile_requested && !g_profile && g_profile_frame >= profile_first) {
      g_profile = true;
      profile_window_start = MonotonicSeconds();
#if SNESRECOMP_PRIVATE_REVIEW
      if (g_snes && g_snes->cart && g_snes->cart->cx4) {
        /* SNESRECOMP_CX4_SHADOW=1 (private-review builds): the original Cx4 graphics path
         * drives output while the native result is checked against it. */
        const char *shadow = HostGetenv("CX4_SHADOW");
        cx4_set_graphics_shadow(g_snes->cart->cx4, shadow && strcmp(shadow, "1") == 0);
        if (shadow && strcmp(shadow, "1") == 0)
          host_report_breadcrumb("Cx4 graphics output shadow: original drives; native private output checked at completion");
      }
      /* SNESRECOMP_CX4_HOST_COSTS=0 (private-review builds): turn off Cx4 per-entry host
       * cost clocks while frame timing is recorded; on by default. */
      const char *cx4_costs = HostGetenv("CX4_HOST_COSTS");
      /* SNESRECOMP_SUPERFX_HOST_COSTS=0 (private-review builds): turn off Super FX per-entry
       * host cost clocks while frame timing is recorded; on by default. */
      const char *sfx_costs = HostGetenv("SUPERFX_HOST_COSTS");
      const bool time_cx4 = g_frame_timings && g_snes && g_snes->cart &&
          g_snes->cart->cx4 && (!cx4_costs || strcmp(cx4_costs, "0") != 0);
      const bool time_sfx = g_frame_timings && g_snes && g_snes->cart &&
          g_snes->cart->superfx && (!sfx_costs || strcmp(sfx_costs, "0") != 0);
      if (time_cx4 || time_sfx) {
        g_service_clock_pair_ns = UINT64_MAX;
        /* One bounded calibration of this exact clock adapter, not another
         * workload. Report the minimum pair cost beside unadjusted time. */
        for (unsigned i = 0; i < 64; ++i) {
          const uint64_t start = HostCostClockNs();
          const uint64_t cost = HostCostClockNs() - start;
          if (cost < g_service_clock_pair_ns) g_service_clock_pair_ns = cost;
        }
        if (time_cx4)
          cx4_set_host_cost_clock(g_snes->cart->cx4, HostCostClockNs, g_service_clock_pair_ns);
        if (time_sfx)
          superfx_set_host_cost_clock(g_snes->cart->superfx, HostCostClockNs, g_service_clock_pair_ns);
      }
      if (g_frame_timings && g_snes && g_snes->cart && g_snes->cart->cx4 && !time_cx4)
        host_report_breadcrumb("Cx4 per-entry cost clocks disabled for matched stage measurement; field, picture and explicit producer waits retained");
      if (g_frame_timings && g_snes && g_snes->cart && g_snes->cart->superfx && !time_sfx)
        host_report_breadcrumb("Super FX per-entry cost clocks disabled; field, picture and explicit producer waits retained");
#endif
    }
    if (g_state_generation != RtlStateGeneration()) {
      SnesHdCaptureReset(g_hd_capture);
      ResetAudioTimeline();
      snes_rewind_shutdown();
      snes_rewind_configure();
      g_state_generation = RtlStateGeneration();
    }
    SDL_Event event;
#if SNESRECOMP_TRACE
    bool open_raster_inspector = false;
#endif

    /* Inert unless SNESRECOMP_CRASH_TEST is set — support drill for the
     * whole crash-capture pipeline (minidump + report + crash copy). */
    host_report_crash_test_tick();

    HostProfileToken event_profile_start = ProfileStart();
    if (game->poll_pause && game->poll_pause(g_paused != 0))
      HandleCommand(kKeys_Pause, true);
    while (SDL_PollEvent(&event)) {
      if (SnesSecondaryViewsEvent(&event)) continue;
      if (HandleDeviceEvent(&event))
        continue;
      if (game->handle_event && game->handle_event(&event)) continue;
      switch (event.type) {
      case SDL_MOUSEWHEEL:
        if (SDL_GetModState() & KMOD_CTRL && event.wheel.y != 0)
          ChangeWindowScale(event.wheel.y > 0 ? 1 : -1);
        break;
      case SDL_MOUSEBUTTONDOWN:
        if (event.button.button == SDL_BUTTON_LEFT && event.button.clicks == 2) {
          if ((g_win_flags & SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP) == 0 && (g_win_flags & SDL_WINDOW_FULLSCREEN) == 0 && SDL_GetModState() & KMOD_SHIFT) {
            g_win_flags ^= SDL_WINDOW_BORDERLESS;
            SDL_SetWindowBordered(g_window, (g_win_flags & SDL_WINDOW_BORDERLESS) == 0 ? SDL_TRUE : SDL_FALSE);
          }
        }
        break;
      case SDL_KEYDOWN:
#if SNESRECOMP_TRACE
        if (SNESRECOMP_SDL_EVENT_KEY(event) == SDLK_F10 &&
            (SNESRECOMP_SDL_EVENT_MOD(event) & KMOD_CTRL) &&
            debug_server_raster_enabled()) {
          open_raster_inspector = !SNESRECOMP_SDL_EVENT_REPEAT(event);
          break;
        }
#endif
#if defined(SNES_HAS_LOBBY_CLIENT)
        if (g_netplay_session && snes_savestate_menu_is_open()) {
          snes_savestate_menu_handle_key(SNESRECOMP_SDL_EVENT_KEY(event),
                                        SNESRECOMP_SDL_EVENT_REPEAT(event));
          HandleInput(SNESRECOMP_SDL_EVENT_KEY(event), SNESRECOMP_SDL_EVENT_MOD(event), true);
          break;
        }
        if (g_netplay_session && SNESRECOMP_SDL_EVENT_KEY(event) == SDLK_ESCAPE) {
          g_netplay_exit_requested = 1;
          break;
        }
#endif
        HandleInput(SNESRECOMP_SDL_EVENT_KEY(event),
                    SNESRECOMP_SDL_EVENT_MOD(event), true);
        break;
      case SDL_KEYUP:
        HandleInput(SNESRECOMP_SDL_EVENT_KEY(event),
                    SNESRECOMP_SDL_EVENT_MOD(event), false);
        break;
      case SDL_QUIT:
        running = false;
        exit_reason = "SDL_QUIT event";
        break;
      }
    }
    PadPollerLatch();
    if (!running)
      break;
#if SNESRECOMP_TRACE
    /* Match the existing frozen-overlay headless qualification route. */
    static long raster_selftest_frame = -2;
    if (raster_selftest_frame == -2) {
      /* SNESRECOMP_RASTER_INSPECTOR_SELFTEST=<frame> (trace builds): open the raster
       * inspector at that frame, step to newest and oldest, dump PPMs, then close it. */
      const char *setting = HostGetenv("RASTER_INSPECTOR_SELFTEST");
      raster_selftest_frame = setting ? strtol(setting, NULL, 0) : -1;
    }
    bool raster_selftest = raster_selftest_frame >= 0 && (long)frameCtr == raster_selftest_frame;
    if (raster_selftest) raster_selftest_frame = -1;
    if ((open_raster_inspector || raster_selftest) && !g_netplay_session &&
        !snes_savestate_menu_is_open() && !snes_rewind_is_open()) {
      RunRasterInspector(&running, raster_selftest);
      if (!running) break;
      continue;
    }
#endif
    OverlaySelftestPadMainTick(frameCtr);
    /* SNESRECOMP_VOLUME_DEMO=<frame>: press VolumeDown once at that frame, so
     * a headless screenshot can show the bar. */
    {
      static long demo = -2;
      static unsigned done_at;
      if (demo == -2) { const char *v = HostGetenv("VOLUME_DEMO"); demo = v ? strtol(v, NULL, 0) : -1; }
      if (demo >= 0 && (long)frameCtr == demo && done_at != frameCtr) {
        done_at = frameCtr;
        HandleVolumeAdjustment(-1);
      }
    }

#ifdef __ANDROID__
    if(snesrecomp_android_commands(&running,&g_paused)) GameReset();
    if(!running) { exit_reason="Android return to launcher"; break; }
#endif
    ProfileEnd(kProfileEvents, event_profile_start);
    lua_bridge_poll();
    /* Save/load requests remain usable while host playback is paused. */
    {
      int ls = debug_server_consume_loadstate();
      if (ls >= 0 && !g_netplay_session) {
        RtlSaveLoad(kSaveLoad_Load, ls);
        GameReset();
      }
      int ss = debug_server_consume_savestate();
      if (ss >= 0 && !g_netplay_session)
        snes_savestate_menu_write_slot(ss);
    }
    SnesReviewPublish(frameCtr, g_paused);
    const bool pause_audio = g_paused || lua_bridge_paused();
    if (pause_audio != audiopaused) {
      audiopaused = pause_audio;
      SetAudioPaused(audiopaused);
    }
    SyncPresentationVSync(capture_mode, &last_turbo, &last_turbo_present,
        &last_vsync_interval, &next_vsync_check);

    if (lua_bridge_paused()) {
      snes_host_clock_reset(&video_clock, MonotonicSeconds(), g_simulation_hz, presentation_hz);
      SDL_Delay(16);
      continue;
    }

    StateMenuPadPoll();
    if (!g_netplay_session && SnesPresentationHistoryHold()) {
      int width, height, pitch;
      const uint8_t *picture = SnesPresentationHistoryPicture(&width, &height);
      uint8_t *pixels = NULL;
      if (picture) {
        g_renderer_funcs.BeginDraw(width, height, &pixels, &pitch);
        if (pixels) for (int y=0; y<height; ++y)
          memcpy(pixels+(size_t)y*pitch, picture+(size_t)y*width*4, (size_t)width*4);
        g_renderer_funcs.EndDraw();
      }
      snes_host_clock_reset(&video_clock, MonotonicSeconds(), g_simulation_hz, presentation_hz);
      SDL_Delay(16);
      continue;
    }
    if (g_paused && !g_savestate_menu_hotkey && !g_state_menu_pad_hotkey && !g_rewind_hotkey &&
        !g_open_launcher_hotkey && !g_settings_menu_hotkey) {
      SnesRa_Idle();
      g_present_alpha = 1;
      DrawPpuFrameWithPerf();
      snes_host_clock_reset(&video_clock, MonotonicSeconds(), g_simulation_hz, presentation_hz);
      SDL_Delay(16);
      continue;
    }

    // Clear gamepad inputs when joypad directional inputs to avoid wonkiness
    if (g_input_state & 0xf0)
      g_gamepad[0].axis_buttons = 0;
    if (g_input_state & 0xf0000)
      g_gamepad[1].axis_buttons = 0;
    double before_debug_wait = MonotonicSeconds();
    if (!g_netplay_session) debug_server_wait_if_paused();
    if (MonotonicSeconds() - before_debug_wait > 0.05)
      g_reset_clock = true;

#if defined(SNES_HAS_LOBBY_CLIENT)
    /* Netplay settles inputs and peer pacing; the host still caps the guest
     * rate. VSync may be off or tied to a 144 Hz display, never a sim clock. */
    if (snes_netplay_active()) {
      /* Refused mid-match; dropped rather than left to fire when it ends. */
      g_open_launcher_hotkey = 0;
      snes_netplay_pump();
      NetplayMenuSelftest(frameCtr);
      if (snes_netplay_is_host()) {
        uint32 human = snes_savestate_menu_filter_guest_input(netplay_capture_pad(NULL));
        if (snes_savestate_menu_is_open()) {
          if (g_state_menu_pad_hotkey) snes_savestate_menu_close();
          else snes_savestate_menu_poll_nav(human, SDL_GetTicks());
        } else if (!snes_netplay_menu_paused()) {
          (void)StateMenuPollOpen(human);
        }
        g_savestate_menu_hotkey = 0;
        if (snes_netplay_menu_ready() && !snes_savestate_menu_is_open())
          (void)snes_netplay_menu_close();
      }
      g_state_menu_pad_hotkey = false;
      if (snes_netplay_menu_paused() && !g_overlay_modal) {
        SetOverlayModal(true);
        SetAudioPaused(true);
        snes_osd_push("Host is managing savestates", 3000);
      } else if (!snes_netplay_menu_paused() && g_overlay_modal) {
        SetOverlayModal(false);
        GameReset();
        ResetAudioTimeline();
        SetAudioPaused(false);
        OverlayNoteClosed();
      }
      if (!snes_host_clock_simulation_due(&video_clock, MonotonicSeconds())) {
        snes_netplay_pump();
        WaitUntil(video_clock.next_simulation);
        continue;
      }
      SnesHostBarrierHooks hooks;
      int run = running;
      int admitted;
      memset(&hooks, 0, sizeof(hooks));
      hooks.capture_local_pad = &netplay_capture_pad;
      hooks.poll_events = &netplay_poll_events;
      hooks.connect_timeout_ms = 30000;
      hooks.peer_timeout_ms = game->netplay_peer_timeout_ms;
      admitted = snes_host_barrier_admit(g_netplay_from_lobby, &run, &hooks);
      running = run;
      if (!running) {
        exit_reason = "netplay barrier requested exit";
        break;
      }
      if (admitted) {
        int burst = 0;
        for (;;) {
          uint32 inputs = snes_netplay_published_inputs() | snes_netplay_active_mask();
          g_profile_frame = frameCtr + 1;
          BeginFrameTiming(frameCtr + 1, false);
          HostProfileToken profile_start = ProfileStart();
          if (game->before_run_frame) game->before_run_frame();
          RtlRunFrame(inputs);
          ProfileEnd(kProfileGuest, profile_start);
          frameCtr++;
          g_present_frame = frameCtr;
          if (game->after_run_frame || game->replay_session) {
            profile_start = ProfileStart();
            SnesDesktopHostFrameStats st = {
              .frame = frameCtr, .run_seconds = MonotonicSeconds() - run_start,
              .audio_output_rate = audio_output_rate,
            };
            HostAfterRunFrame(game, &st);
            ProfileEnd(kProfileGameHook, profile_start);
          }
          snes_osd_note_frame();
          profile_start = ProfileStart();
          CaptureSimulationFrame(frameCtr);
          NoteStateFrame();
          ProfileEnd(kProfileRaster, profile_start);
          RecordFrameTiming(false);
          snes_netplay_finish_frame();
          if (run_frames && frameCtr >= run_frames) {
            running = false;
            exit_reason = "RUN_FRAMES reached";
            break;
          }
          if (burst >= snes_host_catchup_budget())
            break;
          snes_netplay_stage_local(netplay_capture_pad(NULL));
          if (!snes_netplay_poll_admit())
            break;
          burst++;
        }
        snes_host_clock_simulation_done(&video_clock, MonotonicSeconds(), false,
                                        RtlLastFramePeriods());
      } else {
        /* Do not repay a transport stall as a wall-clock turbo burst. The
         * network's explicit catch-up budget above owns peer catch-up. */
        snes_host_clock_reset(&video_clock, MonotonicSeconds(), g_simulation_hz, presentation_hz);
        SDL_Delay(1);
      }
      g_present_alpha = 1;
      if (snes_savestate_menu_is_open()) PresentFrozenWithOverlay();
      else DrawPpuFrameWithPerf();
      ++presentations;
      continue;
    }
#endif /* SNES_HAS_LOBBY_CLIENT */

    /* Pacing. A title that decouples presentation (presentation_hz hook)
     * gets re-presented between simulated frames from the captured field;
     * everyone else presents once per simulated frame. */
    bool paced_realtime = !g_turbo && !g_config.disable_frame_delay && !g_unpaced &&
                          !capture_mode;
    bool paced_custom = PresentationDecoupled() && paced_realtime;
    double video_now = MonotonicSeconds();
    if (video_now >= next_display_check) {
      double hz = WantedPresentationHz(DisplayRefresh());
      if (hz <= 0) hz = g_simulation_hz;
      if (hz != presentation_hz) {
        presentation_hz = video_clock.presentation_hz = hz;
        video_clock.next_presentation = video_now;
      }
      next_display_check = video_now + 0.25;
    }
    if (g_reset_clock) {
      snes_host_clock_reset(&video_clock, video_now, g_simulation_hz, presentation_hz);
      g_reset_clock = false;
    }
    if (paced_realtime && !snes_host_clock_simulation_due(&video_clock, MonotonicSeconds())) {
      if (snes_host_clock_presentation_due(&video_clock, MonotonicSeconds())) {
        if (paced_custom) {
          double presented_at = MonotonicSeconds();
          g_present_alpha = presentation_hz != g_simulation_hz
              ? snes_host_clock_alpha(&video_clock, presented_at) : 1;
          DrawPpuFrameWithPerf();
          ++presentations;
          /* Count deadlines at dispatch, not after the render/upload cost:
           * crossing the next deadline while drawing does not consume it. */
          snes_host_clock_presentation_done(&video_clock, presented_at);
        }
      }
      WaitUntil(paced_custom ? snes_host_clock_next_deadline(&video_clock)
                             : video_clock.next_simulation);
      continue;
    }

    HostProfileToken input_profile_start=ProfileStart();
    /* Input-source assignments apply to each keyboard and mouse map independently. */
    PollLocalControls(snesrecomp_sdl_get_keyboard_state());

    /* Seat 0's HUMAN word, kept separate from the script's and the debug
     * server's: the overlays are human facilities, and a repro script must
     * never be able to open a modal panel it has no way to close.
     *
     * Filtered ONCE per frame, and the filtered word is what both the guest
     * and the open gesture see -- which is what snes_savestate_menu.h asks
     * for. Passing the unfiltered word to the gesture means the button still
     * held when the browser closed re-satisfies Select+R on the very next
     * frame, so it reopens immediately, every frame, and the game never
     * advances again. A resting analog stick or a held shoulder button is
     * enough to trigger it. */
    {
      static long load_frame = -2;
      if (load_frame == -2) {
        /* SNESRECOMP_OVERLAY_SELFTEST_LOADAT=<frame>: at that frame, load the selected save
         * state through the save-state browser (overlay self-test). */
        const char *v = HostGetenv("OVERLAY_SELFTEST_LOADAT");
        load_frame = v ? strtol(v, NULL, 0) : -1;
      }
      if (load_frame >= 0 && (long)frameCtr == load_frame) {
        fprintf(stderr, "[overlay_selftest] loading the state saved earlier, at frame %ld\n",
                load_frame);
        (void)snes_savestate_menu_poll_open(SNES_PAD_SELECT | SNES_PAD_R);
        if (snes_savestate_menu_is_open()) {
          uint32_t t = SDL_GetTicks();
          snes_savestate_menu_poll_nav(SNES_PAD_A, t);     /* A = load */
          snes_savestate_menu_poll_nav(0, t + 1);
          snes_savestate_menu_close();
          GameReset();
          fprintf(stderr, "[overlay_selftest] load issued\n");
        }
      }
    }

    uint32 human = OverlayFilterGuestInput(
        snes_savestate_menu_filter_guest_input(OverlayNavInputs()));
    uint32 inputs = human | (g_gamepad[1].axis_buttons << 12);

    /* Overlay self-test (SNESRECOMP_OVERLAY_SELFTEST=<frame>, off by default).
     * The overlays can only be driven by a human, so nothing automated ever
     * exercised the modal path -- and what shipped there froze the game.
     * This opens the browser at a chosen frame, pumps the present path the
     * modal loop uses, closes it, and lets the run continue. The property
     * being checked is exact: a frozen overlay must leave the guest BIT
     * IDENTICAL, so a traced run with this armed must match one without it. */
    {
      static long selftest_frame = -2;
      if (selftest_frame == -2) {
        const char *v = HostGetenv("OVERLAY_SELFTEST");
        selftest_frame = v ? strtol(v, NULL, 0) : -1;
      }
      if (selftest_frame >= 0 && (long)frameCtr == selftest_frame) {
        fprintf(stderr, "[overlay_selftest] opening save-state browser at frame %ld\n",
                selftest_frame);
        (void)snes_savestate_menu_poll_open(SNES_PAD_SELECT | SNES_PAD_R);
        if (!snes_savestate_menu_is_open()) {
          fprintf(stderr, "[overlay_selftest] FAILED: gesture did not open it\n");
        } else {
          for (int i = 0; i < 30; i++)
            PresentFrozenWithOverlay();
          /* Save/load are pad-only (X saves, A loads), so this synthesizes
           * those edges. */
          if (HostGetenv("OVERLAY_SELFTEST_SAVEONLY")) {
            uint32_t t = SDL_GetTicks();
            fprintf(stderr, "[overlay_selftest] pad X (save) only\n");
            snes_savestate_menu_poll_nav(SNES_PAD_X, t);
            snes_savestate_menu_poll_nav(0, t + 1);
          }
          /* SNESRECOMP_OVERLAY_SELFTEST_SAVELOAD (any value): in the overlay self-test,
           * press X (save) then A (load) while the browser is open. */
          if (HostGetenv("OVERLAY_SELFTEST_SAVELOAD")) {
            uint32_t t = SDL_GetTicks();
            fprintf(stderr, "[overlay_selftest] pad X (save)...\n");
            snes_savestate_menu_poll_nav(SNES_PAD_X, t);
            snes_savestate_menu_poll_nav(0, t + 1);
            PresentFrozenWithOverlay();
            fprintf(stderr, "[overlay_selftest] pad A (load)...\n");
            snes_savestate_menu_poll_nav(SNES_PAD_A, t + 2);
            snes_savestate_menu_poll_nav(0, t + 3);
            fprintf(stderr, "[overlay_selftest] after load, menu is %s\n",
                    snes_savestate_menu_is_open() ? "open" : "closed");
          }
          snes_savestate_menu_close();
          fprintf(stderr, "[overlay_selftest] pumped 30 present passes, closed: %s\n",
                  snes_savestate_menu_is_open() ? "STILL OPEN" : "ok");
          GameReset();
        }
      }
    }

    /* In-game launcher self-test (SNESRECOMP_INGAME_LAUNCHER_SELFTEST=<frame>,
     * off by default): opens the launcher over the frozen guest at that frame.
     * Pair it with recomp-ui's LNG_SMOKE_FRAMES=<n>, which closes the window
     * after n frames -- RESUME, in session. The property is the overlays' own:
     * a frozen guest comes back BIT IDENTICAL, so later frames must match a
     * run that never opened it. ..._RESTART=1 takes the restart path instead,
     * as an edit a live session cannot take would. */
    {
      static long launcher_frame = -2;
      if (launcher_frame == -2) {
        const char *v = HostGetenv("INGAME_LAUNCHER_SELFTEST");
        launcher_frame = v ? strtol(v, NULL, 0) : -1;
      }
      if (game->in_game_launcher && launcher_frame >= 0 &&
          (long)frameCtr == launcher_frame) {
        fprintf(stderr, "[ingame_launcher_selftest] opening the launcher at frame %ld\n",
                launcher_frame);
        launcher_frame = -1;
        g_open_launcher_hotkey = 1;
      }
    }
    if (game->in_game_launcher &&
        (g_open_launcher_hotkey || PadGesturePressed(&g_launcher_gesture)) &&
        !snes_rewind_is_open() && !snes_savestate_menu_is_open()) {
      g_open_launcher_hotkey = 0;
      RunInGameLauncher(&running, &exit_reason);
      if (!running) break;
      continue;   /* guest was frozen: no frame to run or present */
    }
    g_open_launcher_hotkey = 0;
    if (RunRewindRequest(&running))
      continue;   /* guest was frozen: no frame to run or present */
    if (RunSettingsRequest(&running, frameCtr)) {
      if (!running) {
        exit_reason = "quit while the settings menu was open";
        break;
      }
      continue;   /* guest was frozen: no frame to run or present */
    }
    /* Exactly ONE poll_open per frame: it latches the previous word to edge
     * detect on, so a second call in the same frame eats the edge. */
    (void)StateMenuPollOpen(human);
    if (snes_savestate_menu_is_open()) {
      RunSavestateMenuLoop(&running);
      GameReset();
      continue;   /* guest was frozen: no frame to run or present */
    }
    if (g_paused) continue;
    /* The script ticks HERE, after every path that can leave this iteration
     * without running a frame. Ticked above the overlay checks, an
     * iteration that opened a panel consumed a script frame the guest never
     * saw, and every later scripted press landed a frame early. */
    inputs |= SnesInputPackSeat(PollTitleActions(), 0);
    inputs |= TickScript();
    inputs |= HeadlessCapture_InputWord(frameCtr + 1);
    SyncPresentationVSync(capture_mode, &last_turbo, &last_turbo_present,
        &last_vsync_interval, &next_vsync_check);
    if (g_script_quit) {
      running = false;
      exit_reason = g_script_failed ? "script until timed out" : "script quit";
      break;
    }
    inputs |= debug_server_get_controller_inputs();
#if SNESRECOMP_ENABLE_MODS
    inputs = ModTransformInputs(inputs);
#endif
    ProfileEnd(SNES_HOST_INPUT,input_profile_start);
    BeginFrameTiming(frameCtr + 1, false);
    HostProfileToken profile_start = ProfileStart();
    double guest_start = MonotonicSeconds();
    PushExtraSeats(frameCtr + 1);
    if (game->before_run_frame) game->before_run_frame();
    g_audio_producer_active = paced_realtime && g_audio_device != 0;
    /* Run-ahead owns the whole frame when it is on: it advances the guest
     * once and speculates N further, so calling RtlRunFrame as well would
     * double-advance. It declines (returns 0) during netplay and whenever
     * the machine cannot snapshot, which is why this is a fallback rather
     * than a branch. Never during turbo: speculating about frames that are
     * being skipped costs work for a picture nobody is reading. */
    bool runahead_captured = false;
    {
      const uint32 word = lua_bridge_frame_start(inputs | GetActiveControllers() | debug_server_get_controller_active_mask());
      if (g_turbo || !snes_runahead_run_frame(word))
        RtlRunFrame(word);
      else
        runahead_captured = true;   /* it rasterised the speculated frame */
    }
    lua_bridge_frame_end();
    ApplyScriptForcePokes();
    snes_osd_note_frame();
    ProfileEnd(kProfileGuest, profile_start);
    frameCtr++;
    g_present_frame = frameCtr;
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
    if (capture_mode && g_config.output_method == kOutputMethod_OpenGL)
      snesrecomp_opengl_capture_frame(frameCtr);
#endif
    if (capture_mode && HeadlessCapture_AudioEnabled()) {
      static int16 capture_audio[4096 * 2];
      int n = HeadlessCapture_AudioFramesFor(frameCtr);
      if (n > 4096) n = 4096;
      RtlRenderAudio(capture_audio, n, 2);
      HeadlessCapture_Audio(capture_audio, n, frameCtr);
    }
    if (game->after_run_frame || game->replay_session) {
      profile_start = ProfileStart();
      double now = MonotonicSeconds();
      SnesDesktopHostFrameStats st = {
        .frame = frameCtr,
        .run_seconds = now - run_start,
        .guest_seconds = now - guest_start,
        .audio_output_rate = audio_output_rate,
      };
      HostAfterRunFrame(game, &st);
      ProfileEnd(kProfileGameHook, profile_start);
    }

#ifdef ENABLE_ORACLE_BACKEND
    {
      extern void emu_oracle_run_frame(uint16_t j1, uint16_t j2);
      emu_oracle_run_frame(runner_to_snes_joypad((uint16_t)(inputs & 0xFFF)),
                           runner_to_snes_joypad((uint16_t)((inputs >> 12) & 0xFFF)));
    }
#endif

    if (frameCtr == 1)
      host_report_breadcrumb("first frame simulated");
    else if (frameCtr % 3600 == 0)   /* ~once a minute at 60 fps */
      host_report_breadcrumb("heartbeat: frame=%u", frameCtr);
    if (g_turbo) {
      double now = MonotonicSeconds();
      if (last_turbo_present <= 0.0 || (now - last_turbo_present) >= (1.0 / 50.0)) {
        last_turbo_present = now;
        g_snes->disableRender = false;
      } else {
        g_snes->disableRender = true;
      }
    } else {
      g_snes->disableRender = false;
    }
    snes_osd_set_turbo(g_turbo);

    profile_start = ProfileStart();
    /* Run-ahead already did this, from the speculated frame, before it
     * rewound. Doing it again here would redraw from the rewound state and
     * throw the speculation away -- which is precisely what made the feature
     * inert. */
    if (!runahead_captured)
      CaptureSimulationFrame(frameCtr);
    NoteStateFrame();
    g_audio_producer_active = false;
    ProfileEnd(kProfileRaster, profile_start);
    profile_start = ProfileStart();
    if (state_trace && frameCtr >= trace_first)
      fprintf(state_trace, "%u,%08x,%04x,%04x,%04x,%04x,%04x,%02x,%02x,%02x\n",
              frameCtr, crc32_compute(g_ram, 0x20000), g_cpu.A, g_cpu.X, g_cpu.Y,
              g_cpu.S, g_cpu.D, g_cpu.DB, g_cpu.PB, g_cpu.P);
    ProfileEnd(kProfileTrace, profile_start);
    RecordFrameTiming(runahead_captured);
    /* Only real-time play skips a stall: unpaced and scripted runs keep
     * presenting every frame, so their frame numbering is unchanged. */
    bool stalled = paced_realtime && !capture_mode && game->guest_stall &&
                   game->guest_stall() != 0;
    RtlAudioSetFastForward(stalled);
    if (paced_realtime && !stalled) {
      bool keep_debt = game->keep_pacing_debt && game->keep_pacing_debt();
      snes_host_clock_simulation_done_from_start(&video_clock, guest_start,
                                      MonotonicSeconds(), keep_debt,
                                      RtlLastFramePeriods());
    }
    else
      snes_host_clock_reset(&video_clock, MonotonicSeconds(), g_simulation_hz, presentation_hz);
    if (!g_snes->disableRender && !stalled &&
        (!paced_custom || snes_host_clock_presentation_due(&video_clock, MonotonicSeconds()) ||
         (run_frames && frameCtr >= run_frames))) {
      double presented_at = MonotonicSeconds();
      g_present_alpha = paced_custom && presentation_hz != g_simulation_hz
          ? snes_host_clock_alpha(&video_clock, presented_at) : 1;
      DrawPpuFrameWithPerf();
      ++presentations;
      snes_host_clock_presentation_done(&video_clock, presented_at);
    }
    if (review_refresh) { review_refresh = 0; g_paused = true; }
    if (run_frames && frameCtr >= run_frames) {
      running = false;
      exit_reason = "RUN_FRAMES reached";
    }
  }

#if SNESRECOMP_STANDARD_REVIEW
  recomp_review_destroy(g_standard_review);g_standard_review=NULL;
#endif
  HostObserve(SNES_HOST_END,0,MonotonicSeconds(),0,-1,-1,NULL);
  g_observation_clock=NULL;g_observation_presentations=NULL;
  const double run_end = MonotonicSeconds();
  const double run_cpu_end = ProcessCpuSeconds();
  CloseDeadlineTimer();
  if (state_trace) fclose(state_trace);
  if (g_frame_timings) {
    FILE *f = fopen(frame_timing_path, "w");
    if (f) {
      fprintf(f, "frame,present_seconds,guest_periods,guest_ms,raster_ms,acquire_ms,compose_ms,present_ms,trace_ms,hook_ms,events_ms,wait_ms,field,replay,aggregate,field_seconds,period_ns,presentations");
#if SNESRECOMP_PRIVATE_REVIEW
      fprintf(f, ",present_cpu_ms,present_non_cpu_ms,picture_changed,cx4_raw_ns,cx4_ns,cx4_timed_batches,cx4_timed_spans,cx4_clock_reads,cx4_clock_pair_ns,cx4_unmatched_raw_ns,cx4_unmatched_ns,cx4_unmatched_batches,cx4_overflow_raw_ns,cx4_overflow_ns,cx4_overflow_batches,cx4_entries,audio_producer_wait_ms,audio_producer_delay_calls,cx4_native_jobs,cx4_declined_jobs,cx4_shadow_jobs,cx4_shadow_equal,cx4_shadow_mismatch");
      fprintf(f, ",superfx_raw_ns,superfx_ns,superfx_other_raw_ns,superfx_other_ns,superfx_other_batches,superfx_replay_raw_ns,superfx_replay_ns,superfx_replay_batches,superfx_unmatched_raw_ns,superfx_unmatched_ns,superfx_unmatched_batches,superfx_overflow_raw_ns,superfx_overflow_ns,superfx_overflow_batches,superfx_timed_batches,superfx_timed_spans,superfx_clock_reads,superfx_clock_pair_ns,superfx_starts,superfx_stops,superfx_nested_batches,superfx_identity_changes,superfx_identity_invalidations,superfx_entries");
#endif
      fputc('\n', f);
      for (unsigned n = 0; n < g_frame_timing_count; ++n) {
        const FrameTiming *t = &g_frame_timings[n];
        fprintf(f, "%u,%.9f,%.6f", t->frame,
            t->presentations ? t->present_at - profile_window_start : -1, t->periods);
        for (unsigned i = 0; i < kProfileCount; ++i) fprintf(f, ",%.6f", t->stages[i] * 1000);
        fprintf(f, ",%u,%u,%u,%.9f,%.0f,%u", t->field, t->replay, t->aggregate,
            t->at - profile_window_start, t->periods * 1e9 / g_simulation_hz,
            t->presentations);
#if SNESRECOMP_PRIVATE_REVIEW
        fprintf(f, ",%.6f,%.6f", t->present_cpu >= 0 ? t->present_cpu * 1000 : -1,
            t->present_cpu >= 0 ? fmax(0, t->stages[kProfilePresent] - t->present_cpu) * 1000 : -1);
        const Cx4HostFrameCosts *c = &t->cx4;
        fprintf(f, ",%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,\"[",
            t->picture_changed, (unsigned long long)c->raw_ns, (unsigned long long)c->ns,
            (unsigned long long)c->timed_batches, (unsigned long long)c->timed_spans,
            (unsigned long long)c->clock_reads, (unsigned long long)c->clock_pair_ns,
            (unsigned long long)c->unmatched_raw_ns, (unsigned long long)c->unmatched_ns,
            (unsigned long long)c->unmatched_batches, (unsigned long long)c->overflow_raw_ns,
            (unsigned long long)c->overflow_ns, (unsigned long long)c->overflow_batches);
        for (uint32_t i = 0; i < c->entry_count; ++i) {
          const Cx4HostEntryCost *e = &c->entries[i];
          fprintf(f, "%s{\"\"base\"\":%u,\"\"pb\"\":%u,\"\"pc\"\":%u,\"\"raw_ns\"\":%llu,\"\"ns\"\":%llu,\"\"batches\"\":%llu}",
              i ? "," : "", e->base, e->pb, e->pc, (unsigned long long)e->raw_ns,
              (unsigned long long)e->ns, (unsigned long long)e->batches);
        }
        fprintf(f, "]\"");
        /* This explicit pacing delay is already inside raw guest/raster
         * spans. Export separately so work accounting subtracts it once;
         * it is not another additive stage or the deadline-wait column. */
        fprintf(f, ",%.6f,%llu", t->audio_producer_wait * 1000,
            (unsigned long long)t->audio_producer_delay_calls);
        fprintf(f, ",%llu,%llu,%llu,%llu,%llu", (unsigned long long)c->native_jobs,
            (unsigned long long)c->declined_jobs, (unsigned long long)c->shadow_jobs,
            (unsigned long long)c->shadow_equal, (unsigned long long)c->shadow_mismatch);
        const SuperFxHostFrameCosts *gsu = &t->superfx;
        const uint64_t gsu_columns[] = {
          gsu->raw_ns, gsu->ns, gsu->other_raw_ns, gsu->other_ns, gsu->other_batches,
          gsu->replay_raw_ns, gsu->replay_ns, gsu->replay_batches,
          gsu->unmatched_raw_ns, gsu->unmatched_ns, gsu->unmatched_batches,
          gsu->overflow_raw_ns, gsu->overflow_ns, gsu->overflow_batches,
          gsu->timed_batches, gsu->timed_spans, gsu->clock_reads, gsu->clock_pair_ns,
          gsu->starts, gsu->stops, gsu->nested_batches, gsu->identity_changes, gsu->identity_invalidations
        };
        for (unsigned i = 0; i < sizeof(gsu_columns) / sizeof(gsu_columns[0]); ++i)
          fprintf(f, ",%llu", (unsigned long long)gsu_columns[i]);
        fprintf(f, ",\"[");
        for (uint32_t i = 0; i < gsu->entry_count; ++i) {
          const SuperFxHostEntryCost *e = &gsu->entries[i];
          fprintf(f, "%s{\"\"pc24\"\":%u,\"\"raw_ns\"\":%llu,\"\"ns\"\":%llu,\"\"batches\"\":%llu,\"\"starts\"\":%llu,\"\"stops\"\":%llu}",
              i ? "," : "", e->pc24, (unsigned long long)e->raw_ns,
              (unsigned long long)e->ns, (unsigned long long)e->batches,
              (unsigned long long)e->starts, (unsigned long long)e->stops);
        }
        fprintf(f, "]\"");
#endif
        fputc('\n', f);
      }
      fclose(f);
    } else {
      host_report_breadcrumb("could not write frame timing file: %s", frame_timing_path);
    }
    free(g_frame_timings);
    g_frame_timings = NULL;
    host_report_breadcrumb("frame timing: %u samples, %u dropped; field is a unique sample ordinal (aggregate marks run-ahead); present_non_cpu is a wall-minus-thread-CPU estimate with OS granularity/preemption, not proven VSync wait", g_frame_timing_count, g_frame_timing_dropped);
    host_report_breadcrumb("frame timing: %u unowned presents, %.6f ms raw presentation plus %.6f ms acquire/compose retained as an aggregate, not divided among fields",
        g_frame_timing_unmatched_presents, g_frame_timing_unmatched_present[kProfilePresent] * 1000,
        (g_frame_timing_unmatched_present[kProfileAcquire] + g_frame_timing_unmatched_present[kProfileCompose]) * 1000);
#if SNESRECOMP_PRIVATE_REVIEW
    free(g_frame_timing_previous_picture);
    g_frame_timing_previous_picture = NULL;
    cx4_set_host_cost_clock(g_snes && g_snes->cart ? g_snes->cart->cx4 : NULL, NULL, 0);
    superfx_set_host_cost_clock(g_snes && g_snes->cart ? g_snes->cart->superfx : NULL, NULL, 0);
#endif
  }
  lua_bridge_shutdown();
  HeadlessCapture_Finish();
  host_report_breadcrumb("exit: %s after %u frames", exit_reason, frameCtr);
  host_report_breadcrumb("video totals: simulations=%u presentations=%llu seconds=%.3f",
                         frameCtr, (unsigned long long)presentations,
                         run_end - run_start);
  host_report_breadcrumb("frame service: implementation=%s seconds=%.9f fps=%.3f cpu_seconds=%.9f",
      PpuSpanRendererEnabled() ? "span-ppu" : "reference", run_end - run_start,
      run_end > run_start ? frameCtr / (run_end - run_start) : 0,
      run_cpu_start >= 0 && run_cpu_end >= run_cpu_start
          ? run_cpu_end - run_cpu_start : -1);
  if (g_profile) {
    double profile_seconds = run_end - profile_window_start;
    host_report_breadcrumb("video profile window: first=%u last=%u seconds=%.6f presentations=%u",
        profile_first, frameCtr, profile_seconds, g_timings[kProfilePresent].count);
    static const char *names[kProfileCount] = {
      "guest", "raster-capture", "surface-acquire", "compose", "upload-present", "state-trace", "game-hook",
      "event-pump", "deadline-wait"
    };
    for (unsigned i = 0; i < kProfileCount; ++i)
      host_report_breadcrumb("video profile: stage=%s count=%u total_ms=%.3f mean_ms=%.3f max_ms=%.3f max_frame=%u",
          names[i], g_timings[i].count, g_timings[i].total * 1000,
          g_timings[i].count ? g_timings[i].total * 1000 / g_timings[i].count : 0,
          g_timings[i].maximum * 1000, g_timings[i].maximum_frame);
  }

  if (g_config.autosave && !g_netplay_session)
    HandleCommand(kKeys_Save + 0, true);
  /* A live config change made in-game -- a hotkey, a snesrecomp_set_* helper,
   * or a dependent game's own menu -- survives the session, like the
   * launcher's. */
  if (g_config_dirty)
    WriteConfigFile(g_active_config_file);

  if (game->on_shutdown) game->on_shutdown();
  if (!g_netplay_session && (!game->sram_write_allowed || game->sram_write_allowed()))
    RtlWriteSram();
  fprintf(stderr, "{\"snesrecomp_frame_outputs\":{\"enhanced_fields_produced\":%llu,"
      "\"enhanced_compositions\":%llu,"
      "\"game_compositions\":%llu,\"ppu_compositions\":%llu,"
      "\"external_compositions\":%llu,\"hires_compositions\":%llu}}\n",
      (unsigned long long)s_enhanced_fields_produced,
      (unsigned long long)s_enhanced_compositions,
      (unsigned long long)s_game_compositions,
      (unsigned long long)s_ppu_compositions,
      (unsigned long long)s_external_compositions,
      (unsigned long long)s_hires_compositions);
  SnesCoverageBundleFinish(frameCtr);
#if defined(SNES_HAS_LOBBY_CLIENT)
  /* Reopen the launcher from a clean process. No match state is resumed and
   * offline mod selections are already the durable on-disk plan. */
  if (g_netplay_from_lobby && snes_netplay_return_to_lobby_requested()) {
    g_relaunch.pending = g_relaunch.launcher = true;
    g_relaunch.with_state = false;
    snprintf(g_relaunch.rom, sizeof(g_relaunch.rom), "%s", g_rom_path);
  }
  snes_netplay_shutdown();
  snes_host_lobby_shutdown();
#endif
  SnesRa_Quit(3000);   /* unlocks earned just before quitting: up to 3 s, never a timeout */
  snes_rewind_shutdown();
  snes_runahead_shutdown();
#if defined(SNESRECOMP_HOST_HAS_BLEND)
  if (g_blend) recomp_frame_blend_destroy(g_blend);
#endif

  /* Before audio/video teardown: the final audio report, then drain the
   * recorder's accepted records (SDL owns its worker thread). */
  if (game->replay_session)
    snesrecomp_desktop_audio_diagnostics(SnesReplaySessionDiagnosticsEnabled(), NULL, 1);
  SnesSecondaryViewsDestroy();
  SnesFrameViewsReset();
  if (game->replay_session) SnesReplaySessionShutdown();
  free(g_hires_preview); g_hires_preview = NULL; g_hires_preview_capacity = 0;
  g_present_horizontal_scale = 1;

  // clean sdl
  SetAudioPaused(true);
#if SNESRECOMP_SDL3
  /* Destroying the stream closes the device it was opened against. */
  SDL_DestroyAudioStream(g_audio_stream);
  g_audio_stream = NULL;
#else
  SDL_CloseAudioDevice(g_audio_device);
#endif
  SDL_DestroyMutex(g_audio_mutex);
  g_audio_mutex = NULL;
  free(g_audiobuffer);

  g_renderer_funcs.Destroy();
  SnesHdCaptureDestroy(g_hd_capture); g_hd_capture = NULL;
  free(g_hd_osd); g_hd_osd = NULL; g_hd_osd_capacity = 0;

  snesrecomp_sdl_show_cursor(true);
  g_cursor = true;
  SDL_DestroyWindow(window);
  PadPollerStop();
  SDL_Quit();
  SnesPresentationHistoryClear();
  /* After everything is released -- the audio device, the window, the SRAM
   * and config writes -- so the new process starts against a quiet machine. */
  if (g_relaunch.pending) {
    const char *relaunch_args[10];
    int n = 0;
    relaunch_args[n++] = g_relaunch.launcher ? "--launcher" : "--no-launcher";
    if (snesrecomp_data_dir()) {
      /* The restarted game must keep writing where its launcher expects. */
      relaunch_args[n++] = "--data-dir";
      relaunch_args[n++] = snesrecomp_data_dir();
    }
    if (g_active_config_file) {
      relaunch_args[n++] = "--config";
      relaunch_args[n++] = g_active_config_file;
    }
    if (g_relaunch.with_state) {
      relaunch_args[n++] = "--resume-state";
      relaunch_args[n++] = g_relaunch.state;
    }
    relaunch_args[n++] = "--rom";
    relaunch_args[n++] = g_relaunch.rom;
    SnesDesktopFinishLogging();
    if (!snesrecomp_host_relaunch(n, relaunch_args)) {
      host_report_breadcrumb("in-game launcher: restart FAILED; start the game again");
      return 1;
    }
    host_report_breadcrumb("in-game launcher: restarted");
  }
  return (g_script_failed || HeadlessCapture_Failed()) ? 3 : g_selftest_pad_failed ? 4 : 0;
}

/* ── Input plumbing ───────────────────────────────────────────────────────── */

/* The FPS readout is the framework OSD's (snes_osd.c: grey panel, turbo and
 * save-slot toasts share it), toggled by [KeyMap] DisplayPerf. The host used
 * to draw a second one -- bare white digits in the frame's corner -- so a
 * player who pressed the key saw two counters that disagreed. */

static void PollLocalControls(const uint8_t *keys) {
  /* Replace the whole keyboard word so changing a seat to Gamepad/None also
   * releases keys held under its previous assignment. Hotkeys remain separate. */
  uint32 p1 = g_config.player_src[0] == 1
      ? keybinds_read_player_desktop(keys, g_mouse_buttons, 1) : 0;
  uint32 p2 = g_config.player_src[1] == 1
      ? keybinds_read_player_desktop(keys, g_mouse_buttons, 2) : 0;
  g_input_state = p1 | (p2 << 12);
  for (int seat = 2; seat < kSnesHostPadSeats; ++seat)
    g_seat_keys[seat] = g_config.player_src[seat] == 1
        ? keybinds_read_player_desktop(keys, g_mouse_buttons, seat + 1) : 0;
}

static void HandleCommand(uint32 j, bool pressed) {
  static const uint8 kKbdRemap[] = { 4, 5, 6, 7, 2, 3, 8, 0, 9, 1, 10, 11 };
  if (j < kKeys_Controls)
    return;

  if (j <= kKeys_Controls_Last) {
    uint32 m = 1 << kKbdRemap[j - kKeys_Controls];
    g_input_state = pressed ? (g_input_state | m) : (g_input_state & ~m);
    return;
  }

  if (j <= kKeys_ControlsP2_Last) {
    uint32 m = 0x1000 << kKbdRemap[j - kKeys_ControlsP2];
    g_input_state = pressed ? (g_input_state | m) : (g_input_state & ~m);
    return;
  }

  {
    const int seat = ConfigSeatForControl((int)j);
    if (seat >= 2) {
      uint16 m = (uint16)(1u << kKbdRemap[(j - kKeys_ControlsP3) % 12]);
      g_seat_keymap[seat] = pressed ? (uint16)(g_seat_keymap[seat] | m)
                                    : (uint16)(g_seat_keymap[seat] & ~m);
      return;
    }
  }

  if (g_netplay_session) {
    switch (j) {
    case kKeys_SaveStateMenu:
#if defined(SNES_HAS_LOBBY_CLIENT)
      if (pressed && snes_netplay_is_host()) g_savestate_menu_hotkey = 1;
#endif
      return;
    case kKeys_Fullscreen: case kKeys_WindowBigger: case kKeys_WindowSmaller:
    case kKeys_DisplayPerf: case kKeys_Screenshot:
    case kKeys_VolumeUp: case kKeys_VolumeDown:
      break; /* Presentation controls do not change the agreed simulation. */
    default:
      return; /* Pause the game with synchronized SNES Start instead. */
    }
  }

  if (j == kKeys_Turbo) {
    g_turbo = pressed;
    return;
  }

  if (!pressed)
    return;
  if (j <= kKeys_Load_Last) {
    RtlSaveLoad(kSaveLoad_Load, j - kKeys_Load);
    GameReset();
  } else if (j <= kKeys_Save_Last) {
    snes_savestate_menu_write_slot(j - kKeys_Save);
  } else {
    switch (j) {
    case kKeys_Fullscreen:
      g_win_flags ^= SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP;
      SDL_SetWindowFullscreen(g_window, g_win_flags & SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP);
      RefreshGameCursor(true);
      /* Keep the config in step with the window: the launcher reads
       * g_config.fullscreen to seed its Display row, and the shutdown write
       * persists it. Without this, toggling fullscreen in-game and quitting
       * put the launcher back on "Windowed" next run -- the same forgetting
       * the launcher's own row suffered from. Exclusive (2) stays exclusive:
       * this key only moves between windowed and borderless. */
      g_config.fullscreen =
          (g_win_flags & SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP) ? 1 : 0;
      g_config_dirty = true;
      break;
    case kKeys_Reset:
      ConsoleReset();
      break;
    case kKeys_SettingsMenu:
      g_settings_menu_hotkey = 1;
      break;
    case kKeys_Pause: g_paused = !g_paused; break;
    case kKeys_PauseDimmed:
      g_paused = !g_paused;
#ifdef _WIN32
      if (g_paused && g_renderer) {
        SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 159);
        SDL_RenderFillRect(g_renderer, NULL);
        SDL_RenderPresent(g_renderer);
      }
#endif
      break;
    case kKeys_WindowBigger: ChangeWindowScale(1); break;
    case kKeys_WindowSmaller: ChangeWindowScale(-1); break;
    case kKeys_DisplayPerf:
      snes_osd_toggle_fps();
      g_config.display_perf_title = snes_osd_fps_visible() != 0;
      break;
    case kKeys_SaveStateMenu: g_savestate_menu_hotkey = 1; break;
    case kKeys_Rewind: g_rewind_hotkey = 1; break;
    case kKeys_Screenshot: RequestScreenshot(); break;
    case kKeys_OpenLauncher:
      if (g_game->in_game_launcher) g_open_launcher_hotkey = 1;
      break;
    case kKeys_PresentationDebug:
      if (!g_netplay_session) SnesPresentationHistoryToggle();
      break;
    case kKeys_PresentationStepForward:
      if (!g_netplay_session) SnesPresentationHistoryForward();
      break;
    case kKeys_PresentationStepBack:
      if (!g_netplay_session) SnesPresentationHistoryBack();
      break;
    case kKeys_ToggleRenderer:
      snesrecomp_desktop_set_new_renderer(!snesrecomp_desktop_new_renderer());
      printf("New renderer = %x\n", g_ppu_render_flags & kPpuRenderFlags_NewRenderer);
      break;
    case kKeys_ToggleWidescreen:
      printf("Widescreen is a per-title presentation setting; see the launcher's Mods page.\n");
      break;
    case kKeys_ToggleVSync:
      snesrecomp_set_vsync(g_config.vsync ? 0 : 1);
      break;
    case kKeys_ToggleFrameBlend:
      snesrecomp_set_frame_blend(!snesrecomp_get_frame_blend());
      break;
    case kKeys_ToggleRunAhead:
      snesrecomp_set_run_ahead(g_config.run_ahead + 1);
      break;
    case kKeys_VolumeUp:
    case kKeys_VolumeDown: HandleVolumeAdjustment(j == kKeys_VolumeUp ? 1 : -1); break;
    default: assert(0);
    }
  }
}

static void HandleInput(int keyCode, int keyMod, bool pressed) {
  if (g_game && g_game->quick_state_actions) {
    SDL_Scancode scan = snesrecomp_sdl_scancode_from_key((SDL_Keycode)keyCode);
    for (int i = 0; i < 2; ++i)
      if (g_config.input_action_key[i] > 0 && g_config.input_action_key[i] == (int)scan)
        return; /* The shared quick action owns this key, ahead of slot keys. */
  }
  int j = FindCmdForSdlKey(keyCode, (SDL_Keymod)keyMod);
  if (j != 0)
    HandleCommand(j, pressed);
}

static void RequestScreenshot(void) {
  static double s_last_screenshot_time = -1000.0;
  double now = MonotonicSeconds();
  if (now - s_last_screenshot_time < 0.5)
    return;
  s_last_screenshot_time = now;

#if defined(__ANDROID__) || SNESRECOMP_SDL_GLES2_ONLY
  fprintf(stderr, "Screenshots require the desktop OpenGL backend.\n");
#else
  if (g_config.output_method != kOutputMethod_OpenGL) {
    fprintf(stderr, "Screenshots require OutputMethod = OpenGL in config.ini "
                    "(shaders share the same limitation).\n");
    return;
  }
  OpenGLRenderer_RequestScreenshot();
#endif
}

static uint32 GetActiveControllers(void) {
  uint32 ctrl = g_script_controllers |
                (g_config.player_src[0] == 1 ? 1u : 0u) |
                (g_config.player_src[1] == 1 ? 2u : 0u);
  ctrl |= g_gamepad[0].joystick_id != -1 ? 1 : 0;
  ctrl |= g_gamepad[1].joystick_id != -1 ? 2 : 0;
  return ctrl << 30;
}

/* Seat `j` is reserved by the launcher for a different pad that is connected. */
static bool SeatHeldForOtherPad(int j, uint32 joystick_id) {
  uint32 want = g_seat_instance[j];
  if (!want || want == joystick_id + 1) return false;
#if SNESRECOMP_SDL3
  int n = 0;
  SDL_JoystickID *ids = SDL_GetGamepads(&n);
  bool connected = false;
  for (int i = 0; ids && i < n; ++i) connected |= (uint32)ids[i] + 1 == want;
  SDL_free(ids);
  return connected;
#else
  return false;
#endif
}

static bool SeatGuidMatches(int seat, SDL_Joystick *joystick) {
  if (!g_config.player_guid[seat][0]) return true;
  char guid[33];
#if SNESRECOMP_SDL3
  SDL_GUIDToString(SDL_GetJoystickGUID(joystick), guid, sizeof(guid));
#else
  SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(joystick), guid, sizeof(guid));
#endif
  return strcmp(guid, g_config.player_guid[seat]) == 0;
}

static void OpenOneGamepad(int i) {
  if (!SDL_IsGameController(i)) {
    OpenOneJoystick(i);
    return;
  }
  SDL_GameController *controller = SDL_GameControllerOpen(i);
  if (!controller) {
    fprintf(stderr, "Could not open gamepad %d: %s\n", i, SDL_GetError());
    return;
  }

  uint32 joystick_id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller));
  if (GetGamepadInfo(joystick_id) || SelftestPadExcludes(joystick_id)) {
    SDL_GameControllerClose(controller);
    return;
  }

  uint8 scan_order[1 + kSnesHostPadSeats];
  scan_order[0] = (uint8)SDL_GameControllerGetPlayerIndex(controller);
  for (int k = 0; k < kSnesHostPadSeats; ++k) scan_order[1 + k] = (uint8)k;
  /* The self-test pad must be player 1: the overlay gestures read seat 0. */
  if (g_selftest_pad && SDL_JoystickInstanceID(g_selftest_pad) == joystick_id)
    scan_order[0] = 0;

  int found_idx = -1;
  const int seats = HostConfiguredSeats();
  /* The seat the launcher picked this very device for comes first. */
  for (int j = 0; j < seats; ++j)
    if (g_config.enable_gamepad[j] && g_seat_instance[j] == joystick_id + 1 &&
        g_gamepad[j].joystick_id == -1) {
      found_idx = j;
      break;
    }
  /* Otherwise SDL's player index, then the first free seat. Never a seat
   * another pad already drives (the preferred index used to take it over,
   * leaving that pad without a seat), nor one held for another connected
   * device the launcher picked. */
  for (int k = 0; found_idx < 0 && k < 1 + kSnesHostPadSeats; k++) {
    uint8 j = scan_order[k];
    if (j < seats && g_config.enable_gamepad[j] && g_gamepad[j].joystick_id == -1 &&
        !SeatHeldForOtherPad(j, joystick_id) &&
        SeatGuidMatches(j, SDL_GameControllerGetJoystick(controller))) {
      found_idx = j;
      break;
    }
  }

  printf("Found controller '%s' assigning to player %d\n", SDL_GameControllerName(controller), found_idx + 1);
  if (found_idx >= 0) {
    GamepadInfo *gi = &g_gamepad[found_idx];
    memset(gi, 0, sizeof(GamepadInfo));
    gi->index = found_idx;
    gi->joystick_id = joystick_id;
  } else {
    SDL_GameControllerClose(controller);
  }
}

static void OpenOneJoystick(int i) {
  if (SDL_IsGameController(i)) return;
  SDL_Joystick *joystick = SDL_JoystickOpen(i);
  if (!joystick) {
    fprintf(stderr, "Could not open raw joystick %d: %s\n", i, SDL_GetError());
    return;
  }
  SDL_JoystickID id = SDL_JoystickInstanceID(joystick);
  if (GetGamepadInfo(id) || SelftestPadExcludes(id)) { SDL_JoystickClose(joystick); return; }
  int slot = -1;
  for (int j = 0; j < HostConfiguredSeats(); ++j) {
    if (g_config.enable_gamepad[j] && g_gamepad[j].joystick_id == -1 &&
        !SeatHeldForOtherPad(j, (uint32)id) && SeatGuidMatches(j, joystick)) {
      slot = j; break;
    }
  }
  if (slot < 0) { SDL_JoystickClose(joystick); return; }
  GamepadInfo *gi = &g_gamepad[slot];
  memset(gi, 0, sizeof(*gi));
  gi->joystick = joystick;
  gi->raw_joystick = true;
  gi->index = slot;
  gi->joystick_id = id;
  printf("Found unmapped raw joystick '%s' assigning to player %d\n",
         SDL_JoystickName(joystick), slot + 1);
}

static int RemapSdlButton(int button) {
  switch (button) {
  case SDL_CONTROLLER_BUTTON_A: return kGamepadBtn_A;
  case SDL_CONTROLLER_BUTTON_B: return kGamepadBtn_B;
  case SDL_CONTROLLER_BUTTON_X: return kGamepadBtn_X;
  case SDL_CONTROLLER_BUTTON_Y: return kGamepadBtn_Y;
  case SDL_CONTROLLER_BUTTON_BACK: return kGamepadBtn_Back;
  case SDL_CONTROLLER_BUTTON_GUIDE: return kGamepadBtn_Guide;
  case SDL_CONTROLLER_BUTTON_START: return kGamepadBtn_Start;
  case SDL_CONTROLLER_BUTTON_LEFTSTICK: return kGamepadBtn_L3;
  case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return kGamepadBtn_R3;
  case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return kGamepadBtn_L1;
  case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return kGamepadBtn_R1;
  case SDL_CONTROLLER_BUTTON_DPAD_UP: return kGamepadBtn_DpadUp;
  case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return kGamepadBtn_DpadDown;
  case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return kGamepadBtn_DpadLeft;
  case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return kGamepadBtn_DpadRight;
  default: return -1;
  }
}

/* Set/clear a SNES controller bit from a gamepad source. Mirrors
 * HandleCommand's kKeys_Controls / kKeys_ControlsP2 logic but writes
 * to g_pad_buttons so the per-frame keyboard polling can't clobber
 * gamepad-set bits. Non-controller commands (system shortcuts bound
 * via [GamepadMap]) fall through to HandleCommand so things like state
 * save/load on a gamepad button still work. */
static void SetPadButtonOrFallthrough(uint32 j, bool pressed) {
  static const uint8 kKbdRemap[] = { 4, 5, 6, 7, 2, 3, 8, 0, 9, 1, 10, 11 };
  if (j >= kKeys_Controls && j <= kKeys_Controls_Last) {
    uint32 m = 1u << kKbdRemap[j - kKeys_Controls];
    g_pad_buttons = pressed ? (g_pad_buttons | m) : (g_pad_buttons & ~m);
    return;
  }
  if (j >= kKeys_ControlsP2 && j <= kKeys_ControlsP2_Last) {
    uint32 m = 0x1000u << kKbdRemap[j - kKeys_ControlsP2];
    g_pad_buttons = pressed ? (g_pad_buttons | m) : (g_pad_buttons & ~m);
    return;
  }
  {
    const int seat = ConfigSeatForControl((int)j);
    if (seat >= 2) {
      uint16 m = (uint16)(1u << kKbdRemap[(j - kKeys_ControlsP3) % 12]);
      g_seat_pad[seat] = pressed ? (uint16)(g_seat_pad[seat] | m)
                                 : (uint16)(g_seat_pad[seat] & ~m);
      return;
    }
  }
  if (g_overlay_modal)
    return;   /* a panel owns the screen: no state loads behind it */
  HandleCommand(j, pressed);
}

static void HandleGamepadInput(GamepadInfo *gi, int button, bool pressed) {
  if (!!(gi->modifiers & (1 << button)) == pressed)
    return;
  gi->modifiers ^= 1 << button;
  if (pressed)
    gi->last_cmd[button] = FindCmdForGamepadButton(button + gi->index * kGamepadBtn_Count, gi->modifiers);
  if (gi->last_cmd[button] != 0)
    SetPadButtonOrFallthrough(gi->last_cmd[button], pressed);
}

/* [Sound] Volume (0..100) -> the mixer. The launcher's slider, the keys and
 * config.ini all speak percent; only the mixer sees 0..128. */
static void ApplyVolume(void) {
  int v = g_config.volume < 0 ? 0 : g_config.volume > 100 ? 100 : g_config.volume;
  g_config.volume = v;
#if SYSTEM_VOLUME_MIXER_AVAILABLE
  SetApplicationVolume(v);
#endif
  g_sdl_audio_mixer_volume = (v * SNESRECOMP_SDL_MIX_MAXVOLUME + 50) / 100;
}
static void HandleVolumeAdjustment(int volume_adjustment) {
  g_config.volume = IntMin(IntMax(0, g_config.volume + volume_adjustment * 5), 100);
  ApplyVolume();
  g_config_dirty = true;
  /* The bar at the right edge of the frame, for a moment. */
  snes_osd_note_volume(g_config.volume);
}

// Approximates atan2(y, x) normalized to the [0,4) range
// with a maximum error of 0.1620 degrees
// normalized_atan(x) ~ (b x + x^2) / (1 + 2 b x + x^2)
static float ApproximateAtan2(float y, float x) {
  uint32 sign_mask = 0x80000000;
  float b = 0.596227f;
  // Extract the sign bits
  uint32 ux_s = sign_mask & *(uint32 *)&x;
  uint32 uy_s = sign_mask & *(uint32 *)&y;
  // Determine the quadrant offset
  float q = (float)((~ux_s & uy_s) >> 29 | ux_s >> 30);
  // Calculate the arctangent in the first quadrant
  float bxy_a = b * x * y;
  if (bxy_a < 0.0f) bxy_a = -bxy_a;  // avoid fabs
  float num = bxy_a + y * y;
  float atan_1q = num / (x * x + bxy_a + num + 0.000001f);
  // Translate it to the proper quadrant
  uint32_t uatan_2q = (ux_s ^ uy_s) | *(uint32 *)&atan_1q;
  return q + *(float *)&uatan_2q;
}

static void HandleGamepadAxisInput(GamepadInfo *gi, int axis, Sint16 value) {
  if (axis == SDL_CONTROLLER_AXIS_LEFTX || axis == SDL_CONTROLLER_AXIS_LEFTY) {
    *(axis == SDL_CONTROLLER_AXIS_LEFTX ? &gi->last_axis_x : &gi->last_axis_y) = value;
    int buttons = 0;
    int deadzone = ConfigPlayerDeadzone((int)(gi - g_gamepad));
    if (gi->last_axis_x * gi->last_axis_x + gi->last_axis_y * gi->last_axis_y >= deadzone * deadzone) {
      // in the non deadzone part, divide the circle into eight 45 degree
      // segments rotated by 22.5 degrees that control which direction to move.
      static const uint8 kSegmentToButtons[8] = {
        1 << 4,           // 0 = up
        1 << 4 | 1 << 7,  // 1 = up, right
        1 << 7,           // 2 = right
        1 << 7 | 1 << 5,  // 3 = right, down
        1 << 5,           // 4 = down
        1 << 5 | 1 << 6,  // 5 = down, left
        1 << 6,           // 6 = left
        1 << 6 | 1 << 4,  // 7 = left, up
      };
      uint8 angle = (uint8)(int)(ApproximateAtan2(gi->last_axis_y, gi->last_axis_x) * 64.0f + 0.5f);
      buttons = kSegmentToButtons[(uint8)(angle + 16 + 64) >> 5];
    }
    gi->axis_buttons = buttons;
  } else if (axis == SDL_CONTROLLER_AXIS_RIGHTX) {
    gi->right_axis_x = value;
  } else if (axis == SDL_CONTROLLER_AXIS_RIGHTY) {
    gi->right_axis_y = value;
  } else if ((axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) {
    *(axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? &gi->left_trigger : &gi->right_trigger) =
        value > 0 ? value : 0;
    if (value < 12000 || value >= 16000)  // hysteresis
      HandleGamepadInput(gi, axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? kGamepadBtn_L2 : kGamepadBtn_R2, value >= 12000);
  }
}

/* ── config.ini discovery ─────────────────────────────────────────────────── */

// Go some steps up and find config.ini
static void SwitchDirectory(void) {
  char buf[4096];
  if (!getcwd(buf, sizeof(buf) - 32))
    return;
  size_t pos = strlen(buf);

  for (int step = 0; pos != 0 && step < 3; step++) {
    memcpy(buf + pos, "/config.ini", 12);
    FILE *f = fopen(buf, "rb");
    if (f) {
      fclose(f);
      buf[pos] = 0;
      if (step != 0) {
        printf("Found config.ini in %s\n", buf);
        int err = chdir(buf);
        (void)err;
      }
      return;
    }
    pos--;
    while (pos != 0 && buf[pos] != '/' && buf[pos] != '\\')
      pos--;
  }
}

/* Default config.ini written next to the executable when none was
 * discoverable on launch. The [GamepadMap] section gives a plugged-in Xbox
 * controller working defaults out of the box. A title overrides the whole
 * text through SnesDesktopHostGame.default_config_ini. */
static const char kDefaultConfigIniContent[] =
  "[General]\n"
  "# Automatically save state on quit and reload on start\n"
  "Autosave = 0\n"
  "\n"
  "# Disable the SDL_Delay that happens each frame (slightly better\n"
  "# perf if your display is set to exactly 60hz)\n"
  "DisableFrameDelay = 0\n"
  "\n"
  "[Graphics]\n"
  "# Window size (Auto or WidthxHeight)\n"
  "WindowSize = Auto\n"
  "\n"
  "# Fullscreen mode (0=windowed, 1=desktop fullscreen, 2=fullscreen w/mode change)\n"
  "Fullscreen = 0\n"
  "\n"
  "# Window scale (1=100%, 2=200%, 3=300%, etc.)\n"
  "WindowScale = 3\n"
  "\n"
  "# Use the optimized SNES PPU implementation\n"
  "NewRenderer = 1\n"
  "\n"
  "# Don't keep the aspect ratio\n"
  "IgnoreAspectRatio = 0\n"
  "\n"
  "# Remove the sprite limits per scan line\n"
  "NoSpriteLimits = 1\n"
  "\n"
  "[Sound]\n"
  "EnableAudio = 1\n"
  "# 0..100; VolumeUp / VolumeDown move it in 5% steps and show a bar.\n"
  "Volume = 100\n"
  "AudioFreq = 32000\n"
  "AudioChannels = 2\n"
  "AudioSamples = 512\n"
  "\n"
  "[KeyMap]\n"
  "# This section is for system-level shortcuts (save/load state,\n"
  "# fullscreen, pause, etc.). The 12 SNES controller buttons live\n"
  "# in keybinds.ini next to the executable.\n"
  "Fullscreen = Alt+Return\n"
  "Reset = Ctrl+r\n"
  "Pause = Shift+p\n"
  "PauseDimmed = p\n"
  "Turbo = Tab\n"
  "WindowBigger = Ctrl+Up\n"
  "WindowSmaller = Ctrl+Down\n"
  "VolumeUp = Keypad +\n"
  "VolumeDown = Keypad -\n"
  "DisplayPerf = f\n"
  "ToggleRenderer = r\n"
  "SaveStateMenu = F11\n"
  "Rewind = Backspace\n"
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
  "Screenshot = PrintScreen\n"
#endif
  "Load =      F1,     F2,     F3,     F4,     F5,     F6,     F7,     F8,     F9,     F10\n"
  "Save = Shift+F1,Shift+F2,Shift+F3,Shift+F4,Shift+F5,Shift+F6,Shift+F7,Shift+F8,Shift+F9,Shift+F10\n"
  "\n"
  "[GamepadMap]\n"
  "# Enable each player's gamepad slot. SDL_GameController-compatible\n"
  "# controllers (Xbox, PlayStation, Switch Pro, etc.) auto-detect\n"
  "# when plugged in. Set to false to force keyboard-only.\n"
  "EnableGamepad1 = true\n"
  "EnableGamepad2 = true\n"
  "\n"
  "# Default Xbox-layout mapping. Order matches kKeys_Controls:\n"
  "#   Up, Down, Left, Right, Select, Start, A, B, X, Y, L, R\n"
  "# Edit + restart to rebind. Shoulder = L1/Lb (top), trigger = L2.\n"
  "Controls =   DpadUp, DpadDown, DpadLeft, DpadRight, Back, Start, B, A, Y, X, Lb, Rb\n"
  "ControlsP2 = DpadUp, DpadDown, DpadLeft, DpadRight, Back, Start, B, A, Y, X, Lb, Rb\n";

static const char *DefaultConfigIni(void) {
  if (g_game->default_config_ini) return g_game->default_config_ini;
  if (!g_game->state_menu_hotkeys && !g_game->native_widescreen)
    return kDefaultConfigIniContent;
  static char menu_config[sizeof(kDefaultConfigIniContent) + 192];
  static char ws_buf[sizeof(kDefaultConfigIniContent) + 64];
  const char *src = kDefaultConfigIniContent;
  if (g_game->native_widescreen) {
    const char *anchor = strstr(src, "NoSpriteLimits = 1\n");
    if (anchor) {
      size_t split = (size_t)(anchor - src) + strlen("NoSpriteLimits = 1\n");
      snprintf(ws_buf, sizeof(ws_buf), "%.*sWidescreen = 1\n%s",
               (int)split, src, src + split);
      src = ws_buf;
    }
  }
  if (g_game->state_menu_hotkeys) {
    const char *keys = strstr(src, "SaveStateMenu = F11\n");
    const char *after_load = strchr(strstr(keys, "Load ="), '\n') + 1;
    snprintf(menu_config, sizeof(menu_config), "%.*s%s%s",
        (int)(keys - src), src,
        "SaveStateMenu = F7\nRewind = F8\n"
#if !defined(__ANDROID__) && !SNESRECOMP_SDL_GLES2_ONLY
        "Screenshot = PrintScreen\n"
#endif
        "Load = F1,F2,F3,F4,F5,F6,F11,F12,F9,F10\n", after_load);
    return menu_config;
  }
  return src;
}

/* Write the default config.ini next to the executable and chdir there. Silent
 * no-op if it can't derive the exe directory from `exe_path`. */
static void WriteDefaultConfigIni(const char *exe_path) {
  if (!exe_path || !*exe_path) return;
  const char *slash = NULL;
  for (const char *p = exe_path; *p; p++)
    if (*p == '/' || *p == '\\') slash = p;
  if (!slash) return;
  size_t dir_len = (size_t)(slash - exe_path);
  if (dir_len + 12 >= 1024) return;  /* path too long */
  char dir[1024];
  memcpy(dir, exe_path, dir_len);
  dir[dir_len] = 0;
  char ini_path[1024];
  snprintf(ini_path, sizeof(ini_path), "%s/config.ini", dir);
  FILE *f = fopen(ini_path, "w");
  if (!f) {
    fprintf(stderr, "Warning: could not write default config.ini to %s\n", ini_path);
    return;
  }
  fputs(DefaultConfigIni(), f);
  fclose(f);
  printf("[config.ini] Generated %s\n", ini_path);
  if (chdir(dir) != 0) {
    fprintf(stderr, "Warning: could not chdir to %s\n", dir);
  }
}

/* Ensure config.ini is reachable from cwd. SwitchDirectory walks up to
 * 3 levels looking for one and chdir's if it finds it; if it didn't,
 * write a default so first-launch from a clean release directory always
 * has a working config. */
static void EnsureConfigIniNextToExe(const char *exe_path) {
  FILE *f = fopen("config.ini", "rb");
  if (f) {
    fclose(f);
    return;
  }
  /* Prefer the anchored cwd: snesrecomp_anchor_to_exe_dir() has already pointed
   * it at the .AppImage's folder (or the exe dir on Windows). Deriving the
   * directory from argv[0] instead resolves inside the read-only AppImage
   * mount, where the write silently fails. */
  f = fopen("config.ini", "w");
  if (f) {
    fputs(DefaultConfigIni(), f);
    fclose(f);
    printf("[config.ini] Generated config.ini in the anchored directory\n");
    return;
  }
  /* Anchor declined (read-only install): fall back to the exe-relative write. */
  WriteDefaultConfigIni(exe_path);
}

/* --data-dir, first run: copy a file the install ships (its config.ini, its
 * keybinds.ini) into the data folder, so the player starts from the port's
 * defaults rather than the engine's. Existing files are never replaced: they
 * are the player's. No-op without --data-dir, where both folders are one. */
static void SeedFromInstall(const char *leaf) {
  char from[1024], to[1024];
  if (!snesrecomp_data_dir() ||
      !snesrecomp_install_dir_path(leaf, from, sizeof(from)) ||
      !snesrecomp_exe_dir_path(leaf, to, sizeof(to)))
    return;
  FILE *existing = fopen(to, "rb");
  if (existing) {
    fclose(existing);
    return;
  }
  FILE *in = fopen(from, "rb");
  if (!in) return;
  FILE *out = fopen(to, "wb");
  bool ok = out != NULL;
  char chunk[8192];
  size_t n;
  while (ok && (n = fread(chunk, 1, sizeof(chunk), in)) > 0)
    ok = fwrite(chunk, 1, n, out) == n;
  ok = ok && !ferror(in);
  fclose(in);
  if (out && fclose(out) != 0) ok = false;
  if (!ok) {
    remove(to);   /* half a config is worse than the engine's defaults */
    fprintf(stderr, "[%s] could not copy the shipped file into the data folder\n", leaf);
    return;
  }
  printf("[%s] Copied the shipped %s into the data folder\n", leaf, leaf);
}

/* keybinds.ini lives in the data folder under --data-dir, beside the
 * executable otherwise (argv[0] / the AppImage, as it always has). */
static void HostKeybindsInit(const char *program_path) {
  char ini[1024];
  if (snesrecomp_data_dir() && snesrecomp_exe_dir_path("keybinds.ini", ini, sizeof(ini)))
    keybinds_init_file(ini);
  else
    keybinds_init(program_path);
}
