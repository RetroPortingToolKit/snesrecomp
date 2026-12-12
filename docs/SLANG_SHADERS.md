# RetroArch slang presets (`.slangp`) through librashader

The desktop OpenGL presenter can run RetroArch **slang** shader presets — the
[libretro/slang-shaders](https://github.com/libretro/slang-shaders) collection
and anything written for it — through
[librashader](https://github.com/SnowflakePowered/librashader). It sits beside
the existing GLSL (`.glslp`) support and is opt-in twice:

1. **Build time.** Configure with `-DSNESRECOMP_LIBRASHADER=ON`. This compiles
   `runner/src/desktop/slang_shader.c` against librashader's C headers
   (`third_party/librashader/include/librashader.h` and `librashader_ld.h`,
   MIT). Nothing is linked: there is no import library and no build-time
   dependency on librashader itself. With the option `OFF` (the default) a
   `.slangp` choice reports *SLANG: THIS BUILD HAS NO LIBRASHADER SUPPORT*
   and the plain picture is drawn.
2. **Run time.** The librashader library is loaded the first time a `.slangp`
   preset is chosen. Without it the OSD says *SLANG: LIBRASHADER NOT FOUND*
   and the game runs as before.

No shaders ship with the host, and no librashader binary is committed.

## Installing librashader

librashader is MPL-2.0. Its binary must be distributed under MPL-2.0 terms if
you ship it with a game; the host only loads it.

The Windows release zip (v0.12.0) holds `librashader.dll` plus `.lib`, `.pdb`
and a header, but no license text: only the DLL is needed, and anyone shipping
it adds the MPL-2.0 text and a pointer to the source themselves.

| Platform | File | Where the host looks |
|---|---|---|
| Windows x64 | `librashader.dll` from the `librashader-x86_64-windows-vX.Y.Z-optimized.zip` GitHub release asset | beside the game `.exe` |
| Linux | `librashader.so` (or the `librashader.so.2` SONAME) from the project's openSUSE Build Service packages, or built with `cargo run -p librashader-build-script -- --profile optimized` | beside the game, then the library path |
| macOS | `librashader.dylib` from the macOS release zip | beside the game, then the library path |

The search order is: the `SNESRECOMP_LIBRASHADER` environment variable (a full
path), the folder of the executable, then the platform's default library
search. A library with a C ABI other than **2** is skipped (logged as
*SLANG: LIBRASHADER VERSION NOT SUPPORTED*); ABI 2 covers librashader 0.5.0
onward, and the host was written against 0.12 (API 5). An older ABI-2 library
works: the host fills its option structs for the lower of the two API
versions.

## Choosing a preset

A preset is chosen exactly like a `.glslp`: the path's ending decides.

- **config.ini:** `[Graphics] Shader = assets/shaders/crt-royale.slangp`
  (any absolute or relative path works; `assets/shaders/...` paths resolve
  beside the executable, like the bundled GLSL presets).
- **In-game settings → SHADER:** lists every `*.glslp` and `*.slangp` directly
  in `assets/shaders/` beside the executable.
- The `auto` renderer switches to OpenGL whenever a shader is set; the SDL,
  Direct3D, Metal and software presenters cannot run one.

The slang-shaders collection is a deep tree that references shared passes
and textures by relative path, so do not copy single presets out of it. Put
the checkout somewhere (for example `assets/shaders/slang-shaders/`) and
either point `Shader =` at a preset inside it, or put a one-line wrapper
preset directly in `assets/shaders/` so the menu lists it:

```ini
# assets/shaders/crt-royale.slangp
#reference "slang-shaders/crt/crt-royale.slangp"
```

The menu shows at most 32 presets, so wrappers are also how you choose which.

## Parameters

Under **SHADER** in the in-game settings, two rows appear (dimmed while no
slang preset runs):

- **SLANG PARAMETER** — pick one of the running preset's parameters
  (`3/41 SCANLINE STRENGTH`; the shader's own description, or its name).
- **SLANG VALUE** — change it, in the shader's own step, between its own
  minimum and maximum. The change shows on the next frame. When it differs
  from the preset's value, the row also shows `(PRESET x)`.

Changed values are kept per preset in `slang_params.txt` in the working
folder (the game folder; override the file with
`SNESRECOMP_SLANG_PARAMS_FILE`). Each line is
`preset<TAB>parameter<TAB>value`; only values that differ from the preset are
kept, so a preset update that changes a default still reaches anyone who never
touched that parameter. Set a value back to the preset's to drop its line.

For scripted runs, `SNESRECOMP_SLANG_PARAMS="GAMMA=2.4;MASK=0.5"` sets
parameters when the preset loads and wins over the file (it is not saved).

## What the shader sees

- **Source:** the presented picture at its real size — 256 or 512 wide (hi-res
  modes), the widened picture with widescreen on, or the HD Mode 7 image when
  that is drawn. It is flipped once, at source resolution, to GL's
  bottom-row-first order, so shaders with a vertical sense (scanline phase,
  masks, curvature corners) see it the right way up.
- **Output:** a texture the size of the viewport (pixel shape, integer scaling
  and widescreen already applied), copied into the viewport rectangle. Blurred
  borders are drawn around it first, so the two compose.
- **FrameCount:** frames presented since the preset loaded (history is
  cleared on the first). **FrameDirection:** always 1; rewind restores a
  snapshot rather than playing backwards. **Rotation:** 0.
- The preset replaces the presenter's own filtering (linear/nearest) while it
  runs; the OSD and the HD overlay are drawn on top as before.

## Limits

- OpenGL only. The presenter asks for a 4.0 context and accepts 3.3, so the
  chain is created with GLSL 330 and without Direct State Access. That also
  means librashader's on-disk shader cache is off: heavy presets
  (crt-royale, crt-guest-advanced) compile on every load, which can take a
  few seconds.
- Presets that need `mipmap_input0` get no mipmapped source (librashader
  never generates input mipmaps).
- The frame-time, original-aspect and sensor uniform extensions are not
  enabled; HDR output is not used (SDR, 200 nits).
- Any failure — library missing, wrong ABI, a preset that does not parse or
  compile, or a frame that fails — leaves the plain picture, logs the
  librashader error on stderr and shows one OSD line. A failed preset is not
  retried until a different shader is chosen.

## Verified

2026-12-12, Super Mario World, Windows, NVIDIA (GL 4.0 context), librashader
0.12.0, hidden window + capture: crt-easymode and zfast-crt render upright;
parameters from `slang_params.txt` and `SNESRECOMP_SLANG_PARAMS` give the same
picture; DLL removed or a missing preset gives a picture byte-identical to no
shader; the plain and `.glslp` paths are byte-identical to the build before
this feature.

## For maintainers

- `runner/src/desktop/slang_preset.[ch]` — no GL, no librashader: preset
  selection, parameter step mapping, the override file, the env list, status
  text. Tested by `tests/host/slang_preset_test.c` (`tests/run_c_tests.sh`).
- `runner/src/desktop/slang_shader.[ch]` — the loader (the `librashader_ld.h`
  assignment macros over a handle the host opens itself, because the header's
  own `librashader_load_instance()` only searches the bare file name), the
  filter chain, GL state save/restore around librashader, and the settings
  rows. Compiled as stubs unless `SNESRECOMP_LIBRASHADER` is on.
- Hooks: `opengl.c` (`LoadShaderFromConfig`, `EndDraw`, `Destroy`),
  `host_main.c` (the SHADER list accepts `.slangp`; the parameter rows), and
  `snesrecomp_target_slang_shader()` in `runner/runner.cmake`.
