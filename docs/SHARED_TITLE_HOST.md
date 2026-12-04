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
`build_android.py` owns hash-pinned dependency staging and without-MSU content
staging; titles supply the dependency lock and Gradle/JNI data. No new Android
port or dependency version is introduced by this entry.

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
