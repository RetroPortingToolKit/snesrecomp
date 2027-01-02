# Visual Remix Integration (`recomp-remix-api`)

`snesrecomp` supports optional visual remix packages through the compile-time
public C11 interface in `external/shared-cores/recomp-remix-api`
(`recomp_remix_api.h`).

## Architecture and Trust Model

- **No runtime native code loading:** `snesrecomp` never calls `dlopen` or
  `LoadLibrary`, defines no plugin search paths, and reads no environment
  variables to load or enable native libraries.
- **Public stub by default:** Every public clone, fork build, and CI check
  compiles the zero-overhead stub (`recomp-remix-api::stub`) with no private
  repository required. The private core repository is never listed in
  `.gitmodules`.
- **Optional static private core:** Official builds that include the private
  core check it out to a git-ignored path (such as
  `external/private/recomp-remix-core`) and configure CMake with
  `-DRECOMP_REMIX_CORE_DIR=<path>`. The build version text reports when the
  core is compiled in (for example, `<version>+remix-core-1.0.0`); builds
  compiled with the stub keep the base version string unchanged.
- **Data-only `.snesmod` activation:** Visual remix stays completely off unless
  a `.snesmod` package targeting the verified stock ROM is installed and
  enabled in the Mods tab, claiming the trusted presentation-only plugin ID
  `snesrecomp.visual_remix`. There is no separate `config.ini` key and no
  startup file probing.
- **Zero impact when no package is enabled:** With no remix package installed
  or enabled, no notice is shown in the Mods tab, no remix log line is emitted,
  no extra `config.ini` entry is written, and presented frames match `main`
  bit-for-bit whether the stub or the private core is compiled in.

## Presentation-Only Read-Only Contract

The public `recomp_remix_api.h` interface passes read-only frame and scene
inputs (`RrmxLayer2D`, `RrmxSprite2D`, completed ARGB8888 frames) and receives
composited presentation frames clamped to `16384` pixels on each axis.
Player builds expose no RAM pointers, RAM reads/writes, checkpoints, pause
control, Lua scripting, sockets, HTTP clients, keyboard/mouse events, or
clipboard access.

The one exception is `--inspect`, for the program that started the game: see
`docs/INSPECT.md`.

## Platform Support and Swappable GPU Backends

- Existing OpenGL 3.1 and SDL presenters remain the default and behave
  identically whether or not a remix GPU backend is compiled in.
- On platforms without an enabled real-time GPU backend (currently Windows and
  Linux until a portable GPU backend meets the `< 8 ms/frame` target at 4x on
  a real game), enabling a remix package surfaces a non-blocking
  `"Visual Remix is not supported on this platform yet."` notice in the Mods
  tab and logs one line, while the game runs normally. With no remix package
  enabled, no notice and no log line appear.

## PPU Layer Tap, Sprite Hashing, and Lifetimes

- **Read-only PPU tap:** `snes_remix.c` binds all five planes (`BG1..BG4`,
  `OBJ`) with explicit row count (`240`) only while an active remix package is
  running. It never clears or mutates title-owned `overlayRenderBuffer` or
  `overlayCaptures`.
- **Run-ahead alignment:** OAM sprites and BG scroll registers are captured
  inside `CaptureSimulationFrame()` immediately after scanout and before
  `snes_runahead_run_frame()` rewinds the machine.
- **Hi-res (512-wide) alignment:** On 512-wide hi-res frames, 256-wide tapped
  layers and OAM sprites are doubled horizontally (2x) rather than centered.
- **Pixel-only `hash64`:** `RrmxSprite2D.hash64` hashes sprite dimensions
  `(w, h)` and unflipped pixel color indices only (no VRAM tile slot or CGRAM
  palette index). Identical art in two VRAM slots or palettes shares the same
  `hash64`. Rectangular sprites (`16x32`, `32x64`) apply the PPU's per-half
  vertical flip rule.
- **Buffer lifetimes:** Pointers passed to `rrmx_api_submit_layers_2d()` and
  `rrmx_api_submit_sprites_2d()` are borrowed only for the duration of the
  call. On shutdown, `snes_remix_shutdown()` calls `rrmx_api_destroy()` before
  freeing host-owned tap and sprite buffers.
- **OpenGL presentation:** When remix produces an HD frame, `host_main.c`
  composites OSD onto that frame and bypasses Mode 7 HD replacement for that
  frame so the remix output and OSD are presented cleanly.

## Versioning

- `recomp_remix_api.h` defines `RECOMP_REMIX_API_VERSION` (checked at compile
  time via `_Static_assert` by cores so mismatches fail the build).
- Packages require `"schema_version": 1` in `remix.json` and fail closed with
  a clear diagnostic on unknown versions, malformed JSON, mismatched `game_id`,
  or paths escaping `snes_mod_runtime_package_root_c()`.
- Core tags `core-vX.Y.*` match API tags `api-vX.Y.*` (see
  `external/shared-cores/recomp-remix-api/docs/VERSIONING.md`).
