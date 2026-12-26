#!/usr/bin/env bash
# Build any SNES ROM as a native SNESRecomp project: scaffold the project, seed its compile list from the ROM,
# generate the C, screen the generated routines, build. The ROM can come from a base ROM plus a BPS/IPS patch.
#
#   tools/build_rom/build_rom.sh --rom GAME.sfc [--name NAME] [--work DIR]
#   tools/build_rom/build_rom.sh --rom BASE.sfc --patch CHANGES.bps|CHANGES.ips [--name NAME] [--work DIR]
#              [--interpreted]   (compile nothing: the interpreter-only reference build, for tests)
#              [--no-build]      (stop after generating the C)
#              [--framework DIR] (build with this snesrecomp checkout at its committed HEAD instead of the one this
#                                 script is in: the scaffold templates, the generator and the project's framework
#                                 copy all come from it. Default: this checkout.)
#              [--rebuild]       (with --work DIR of an earlier build and --framework DIR: keep the work dir, check
#                                 out the new framework commit in its project, regenerate the C only if the recompiler
#                                 or its inputs changed, and rebuild incrementally. Same result as a fresh build at that
#                                 commit; refuses when the scaffold templates changed. No --rom/--patch needed.)
#              [--coverage FILE] (also seed from a coverage capture of an interpreter run, tools/compile_list/dyn_seed.py;
#                                 repeatable)
#              [--entries FILE] [--dispatch-ptr ADDR] [--dispatch-ptr-long ADDR] [--no-reset-sim]
#                                (passed to tools/compile_list/static_seed.py: extra descent starts and dispatch helpers
#                                 for a ROM whose code the vectors do not reach, see its --help)
#
# Steps: apply the patch (BPS or IPS) if one is given; drop a copier header and read the cartridge mapping (LoROM,
# HiROM, ExHiROM, S-DD1, SA-1) -> scaffold a project with tools/new_project/setup_project.sh -> seed the compile list
# (tools/compile_list/static_seed.py, then dyn_seed.py per --coverage) -> generate C -> keep routines with
# data-dependent control flow interpreted (tools/compile_list/stack_idioms.py) -> build.
# Everything it creates goes under --work (default ./work-NAME), which is not meant to be committed.
#
# Needs: git, python3 (3.11+), clang, cmake, ninja, SDL3 development files, Rust (cargo). ccache is used for the build
# when installed (NO_CCACHE=1 turns it off; the cache is shared between work dirs).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TOOLS="$ROOT/tools"
ROM= PATCH= NAME= WORK= FRAMEWORK="$ROOT" BUILD=1 INTERPRETED=0 REBUILD=0 COVERAGE=() SEED=()
while [ $# -gt 0 ]; do
    case "$1" in
        --rom) ROM=$2; shift 2;;
        --patch) PATCH=$2; shift 2;;
        --name) NAME=$2; shift 2;;
        --work) WORK=$2; shift 2;;
        --framework) FRAMEWORK=$(realpath "$2"); shift 2;;
        --no-build) BUILD=0; shift;;
        --interpreted) INTERPRETED=1; shift;;
        --rebuild) REBUILD=1; shift;;
        --coverage) COVERAGE+=("$(realpath "$2")"); shift 2;;
        --entries) SEED+=(--entries "$(realpath "$2")"); shift 2;;
        --dispatch-ptr|--dispatch-ptr-long) SEED+=("$1" "$2"); shift 2;;
        --no-reset-sim) SEED+=(--no-reset-sim); shift;;
        -h|--help) sed -n '2,/^set -euo/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 0;;
        *) echo "unknown argument: $1 (see --help)" >&2; exit 2;;
    esac
done
[ -n "$ROM" ] || [ "$REBUILD" = 1 ] || { echo "usage: $0 --rom ROM [--patch PATCH] [--name NAME] [--work DIR] (see --help)" >&2; exit 2; }
for t in git python3 clang cmake ninja cargo; do command -v "$t" >/dev/null || { echo "missing tool: $t" >&2; exit 1; }; done
python3 -c 'import sys; sys.exit(sys.version_info < (3, 11))' || { echo "python3 3.11+ needed" >&2; exit 1; }
[ -z "$ROM" ] || ROM=$(realpath "$ROM"); [ -z "$PATCH" ] || PATCH=$(realpath "$PATCH")
if [ -z "$NAME" ] && [ -n "$ROM" ]; then
    NAME=$(basename "${PATCH:-$ROM}" | sed -E 's/\.(bps|ips|sfc|smc)$//I; s/[^A-Za-z0-9]+/-/g; s/-+$//' | tr 'A-Z' 'a-z')
fi
[ -n "$WORK" ] || WORK="./work-${NAME:-rom}"
mkdir -p "$WORK"; WORK=$(realpath "$WORK")

# The scaffold and the project take the framework checkout's committed HEAD: uncommitted changes would be silently left out.
[ -e "$FRAMEWORK/.git" ] || { echo "--framework: not a git checkout: $FRAMEWORK" >&2; exit 2; }
[ -z "$(git -C "$FRAMEWORK" status --porcelain --untracked-files=no)" ] ||
    { echo "--framework: commit or stash the changes in $FRAMEWORK first" >&2; exit 2; }

# ccache (when installed) for the project build: C/C++ launcher; CCACHE_BASEDIR makes the object keys independent of
# which work dir the project sits in, so identical sources hit across work dirs. NO_CCACHE=1 turns it off.
CMAKE_CC=(-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++)
if [ -z "${NO_CCACHE:-}" ] && command -v ccache >/dev/null; then
    # "cmake -E env", not "env": the MSYS env program mangles the backslashes of a Windows compile command.
    BASE=$WORK; command -v cygpath >/dev/null && BASE=$(cygpath -m "$WORK")
    CMAKE_CC+=("-DCMAKE_C_COMPILER_LAUNCHER=cmake;-E;env;CCACHE_BASEDIR=$BASE;ccache" "-DCMAKE_CXX_COMPILER_LAUNCHER=cmake;-E;env;CCACHE_BASEDIR=$BASE;ccache")
fi

# Routines whose control flow depends on run-time data (return-address rewrites, computed jumps off the stack, jumps into
# code built in RAM) cannot run compiled: find them in what was generated, keep them interpreted and regenerate, until
# none is left compiled.
screen_and_regen() {  # PROJECT ROM
    local pass out
    for pass in 1 2 3; do
        echo "== Checking for data-dependent control flow (pass $pass) =="
        out=$(python3 -I "$TOOLS/compile_list/stack_idioms.py" "$1" "$2" --apply); tail -2 <<<"$out"
        grep -q '^0 routine(s) set to interpreted' <<<"$out" && break
        (cd "$1" && bash tools/regen.sh --rom "$2")
    done
}

if [ "$REBUILD" = 1 ]; then
    [ -d "$WORK/projects" ] || { echo "--rebuild: $WORK is not a build_rom.sh work dir" >&2; exit 2; }
    set -- "$WORK"/projects/*/; [ $# = 1 ] || { echo "--rebuild: expected one project in $WORK/projects" >&2; exit 2; }
    P=${1%/}; PROJECT=$(basename "$P")
    OUT_ROM=$(ls "$WORK"/*.sfc | head -1)
    [ -z "$NAME" ] || OUT_ROM="$WORK/$NAME.sfc"
    [ -f "$OUT_ROM" ] || { echo "--rebuild: no ROM in $WORK" >&2; exit 2; }
    new=$(git -C "$FRAMEWORK" rev-parse HEAD); old=$(git -C "$P/snesrecomp" rev-parse HEAD)
    echo "== Rebuild: framework $(git -C "$P/snesrecomp" rev-parse --short HEAD) -> $(git -C "$FRAMEWORK" rev-parse --short HEAD) =="
    git -C "$P/snesrecomp" fetch -q "$FRAMEWORK" "$new"
    TPL="tools/new_project/templates tools/new_project/fill_tokens.py tools/new_project/write_recomp_json.py"
    # shellcheck disable=SC2086
    git -C "$P/snesrecomp" diff --quiet "$old" "$new" -- $TPL ||
        { echo "--rebuild: the project scaffold templates differ between the two framework commits: run a full build_rom.sh" >&2; exit 3; }
    GEN="recompiler recompiler-rs snesrecomp_cli.py tools :(exclude)tools/new_project :(exclude)tools/build_rom :(exclude)tools/compile_list :(exclude)tools/tas"
    # shellcheck disable=SC2086
    git -C "$P/snesrecomp" diff --quiet "$old" "$new" -- $GEN && REGEN=0 || REGEN=1
    git -C "$P/snesrecomp" checkout -q --detach "$new"
    git -C "$P/snesrecomp" submodule update -q --init --recursive
    git -C "$P" add snesrecomp 2>/dev/null || true
    git -C "$P" -c user.name=build_rom -c user.email=build_rom@localhost commit -q -m "Pin the framework (build_rom.sh --rebuild)" || true
    if [ "$REGEN" = 1 ]; then
        echo "== The recompiler or its inputs changed: regenerating =="
        (cd "$P" && bash tools/regen.sh --rom "$OUT_ROM")
        screen_and_regen "$P" "$OUT_ROM"
    else
        echo "== Recompiler inputs unchanged: generated C kept =="
    fi
    echo "== Building =="
    cmake -S "$P" -B "$P/build" -G Ninja -DCMAKE_BUILD_TYPE=Release "${CMAKE_CC[@]}"
    cmake --build "$P/build"
    echo; echo "Project: $P"; echo "Run:     \"$P/build/$PROJECT\" --rom \"$OUT_ROM\""
    exit 0
fi

OUT_ROM="$WORK/$NAME.sfc" SOURCE=$ROM
if [ -n "$PATCH" ]; then
    echo "== Patching =="
    python3 -I "$TOOLS/build_rom/patch.py" "$ROM" "$PATCH" "$OUT_ROM.patched"
    SOURCE="$OUT_ROM.patched"
fi
echo "== Checking the ROM =="
python3 -I "$TOOLS/build_rom/prepare_rom.py" "$SOURCE" "$OUT_ROM"
[ "$SOURCE" = "$ROM" ] || rm -f "$SOURCE"

echo "== Framework ($FRAMEWORK at $(git -C "$FRAMEWORK" rev-parse --short HEAD)) =="
PROJECT_PARENT="$WORK/projects"; mkdir -p "$PROJECT_PARENT"
before=$(ls "$PROJECT_PARENT")
echo "== Scaffolding the project =="
sh "$FRAMEWORK/tools/new_project/setup_project.sh" --rom "$OUT_ROM" --dir "$PROJECT_PARENT" --name "$NAME" --players 1 \
    --recomp-ui --no-netplay --no-ci --no-fetch-boxart --no-github --no-generate --no-build --yes
PROJECT=$(comm -13 <(echo "$before") <(ls "$PROJECT_PARENT") | head -1)
[ -n "$PROJECT" ] || { echo "the scaffold did not create a project (already exists in $PROJECT_PARENT?)" >&2; exit 1; }
P="$PROJECT_PARENT/$PROJECT"

echo "== Pinning the framework =="
sha=$(git -C "$FRAMEWORK" rev-parse HEAD)
git -C "$P/snesrecomp" fetch -q "$FRAMEWORK" "$sha"
git -C "$P/snesrecomp" checkout -q --detach "$sha"
git -C "$P/snesrecomp" submodule update -q --init --recursive
git -C "$P" add snesrecomp 2>/dev/null || true
git -C "$P" -c user.name=build_rom -c user.email=build_rom@localhost commit -q -m "Pin the framework (build_rom.sh)" || true

if [ "$INTERPRETED" = 1 ]; then
    echo "== --interpreted: no compile list =="
else
    echo "== Seeding the compile list from the ROM =="
    python3 -I "$TOOLS/compile_list/static_seed.py" "$P" "$OUT_ROM" ${SEED[@]+"${SEED[@]}"}
    if [ ${#COVERAGE[@]} -gt 0 ]; then
        echo "== Seeding the compile list from ${#COVERAGE[@]} coverage capture(s) =="
        python3 -I "$TOOLS/compile_list/dyn_seed.py" "$P" "$OUT_ROM" "${COVERAGE[@]}"
    fi
fi
# Region-paced timing: compiled code charges each opcode/operand fetch and data access at its memory region's speed and
# internal cycles at 6 master clocks, as the interpreter does, instead of a flat cost per CPU cycle. Keeps the beam,
# IRQs and the APU where hardware has them.
# AOT resume: a compiled frame suspended at a deadline continues compiled instead of finishing in the interpreter.
for key in instruction_blocks region_paced aot_resume; do
    grep -q "^$key *=" "$P/recomp/generate.toml" || echo "$key = true" >> "$P/recomp/generate.toml"
done
echo "== Generating C =="
(cd "$P" && bash tools/regen.sh --rom "$OUT_ROM")
[ "$INTERPRETED" = 1 ] || screen_and_regen "$P" "$OUT_ROM"
if [ "$BUILD" = 1 ]; then
    echo "== Building =="
    cmake -S "$P" -B "$P/build" -G Ninja -DCMAKE_BUILD_TYPE=Release "${CMAKE_CC[@]}"
    cmake --build "$P/build"
fi
echo
echo "Project: $P"
echo "Run:     \"$P/build/$PROJECT\" --rom \"$OUT_ROM\""
