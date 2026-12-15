# Windows startup and frame delivery investigation (2026-09-30)

Tracked in `beads-h7t4` (shared startup, GitHub #129) and `beads-8wg.1.56`
(Mega Man X frame delivery). MMX used the shared SDL3 desktop host, native
60.098811862 Hz simulation, audio enabled, and its existing mods/settings.

## Reproduced startup cause and fix

The desktop host forced stdout/stderr to `_IONBF`. MinGW formatted output
can then issue writes for individual characters. PowerShell `Start-Process`
redirection supplied a disk handle with `FILE_WRITE_THROUGH`: each tiny write
waited for storage. The apparent multi-second gaps between startup milestones
were mostly the previous diagnostic line blocking, not config/ROM parsing.

A standalone C probe, with no SDL, ROM, or game code, measured:

| Operation | Elapsed |
| --- | ---: |
| Unbuffered formatted diagnostic line, PowerShell redirected file | 3.39–3.85 s |
| Buffered formatting plus one flush, same redirect | 0.033 s |
| Reading the complete config | 0.00023 s |

`NtQueryInformationFile(FileModeInformation)` reported mode `0x22`
(synchronous, write-through) for PowerShell redirects, versus `0x20` for
an ordinary Python-opened file. A fresh console was fast as well. No Windows
file flags are overridden by the fix.

The host now supplies 4 KiB stdio buffers **before** its first breadcrumb.
Breadcrumb boundaries flush both streams; boot progress and fatal reports
remain immediately available. Existing crash handlers flush stderr. Other
diagnostics can remain buffered until a breadcrumb, explicit flush, a full
buffer, or normal exit. The in-memory crash breadcrumb ring is unchanged.

Same executable/config/hidden scripted launcher, before and after:

| Launch path | Before GUI initialization | After |
| --- | ---: | ---: |
| PowerShell `Start-Process`, stdout/stderr redirected | 13.232 s | 0.115 s |
| Python, ordinary file redirection | 0.019 s | 0.016 s |

These are breadcrumb timestamps for entering launcher initialization, not
physical first-pixel measurements or a cold filesystem-cache benchmark.
The owner also reported double-click slowness; that path needs confirmation
on the updated build. This fix addresses the reproduced write-through stall,
not every possible source of Windows process-start latency.

## Frame timing evidence and limits

A stale private MMX test process from September 28 was still consuming one
full CPU core. It was stopped before the frame comparisons. It could have
added contention, but its role in the reported stutter was not established.

The primary display reported 165 Hz; SDL selected Direct3D 11. Independent
offline runs captured 1,200 frames with real audio and presentation. The
steady section (frames 601–1200) gave these completed-present intervals:

**Qualification correction:** subsequent headed inspection showed that the
early Start presses in these initial offline scripts were ignored during the
logos. Those samples describe boot/title presentation, not Highway movement.
They remain useful startup/presentation baselines, but must not be cited as
validation of moving co-op characters. The subsequent MMX Highway route waits
for gameplay mode and verifies both characters visually before measurement.

| Run | Mean | 95th percentile | 99th percentile | Maximum |
| --- | ---: | ---: | ---: | ---: |
| Offline, VSync on | 16.639 ms | 17.875 ms | 21.436 ms | 26.178 ms |
| Offline, VSync off | 16.640 ms | 17.424 ms | 17.976 ms | 18.664 ms |
| Local UDP peer 0, VSync on | 16.640 ms | 17.934 ms | 18.626 ms | 20.124 ms |
| Local UDP peer 1, VSync on | 16.641 ms | 17.873 ms | 18.496 ms | 20.680 ms |

Both real desktop peers agreed on boot digest `c5d5e6fb`. Early large intervals
also coincide with native loading frames spanning 74.65 or 19.16 SNES periods;
those must be distinguished from ordinary one-period gameplay.

Replacing the wait loop with `SDL_DelayPrecise` produced mixed results:
VSync-on p99 improved to 19.203 ms, but VSync-off p99 worsened to 20.722 ms.
That experiment was reverted. No simulation-rate, audio, VSync, or display
settings were changed for the owner.

At fixed 165 Hz, 60.0988 Hz content cannot occupy an equal integer number of
refreshes per game frame (typically two or three, about 12.12/18.18 ms).
This is a plausible contributor to visible uneven scrolling. Variable refresh
may change that behavior, and these traces do **not** measure monitor scanout
or establish whether VRR is engaged. They demonstrate host interval variation,
not a complete diagnosis of every user-observed hitch or a WAN performance
certification. Player confirmation and a scanout/VRR comparison remain open.

## Reusable, low-overhead capture

Set `SNESRECOMP_FRAME_TIMING` to an absolute CSV path and launch normally.
Optionally set `SNESRECOMP_HOST_PROFILE_START_FRAME` (default 1). Exit normally
to write the file. The feature also activates aggregate host profiling in
offline and netplay loops. Without either profiling option it does not allocate
the timing buffer or sample performance counters for these measurements.

Up to 36,000 completed presentations are retained in memory, about ten minutes
at 60 FPS. No file writes occur per frame. The CSV records simulation frame,
completed-present timestamp, native guest periods, and accumulated guest,
raster/rewind, surface acquisition, composition, upload/present, state trace,
game hook, event pump, and deadline wait times since the previous presentation.
Repeated frame numbers can represent netplay waiting or presentation without
advancing the guest. The first row includes work since profiling activation.
Network admission/replay and miscellaneous host work are not separately
attributed; stage sums need not equal the presentation interval.

`guest_periods` comes from `RtlLastFramePeriods()`, which uses the runtime's
APU frame-clock duration. A value greater than one explains a longer host
deadline, but does not by itself prove that original hardware would exhibit
the same slowdown. The repeatable MMX Highway hitches now point to this shared
simulation/audio-time accounting as a follow-up, beyond display cadence alone.

Renderer, effective VSync, display refresh, and simulation rate appear in
the log when profiling is requested. Recording stops when the buffer is full;
it does not grow without bound. Exit-time CSV I/O is excluded from the reported
run/profile duration. The older pixel-checksum `PRESENT_LOG` flushes per frame
and should not be used to measure subtle timing differences.

## GPU program warm-up and the controller thread (2026-12-12)

Two desktop-host smoothness measures, prompted by a Mega Drive recompilation
that saw an 18.5 s first-use shader stall (cold Mesa cache, Steam Deck) and
an 8 ms main-thread stall every 3.4 s inside SDL's HIDAPI Steam Deck driver.

### GPU programs are built and drawn before they are needed

The OpenGL presenter's programs are the base and screenshot-flash programs,
the `.glslp` preset passes, and the HD Mode 7 programs (register, affine
double or single precision, coordinate, supersample resolve). Before this
change the base programs and the preset were compiled at renderer start-up,
but never drawn. The HD Mode 7 programs were created on the **first Mode 7
frame**, which can come in the middle of play (HD Mode 7 is on by default, and
the `auto` renderer then selects OpenGL). Choosing a preset in the in-game
settings menu changed `g_config.shader` only: the compile ran at the next
`Reconfigure`, which could be a turbo toggle or VSync change during play.

Now (`runner/src/desktop/shader_warmup.h`, `opengl.c` `WarmPrograms`):

- At start-up, every program the current settings can use is built. Each one
  is drawn once off-screen with its real bindings (sampler units, colour
  format; the HD coordinate program into an `RGBA32I` target), the back
  buffer is cleared, and the host calls `glFinish`. A driver that defers
  compilation to first use (Mesa compiles state variants at draw time) does
  that work here. The preset draw runs at the real viewport size, so the
  pass targets also get their storage. It leaves the frame history and
  `FrameCount` untouched, so the first real frame renders as it did before.
- The settings menu's shader row calls `Reconfigure` when the preset
  changes. The new preset is built and warmed while the menu is open, and
  the menu's own frames preview it. A preset change or HD Mode 7 switched on
  in the launcher is warmed at the same point. If nothing changed,
  `Reconfigure` does no warm-up work.
- The log records each warm-up:
  `video warm-up (start-up): base=2 preset_passes=3 hd_programs=4 build_ms=…
  hd_build_ms=… draw_ms=…`. The first presentation also logs
  `video first frame presented`.

Options: `[Graphics] ShaderWarmup = 1` (default). Set `0` to go back to
building on first use. `SNESRECOMP_SHADER_WARMUP=0|1` overrides the key.
This setting only changes presentation timing: it does not touch guest
state or pixel output. For measurement, `SNESRECOMP_SHADER_CACHE_BUST=1`
adds a `#define` unique to the process after `#version` in every host GLSL
source. A driver's persistent shader cache then misses, so compiles are
measured cold. NVIDIA on Windows ignores `__GL_SHADER_DISK_CACHE`.

Measured on an RTX 5070 (driver 621.24), Windows 11, hidden window,
`[Graphics] Shader = HQ4x.glslp` (3 passes). The machine was busy with a game
and other builds, so the table uses only uncontended pairs. A spike of 100 ms
or more anywhere in a run marks it as contended:

| Run | Warm-up off (old behaviour) | Warm-up on |
| --- | ---: | ---: |
| SMK attract demo, first Mode 7 frame (1,984), cold cache | 68.3 / 91.8 ms | 1.9 / 2.3 ms |
| same frame, warm driver cache (one quiet run before the change) | 184.2 ms | 2.0–2.9 ms |
| SMW renderer start-up (window → renderer ready), cold cache | 75–83 ms | 132–142 ms |
| SMW first frame presented | 0.73–0.86 ms | 0.71–1.30 ms |
| Warm-up cost itself, cold: build / HD build / draws | — | 63–66 / 50–58 / 6.5–7.3 ms |

The HD Mode 7 build (about 50 ms cold here, hundreds of ms on slower drivers)
moves from the first Mode 7 frame to start-up. The cost is moved, not added.
On this NVIDIA driver the preset was already compiled at start-up and its
first draw costs under 1 ms, so the preset part of the warm-up matters on
drivers that defer compilation (Mesa, the reported Steam Deck case). That is
not measured here.

### Opt-in controller polling thread

By default SDL updates joysticks inside `SDL_PollEvent`, on the main thread,
when the host drains events at the top of each frame. With
`[General] ControllerThread = 1` or `SNESRECOMP_CONTROLLER_THREAD=1`, the
host sets `SDL_HINT_AUTO_UPDATE_JOYSTICKS=0` before `SDL_Init`, and a thread
calls `SDL_UpdateJoysticks` at 500 Hz. SDL3 documents that function as safe
to call from any thread. `SDL_HINT_JOYSTICK_THREAD` is not a substitute: it
only moves Windows device-change and raw-input messages, and is already on
by default. Notes:

- **Input timing for the guest is unchanged.** SDL still posts the resulting
  controller events to its queue. The main loop drains them at the same
  fixed point of each frame, through the same `HandleDeviceEvent`, and the
  guest reads one input word per frame, assembled where it always was.
  Replays, run-ahead, rollback, netplay and RetroAchievements consume that
  word. Events can be accepted up to one poll period earlier than the next
  frame boundary. Which frame an event lands in already depends on USB and
  driver timing today. Check: a 3,000-frame scripted SMW run (dummy video and
  audio, a real Xbox 360 pad connected) produced byte-identical end-state
  dumps (WRAM, VRAM, CGRAM, OAM, SRAM, APU, DMA, registers, framebuffer) and
  an identical per-frame WRAM trace with the thread off and on.
- The two host features that read device state directly (title action
  bindings and the state-menu controller chord) go through `SeatPadRead`.
  With the thread on, they read a snapshot the poller publishes after each
  update (`pad_poller.h`, a triple buffer: neither side waits). The main
  loop latches it after each event drain, so every reader in a frame sees
  the same one, and the main thread never waits on SDL's joystick lock
  while an update is slow.
- Availability: SDL3 desktop builds only, and not on macOS (IOKit joystick
  input runs on the thread's own run loop). SDL2 builds and capture mode
  ignore the option and log that. On exit the host logs
  `controller thread: polls=… update_max_ms=… updates_over_4ms=…`, so a
  slow driver shows up in an ordinary log.

The stall was **not reproduced on this machine**. With an Xbox 360 pad
(XInput, not HIDAPI), a standalone SDL 3.4.10 probe drained events in at most
0.80 ms over 3 minutes at 60 Hz (p99.9 0.24 ms). In paced 3-minute SMW runs
with the pad connected, per-frame `events_ms` was p50 0.026 / p99 0.875 ms
with the thread off, and 0.017 / 0.296 ms with it on. The p99.9 and maximum
(17–37 ms) were the same either way, which is machine load, not the
controller. The option stays off by default until someone measures it on a
device that stalls, such as a Steam Deck. To measure: set
`SNESRECOMP_FRAME_TIMING` and compare `events_ms` with the thread off and on.

## Two-player scripted movement

The desktop `--script` driver accepts `p1:` and `p2:` prefixes on individual
buttons. Unprefixed buttons still address P1. For example:

```text
press right+p2:right 480
press right+p2:right+b+p2:b+y+p2:y 20
```

Both masks enter the normal packed `RtlRunFrame` controller word. A port
mentioned by a script remains logically connected during release/wait frames,
even with keyboard/gamepad sources disabled. This lets production builds run
headed controller tests without enabling the TCP debugger or writing gameplay
positions directly. P2 prefixes are a desktop-host extension; the original
unprefixed P1 script syntax remains compatible with existing oracle scripts.
