#!/usr/bin/env bash
# Verify both real mappers against physical chip windows, without an emulator.
set -euo pipefail
engine=$(cd "$(dirname "$0")/../.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/snesrecomp-exhirom-contract.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
target=${CARGO_TARGET_DIR:-$out/rust}
mkdir -p "$target"
target=$(cd "$target" && pwd)
cd "$engine/recompiler-rs"
cargo build --locked --release --lib --target-dir "$target"
lib="$target/release"
cc="${CC:-cc}"
flags=(-std=c11 -O2 -ffunction-sections -fdata-sections -I"$engine/runner/src" -I"$engine/runner/src/snes" -I"$engine/tests/cart")
"$cc" "${flags[@]}" -c "$engine/tests/exhirom/contract.c" -o "$out/contract.o"
"$cc" "${flags[@]}" -c "$engine/runner/src/snes/cart.c" -o "$out/cart.o"
"$cc" "${flags[@]}" -c "$engine/runner/src/snes/snes_other.c" -o "$out/loader.o"
rustc --edition 2021 -O "$engine/tests/exhirom/contract.rs" \
    --extern "snesrecomp_analyzer=$lib/libsnesrecomp_analyzer.rlib" -L "dependency=$lib/deps" \
    -C "link-arg=$out/contract.o" -C "link-arg=$out/cart.o" -C "link-arg=$out/loader.o" \
    -o "$out/contract"
"$out/contract"
