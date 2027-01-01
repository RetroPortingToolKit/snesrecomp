# Shared title host and content declarations

Titles keep identity data, game hook bodies and content codecs. `SnesGame.cmake`
owns the launcher, shared desktop host, dependency wiring and source identities.
A title declaring netplay gets internet transport and rollback; no private ICE
switch is needed. Unsupported run-ahead/frame blend declarations also apply to
hotkeys and environment configuration, while retaining the player's saved choice.
Custom completed surfaces opt into HD composition with `present_hd`; leaving it
zero preserves the existing custom-presenter behavior.

Existing Diagnostics mods consume `host_observation` notifications, gated by
`host_observation_enabled`. Session/end notifications retain crash metadata when
timing is off. The host records actual input, guest, raster, composition, backend
upload/swap, pacing and iteration boundaries. Unavailable backend-specific data
is reported as unavailable by the recorder. These observations do not drive the
simulation. `required_mod_packages` refuses partial catalog extractions before
the launcher, independent of feature enablement.

`build_game.py` uses original images and builds stock and declared native modules.
`--generate-only` prepares those modules for an existing Android Gradle project.
`build_android.py` stages the locked dependencies, without-MSU content and
platform notice. It adds the pinned platform Java sources to the Gradle app.
The native Android runner links `recomp::platform` against the app's SDL2
target and defaults to the optimized release profile. Initialize the engine
submodules before building.

Android native dependencies require CMake 3.24 or newer. Pass `--cmake`
with the executable path if the required version is outside PATH.

For a side-by-side device check, pass `--qa --abis arm64-v8a` to
`tools/build_android.py`. This keeps the Release configuration and adds
`.qa` to the app ID. Gradle signs with its test key in the build cache.
Keep this APK separate from player releases. Ordinary release signing
still uses `--signing`.

Existing activities can keep their own ROM import, controls and JNI callbacks.
For shared touch controls and the Android picker, use the core's
`org.retroporting.platform.PlatformActivity`. The default SNES shared library
is `main`. An app using static libc++ must override `getLibraries()` to
load just `SDL2` and `main`. Use the SNES controller's low twelve bits as
pad masks. The host combines touch with physical player-one input and
applies quick saves and loads on the gameplay thread. Android suspension
leaves the player's pause setting intact. See the
[platform integration guide](../external/shared-cores/recomp-platform-core/README.md)
for the manifest and layout fields.

`generated_content` declares a tracked codec entry, tracked source inputs, output
paths, content editions and hash-pinned original community inputs. The engine
runs it with source-built helpers and records every generated file's hash.
`package_game.py` stages only that receipt's files. Arbitrary build-tree payloads
remain refused. A licensed PCM declaration exempts only the MSU1 audio signature
at those recorded paths, never cartridge/image signatures or forbidden filenames.

`--package-only` reuses a release binary after checking its compiled title,
engine and UI identity, configuration and executable hash. This permits two
content editions without rebuilding. Existing macOS dynamic-library closure and
ad-hoc signing, and Linux `--appimage`, use shared packaging entries. Platform
packaging still runs on the corresponding platform.

Existing opt-in title fixtures use `SnesFixture.cmake` to link the real engine
host. No fixture is a shipping launcher or a release dependency.

Optional first-Play content uses `prepare_content` and a plain shared preparation
window, before `prepare_rom`. The callback must leave stock content playable and
report unavailable optional packs through the Mods provider. Shared
`exclusive_content_lock` serializes publication across processes.
Callbacks that set `content_preparation_reports_progress` start without a
window. Call `SnesHostContentPreparationWorkStarted` on the worker only when
generation or cleanup is needed. Source-built Python helpers use
`content_progress.report_preparation_work`; pass the host notification to
`RunContentHelper` to forward that signal. Cache validation emits no signal,
so cached starts create no progress window. Helpers without a progress callback
retain their existing behavior. The worker and publication lock have no
elapsed-time cutoff. Closing the window hides it; the work finishes before the
application exits.


`save_root` declares an application's battery/state base (the default derives
from `sram_path`). Replay and guest sessions create a protected context beneath
that app's scope; title-relative root changes stay within it. Guest battery
flushes and restores honor the host's read/write permissions.

Release scans inspect the full raw staged tree before AppImage compression,
including nested archives and frozen helpers. Run the scan with the helper's
build Python environment so its frozen payloads can be opened.
