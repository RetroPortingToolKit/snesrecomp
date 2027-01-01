# SNESRecomp mod packages and trusted plugins

For a hands-on guide to making mods with ordinary tools, start with
[`MOD_AUTHORING.md`](MOD_AUTHORING.md).

SNES mod support is an explicit per-game build feature:

```cmake
set(SNESRECOMP_ENABLE_MODS ON CACHE BOOL "" FORCE)
include(${SNESRECOMP_ROOT}/runner/runner.cmake)
```

The framework default is `OFF`; every project the scaffolder produces sets it
`ON` (`tools/new_project`), ships an empty `mods/preloaded` catalog, and wires
the runtime in `src/main.c` -- a title cannot exchange mods with a netplay peer
without it, so it is not left to be remembered. An enabled build also enables
recomp-ui's Mods surface, but that surface remains hidden until the game
initializes the runtime and supplies its provider.

## Product and trust model

The design follows psxrecomp's package/feature split:

- A **package** is an installation, update, provenance, and trust boundary.
- A **feature** is independently enabled and may have boolean, choice, or
  bounded-integer options.
- A **trusted plugin** is game-owned native behavior already statically linked
  into the executable and registered under a stable ID.

`.snesmod` archives are ZIP files with a root `manifest.toml`. Archives contain
data only. They cannot provide native code, symbols, DLLs, or library paths.
The loader accepts stored and DEFLATE entries, verifies CRCs, rejects encrypted
or unsafe paths, caps archives at 4096 files and 256 MiB expanded, stages
extraction, validates the manifest, and publishes a version atomically.

## Package layout

The runtime is initialized with a root directory beside the executable, and
everything else hangs off that root:

```text
<exe-dir>/mods/preloaded/          <- the root a scaffolded title passes to
  state.toml                          snes_mod_runtime_initialize_c()
  packages/
    example.display/
      1.0.0/
        manifest.toml
```

`state.toml` is USER state (which features are on, with which options), written
at run time. `packages/` is BUILD output.

**A title never spells that destination.** It declares where its own packages
come from and the framework stages them:

```cmake
snesrecomp_target_mod_catalog(<target> ${CMAKE_SOURCE_DIR}/mods/preloaded)
```

`runner.cmake` owns the layout, so changing it later touches one file instead
of every port, and two guards make "the title forgot" impossible: a project
with packages that never declares them fails to CONFIGURE, and a declared
package that does not arrive fails the BUILD. Pass `NONE` instead of a
directory to state, explicitly, that a title ships no catalog. Built-in
features should default to disabled.

Older titles predate this: they hand-wrote a `copy_directory` into
`<exe-dir>/mods` and initialize the runtime from `mods` rather than
`mods/preloaded`. That layout still works — the root is whatever the title
passes — but it is per-title, which is exactly what the function above exists
to end. Moving one is two lines: the CMake call, and the root string in
`main.c`.

## Manifest format 1

```toml
format_version = 1
id = "example.display"
version = "1.0.0"
name = "Example Display Enhancements"
author = "Example Author"
description = "Game-specific presentation features."
license = "MIT"
resolver = "declarative"
save_compatibility = "shared"

[[target]]
game_id = "example-game-us"
rom_sha256 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

[[feature]]
id = "widescreen"
name = "Widescreen (16:9)"
description = "Enables the game's surveyed widescreen implementation."
group = "Display"
default_enabled = false

[[plugin]]
feature = "widescreen"
id = "example.widescreen"
```

A feature that only works on top of another declares it with `requires`, a
comma-separated list of `package-id/feature-id`:

```toml
[[feature]]
id = "learner"
name = "Learner Mode"
requires = "example.coop/coop"
```

Enabling the feature enables everything it requires (transitively, each one
settling its own plugin rivals). Turning a requirement off, or deselecting it
because a rival claimed the same plugin, turns its dependents off too. The
launcher appends "Requires <name>." to the feature's description. A
requirement that is not installed, or a saved state that holds a dependent
without its requirement, is a validation error, so the plan is refused rather
than run partly.

Options use the same feature-oriented concepts exposed by recomp-ui:

```toml
[[option]]
feature = "example-feature"
id = "mode"
label = "Mode"
type = "choice"
default = "stock"

[[option.choice]]
value = "stock"
label = "Stock"

[[option.choice]]
value = "enhanced"
label = "Enhanced"
```

Supported option types are `boolean`, `choice`, and bounded `integer`. The
initial SNES runtime exposes options and persists them for plugins that add
typed query services later; the first MMX integrations need only activation.

## Trusted host PCM overlays

Trusted static plugins may register bounded copied signed-16 PCM (16 MiB total)
with `snes_mod_audio_register_pcm_s16`, then start overlap-safe one-shots with
`snes_mod_audio_play`. Clips declare mono/stereo layout and source rate; the
runner resamples them deterministically onto the actual output-device rate and
mixes with integer gain (0-200%) and stereo saturation. Unregistering a clip
stops its voices; reset and successful save-state loads stop every voice while
keeping registrations available for the active trusted plugin plan.

The mixer has no SDL device or callback of its own. In `RtlRenderAudio` it runs
immediately after the S-DSP output has been delivered at the device rate by
recomp-audio-core and MSU-1 has been mixed over it. This preserves the normal
device clock. With no registered or playing clips the mix call is a no-op and
native/MSU output is unchanged.

## Plugin registration

Game code registers trusted behavior before `main()`:

```c
#include "mod_runtime.h"

static void enable_widescreen(void) {
  GameDisplay_SetWidescreenEnabled(true);
}

static void reset_display_mods(void) {
  GameDisplay_SetWidescreenEnabled(false);
}

SNES_MOD_CONSTRUCTOR(register_display_mods) {
  snes_mod_register_reset_callback(reset_display_mods);
  snes_mod_register_activation_plugin(
      "example.widescreen", enable_widescreen);
}
```

On Play, the runtime verifies the selected stock ROM, resolves all enabled
features, rejects missing or multiply claimed plugin IDs, persists state, runs
each registered reset callback, then activates the resolved plugins. Reset
callbacks make the package state authoritative over old config files: disabling
widescreen restores native 4:3 on the next launch even if a legacy config once
stored `Widescreen = 1`.

An optional `experimental = true` in a `[[feature]]` marks it with the
launcher's Experimental channel badge. Omitted or false remains Stable;
this metadata does not change activation, defaults or network identity.

A feature may declare `distinct_options = "first-position,second-position"`
to require distinct values for two or more of its choice options. The IDs must
refer to choice options in that same feature. Enabled features with duplicate
assignments show a diagnostic using the option labels and cannot commit a plan
until corrected. Disabled features do not block Play. This supports exclusive
control positions and similar assignments without a separate settings system.

Features that claim the same plugin ID are alternatives. Enabling one, by
feature or by package, deselects every other enabled feature claiming any of
its plugins, so a package can declare mutual exclusion by also claiming its
rival's plugin. A saved state that still has two claimants enabled is reported
as a conflict on Play. `tests/mod_resources/exclusive_plugin_test.cpp` covers
this through the real launcher provider.

Trusted runtime mods support guest-RAM writes, guarded writes to the loaded
game image/cartridge, hooks and content overlays/imports. Keep the original
on-disk image read-only and use it as the recompilation input; loaded-image
writes are a separate runtime contract. Preserve target identity, expected-byte
guards, conflict checking, plan fingerprints and transactional rollback.
Those checks validate operations and must never become a blanket prohibition
on guest-RAM or in-memory image writes. Package order is not an implicit patch
priority, and runtime capabilities do not authorize arbitrary downloaded code.

An executable normally offers every built-in mod whose manifest it finds. A
title that offers only some of them names the full catalog in `title.json`
(`builtin_mods`, [TITLE_BUILD.md](TITLE_BUILD.md)); the rest are then absent
for it, whatever is in its mods folder. This concerns the program's own
(package, feature) pairs only, in every version its catalog holds. Other
packages are never filtered, also when a feature of theirs uses the plugin of
a built-in the title leaves out: the plugin is in the program, and its own
guards decide on the loaded image. A feature whose guards do not hold there is
off with a reason; the plan, the other features and Play are not affected.
What was left out of a package is logged once per package and version
(`mods: <package> <version>: this game does not offer ...`), and installing
such a package says so in the launcher. `snes_mod_runtime_builtin_offered_c`
tells support code whether a built-in feature exists for this title.

## Temporary session selections

`snes_mod_runtime_begin_temporary_c()` snapshots the current feature choices
and package versions once. A lobby may then enable required features or adopt
the host's canonical configuration and commit it normally. Commits persist the
offline choices while the temporary selection is active. Resource picker
paths (including shared source ROM paths) remain local durable preferences.
`snes_mod_runtime_end_temporary_c()` restores offline choices, clears the
committed plan/cosmetic grants, and revalidates. Call it when leaving the
netplay flow without launching. No paths enter the network's effective set.

The desktop host exposes `configure_launcher`, `prepare_netplay` and
`netplay_ready` title hooks to stage a session policy, reject an invalid plan
before commit, and reject required plugins that failed to activate. A failed
network start never silently falls back to offline play. Netplay cold boots
without local SRAM/autosaves and blocks state-changing emulator shortcuts;
the synchronized game's own pause controls remain available.

## Visual Remix packages (`snesrecomp.visual_remix`)

Visual Remix is an optional, compile-time presentation feature driven solely by
data-only `.snesmod` packages claiming the trusted presentation plugin
`snesrecomp.visual_remix`. There is no runtime native library loading, no
plugin search path, and no environment-variable discovery. When no remix
package is enabled, no startup probe runs, no PPU tap surface is bound, and
zero Mods-tab notices or log lines are emitted.

### Package layout and `remix.json`

```text
packages/
  example.visual-remix/
    1.0.0/
      manifest.toml
      remix.json
      models/hero.vox      (optional)
      textures/tile.rmdn   (optional)
```

- `manifest.toml` declares `presentation_only = true` on the feature and binds
  `[[plugin]]` to `id = "snesrecomp.visual_remix"`.
- `remix.json` must sit at the package version root as a complete JSON object
  with integer `schema_version = 1` and a non-empty `game_id` matching the
  running game's verified identity.
- Optional `.vox` and `.rmdn` data files must live inside the package version
  root as regular files (no symlinks, junctions, absolute paths, or `..`
  traversal). See `recomp-remix-api`'s `docs/REMIX_PACKAGE_FORMAT.md` for the
  full key schema.
- Packages fail closed: unknown `schema_version`, malformed JSON, unsafe paths,
  or a mismatched `game_id` disable Visual Remix for that launch while leaving
  the game running unchanged.

### Netplay presentation-only admissibility

Ordinary `presentation_only = true` packages must contain only `manifest.toml`.
Because a Visual Remix package ships presentation data files read exclusively
by the compiled-in remix core, a package may keep its `presentation_only` claim
when all of the following hold:

- Every feature in the package declares `presentation_only = true` and names
  only plugins the executable registered as data-only presentation plugins
  with `snes_mod_register_data_presentation_plugin` (or no plugins), with at
  least one feature claiming such a plugin. `snesrecomp.visual_remix` is the
  one registered this way today; the rule reads the registration, not the name.
- The manifest declares zero `[[patch]]`, `[[variant]]`, and `[[resource]]`
  entries.
- Every entry under the package version root is a regular file or directory
  with zero symlinks, and the only regular files are root `manifest.toml`, root
  `remix.json`, and `*.vox` or `*.rmdn` files.

Adding any other file (such as `.lua`, `.toml`, or `.bin`) or claiming any
other plugin refuses the claim and treats the feature as simulation-affecting.
Admissibility still requires the session cosmetic allowlist grant before a
match exempts the feature.

### Mods-tab and stderr notices

Notices appear only when an enabled package claims `snesrecomp.visual_remix`.
They are non-blocking: Play still succeeds and the game renders stock frames.

- **Public stub build (no remix core compiled in):**
  - Mods tab: `Visual Remix is not supported in this build (remix core not compiled in).`
  - stderr: `[snes_remix] Visual Remix is not supported in this build (remix core not compiled in). Running normally.`
- **Unsupported platform or unavailable GPU backend:**
  - Mods tab: the backend probe notice (for example, `Visual Remix is not supported on this platform yet.`)
  - stderr: `[snes_remix] <notice> Running normally.`
- **Missing, malformed, or mismatched `remix.json` (checked before Play):**
  - Mods tab:
    - `Missing remix.json in Visual Remix package.`
    - `Malformed remix.json in Visual Remix package.`
    - `Unsupported remix.json schema_version (expected 1).`
    - `remix.json game_id does not match this game.`
  - stderr (on activation failure): `[snes_remix] package disabled: <reason>`
- **GPU device lost while playing:**
  - Mods tab, as soon as it happens: `Visual Remix disabled after GPU device loss.`
  - stderr: `[snes_remix] Visual Remix disabled after GPU device loss. Running normally.`

## Deprecated patched-ROM recompilation path

Do not recompile ROM hacks or use the legacy `[[patch]]` plus recompiled
content-variant path for new mods. Reimplement the hack's intended behavior
and data through a `.snesmod` against the supported stock ROM. See
[the authoring guide](MOD_AUTHORING.md#reimplement-an-existing-rom-hack).

The engine retains legacy manifest parsing for compatibility and reports a
deprecation warning when a package declares `[[patch]]`. This is not an
authoring recommendation. The remaining program-module and selector internals
are described in [Content Variants](CONTENT_VARIANTS.md) for maintainers.
Title-specific ingestion/import engines, including Super Mario World's and
F-Zero Forever's, are separate work and are not deprecated by this notice.
