/* SPDX-License-Identifier: MIT
 * snesrecomp compile-time adapter for recomp-remix-api (recomp_remix_api.h).
 *
 * Presentation-only, read-only inputs. Activated strictly by an enabled
 * data-only .snesmod package claiming the trusted presentation plugin
 * "snesrecomp.visual_remix". No runtime library loading, no environment
 * variables, no config.ini key, and no startup probes.
 */
#ifndef SNESRECOMP_SNES_REMIX_H
#define SNESRECOMP_SNES_REMIX_H

#include "recomp_remix_api.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SNES_REMIX_MOD_PLUGIN_ID "snesrecomp.visual_remix"

/* Register the trusted presentation-only mod plugin ("snesrecomp.visual_remix")
 * with snesrecomp's mod runtime. Safe to call once before mod initialization. */
void snes_remix_register_mod_plugin(void);

/* Format build version text, reporting core presence when compiled in.
 * When the stub is linked, copies `base_version` unchanged. */
const char *snes_remix_format_build_version(const char *base_version,
                                            char *out_buf, size_t out_cap);

/* Supply the running game's verified identity. Does not probe disk or activate
 * remix unless a .snesmod package claiming SNES_REMIX_MOD_PLUGIN_ID was
 * activated by the mod runtime. */
void snes_remix_init(const char *game_id, const char *display_name);

/* Activate remix directly from a verified package root directory (called by
 * the mod plugin callback and by unit tests). Fails closed on any error. */
RrmxStatus snes_remix_activate_package(const char *game_id, const char *display_name,
                                       const char *package_root, const char *entry_file,
                                       char *err_buf, size_t err_cap);

bool snes_remix_is_active(void);

/* Bind read-only PPU layer taps before PPU scanout (no-op when inactive). */
void snes_remix_prepare_frame(void);

/* Snapshot OAM sprites and PPU scroll state right after PPU scanout and
 * BEFORE run-ahead rewinds the machine (no-op when inactive). */
void snes_remix_capture_ppu_state(void);

/* Submit captured layers/sprites and process the completed frame (no-op when inactive). */
void snes_remix_on_frame(uint8_t *pixel_buffer, size_t pitch_bytes, int width, int height);

/* Process a title-owned external presenter frame (no-op when inactive). */
void snes_remix_on_external_frame(uint8_t *pixel_buffer, size_t pitch_bytes,
                                  int width, int height);

/* Retrieve upscaled remix frame if active and produced (dimensions clamped to 16384). */
bool snes_remix_get_hd_frame(const uint32_t **out_pixels, int *out_width, int *out_height);

/* ---- For snes_inspect.c, only while the program that started the game holds it ---- */

typedef struct SnesRemixThing {
  bool sprite;          /* else a background layer */
  uint64_t hash64;      /* sprite: the same pixel hash packages match on */
  int palette;
  int layer;            /* background: 0..3 */
  int x, y, w, h;       /* sprite: its box in the frame below */
  int whole[4];         /* x, y, w, h with the sprites of the same palette that touch it */
  uint32_t argb;
  int frame_w, frame_h;
} SnesRemixThing;

/* Keep layers and sprites of the next frames although no package is active. */
void snes_remix_keep_frame(bool on);

/* What is drawn at a point (0..1 each way) of the last finished frame. */
bool snes_remix_thing_at(float nx, float ny, SnesRemixThing *out);

/* Show the remix.json in `folder` in place of the current look. A file the core
 * refuses changes nothing. snes_remix_drop_look() shows the game without one. */
bool snes_remix_try_look(const char *folder, char *err, size_t err_cap);
void snes_remix_drop_look(void);

/* Destroy remix context FIRST, then release host tap/sprite buffers. */
void snes_remix_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* SNESRECOMP_SNES_REMIX_H */
