# Building and packaging a title

The title owns `title.json`, its original-ROM identity, cfg/symbol files,
source hooks, version and artwork. The engine owns the build and packager.
Generated C and `funcs.h` stay in the build directory. The original ROM is
opened read-only; a copier header is removed in memory when present.

From a recursive title checkout, using its pinned engine:

```sh
python snesrecomp/tools/build_game.py --title . --rom /path/to/original.sfc \
  --build-dir /work/build/game-quick --cache /work/cache/snesrecomp
```

Use the same cache directory for every title. It holds compiler objects and
Cargo build/dependency data. CMake dependencies have build directories within
each title's build tree so simultaneous builds cannot reconfigure one another.
Pass an absolute
native CMake path through `--cmake` when several toolchains are installed.
Windows uses MinGW GCC/G++; CMake and Ninja must be on PATH. Windows build
and cache directories must be outside C:. The driver redirects temporary
files into the cache. Run substantial work through the host's shared build
queue when that host requires it; the driver does not create another queue.
Title-specific Python dependencies are pinned in `build-requirements.txt`.
The same command installs them into a locked environment within the shared
cache, without changing the machine's Python installation.
Variants use `--metadata variants/<name>/title.json` with the variant's
original ROM and a separate build directory. Metadata declares `cfg_dir`,
`executable` and optionally `generated_dir`; the same build and packager
commands handle them.

`quick` is the default engine profile, with `-O1` and Debug, for agent engineering.
Every human review and player build uses `release`, with `-O3` and Release. Debug histories
follow the actual configuration: on in Debug/development and qa-stop, off
in player Release builds. Functional counters, mods and input recording
remain available independently. Do not set engine profiles in a title.

For an optimized native QA selector, use `--profile release --purpose developer`.
Developer builds provide the shared review endpoint described in
[STANDARD_REVIEW.md](STANDARD_REVIEW.md). Player builds exclude it and diagnostic
listeners regardless of optimization level. Developer artifacts cannot be
packaged as player releases.

For the older gameplay TCP client, additionally use
`--define=-DSNESRECOMP_GAMEPLAY_CONTROL=ON`. This retains
the existing TCP input, RAM, current-build state, screenshot and runtime
pause/resume/quit commands. Forensic histories and their hot-path callbacks
remain disabled. The option does not bypass the normal launcher's Play action.

The native HLE path is the default. Every build links the counted fallback
interpreter. `--engine-path lle` selects the reference build;
`--engine-path qa-stop` deliberately stops on unsupported native operations.
Old execution-mode and force-floor environment overrides fail loudly rather
than silently changing which code a built program executes. Startup and
normal exit identify the selected path and report execution counters.

A title's CMake project includes `cmake/SnesGame.cmake` and calls:

```cmake
snesrecomp_add_game(MyGame TIER2 SOURCES ${GAME_SOURCES})
```

`GAME_SOURCES` contains the descriptor shim and game hooks. The entry owns
SDL, the desktop host, fibers, generated code, shared libraries, the launcher,
cover discovery, config seeds, ROM identity and Mods staging. Netplay is
linked only when the title declares it. Variant titles can supply METADATA,
GENERATED_DIR and CFG_DIR. Extra game definitions/includes/libraries are
data passed to the same call, not another platform pipeline.
Titles with a custom renderer declare `NATIVE_RENDERER` and
`REFERENCE_RENDERER` hook sources. The engine's named HLE/LLE path selects
between them; a title does not expose another independent renderer build
selection. `RENDERER_DEFINE` and `RENDERER_DEFINITION_SOURCES` supply any
compatibility macro consumed by those game hooks.
`IDENTITY_SOURCES` names the hook files needing the common build and snapshot
identity; titles do not duplicate revision and build-settings hashing.

One repository can build several executables from the same program, one
`snesrecomp_add_game` call (with its own METADATA) each, built with
`build_game.py --metadata <file>`. Four optional metadata fields serve that:

- `data_dir`: a folder name. Everything the executable writes beside itself
  (config.ini, keybinds.ini, rom.cfg, saves, its staged mod catalog and the
  catalog's state, logging.ini, session logs and run reports) lives in that
  subfolder instead, so the executables can share one folder without sharing
  any of it. Read-only installed assets stay beside the executable. When the
  folder cannot be made or written the game refuses to start and says so; it
  never falls back to the shared folder, also not with `--config`.
- `fixed_content`: the executable plays one patched game (a ROM hack) built
  IN MEMORY at boot from the verified original ROM and the player's patch;
  both files are the player's, nothing derived from the patch ships, and
  nothing patched is written. It pins the patch (`patch_size`,
  `patch_sha256`, `patch_types`, `patch_label` shown to the player) and the
  built image (`image_sha256`), and requires a `data_dir`. `patch_types` lists
  what the file dialog offers: `ips`, `bps`, the formats the engine applies
  (`runner/src/rom_patch.h`); both when it is absent. The launcher asks for
  the patch on Home, right below the ROM, and `--patch <path>` names it on the
  command line. Either way it is remembered like the ROM (`patch.cfg`,
  `rom.cfg`): a start that fails never replaces the remembered file. A
  missing, truncated or different patch is refused with the reason
  (`runner/src/fixed_content.h`). The title's `prepare_rom` then sees the
  built image.
- `builtin_mods`: the mod catalog (a folder like `mods`) of every built-in mod
  the executable's code implements, for a title whose own `mods` catalog offers
  fewer of them. A relative path inside the title (no `..`, not absolute);
  every version of a package in it counts. Built-in packages, features,
  options and choices the title does not offer do not exist for it: a manifest
  naming them that turns up in the mods folder (the other executable's
  package, say) adds nothing, which the log says once and the launcher says
  when such a package is installed.
  Mods the catalog does not name are somebody else's and install and run as
  anywhere, with any plugin of the program. Without the field every
  built-in a manifest names is offered.
- `base_title`: a derived title in its own repository, built from another
  title's checkout inside it (a submodule folder named here). Its metadata
  names the base's program, identity and cover through that folder
  (`"cfg_dir": "<base>/recomp"`, ...); its CMake project includes the engine,
  then the base with `add_subdirectory`, and adds its target with the hook
  sources the base exports. The base checkout's revision and changes are part
  of the build identity, generation inputs inside it are listed by it, and its
  shader presets and `logging.ini` serve the derived title when it has none.
  A repository before its first commit is identified by its files. Both
  executables are built, the base's own from its nested project, each seeded
  from its own project folder's `config.ini`, `rom.cfg` and mod catalog.
  Engine sources are compiled with the same per-file settings in each
  (`cmake/SnesSourceDefinitions.cmake`; engine CMake sets those only through
  `snesrecomp_source_definitions`, never as a bare source property).

Diagnostic target wiring uses `SNESRECOMP_DEBUG_RINGS`, a generator expression
that follows the actual configuration: Debug, cosim and qa-stop have histories;
player Release builds do not. Use it in target/source generator expressions,
never in a configure-time `if()`. `SNESRECOMP_ENABLE_TRACE` is only a deprecated
boolean for single-config compatibility (ON for Debug/cosim/qa-stop). It is OFF
for mixed multi-config projects unless cosim/qa-stop applies to every config.
Migrations must remove private trace defines, source lists and old per-history
switches; the shared entry supplies all of them. In older engine revisions the
legacy variable held an expression string and was always true in `if()`.
An explicit `SNESRECOMP_ENABLE_MODS=OFF` or `RECOMP_UI_ENABLE_MODS=OFF` request
is an error; Mods and the Mods page are required for every title.
Include `SnesGame.cmake` before `recomp_ui.cmake`; the shared entry initializes
the required Mods setting before the UI declares its generic OFF default.
Titles using only `snesrecomp_add_game` need no separate UI include. An old
cache created in the reverse order must explicitly enable the required Mods
setting when reconfigured; the engine will not silently override OFF.

Minimal `title.json`:

```json
{
  "executable": "MyGame",
  "name": "My Game",
  "players": 1,
  "identity": "rom_identity.txt",
  "mods": "mods/preloaded",
  "widescreen": true,
  "netplay": false,
  "cfg_dir": "recomp"
}
```

No string in the metadata may contain `;`, `$` or a control character: they
change meaning on the way through CMake and the build tool, so configuring
stops and names the field. `name` may not contain quotes or backslashes either.

`mods` may be `NONE`. Cover discovery tries `recomp/launcher/boxart.tga`,
`assets/cover.tga` and `cover.tga`; an explicit relative `cover` overrides it.
Widescreen is a supported capability, not a forced saved setting. The
descriptor's `widescreen_mod` hook supplies a `SnesWidescreenMod` declaration:
game settings/application callbacks, package/feature identity and optional
HUD anchoring. The engine presents Widescreen in Mods, with Fit to screen,
16:9, 21:9 and 32:9. Off returns the native picture. Fresh settings use
`SNES_WIDESCREEN_DEFAULTS`; updates preserve explicit player choices.

Packaging builds the optimized profile itself in a separate release tree:

Before and after compiling, it refuses uncommitted or untracked changes in the
title, engine or recomp-ui checkout, including dirty submodules. A reused tree
must name this engine and the title's actual recomp-ui submodule in its CMake
cache; a different source root is refused. Commit the source and use the
intended default-branch pins before preparing a release.

A derived title (`base_title`) pins its base title, and the base pins the
engine and recomp-ui. The same checks cover all of them: every checkout has
commits, is clean, is on its default history and is the revision its owner
pins. `tools/title_sources.py` decides which checkouts these are for every
build and packaging tool. A prebuilt Linux receipt of a derived title also
names the base's commit (`baseSource`).

```sh
python snesrecomp/tools/package_game.py --title . --rom /path/to/original.sfc \
  --build-dir /work/build/game-release --cache /work/cache/snesrecomp \
  --stage /work/stage/game-version --output /work/releases/game-version.zip
```

On Linux the output is a `.tar.gz`, containing the executable, its non-system
libraries and `Run.sh`. Graphics and audio drivers, the C and C++ runtimes,
FreeType, HarfBuzz and zlib stay on the player's system; `release/linux_runtime.py`
has the list. SDL3 is the engine's pinned release, built from source into
the executable even if the machine has another copy; the packager refuses one built
without X11, Wayland, PulseAudio, PipeWire, ALSA, HIDAPI or udev, so install their
development packages first. Windows packages the verified PE dependency closure;
`--runtime-dir` can name an explicit MinGW runtime directory. No toolchain or
emulator is packaged. New stages/archives use new paths; existing files are
never removed by the packager. A stage that it started and could not finish is
removed again.

A Linux release must start on glibc 2.35 (Ubuntu 22.04, SteamOS 3.5 and newer).
The packager refuses a program or library that needs newer symbol versions, so
build releases in the container, on Windows or Linux with Docker:

```sh
python snesrecomp/tools/linux_container.py --source . --work /big/linux \
  --settings snesrecomp/packaging/linux/settings.json --input original.sfc -- \
  python3 snesrecomp/tools/package_game.py --title . --rom /input/original.sfc \
  --build-dir /work/out/build --cache /work/out/cache --stage /work/out/stage \
  --output /work/out/Title-linux-v1.2.3-x86_64.tar.gz --jobs 8 --appimage
```

`packaging/linux/release.Dockerfile` has the compiler, Python, CMake, SDL and
the display and sound headers for any engine. `settings.json` adds the packages
and the Rust version that this engine needs. The image and the caches in
`--work` are reused by later builds.

To package for your own computer on any distribution, without Docker, add
`--purpose local` to `package_game.py`. It uses the libraries installed there
and is not for distribution.

The packager refuses quick, debug, LLE or mismatched-version output. It checks
the staged catalog against the declared source, rejects forbidden content,
checks the executable's version and local source/build paths, then reads the
archive back and compares every member's hash. It never publishes a release.
Dependency notices come from the engine, recomp-ui, ImGui and the dependency
source directories recorded by that build's CMake cache, under `licenses/`.
Linux release packaging also requires `dpkg-query` and the installed Debian-family
package notices for bundled runtime libraries. It includes their referenced
common-license texts and records package versions and hashes. Missing ownership
or notice data stops packaging before an archive is written.
Title-specific extra data is a `payload` array of objects with `source`
(`title` only), `path` and optional `destination`. Build-tree payloads are
refused. Files and directories must match tracked title files exactly, with
no ignored extras or symlinks. Paths are relative, with no parent traversal.
The built and packaged `mods/preloaded` trees must each match the tracked
title catalog exactly, including the file list and bytes; local `state.toml`
selections cannot ship. Extra `forbid` glob patterns and `forbid_magic`
(hex signature to description) are title data. Owner saves, ROM hints and
local mod selections are never standard release payload.
The selected metadata JSON must itself be tracked; ignored local variants
cannot define release policy.

Launcher assets and shaders are staged only from their committed UI/engine
sources and the declared title cover. Extra title art uses an `assets` array
with a title-source `path` and asset-relative `destination`. Each permitted
file must match the build's staged bytes. Other files under build/assets are
not copied, regardless of extension.

The shared startup logger retains closed session logs for seven days, skips
live processes and leaves replay histories alone. Windows command-line paths
are decoded from the Unicode command line to UTF-8. The replay reproduction
tool has a 600-second default `--timeout`; expiry returns 124 and retains its
log and reproduction metadata.

Generation prepares disassembly metadata with `--check`, using the committed
symbol facts and CFG overlay. A stale import fails before compilation. To
refresh facts deliberately, run the engine's `diz_annotations.py` with the
title root and original ROM, inspect and commit the resulting source changes,
then build. `--annotate-generated` writes comments only into generated C in
the build tree. Normal builds never refresh tracked `symbols/` files.

## Host extension hooks

`SnesDesktopHostGame.lobby_options` accepts the title's existing
`SnesHostLobbyOpts` policy declaration through a callback: match capabilities, approved cosmetic
mods, ruleset checks and ready policy. The shared host still initializes and
owns the lobby, launch result, session barrier and shutdown. A zero player
limit uses the descriptor's player count. The callback runs after the mod
catalog is initialized, so the title can resolve approved package digests.
This preserves title rules without
another launcher or lobby lifecycle in the title.

Sources listed in `IDENTITY_SOURCES` receive `SNESRECOMP_SOURCE_BUILD_ID` for
existing source-based peer checks. It includes game/engine revisions and
tracked edits, independent of the build host. `SNESRECOMP_GAME_BUILD_ID` and
`SNESRECOMP_SNAPSHOT_ID` retain their platform/configuration identity for local
snapshots; the source identifier alone does not qualify simulation compatibility.

The descriptor can attach title event/pause policy and an external completed
surface; SDL/OpenGL presentation, auxiliary windows and surface composition
remain in the engine. A title supplies view rectangles through `secondary_view`
and `SnesSurfaceView` data, not another window loop. `on_machine_ready` runs
after machine registration and mod activation. A visible title diagnostics mod
may request the common `coverage_bundle_enabled` capture hook.

`ConfigSetBindings` registers persistent title settings with the shared INI
parser/writer. The title supplies data, defaults and optional enum codecs.
`SnesSettingsMod` supplies common Mods-page feature/option routing, including
player-supplied resource pickers; a title supplies resource validation.

Diagnostic builds retain up to 120 completed pictures, bounded to 128 MiB,
for PresentationDebug (Ctrl+F5), PresentationStepForward (Ctrl+F6) and
PresentationStepBack (Ctrl+F7). These controls freeze pictures and do not
rewind the simulation. They are unavailable during netplay and compile to
no-ops in player builds. Save states and rewind are separate controls.

Every title has the same state keys: F1-F4 load slots 1-4, Shift+F1-F4 save
them, F7 opens the save-state panel and F8 opens rewind. Slots 5 and up have no
hotkeys, on the keyboard or a pad; the panel loads and saves every slot. States in
slots 14 to 20, saved with keys a player once added by hand, are listed too. F5, F6
and F9-F12 have no default; leave F12 free, Steam takes its screenshots with it.
Players can rebind these keys in the `[KeyMap]` section of `config.ini`.

An older file is read like this: entries after the fourth on its `Load` and
`Save` lines are ignored, with one log line. A panel or rewind key that an earlier
version shipped (F11, F12, and the title's own `old_rewind_key`) becomes F7 or F8,
once; the host then writes `KeyMapVersion = 2`, and any key set after that stays.
Every other key in the file is the player's and stays.

Declared `content_helpers` entries in `title.json` name a Python content extractor
(`name`, `entry`, optional `exclude` and `notices` arrays). The shared build freezes
it with the build environment's PyInstaller; the shared packager verifies its
source digest, binary hash and redistribution notices before staging it. Players
need no Python installation. Extractors consume the original player-selected
image at runtime; this declaration never admits arbitrary build-tree payloads.
Only extractor sources and the helper declaration trigger rebuilding the helper.
A frozen helper contains its Python, so a package accepts only the interpreter
reviewed for the platform (`pythons` in
`tools/release/licenses/content-helpers/SOURCES.json`), and the packager checks
this before it builds. On Windows it uses an installed copy of that exact version
whichever Python started it; `SNESRECOMP_HELPER_PYTHON` can name its `python.exe`.
On Linux it downloads the pinned build into the cache. Linux helpers load
`libz.so.1`, `libgcc_s.so.1` and `libstdc++.so.6` from the player's system.

A title with native foreign character controllers declares `foreign_controllers: true`
to use the engine's registry, trace and serialization in `foreign_controller.h`.
Controller bodies and their game interactions remain in the title.

The desktop descriptor may prepare an in-memory cartridge (`prepare_rom`) after
observing the original image, then select its matching game hook table. It may
bind its existing content/music preferences with `configure_launcher_settings`,
and declare a simulation profile through `configure_netplay` after the shared
launch decoder runs. These hooks own title data and rules; the host owns file
resolution, transport, frame admission and application lifecycle. Lobby options
may adjust the common host hooks before initialization. An `hd_frame` also applies
to a custom `present_frame` surface when their dimensions match; the shared
presenter retains foregrounds and OSD without another title-owned GL pipeline.

`native_modules` declares additional namespaced programs: `id`, C `prefix`,
`cfg_dir`, optional availability `define`, root-scan flags and SHA-256-pinned
`image_overlays`. The engine generates them from the original input into
`build/native-modules/<id>` and links their descriptors. `native_helpers` names
title-owned CMake content-codec targets; the shared build records their hashes
and the packager stages their verified outputs. A Python `content_helpers`
entry may declare committed `data` files with `source: title|engine`, `path`
and relative `destination`. Undeclared build output remains forbidden.

An alternate metadata file uses the same entry with `--metadata <file>` and
a separate build directory. A recipe may set `generation_cfg_dir =
"{out_dir}.cfg"` to assemble its CFG beside generated output. Hooks receive
that resolved directory; source inputs stay clean. Runtime patches use
`snesrecomp_target_content_packs`, never a private IPS/BPS implementation.

`launcher_closed` drains title content workers before launcher settings expire.
`render_hd_surface` composes title camera layouts with the engine sampler;
context, filtering, OSD and swap remain shared. `hd_presented` reports actual
GPU engagement. A custom compositor that has no speculative/blended surfaces
declares `run_ahead_unsupported` or `frame_blend_unsupported`; the host hides
those controls and applies the capability without overwriting saved choices.
Foreign-controller trace storage follows `SNESRECOMP_DEBUG_RINGS` and is absent
from release player builds.

### Plain ExHiROM cartridges

Use a linear image in cartridge order. For modes $25 and $35 the extended
header and the reset vector are in the second ROM chip at file offsets
$40FFC0 and $40FFFC, respectively, after removing any copier prefix.
System banks $00–$3F and full banks $40–$7D select this chip. System
banks $80–$BF and full banks $C0–$FF select the first chip. System
banks expose ROM from $8000 and banks $7E–$7F remain WRAM.

The mode byte identifies the ROM layout. Two boards with that layout
decode different SRAM windows. When SRAM is populated, the default board
maps $6000–$7FFF in banks $20–$3F and $A0–$BF. A title adapter for a
verified SHVC-LJ3M-01 PCB can set the following field in its existing
initialize callback, after cartridge loading and before reset.

```c
g_snes->cart->exhiromBoard = EXHIROM_BOARD_LJ3M_01;
```

This PCB decodes $6000–$7FFF in banks $80–$BF. Loading another cartridge
restores the default. Cartridge types $00–$02 are covered by this plain
mapper. Boards with a Sharp RTC need an additional peripheral.

## Starting a native title

With `snesrecomp` and `recomp-ui` pinned in the title root, create its
`title.json`, `VERSION`, identity, configuration and `src/hooks.c`.
Run the following once from the title root to install the CMake entry.
It refuses to replace an existing project. Adjust the source list and
engine options for the title, then use the build command above.

```sh
python snesrecomp/external/shared-cores/recomp-platform-core/recomp_project.py . --template snesrecomp/templates/title/CMakeLists.txt.in
```

Derived titles keep their existing base checkout and metadata overrides.
