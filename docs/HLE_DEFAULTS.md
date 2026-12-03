# Native execution and frame services

Every supported host defaults to the named `hle` build. Use the shared
`build_game.py --engine-path lle` command for the deliberate reference build.
The selection is fixed in the executable; player builds retain the counted
interpreter floor. A missing compiled guest body continues through that floor
and appears in the normal exit report. `qa-stop` is a separate diagnostic build.

`SNESRECOMP_FRAME_IMPL=AUTO` routes completed frame services and uses cached
host staging. It selects the existing span PPU where supported. `REFERENCE`
selects the per-pixel reference; the named `lle` build chooses it automatically.
The old FRAME_IMPL HLE/LLE values described buffer staging, not native pixels,
and are no longer accepted. Titles use the named engine path rather than
independent provider switches.

The span PPU is software PPU rendering, not a native game renderer. Unsupported
span modes run the reference renderer and are counted, with a bounded reason
message. The normal PPU report distinguishes span lines, reference lines and
state-only lines. These counts do not establish native game-renderer coverage.

Titles can supply a native image through `enhanced_render_frame` or the shared
capture/composition hooks. The host executes the guest raster once, produces
the enhanced image from that boundary, and keeps the completed pixels for extra
presentations. It never executes guest raster IRQ/HDMA work merely to present
another image. Native-image production, cached enhanced compositions, title
compositions, software PPU compositions, external views and hi-res compositions
have separate normal-exit counts.

Discarded rollback and intermediate run-ahead fields retain CPU, beam,
sprite-status, IRQ and HDMA effects. Pixel generation and native publication
are suppressed. The final speculative picture is captured before restoring
the real machine. Reset/state jumps invalidate completed native images.

DSP scheduling and voice mixing use the same build selection; see
[DSP_MIX.md](DSP_MIX.md). SPC700 execution remains a counted coverage gap;
a native DSP mixer does not imply a native SPC700 program.

## Historical buffer-staging qualification

The following measurements describe the 2026-10-07 cached-buffer staging
change. Their HLE/LLE labels identify the historical staging choices. They
do not qualify a native PPU or the current DSP scheduler.

One matched uncapped Windows x64 SDL/audio pair per game produced:

| Game | LLE FPS | HLE FPS | FPS increase | Process CPU reduction |
|---|---:|---:|---:|---:|
| Mega Man X | 340.936 | 889.911 | 161.02% | 67.17% |
| Doom | 250.122 | 443.316 | 77.24% | 43.12% |
| Super Metroid | 427.737 | 1259.308 | 194.41% | 66.67% |

Each pair completed the same simulation and presentation count with normal
rendering and audio, profiling/capture disabled, and pacing removed. Routes
include boot and menus: MMX reaches intro-highway movement/jump/fire; Doom
reaches E1M1 movement/turn/fire; Super Metroid uses natural attract gameplay.
MMX terminal WRAM/VRAM/CGRAM/OAM checks matched. One basic adaptive presentation
check was clean, and the owner accepted all three HLE games at normal speed
with adaptive widescreen on 2026-10-07.

The measured binaries and exact owner responses are recorded in the
[qualification evidence](qualification/frame-service-windows-20261007.json).
Newer title changes are preserved during integration; these measurements and
playchecks identify the recorded binaries, not every subsequent title revision.
Foreign PSX compiler activity was present. These are bounded observations on
this Windows host, not statistical guarantees, whole-game coverage, or claims
about mobile/Xbox performance. Super Mario Kart and Super Mario World use
separate loops and were excluded. The unrelated 8bpp experiment remains draft
in [PR 151](https://github.com/RetroPortingToolKit/snesrecomp/pull/151).
