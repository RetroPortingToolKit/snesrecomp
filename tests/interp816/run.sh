#!/usr/bin/env bash
# Build + run the interp816 / interp_bridge validation harnesses.
# Run from anywhere (e.g. under WSL): tests/interp816/run.sh
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"
mkdir -p build
MOD_CORE="$ROOT/external/shared-cores/recomp-mod-core"
"${CXX:-g++}" -std=c++17 -O1 -I "$MOD_CORE/include" \
    -c "$MOD_CORE/src/runtime.cpp" -o build/bridge_mod_core.o
MOD_CXX_LIB=-lstdc++
case "$(uname -s)" in Darwin) MOD_CXX_LIB=-lc++ ;; esac
# _POSIX_C_SOURCE because -std=c11 is strict ISO: it hides setenv() (phase 1's
# bridge_test) and gmtime_r() (tier2_capture.c), so phase 1 has never compiled
# on Linux. Pre-existing on both main and this branch.
CFLAGS="-std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wno-unused-parameter -O1"

echo "=== Phase 0: interp816 core ==="
gcc $CFLAGS -I runner/src/snes \
    tests/interp816/interp816_test.c runner/src/snes/interp816.c \
    -o build/interp816_test
./build/interp816_test

echo ""
for fused in 0 1; do
    echo "=== Phase 1: interp_bridge contract (fused ROM reads $fused) ==="
    gcc $CFLAGS -DSNESRECOMP_TIER2_TEST=1 \
        -DSNESRECOMP_INTERP_FUSED_ROM_READ=$fused -I runner/src -I runner/src/snes -I external/shared-cores/recomp-mod-core/include \
        tests/interp816/bridge_test.c \
        runner/src/snes/interp816.c runner/src/snes/interp_bridge.c \
        runner/src/snes/tier2_capture.c runner/src/sha256.c \
        -I external/shared-cores/recomp-mod-core/include \
        external/shared-cores/recomp-mod-core/src/rmod_sha256.c \
        external/shared-cores/recomp-mod-core/src/rmod_crc32.c \
        build/bridge_mod_core.o $MOD_CXX_LIB \
        runner/src/snes/cx4.c -lm -o build/bridge_test_$fused
    ./build/bridge_test_$fused
    ./build/bridge_test_$fused --native-yield-budget
done
