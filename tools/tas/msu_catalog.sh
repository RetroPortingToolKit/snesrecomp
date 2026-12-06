#!/usr/bin/env bash
# Make a local mod catalog that turns an MSU-1 pack on for a headless run.
#
#   msu_catalog.sh CWD GAME_ID ROM_SHA256 MSU_FILE
#
# The runner clears SNESRECOMP_MSU1 when its mod runtime is up (snesrecomp mod_runtime.cpp,
# apply_committed_resource_environment) and sets it from the selected "snes.msu1.pack" resource instead, so the
# environment variable alone does nothing. With --config FILE the catalog root is ./mods/preloaded relative to the
# working directory: run the build with CWD as its working directory (segments.sh --ppu already passes --config) and
# it plays MSU_FILE's tracks (<base>-N.pcm beside the .msu). GAME_ID and ROM_SHA256 are the build's
# SNESRECOMP_ROM_GAME_ID / SNESRECOMP_ROM_EXPECTED_SHA256 (snesrecomp_rom_identity.h in its project directory).
set -euo pipefail
[ $# -eq 4 ] || { sed -n 2,12p "$0" >&2; exit 2; }
cwd=$1 id=$2 sha=$3 msu=$(realpath -s "$4")
root=$cwd/mods/preloaded
mkdir -p "$root/packages/local.msu1/1.0.0"
cat > "$root/packages/local.msu1/1.0.0/manifest.toml" <<EOF
format_version = 1
id = "local.msu1"
version = "1.0.0"
name = "MSU-1 pack (local test)"
resolver = "declarative"
[[target]]
game_id = "$id"
rom_sha256 = "$sha"
[[feature]]
id = "music"
name = "Music"
default_enabled = true
[[resource]]
feature = "music"
id = "pack"
label = "MSU-1 pack"
required = true
format = "file-or-directory"
identity = "snes.msu1.pack"
file_patterns = "*.msu,*.MSU"
file_description = "MSU-1 pack"
EOF
cat > "$root/state.toml" <<EOF
format_version = 1

[[package]]
id = "local.msu1"
version = "1.0.0"

[[feature]]
package_id = "local.msu1"
id = "music"
enabled = true

[[resource]]
package_id = "local.msu1"
feature_id = "music"
id = "pack"
path = "$msu"
EOF
echo "catalog in $root; run the build with working directory $cwd and --config FILE"
