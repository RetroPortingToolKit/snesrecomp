#pragma once
/* The Native Pace mod (docs/NATIVE_PACE.md): the engine's side of the package
 * snes.enhancement.native-pace. A title that offers it calls this once before
 * snesrecomp_desktop_main() and puts the package, with its own [[target]],
 * in its mod catalog. A title that does neither never sees it. */
#ifdef __cplusplus
extern "C" {
#endif
void snes_native_pace_mod_register(void);
#ifdef __cplusplus
}
#endif
