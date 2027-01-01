#!/usr/bin/env bash
# Build and run the ROM-free C regression harnesses on a POSIX host.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${OUT:-$ROOT/build/c-tests}"
CC="${CC:-gcc}"
mkdir -p "$OUT"

LAUNCHER_LIBS=""
NET_LIBS=""
GC_SECTIONS_LINKER="-Wl,--gc-sections"
FIBER_PLATFORM_FLAGS=""
case "$(uname -s)" in
    Darwin) GC_SECTIONS_LINKER="-Wl,-dead_strip"; FIBER_PLATFORM_FLAGS="-Wno-error=deprecated-declarations" ;;
    # NET_LIBS: Winsock, the route table (rnet_platform.c) and BCryptGenRandom.
    MINGW*|MSYS*) LAUNCHER_LIBS="-lcomdlg32"; NET_LIBS="-lws2_32 -liphlpapi -lbcrypt" ;;
esac

# sha256.c delegates through the public mod-core API, whose checked wrapper
# lives in the real C++ runtime. Compile it once for the standalone C fixtures.
MOD_CORE="$ROOT/external/shared-cores/recomp-mod-core"
"${CXX:-g++}" -std=c++17 -O1 -I "$MOD_CORE/include" \
    -c "$MOD_CORE/src/runtime.cpp" -o "$OUT/mod_core_runtime.o"
MOD_CXX_LIB=-lstdc++
case "$(uname -s)" in Darwin) MOD_CXX_LIB=-lc++ ;; esac

echo "=== bounded audio report windows ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/audio/audio_report_test.c" "$ROOT/runner/src/audio_report.c" \
    -lm -o "$OUT/audio_report_test"
"$OUT/audio_report_test"

echo "=== launcher ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -D_POSIX_C_SOURCE=200809L -I "$ROOT/runner/src" \
    "$ROOT/tests/launcher/launcher_test.c" \
    "$ROOT/runner/src/launcher.c" \
    "$ROOT/runner/src/launcher_cache.c" \
    "$ROOT/runner/src/launcher_picker.c" \
    "$ROOT/runner/src/host_notice.c" \
    "$ROOT/runner/src/rom_image_verify.c" \
    "$ROOT/runner/src/rom_identity.c" \
    "$ROOT/runner/src/host_paths.c" \
    "$ROOT/runner/src/crc32.c" \
    "$ROOT/runner/src/sha1.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" \
    $LAUNCHER_LIBS \
    -o "$OUT/launcher_test"
"$OUT/launcher_test"

echo "=== ROM identity (wrong revision / unknown dump / archive messages) ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/launcher/rom_identity_test.c" \
    "$ROOT/runner/src/rom_identity.c" \
    "$ROOT/runner/src/crc32.c" \
    "$ROOT/runner/src/sha1.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" \
    -o "$OUT/rom_identity_test"
(cd "$OUT" && ./rom_identity_test)

echo "=== Windows UTF-8 process code page (non-ASCII install paths) ==="
case "$(uname -s)" in
    MINGW*|MSYS*)
        # windres is a native program: hand it a Windows path.
        MANIFEST="$ROOT/runner/windows/snesrecomp_utf8.manifest"
        command -v cygpath >/dev/null 2>&1 && MANIFEST="$(cygpath -m "$MANIFEST")"
        printf '1 24 "%s"\n' "$MANIFEST" > "$OUT/utf8_manifest.rc"
        "${WINDRES:-windres}" "$OUT/utf8_manifest.rc" -O coff -o "$OUT/utf8_manifest.o"
        "$CC" -std=c11 -Wall -Wextra -Werror -O1 \
            "$ROOT/tests/host/utf8_codepage_test.c" "$OUT/utf8_manifest.o" \
            -o "$OUT/utf8_codepage_test"
        (cd "$OUT" && ./utf8_codepage_test)
        ;;
    *) echo "  (skipped: Windows only)" ;;
esac

echo "=== DSP capture cursor ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" "$ROOT/tests/audio_capture_cursor_test.c" \
    -o "$OUT/audio_capture_cursor_test"
"$OUT/audio_capture_cursor_test"

echo "=== MSU soundtrack routing ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -D_POSIX_C_SOURCE=200809L -I "$ROOT/runner/src" \
    "$ROOT/tests/audio/msu_track_resolver_test.c" \
    "$ROOT/runner/src/snes/msu1.c" -lpthread -lm -o "$OUT/msu_track_resolver_test"
(cd "$OUT" && ./msu_track_resolver_test)

echo "=== MSU-1 auto-detect and save state ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -D_POSIX_C_SOURCE=200809L -I "$ROOT/runner/src" \
    "$ROOT/tests/audio/msu_auto_state_test.c" \
    "$ROOT/runner/src/snes/msu1.c" -lpthread -lm -o "$OUT/msu_auto_state_test"
(cd "$OUT" && ./msu_auto_state_test)

echo "=== MSU-1 on a slow disk ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -I "$ROOT/runner/src" "$ROOT/tests/audio/msu_slow_disk_test.c" \
    -lpthread -lm -o "$OUT/msu_slow_disk_test"
(cd "$OUT" && ./msu_slow_disk_test)

echo "=== PPU sprite limits ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_sprite_limit_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/ppu_legacy.c" \
    -lm -o "$OUT/ppu_sprite_limit_test"
"$OUT/ppu_sprite_limit_test"

echo "=== PPU sprite geometry (rectangular sizes, X=-256) ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_sprite_geometry_test.c" \
    "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" \
    "$ROOT/runner/src/snes/ppu_legacy.c" \
    -lm -o "$OUT/ppu_sprite_geometry_test"
"$OUT/ppu_sprite_geometry_test"

echo "=== Widescreen: side art from a finite picture's own tiles ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ws_picture_extend_test.c" \
    "$ROOT/runner/src/snes/ws_picture_extend.c" \
    -lm -o "$OUT/ws_picture_extend_test"
"$OUT/ws_picture_extend_test"

echo "=== Widescreen: margin source checked against the screen ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ws_guard_test.c" "$ROOT/runner/src/snes/ws_guard.c" \
    -o "$OUT/ws_guard_test"
"$OUT/ws_guard_test"

echo "=== Widescreen: rooms that share a map sheet ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ws_region_test.c" "$ROOT/runner/src/snes/ws_region.c" \
    -o "$OUT/ws_region_test"
"$OUT/ws_region_test"

echo "=== PPU modes 4-6 fall back to the compatibility renderer ==="
"$CC" -std=c11 -Wall -Wextra -O1     -DSNESRECOMP_REVERSE_DEBUG=0     -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes"     "$ROOT/tests/ppu/ppu_hires_mode_test.c"     "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c"     "$ROOT/runner/src/snes/ppu_legacy.c"     -lm -o "$OUT/ppu_hires_mode_test"
"$OUT/ppu_hires_mode_test"

echo "=== PPU hi-res surface (sub-screen column of modes 5/6 and pseudo hi-res) ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_hires_surface_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/ppu_legacy.c" \
    -lm -o "$OUT/ppu_hires_surface_test"
"$OUT/ppu_hires_surface_test"

echo "=== PPU hi-res surface (native Mode7 line) ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -DSNESRECOMP_REVERSE_DEBUG=0 -DSNESRECOMP_LEGACY_MODE7_NATIVE=1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_hires_surface_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/ppu_legacy.c" \
    -lm -o "$OUT/ppu_hires_surface_native_mode7_test"
"$OUT/ppu_hires_surface_native_mode7_test"

echo "=== PPU mosaic source grid at clipped window edges ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_mosaic_window_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu_legacy.c" \
    "$ROOT/runner/src/execution_mode.c" \
    -lm -o "$OUT/ppu_mosaic_window_test"
"$OUT/ppu_mosaic_window_test"

echo "=== PPU vertical mosaic counter (both renderers, copied registers) ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_mosaic_vertical_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu_legacy.c" \
    "$ROOT/runner/src/execution_mode.c" \
    -lm -o "$OUT/ppu_mosaic_vertical_test"
"$OUT/ppu_mosaic_vertical_test"

echo "=== PPU mosaic in the widescreen margins (8x8 and 16x16 tiles) ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_ws_mosaic_margin_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu_legacy.c" \
    "$ROOT/runner/src/execution_mode.c" "$ROOT/runner/src/snes/ws_shadow.c" \
    -lm -o "$OUT/ppu_ws_mosaic_margin_test"
"$OUT/ppu_ws_mosaic_margin_test"

echo "=== PPU source tiles in the widescreen margins ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_ws_tile_column_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu_legacy.c" \
    "$ROOT/runner/src/execution_mode.c" "$ROOT/runner/src/snes/ws_shadow.c" \
    -lm -o "$OUT/ppu_ws_tile_column_test"
"$OUT/ppu_ws_tile_column_test"

echo "=== PPU sprite priority against BG1/BG2 in modes 1-3 ==="
"$CC" -std=c11 -Wall -Wextra -O1     -DSNESRECOMP_REVERSE_DEBUG=0     -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes"     "$ROOT/tests/ppu/ppu_obj_priority_test.c"     "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c"     "$ROOT/runner/src/snes/ppu_legacy.c"     -lm -o "$OUT/ppu_obj_priority_test"
"$OUT/ppu_obj_priority_test"

echo "=== PPU brightness rounds in the 5-bit domain ==="
"$CC" -std=c11 -Wall -Wextra -O1     -DSNESRECOMP_REVERSE_DEBUG=0     -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes"     "$ROOT/tests/ppu/ppu_brightness_test.c"     "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c"     "$ROOT/runner/src/snes/ppu_legacy.c"     -lm -o "$OUT/ppu_brightness_test"
"$OUT/ppu_brightness_test"

echo "=== PPU widescreen world-mirror band ==="
"$CC" -std=c11 -Wall -Wextra -O1     -DSNESRECOMP_REVERSE_DEBUG=0     -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes"     "$ROOT/tests/ppu/ppu_world_mirror_test.c"     "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c"     "$ROOT/runner/src/snes/ppu_legacy.c"     -lm -o "$OUT/ppu_world_mirror_test"
"$OUT/ppu_world_mirror_test"

echo "=== PPU widescreen elastic anchor band ==="
"$CC" -std=c11 -Wall -Wextra -O1     -DSNESRECOMP_REVERSE_DEBUG=0     -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes"     "$ROOT/tests/ppu/ppu_elastic_band_test.c"     "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c"     "$ROOT/runner/src/snes/ppu_legacy.c"     -lm -o "$OUT/ppu_elastic_band_test"
"$OUT/ppu_elastic_band_test"

echo "=== PPU bounded view anchoring ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_view_anchor_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/ppu_legacy.c" \
    -lm -o "$OUT/ppu_view_anchor_test"
"$OUT/ppu_view_anchor_test"

echo "=== PPU widescreen window scaling ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_window_scale_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" \
    "$ROOT/runner/src/execution_mode.c" "$ROOT/runner/src/snes/ppu_legacy.c" \
    -lm -o "$OUT/ppu_window_scale_test"
"$OUT/ppu_window_scale_test"

echo "=== HD Mode 7 sampling and composition ==="
"$CC" -std=c11 -Wall -Wextra -O1 \
    -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_mode7_hd_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/ppu_legacy.c" \
    -lm -o "$OUT/ppu_mode7_hd_test"
"$OUT/ppu_mode7_hd_test"

echo "=== PPU raster journal ==="
"$CC" -std=c11 -Wall -Wextra -O1     -DSNESRECOMP_REVERSE_DEBUG=0     -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes"     "$ROOT/tests/ppu/ppu_raster_journal_test.c"     "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c"     "$ROOT/runner/src/snes/ppu_legacy.c"     -lm -o "$OUT/ppu_raster_journal_test"

"$OUT/ppu_raster_journal_test"

echo "=== complete beam picture memory and port replay ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_picture_journal_test.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/ppu_legacy.c" -lm -o "$OUT/ppu_picture_journal_test"
"$OUT/ppu_picture_journal_test"

echo "=== PPU register fidelity (CGRAM 15 bits, PPU2 open bus, render-time writes) ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_register_fidelity_test.c" \
    "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" \
    "$ROOT/runner/src/snes/ppu_legacy.c" -lm -o "$OUT/ppu_register_fidelity_test"
# Every switch on, then each one off by itself.
for off in "" cgram15 ppu2bus vramwrites; do
    env SNESRECOMP_CGRAM_15BIT=$([ "$off" = cgram15 ] && echo 0 || echo 1) \
        SNESRECOMP_PPU2_OPEN_BUS=$([ "$off" = ppu2bus ] && echo 0 || echo 1) \
        SNESRECOMP_PPU_RENDER_VRAM_WRITES=$([ "$off" = vramwrites ] && echo 0 || echo 1) \
        "$OUT/ppu_register_fidelity_test" ${off:+"$off"}
done
echo "=== PPU VRAM access while drawing ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/ppu/ppu_active_display_access_test.c" \
    "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/hd_jobs.c" "$ROOT/runner/src/snes/ppu.c" \
    "$ROOT/runner/src/snes/ppu_legacy.c" -lm -o "$OUT/ppu_active_display_access_test"
"$OUT/ppu_active_display_access_test"

echo "=== DMA / HDMA ==="
# sdd1.c is upstream's vendored S-DD1 decoder and is not -Werror clean here:
# sdd1.c:773 reads `(a16 >= 0x00 && 0)`, an always-true comparison on a
# uint16_t ANDed with 0, so the clause is dead. The product build does not
# use -Werror, so this only bites the harness. Exempted rather than edited:
# the file belongs to work still moving upstream, and quietly rewriting
# somebody else's condition is how a real intent ("disabled for now") gets
# lost. Worth reporting there.
"$CC" -std=c11 -Wall -Wextra -Werror -Wno-error=type-limits -O1 \
    -DSNESRECOMP_REVERSE_DEBUG=0 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/hdma_test.c" \
    "$ROOT/runner/src/snes/dma.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    -o "$OUT/hdma_test"
"$OUT/hdma_test"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -Wno-error=parentheses -Wno-error=unused-variable \
    -Wno-error=unused-const-variable -Wno-error=type-limits \
    -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/hdma_timing_test.c" \
    "$ROOT/runner/src/snes/dma.c" \
    "$ROOT/runner/src/snes/snes.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -o "$OUT/hdma_timing_test"
"$OUT/hdma_timing_test"

echo "=== live HDMA CPU stalls and mid-field channel/table changes ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/hdma_cpu_stall_test.c" \
    "$ROOT/runner/src/snes/dma.c" "$ROOT/runner/src/snes/snes.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -o "$OUT/hdma_cpu_stall_test"
"$OUT/hdma_cpu_stall_test"

echo "=== multiply/divide latency at the access clock ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/muldiv_latency_test.c" \
    "$ROOT/runner/src/snes/dma.c" "$ROOT/runner/src/snes/snes.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -o "$OUT/muldiv_latency_test"
"$OUT/muldiv_latency_test"
echo "=== general DMA halt from the write's bus cycles (fast/slow ROM, one-byte next, word store) ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/dma_edge_test.c" \
    "$ROOT/runner/src/snes/dma.c" "$ROOT/runner/src/snes/snes.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -o "$OUT/dma_edge_test"
"$OUT/dma_edge_test"
echo "=== \$4212 open bus and beam events ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/beam_events_test.c" \
    "$ROOT/runner/src/snes/snes.c" "$ROOT/runner/src/snes/dma.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -lm -o "$OUT/beam_events_test"
for mode in on off default; do "$OUT/beam_events_test" "$mode"; done

echo "=== timed DMA beam per byte across a refresh point ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/dma_beam_refresh_test.c" \
    "$ROOT/runner/src/snes/snes.c" "$ROOT/runner/src/snes/dma.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -lm -o "$OUT/dma_beam_refresh_test"
SNESRECOMP_DMA_BEAM=1 "$OUT/dma_beam_refresh_test" on
SNESRECOMP_DMA_BEAM=0 "$OUT/dma_beam_refresh_test" off

echo "=== \$4212 at the access, the automatic joypad read's decision, refresh points ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/hvbjoy_refresh_test.c" \
    "$ROOT/runner/src/snes/snes.c" "$ROOT/runner/src/snes/dma.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -lm -o "$OUT/hvbjoy_refresh_test"
"$OUT/hvbjoy_refresh_test"

echo "=== beam frame driver: IRQ approach and DMA subtraction ==="
for t in irq_approach_test irq_halt_test interrupt_entry_test exact_rules_test nested_irq_test late_nmi_event_test native_pace_test; do
"$CC" -std=c11 -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/frame_driver/$t.c" \
    "$ROOT/runner/src/snes/dma.c" "$ROOT/runner/src/snes/snes.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -lm -o "$OUT/$t"
"$OUT/$t"
done
"$OUT/nested_irq_test" plain
for m in off blocked coproc again wai writes limit; do "$OUT/native_pace_test" "$m"; done
echo "=== H/V IRQ match clock against the bsnes irqPoll reference ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/irq_match_test.c" \
    "$ROOT/runner/src/snes/dma.c" "$ROOT/runner/src/snes/snes.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -o "$OUT/irq_match_test"
"$OUT/irq_match_test"
echo "=== WAI wake clock (6-clock idle grid, IRQ and NMI phases) ==="
"$CC" -std=c11 -O1 -DSNESRECOMP_REVERSE_DEBUG=0 -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/frame_driver/wai_wake_test.c" \
    "$ROOT/runner/src/snes/dma.c" "$ROOT/runner/src/snes/snes.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -lm -o "$OUT/wai_wake_test"
"$OUT/wai_wake_test" exact
"$OUT/wai_wake_test" plain
"$OUT/wai_wake_test" refresh
echo "=== last bus cycle of an instruction (widths, straddles, branches, stack) ==="
"$CC" -std=c11 -Wall -Wextra -O1 -DSNESRECOMP_REVERSE_DEBUG=0 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/tests/dma" -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dma/last_cycle_test.c" "$ROOT/runner/src/snes/last_cycle.c" \
    "$ROOT/runner/src/snes/dma.c" "$ROOT/runner/src/snes/snes.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    $GC_SECTIONS_LINKER -o "$OUT/last_cycle_test"
"$OUT/last_cycle_test"

echo "=== fiber snapshot (rewindable execution position) ==="
# Darwin exposes the POSIX context API but marks it deprecated.
"$CC" $FIBER_PLATFORM_FLAGS -std=c11 -Wall -Wextra -Werror -O1 \
    -D_POSIX_C_SOURCE=200809L \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/desktop" \
    "$ROOT/tests/host/fiber_snapshot_test.c" \
    "$ROOT/runner/src/desktop/fiber_compat.c" \
    -o "$OUT/fiber_snapshot_test"
"$OUT/fiber_snapshot_test"

echo "=== interpreter and bridge ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -D_POSIX_C_SOURCE=200809L -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/interp816/tier2_capture_test.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    -o "$OUT/tier2_capture_test"
(cd "$OUT" && ./tier2_capture_test disabled)
(cd "$OUT" && ./tier2_capture_test lifecycle)
(cd "$OUT" && ./tier2_capture_test)

"$CC" -std=c11 -Wall -Wextra -Wno-unused-parameter -O1 \
    -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/interp816/interp816_test.c" \
    "$ROOT/runner/src/snes/interp816.c" \
    -o "$OUT/interp816_test"
"$OUT/interp816_test"

"$CC" -std=c11 -Wall -Wextra -Wno-unused-parameter -O1 \
    -D_POSIX_C_SOURCE=200809L -DSNESRECOMP_TIER2_TEST=1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/interp816/bridge_test.c" \
    "$ROOT/runner/src/snes/interp816.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/snes/interp_bridge.c" \
    "$ROOT/runner/src/snes/cx4.c" \
    -lm -o "$OUT/bridge_test"
"$OUT/bridge_test"
# Frameless entry (build option SNESRECOMP_AOT_FRAMELESS): one resumable variant, on and off.
for frameless in 1 0; do
"$CC" -std=c11 -Wall -Wextra -Wno-unused-parameter -O1 \
    -D_POSIX_C_SOURCE=200809L -DSNESRECOMP_TIER2_TEST=1 -DBRIDGE_TEST_FRAMELESS=1 \
    -DSNESRECOMP_AOT_FRAMELESS=$frameless \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/interp816/bridge_test.c" \
    "$ROOT/runner/src/snes/interp816.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/snes/interp_bridge.c" \
    "$ROOT/runner/src/snes/cx4.c" \
    -lm -o "$OUT/bridge_test_frameless_$frameless"
"$OUT/bridge_test_frameless_$frameless" --frameless
done

echo "=== DSP-1 bus/core shell ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/runtime_dispatch/rom_image_identity_test.c" \
    "$ROOT/runner/src/snes/snes_other.c" -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" \
    -o "$OUT/rom_image_identity_test"
"$OUT/rom_image_identity_test"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dsp1/dsp1_header_test.c" \
    "$ROOT/runner/src/snes/snes_other.c" \
    -o "$OUT/dsp1_header_test"
"$OUT/dsp1_header_test"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/cart/chip_header_test.c" \
    "$ROOT/runner/src/snes/snes_other.c" \
    -o "$OUT/chip_header_test"
"$OUT/chip_header_test"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    -DSNESRECOMP_DSP1_HLE=0 \
    "$ROOT/tests/dsp1/dsp1_test.c" \
    "$ROOT/runner/src/snes/dsp1.c" \
    "$ROOT/runner/src/snes/dsp1_hle.c" \
    -lm -o "$OUT/dsp1_test"
"$OUT/dsp1_test"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dsp1/dsp1_hle_test.c" \
    "$ROOT/runner/src/snes/dsp1_hle.c" \
    -lm \
    -o "$OUT/dsp1_hle_test"
"$OUT/dsp1_hle_test"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    -DSNESRECOMP_DSP1_HLE=1 \
    "$ROOT/tests/dsp1/dsp1_hle_host_test.c" \
    "$ROOT/runner/src/snes/dsp1.c" \
    "$ROOT/runner/src/snes/dsp1_hle.c" \
    -lm \
    -o "$OUT/dsp1_hle_host_test"
(cd "$OUT" && env -u SNESRECOMP_DSP1_ROM ./dsp1_hle_host_test)

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    -DSNESRECOMP_DSP1_HLE=0 \
    "$ROOT/tests/dsp1/dsp1_firmware_test.c" \
    "$ROOT/runner/src/snes/dsp1.c" \
    "$ROOT/runner/src/snes/dsp1_hle.c" \
    -lm \
    -o "$OUT/dsp1_firmware_test"
"$OUT/dsp1_firmware_test"

# NEC DSP-2/3/4 loader (synthetic files only); built with and without HLE.
for hle in 0 1; do
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    -DSNESRECOMP_DSP1_HLE=$hle \
    "$ROOT/tests/dsp1/dsp1_variant_loader_test.c" \
    "$ROOT/runner/src/snes/dsp1.c" \
    "$ROOT/runner/src/snes/dsp1_hle.c" \
    -lm \
    -o "$OUT/dsp1_variant_loader_test_$hle"
"$OUT/dsp1_variant_loader_test_$hle"
done

# Real DSP-2/3/4 firmware smoke test: skips unless SNESRECOMP_DSPn_ROM is set.
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/dsp1/dsp1_variant_smoke_test.c" \
    "$ROOT/runner/src/snes/dsp1.c" \
    "$ROOT/runner/src/snes/dsp1_hle.c" \
    -lm \
    -o "$OUT/dsp1_variant_smoke_test"
"$OUT/dsp1_variant_smoke_test"

echo "=== SA-1 CPU, mapping and peripherals ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/sa1/sa1_header_test.c" \
    "$ROOT/runner/src/snes/snes_other.c" \
    -o "$OUT/sa1_header_test"
"$OUT/sa1_header_test"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/sa1/sa1_test.c" \
    "$ROOT/runner/src/snes/sa1.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/snes/interp816.c" \
    -o "$OUT/sa1_test"
"$OUT/sa1_test"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -DSNESRECOMP_SA1_TIMER_NATIVE=1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/sa1/sa1_test.c" \
    "$ROOT/runner/src/snes/sa1.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/snes/interp816.c" \
    -o "$OUT/sa1_test_native"
"$OUT/sa1_test_native"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/sa1/timer_span_test.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/snes/interp816.c" \
    -o "$OUT/sa1_timer_span_test"
"$OUT/sa1_timer_span_test"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/sa1/sa1_timing_test.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/snes/interp816.c" \
    -o "$OUT/sa1_timing_test"
SNESRECOMP_SA1_TIMING=accurate "$OUT/sa1_timing_test"
SNESRECOMP_SA1_TIMING=fast "$OUT/sa1_timing_test"
for mode in fast hybrid; do
  SNESRECOMP_SA1_TIMING=$mode "$OUT/sa1_test"
done

echo "=== manual joypad serial protocol ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/joypad/manual_joypad_test.c" \
    "$ROOT/runner/src/snes/joypad.c" \
    -o "$OUT/manual_joypad_test"
"$OUT/manual_joypad_test"

echo "=== automatic joypad register byte order ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/joypad/auto_joypad_test.c" \
    "$ROOT/runner/src/snes/joypad.c" \
    -o "$OUT/auto_joypad_test"
"$OUT/auto_joypad_test"

echo "=== Super Multitap protocol ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/joypad/multitap_test.c" \
    "$ROOT/runner/src/snes/joypad.c" \
    -o "$OUT/multitap_test"
"$OUT/multitap_test"

echo "=== LoROM Game Pak RAM read/write symmetry ==="
"$CC" -std=c11 -Wall -Wextra -O1 -ffunction-sections -fdata-sections \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" -I "$ROOT/tests/cart" \
    "$ROOT/tests/cart/cart_lorom_sram_test.c" \
    "$ROOT/runner/src/snes/cart.c" \
    $GC_SECTIONS_LINKER -o "$OUT/cart_lorom_sram_test"
"$OUT/cart_lorom_sram_test"

echo "=== header SRAM size decoding ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/cart/sram_size_header_test.c" \
    "$ROOT/runner/src/snes/snes_other.c" \
    -o "$OUT/sram_size_header_test"
"$OUT/sram_size_header_test"

echo "=== unmapped cartridge reads return open bus ==="
"$CC" -std=c11 -Wall -Wextra -Wno-unused-parameter -O1 \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" -I "$ROOT/tests/cart" \
    "$ROOT/tests/cart/cart_unmapped_read_test.c" \
    "$ROOT/runner/src/snes/snes_other.c" \
    "$ROOT/runner/src/cpu_state.c" \
    "$ROOT/runner/src/snes/cart.c" \
    $GC_SECTIONS_LINKER -o "$OUT/cart_unmapped_read_test"
"$OUT/cart_unmapped_read_test"

echo "=== runtime dispatch ==="
"$CC" -std=c11 -Wall -Wextra -ffunction-sections -fdata-sections \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/runtime_dispatch/known_lle_entry_test.c" \
    "$ROOT/runner/src/cpu_state.c" \
    "$ROOT/runner/src/snes/cart.c" \
    "$ROOT/runner/src/snes/sdd1.c" \
    "$ROOT/runner/src/snes/cx4.c" \
    "$ROOT/runner/src/snes/dsp1.c" \
    "$ROOT/runner/src/snes/dsp1_hle.c" \
    "$ROOT/runner/src/snes/sa1.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/snes/interp816.c" \
    $GC_SECTIONS_LINKER -lm -o "$OUT/known_lle_entry_test"
"$OUT/known_lle_entry_test"

echo "=== production diagnostic gates ==="
"$CC" -std=c11 -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/runtime_dispatch/diagnostic_gates_test.c" \
    "$ROOT/runner/src/common_cpu_infra.c" \
    $GC_SECTIONS_LINKER -o "$OUT/diagnostic_gates_test"
"$OUT/diagnostic_gates_test"

echo "=== rollback state digest ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/netplay/rb_state_digest_test.c" \
    "$ROOT/runner/src/netplay/snes_state_digest.c" \
    "$ROOT/runner/src/snes/joypad.c" \
    "$ROOT/runner/src/snes/apu.c" \
    "$ROOT/runner/src/snes/spc.c" \
    "$ROOT/runner/src/snes/dsp.c" \
    "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/dsp_clock.c" \
    "$ROOT/runner/src/crc32.c" \
    -o "$OUT/rb_state_digest_test"
"$OUT/rb_state_digest_test"

echo "=== Per-clock S-DSP voice state before key-on ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 -DSNESRECOMP_TRACE=0 -DSNESRECOMP_DSP_NATIVE_MIX=0 \
    -Wno-error=unknown-pragmas -Wno-error=comment \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/audio/dsp_clock_voice_test.c" \
    "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/dsp.c" \
    "$ROOT/runner/src/snes/dsp_clock.c" \
    "$ROOT/runner/src/snes/dsp_shadow.c" \
    "$ROOT/runner/src/snes/audio_shadow.c" \
    "$ROOT/runner/src/audio_trace.c" \
    $GC_SECTIONS_LINKER -lm -o "$OUT/dsp_clock_voice_test"
"$OUT/dsp_clock_voice_test"

echo "=== APU guest-time pacing ==="
"$CC" -std=c11 -Wall -Wextra -Werror \
    -Wno-error=unknown-pragmas -Wno-error=comment \
    -ffunction-sections -fdata-sections \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/runtime_dispatch/apu_port_guest_time_test.c" \
    "$ROOT/runner/src/snes/apu.c" \
    "$ROOT/runner/src/snes/spc.c" \
    "$ROOT/runner/src/snes/dsp.c" \
    "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/dsp_clock.c" \
    $GC_SECTIONS_LINKER -o "$OUT/apu_port_guest_time_test"
"$OUT/apu_port_guest_time_test"

echo "=== SPC700 / S-DSP shared RAM at the access cycle ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 -DSNESRECOMP_DSP_NATIVE_MIX=0 \
    -Wno-error=unknown-pragmas -Wno-error=comment \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/audio/apu_ram_dsp_timing_test.c" \
    "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/apu.c" \
    "$ROOT/runner/src/snes/spc.c" \
    "$ROOT/runner/src/snes/dsp.c" \
    "$ROOT/runner/src/snes/dsp_clock.c" \
    -o "$OUT/apu_ram_dsp_timing_test"
"$OUT/apu_ram_dsp_timing_test"

echo "=== SPC700 DIV and ADDW ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -Wno-error=unknown-pragmas -Wno-error=comment \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/spc/spc_div_addw_test.c" \
    "$ROOT/runner/src/snes/apu.c" \
    "$ROOT/runner/src/snes/spc.c" \
    "$ROOT/runner/src/snes/dsp.c" \
    "$ROOT/runner/src/execution_mode.c" \
    "$ROOT/runner/src/snes/dsp_clock.c" \
    -o "$OUT/spc_div_addw_test"
"$OUT/spc_div_addw_test"

echo "=== benchmark helper ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/benchmark/benchmark_helper_test.c" \
    "$ROOT/runner/src/benchmark.c" \
    -o "$OUT/benchmark_helper_test_phaseoff"
"$OUT/benchmark_helper_test_phaseoff"

"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -DSNESRECOMP_BENCHMARK_PHASES=1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/benchmark/benchmark_helper_test.c" \
    "$ROOT/runner/src/benchmark.c" \
    -o "$OUT/benchmark_helper_test_phaseon"
"$OUT/benchmark_helper_test_phaseon"

echo "=== audio trace history modes ==="
for mode in 0 1 2 3; do
    "$CC" -std=c11 -Wall -Wextra -Werror -O1 \
        -D_POSIX_C_SOURCE=200809L \
        -DSNESRECOMP_AUDIO_TRACE_HISTORY="$mode" \
        -I "$ROOT/runner/src" \
        "$ROOT/tests/audio/audio_trace_history_test.c" \
        "$ROOT/runner/src/audio_trace.c" \
        -o "$OUT/audio_trace_history_test_$mode"
    (cd "$OUT" && "./audio_trace_history_test_$mode")
done

echo "=== audio trace stats clock gate ==="
for mode in 0 1 2 3; do
    "$CC" -std=c11 -Wall -Wextra -Werror -O1 \
        -D_POSIX_C_SOURCE=200809L \
        -DSNESRECOMP_AUDIO_TRACE_HISTORY="$mode" \
        -DSNESRECOMP_AUDIO_TRACE_TEST_WALL_MS=1 \
        -DSNESRECOMP_AUDIO_TRACE_TEST_FOPEN=1 \
        -DSNESRECOMP_AUDIO_TRACE_TEST_GETENV=1 \
        -I "$ROOT/runner/src" \
        "$ROOT/tests/audio/audio_trace_clock_gate_test.c" \
        "$ROOT/runner/src/audio_trace.c" \
        -o "$OUT/audio_trace_clock_gate_test_$mode"
    (cd "$OUT" && env -u SNESRECOMP_AUDIO_STATS \
        "./audio_trace_clock_gate_test_$mode" off)
    (cd "$OUT" && env -u SNESRECOMP_AUDIO_STATS \
        "./audio_trace_clock_gate_test_$mode" snap)
    (cd "$OUT" && env -u SNESRECOMP_AUDIO_STATS \
        "./audio_trace_clock_gate_test_$mode" off-empty)
    (cd "$OUT" && env -u SNESRECOMP_AUDIO_STATS \
        "./audio_trace_clock_gate_test_$mode" snap-empty)
    (cd "$OUT" && env -u SNESRECOMP_AUDIO_STATS \
        "./audio_trace_clock_gate_test_$mode" off-zero)
    (cd "$OUT" && env -u SNESRECOMP_AUDIO_STATS \
        "./audio_trace_clock_gate_test_$mode" snap-zero)
    (cd "$OUT" && env SNESRECOMP_AUDIO_STATS=1 \
        "./audio_trace_clock_gate_test_$mode" stderr)
    (cd "$OUT" && env SNESRECOMP_AUDIO_STATS="audio_trace_clock_gate_stats_$mode.log" \
        "./audio_trace_clock_gate_test_$mode" path)
    (cd "$OUT" && env SNESRECOMP_AUDIO_STATS="audio_trace_clock_gate_fail_$mode.log" \
        SNESRECOMP_AUDIO_TRACE_TEST_FOPEN_FAIL=1 \
        "./audio_trace_clock_gate_test_$mode" open-fail)
done

echo "=== SNES lobby caps (widescreen keys over recomp-net's client) ==="
# The lobby client moved to recomp-net (its codec/state-machine test is
# lib/recomp-net tests/lobby_client_test.c). This compiles the SNES adapter
# together with the real client to test the SNES keys end to end.
"$CC" -std=c11 -Wall -Wextra -O1 \
    -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/lobby" \
    -I "$ROOT/lib/recomp-net/include" -I "$ROOT/lib/recomp-net/src" \
    "$ROOT/tests/netplay/snes_lobby_caps_test.c" \
    "$ROOT/lib/recomp-net/src/chat/rnet_chat_filter.c" \
    "$ROOT/lib/recomp-net/src/chat/rnet_chat_report.c" \
    "$ROOT/lib/recomp-net/src/platform/rnet_platform.c" \
    "$ROOT/lib/recomp-net/src/platform/rnet_stun.c" \
    "$ROOT/lib/recomp-net/src/nat/rnet_host_relay.c" \
    "$ROOT/lib/recomp-net/src/nat/rnet_host_ice.c" \
    "$ROOT/lib/recomp-net/src/nat/rnet_sig_hold.c" \
    "$ROOT/lib/recomp-net/src/lobby/rnet_ice_rtt.c" \
    $NET_LIBS -o "$OUT/snes_lobby_caps_test"
"$OUT/snes_lobby_caps_test"

echo "=== keybinds: the runner-layout keyboard word ==="
# Needs SDL headers for the scancode enum only (no window, no device). Skipped
# rather than failed where they are absent, like the OSD test below.
KB_SDL_CFLAGS=""; KB_SDL_LIBS=""; KB_SDL_DEF=""
if pkg-config --exists sdl3 2>/dev/null; then
    KB_SDL_CFLAGS="$(pkg-config --cflags sdl3)"
    KB_SDL_LIBS="$(pkg-config --libs sdl3)"
    KB_SDL_DEF="-DSNESRECOMP_SDL3=1"
elif pkg-config --exists sdl2 2>/dev/null; then
    KB_SDL_CFLAGS="$(pkg-config --cflags sdl2)"
    KB_SDL_LIBS="$(pkg-config --libs sdl2)"
fi
if [ -n "$KB_SDL_LIBS" ]; then
    # SDL_MAIN_HANDLED: as for config.ini below, and for keybinds.c too, which
    # is built with the same flags. On Windows sdl2.pc renames main to
    # SDL_main and SDL_main.h declares SDL_main(int, char **), which clashes
    # with these harnesses' int main(void); handled, it does not, and
    # SDL2main's WinMain still calls it. -Umain also undoes sdl2.pc's rename,
    # for SDL2 headers that declare SDL_main even when handled.
    "$CC" -std=c11 -Wall -Wextra -O1 -DSDL_MAIN_HANDLED $KB_SDL_DEF $KB_SDL_CFLAGS -Umain \
        -I "$ROOT/runner/src" \
        "$ROOT/tests/joypad/keybinds_runner_layout_test.c" \
        "$ROOT/runner/src/keybinds.c" \
        $KB_SDL_LIBS -o "$OUT/keybinds_runner_layout_test"
    ( cd "$OUT" && ./keybinds_runner_layout_test )
    "$CC" -std=c11 -Wall -Wextra -O1 -DSDL_MAIN_HANDLED $KB_SDL_DEF $KB_SDL_CFLAGS -Umain \
        -I "$ROOT/runner/src" \
        "$ROOT/tests/joypad/keybinds_appimage_test.c" \
        "$ROOT/runner/src/keybinds.c" \
        $KB_SDL_LIBS -o "$OUT/keybinds_appimage_test"
    "$OUT/keybinds_appimage_test"
else
    echo "  (skipped: no SDL headers)"
fi

echo "=== save-state panel: every slot, by pad and by keyboard ==="
if [ -n "$KB_SDL_LIBS" ]; then
    "$CC" -std=c11 -Wall -Wextra -O1 -DSDL_MAIN_HANDLED $KB_SDL_DEF $KB_SDL_CFLAGS \
        -I "$ROOT/runner/src" -I "$ROOT/recompiler/runtime" \
        "$ROOT/tests/host/savestate_menu_test.c" \
        "$ROOT/runner/src/snes_savestate_menu.c" \
        "$ROOT/runner/src/snes_overlay_draw.c" \
        $KB_SDL_LIBS -o "$OUT/savestate_menu_test"
    ( cd "$OUT" && ./savestate_menu_test )
else
    echo "  (skipped: no SDL headers)"
fi

echo "=== blurred borders ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 -I "$ROOT/runner/src" \
    "$ROOT/tests/host/blur_borders_test.c" -lm -o "$OUT/blur_borders_test"
"$OUT/blur_borders_test"

echo "=== config.ini round trip (launcher-editable settings) ==="
# Needs SDL headers for the keycode names config.c resolves [KeyMap] through
# (no window, no device). Skipped rather than failed where they are absent.
if [ -n "$KB_SDL_LIBS" ]; then
    # SDL_MAIN_HANDLED: config.h reaches SDL through sdl_compat.h, and SDL
    # would otherwise rename main() out from under this harness.
    "$CC" -std=c11 -Wall -Wextra -O1 -DSDL_MAIN_HANDLED $KB_SDL_DEF $KB_SDL_CFLAGS -Umain \
        -I "$ROOT/runner/src" -I "$ROOT/runner/src/desktop" \
        "$ROOT/tests/host/config_roundtrip_test.c" \
        -I "$ROOT/external/shared-cores/recomp-input-core/include" \
        "$ROOT/external/shared-cores/recomp-input-core/src/recomp_input.c" \
        "$ROOT/runner/src/desktop/config.c" \
        "$ROOT/runner/src/util.c" \
        $KB_SDL_LIBS -o "$OUT/config_roundtrip_test"
    ( cd "$OUT" && ./config_roundtrip_test )
else
    echo "  (skipped: no SDL headers)"
fi

echo "=== standalone save-state browser (no netplay helper) ==="
if [ -n "$KB_SDL_LIBS" ] && command -v cmake >/dev/null; then
    STANDALONE_SDL=SDL2
    if [ -n "$KB_SDL_DEF" ]; then STANDALONE_SDL=SDL3; fi
    # CMake picks Visual Studio by default on Windows; runner.cmake rejects it.
    case "$(uname -s)" in
        MINGW*|MSYS*) export CMAKE_GENERATOR="${CMAKE_GENERATOR:-Ninja}" ;;
    esac
    cmake -S "$ROOT/tests/netplay/standalone" -B "$OUT/standalone-menu" \
        -DCMAKE_C_COMPILER="$CC" -DSNESRECOMP_SDL_BACKEND="$STANDALONE_SDL"
    cmake --build "$OUT/standalone-menu" --parallel 2
    ctest --test-dir "$OUT/standalone-menu" --output-on-failure
else
    echo "  (skipped: needs SDL headers and CMake)"
fi

echo "=== mod runtime: presentation_only is not compared by netplay ==="
# C++ because mod_runtime is C++, and it is compiled here rather than mocked so
# the real manifest parser, the real effective-set text and the real adopt
# sweep are what the cases run against. The fixture catalog is written into
# $OUT by the test itself, so this stays ROM-free and leaves nothing in the
# source tree.
"${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 \
    -I "$ROOT/runner/src" \
    -x c++ "$ROOT/tests/netplay/mod_presentation_only_test.c" \
    "$ROOT/runner/src/mod_runtime.cpp" \
    "$ROOT/tests/mod_resources/no_native_program.cpp" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/crc32.c" \
    "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
    -o "$OUT/mod_presentation_only_test"
rm -rf "$OUT/mod_presentation_only_fixture"
"$OUT/mod_presentation_only_test" "$OUT/mod_presentation_only_fixture"

echo "=== PPU tile-address accessor expressions ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/ppu/ppu_bg_tile_adr_test.c" \
    -o "$OUT/ppu_bg_tile_adr_test"
"$OUT/ppu_bg_tile_adr_test"

echo "=== mod runtime: exceptions stay inside the C boundary ==="
"${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/mod_resources/c_boundary_test.cpp" \
    -x c++ "$ROOT/runner/src/mod_runtime.cpp" \
    "$ROOT/tests/mod_resources/no_native_program.cpp" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/crc32.c" \
    "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
    -o "$OUT/mod_c_boundary_test"
(cd "$OUT" && ./mod_c_boundary_test)

echo "=== mod runtime: input transforms ==="
"${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/mod_resources/input_transform_test.cpp" \
    -x c++ "$ROOT/runner/src/mod_runtime.cpp" \
    "$ROOT/tests/mod_resources/no_native_program.cpp" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/crc32.c" \
    "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
    -o "$OUT/mod_input_transform_test"
(cd "$OUT" && ./mod_input_transform_test)

echo "=== mod runtime: long and UTF-8 catalog paths ==="
"${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/mod_resources/long_path_test.cpp" \
    -x c++ "$ROOT/runner/src/mod_runtime.cpp" \
    "$ROOT/tests/mod_resources/no_native_program.cpp" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/crc32.c" \
    "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
    -o "$OUT/mod_long_path_test"
"$OUT/mod_long_path_test" "$OUT"

echo "=== mod runtime: shipped catalog beside a --data-dir root ==="
"${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/mod_resources/shipped_root_test.cpp" \
    -x c++ "$ROOT/runner/src/mod_runtime.cpp" \
    "$ROOT/tests/mod_resources/no_native_program.cpp" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
    "$ROOT/runner/src/crc32.c" \
    "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
    -o "$OUT/mod_shipped_root_test"
"$OUT/mod_shipped_root_test" "$OUT"

echo "=== mod runtime: feature requirements enable and drop together ==="
# The launcher provider needs recomp-ui's header, which a game checkout
# carries beside this one (or RECOMP_UI_DIR names).
RECOMP_UI_SRC="${RECOMP_UI_DIR:-$ROOT/../recomp-ui}/src"
if [ -f "$RECOMP_UI_SRC/recomp_launcher.h" ]; then
    "${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 -DRECOMP_LAUNCHER \
        -I "$ROOT/runner/src" -I "$RECOMP_UI_SRC" \
        "$ROOT/tests/mod_resources/feature_requires_test.cpp" \
        -x c++ "$ROOT/runner/src/mod_runtime.cpp" \
    "$ROOT/tests/mod_resources/no_native_program.cpp" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
        "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
        "$ROOT/runner/src/crc32.c" \
        "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
        -o "$OUT/mod_feature_requires_test"
    "$OUT/mod_feature_requires_test" "$OUT/mod_feature_requires_fixture"
    "${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 -DRECOMP_LAUNCHER \
        -I "$ROOT/runner/src" -I "$RECOMP_UI_SRC" \
        "$ROOT/tests/mod_resources/exclusive_plugin_test.cpp" \
        -x c++ "$ROOT/runner/src/mod_runtime.cpp" \
    "$ROOT/tests/mod_resources/no_native_program.cpp" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
        "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
        "$ROOT/runner/src/crc32.c" \
        "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
        -o "$OUT/mod_exclusive_plugin_test"
    "$OUT/mod_exclusive_plugin_test" "$OUT/mod_exclusive_plugin_fixture"
    "${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 -DRECOMP_LAUNCHER \
        -I "$ROOT/runner/src" -I "$RECOMP_UI_SRC" \
        "$ROOT/tests/mod_resources/distinct_options_test.cpp" \
        -x c++ "$ROOT/runner/src/mod_runtime.cpp" \
    "$ROOT/tests/mod_resources/no_native_program.cpp" \
        -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
        "$ROOT/runner/src/crc32.c" \
        "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
        -o "$OUT/mod_distinct_options_test"
    DISTINCT_FIXTURE=$(mktemp -d "$OUT/mod-distinct-options.XXXXXX")
    "$OUT/mod_distinct_options_test" "$DISTINCT_FIXTURE/catalog"
    "${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 -DRECOMP_LAUNCHER \
        -I "$ROOT/runner/src" -I "$RECOMP_UI_SRC" \
        "$ROOT/tests/mod_resources/msu_file_selection_test.cpp" \
        -x c++ "$ROOT/runner/src/mod_runtime.cpp" \
    "$ROOT/tests/mod_resources/no_native_program.cpp" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
        "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
        "$ROOT/runner/src/crc32.c" \
        "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
        -o "$OUT/mod_msu_file_selection_test"
    "$OUT/mod_msu_file_selection_test" "$OUT/mod_msu_file_selection_fixture"
    # The same --data-dir case through the launcher's Remove button.
    "${CXX:-g++}" -std=c++17 -Wall -Wextra -O1 -DRECOMP_LAUNCHER \
        -I "$ROOT/runner/src" -I "$RECOMP_UI_SRC" \
        "$ROOT/tests/mod_resources/shipped_root_test.cpp" \
        -x c++ "$ROOT/runner/src/mod_runtime.cpp" \
        "$ROOT/tests/mod_resources/no_native_program.cpp" \
        -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
        "$ROOT/external/shared-cores/recomp-mod-core/src/runtime.cpp" \
        "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
        "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
        "$ROOT/runner/src/sha256.c" "$ROOT/runner/src/snes/tier2_capture.c" \
        "$ROOT/runner/src/crc32.c" \
        "$ROOT/runner/src/rom_identity.c" "$ROOT/runner/src/sha1.c" \
        -o "$OUT/mod_shipped_root_launcher_test"
    "$OUT/mod_shipped_root_launcher_test" "$OUT"
else
    echo "  (skipped: no recomp-ui; set RECOMP_UI_DIR)"
fi

echo "=== host OSD (FPS readout / turbo / toasts) ==="
# Needs SDL for its clock only (no window; SDL_INIT_TIMER). Skipped rather than
# failed where SDL headers are absent, so this stays a ROM-free harness that
# also runs on a machine without the game's build deps.
OSD_SDL_CFLAGS=""
OSD_SDL_LIBS=""
OSD_SDL_BACKEND=""
if pkg-config --exists sdl3 2>/dev/null; then
    OSD_SDL_CFLAGS="$(pkg-config --cflags sdl3)"
    OSD_SDL_LIBS="$(pkg-config --libs sdl3)"
    OSD_SDL_BACKEND="-DSNESRECOMP_SDL3=1"
elif pkg-config --exists sdl2 2>/dev/null; then
    OSD_SDL_CFLAGS="$(pkg-config --cflags sdl2)"
    OSD_SDL_LIBS="$(pkg-config --libs sdl2)"
    OSD_SDL_BACKEND=""
fi
if [ -n "$OSD_SDL_LIBS" ]; then
    # shellcheck disable=SC2086
    # SDL_MAIN_HANDLED: as for the keybinds harnesses (main() on Windows).
    "$CC" -std=c11 -Wall -Wextra -O1 -DSDL_MAIN_HANDLED \
        -I "$ROOT/runner/src" -I "$ROOT/runner/src/desktop" \
        $OSD_SDL_CFLAGS $OSD_SDL_BACKEND \
        "$ROOT/tests/osd/osd_test.c" \
        "$ROOT/runner/src/snes_osd.c" \
        $OSD_SDL_LIBS -o "$OUT/osd_test"
    "$OUT/osd_test"
else
    echo "  (skipped: no SDL2/SDL3 pkg-config)"
fi

echo "=== account secret path (rebuild must not sign you out) ==="
# _GNU_SOURCE: rnet_auth.c uses getaddrinfo, and the test uses mkdtemp.
"$CC" -std=gnu11 -Wall -Wextra -O1 -D_GNU_SOURCE \
    -I "$ROOT/lib/recomp-net/include" -I "$ROOT/lib/recomp-net/src" \
    "$ROOT/tests/auth/secret_path_test.c" \
    "$ROOT/lib/recomp-net/src/auth/rnet_auth.c" \
    "$ROOT/lib/recomp-net/src/auth/rnet_open_url.c" \
    "$ROOT/lib/recomp-net/src/auth/rnet_sha256.c" \
    "$ROOT/lib/recomp-net/src/platform/rnet_platform.c" \
    -lpthread $NET_LIBS -o "$OUT/secret_path_test"
"$OUT/secret_path_test"

echo "=== rewind ring (ordering, clamping, what commit discards) ==="
# The snapshot API is stubbed, so this tests the ring rather than re-testing
# the save format the save-state menu already exercises.
"$CC" -std=gnu11 -Wall -Wextra -O1 -D_GNU_SOURCE \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/rewind/rewind_test.c" \
    "$ROOT/runner/src/snes_overlay_draw.c" \
    -o "$OUT/rewind_test"
"$OUT/rewind_test"

echo "=== Super FX state and presentation isolation ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/superfx/enhancement_opt_in_test.c" \
    "$ROOT/runner/src/snes/superfx.c" \
    -o "$OUT/superfx_state_test"
"$OUT/superfx_state_test"

echo "=== program module registry ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" \
    "$ROOT/tests/program_module/program_module_test.c" \
    "$ROOT/runner/src/program_module.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" \
    -o "$OUT/program_module_test"
"$OUT/program_module_test"

echo "=== ROM patch (IPS/BPS) ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/rom_patch/rom_patch_test.c" \
    "$ROOT/runner/src/rom_patch.c" \
    "$ROOT/runner/src/crc32.c" \
    -o "$OUT/rom_patch_test"
"$OUT/rom_patch_test"

echo "=== content variants + selector ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" -I "$ROOT/runner/src/snes" -I "$ROOT/third_party" \
    -DSNESRECOMP_ENABLE_MODS=0 \
    "$ROOT/tests/content_variant/content_variant_test.c" \
    "$ROOT/runner/src/content_variant.c" \
    "$ROOT/runner/src/variant_selector.c" \
    "$ROOT/runner/src/program_module.c" \
    "$ROOT/runner/src/rom_patch.c" \
    "$ROOT/runner/src/crc32.c" \
    -I "$ROOT/external/shared-cores/recomp-mod-core/include" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_sha256.c" \
    "$ROOT/external/shared-cores/recomp-mod-core/src/rmod_crc32.c" \
    "$OUT/mod_core_runtime.o" $MOD_CXX_LIB \
    "$ROOT/runner/src/sha256.c" \
    "$ROOT/runner/src/snes_overlay_draw.c" \
    -o "$OUT/content_variant_test"
(cd "$OUT" && "$OUT/content_variant_test")

echo "=== Super FX PC hooks ==="
"$CC" -std=c11 -Wall -Wextra -Werror -O1 \
    -I "$ROOT/runner/src" \
    "$ROOT/tests/superfx/pc_hook_test.c" \
    "$ROOT/runner/src/snes/superfx.c" \
    -o "$OUT/superfx_pc_hook_test"
"$OUT/superfx_pc_hook_test"

# Both include common_rtl.c whole; -fwhole-program drops the host entry
# points they do not exercise instead of linking the full runtime. Its
# desktop config header needs SDL headers, not the library. -Umain undoes the
# -Dmain=SDL_main that sdl2.pc carries on Windows (no SDL2main is linked here
# to call SDL_main); SDL_MAIN_HANDLED keeps SDL_main.h from renaming main()
# again.
# Skipped rather than failed where SDL headers are absent, like the keybinds
# test above.
if pkg-config --exists sdl2 2>/dev/null; then
    RTL_UNIT_FLAGS="$(pkg-config --cflags sdl2) -Umain -DSDL_MAIN_HANDLED -std=c11 -O2 -flto -fwhole-program -ffunction-sections -fdata-sections -DSNESRECOMP_TRACE=0 -D_POSIX_C_SOURCE=200809L -I $ROOT/runner/src/desktop -I $ROOT/runner/src -I $ROOT/external/shared-cores/recomp-persistence-core/include -I $ROOT/external/shared-cores/recomp-audio-core/include"
    # clang ignores -fwhole-program, and lld's PE linker reports the unused
    # entry points' references as undefined even though --gc-sections drops
    # them. Link anyway on Windows; reaching one would fault the test.
    case "$(uname -s)" in
        MINGW*|MSYS*)
            if echo 'int main(void){return 0;}' | "$CC" -x c - \
                    -Wl,-Xlink=-force:unresolved -o "$OUT/rtl_link_probe" 2>/dev/null; then
                RTL_UNIT_FLAGS="$RTL_UNIT_FLAGS -Wl,-Xlink=-force:unresolved"
            fi ;;
    esac
    # common_rtl.c delivers host audio through recomp-audio-core.
    RTL_AUDIO_CORE="$ROOT/external/shared-cores/recomp-audio-core/src/recomp_audio.c"

    echo "=== audio delivery + console reset ==="
    "$CC" $RTL_UNIT_FLAGS "$RTL_AUDIO_CORE" "$ROOT/tests/audio_delivery_test.c" \
        "$ROOT/runner/src/snes/dsp.c" "$ROOT/runner/src/snes/dsp_clock.c" "$ROOT/runner/src/audio_trace.c" \
        "$ROOT/runner/src/execution_mode.c" \
        -Wl,--gc-sections -lm -o "$OUT/audio_delivery_test"
    "$OUT/audio_delivery_test"

    echo "=== SA-1 window access after a DRAM refresh stall ==="
    "$CC" $RTL_UNIT_FLAGS "$RTL_AUDIO_CORE" -I "$ROOT/runner/src/snes" -I "$ROOT/tests/dma" \
        "$ROOT/tests/sa1/sa1_access_refresh_test.c" \
        "$ROOT/runner/src/snes/snes.c" "$ROOT/runner/src/snes/dma.c" "$ROOT/runner/src/snes/sdd1.c" \
        "$ROOT/runner/src/snes/dsp.c" "$ROOT/runner/src/snes/dsp_clock.c" "$ROOT/runner/src/audio_trace.c" \
        -Wl,--gc-sections -lm -o "$OUT/sa1_access_refresh_test"
    "$OUT/sa1_access_refresh_test"

    echo "=== APU port word writes on the master-clock timeline ==="
    "$CC" $RTL_UNIT_FLAGS "$RTL_AUDIO_CORE" "$ROOT/tests/audio_apu_word_write_test.c" \
        "$ROOT/runner/src/execution_mode.c" \
        "$ROOT/runner/src/snes/dsp.c" "$ROOT/runner/src/snes/dsp_clock.c" "$ROOT/runner/src/audio_trace.c" \
        "$ROOT/runner/src/snes/apu.c" "$ROOT/runner/src/snes/spc.c" \
        -Wl,--gc-sections -lm -o "$OUT/audio_apu_word_write_test"
    "$OUT/audio_apu_word_write_test"

    echo "=== master-clock APU timeline default and opt-out ==="
    "$CC" $RTL_UNIT_FLAGS "$RTL_AUDIO_CORE" "$ROOT/tests/apu_master_clock_default_test.c" \
        "$ROOT/runner/src/snes/dsp.c" "$ROOT/runner/src/snes/dsp_clock.c" "$ROOT/runner/src/audio_trace.c" \
        -Wl,--gc-sections -lm -o "$OUT/apu_master_clock_default_test"
    for mode in default env0 env1 envempty api_false api_over_env; do
        "$OUT/apu_master_clock_default_test" "$mode"
    done

    echo "=== APU clock anchor in states and resets ==="
    "$CC" $RTL_UNIT_FLAGS "$RTL_AUDIO_CORE" "$ROOT/tests/apu_clock_state_test.c" \
        "$ROOT/runner/src/snes/dsp.c" "$ROOT/runner/src/snes/dsp_clock.c" "$ROOT/runner/src/audio_trace.c" \
        -Wl,--gc-sections -lm -o "$OUT/apu_clock_state_test"
    "$OUT/apu_clock_state_test"

    echo "=== DMA snapshot layouts ==="
    "$CC" $RTL_UNIT_FLAGS "$RTL_AUDIO_CORE" "$ROOT/tests/dma_snapshot_test.c" \
        "$ROOT/runner/src/snes/dma.c" \
        -Wl,--gc-sections -lm -o "$OUT/dma_snapshot_test"
    "$OUT/dma_snapshot_test"

    echo "=== a failed state save leaves the slot's old state ==="
    "$CC" $RTL_UNIT_FLAGS "$RTL_AUDIO_CORE" "$ROOT/tests/state_file_replace_test.c" \
        "$ROOT/runner/src/snapshot_guard.c" "$ROOT/runner/src/crc32.c" \
        -Wl,--gc-sections -lm -o "$OUT/state_file_replace_test"
    ( cd "$OUT" && ./state_file_replace_test )

    echo "=== 16-bit VRAM stores reach the raster journal ==="
    "$CC" $RTL_UNIT_FLAGS "$RTL_AUDIO_CORE" "$ROOT/tests/ppu/vram_word_store_test.c" \
        "$ROOT/runner/src/snes/ppu.c" "$ROOT/runner/src/snes/ppu_legacy.c" \
        "$ROOT/runner/src/snes/hd_jobs.c" \
        -Wl,--gc-sections -lm -o "$OUT/vram_word_store_test"
    "$OUT/vram_word_store_test"
else
    for t in "audio delivery + console reset" \
             "SA-1 window access after a DRAM refresh stall" \
             "APU port word writes on the master-clock timeline" \
             "master-clock APU timeline default and opt-out" \
             "APU clock anchor in states and resets" \
             "DMA snapshot layouts" \
             "a failed state save leaves the slot's old state" \
             "16-bit VRAM stores reach the raster journal"; do
        echo "=== $t ==="
        echo "  (skipped: no SDL headers)"
    done
fi
