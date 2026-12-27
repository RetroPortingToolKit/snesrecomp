/* Abort stubs for what the beam frame driver's unexercised entry points
 * reach: snes_beam_frame_driver_game_info's state chunk
 * (beam_frame_driver_state.c) and the picture replay's PpuPixelsRequested.
 * The harnesses that include beam_frame_driver.c without them never call
 * either, but the PE linker (MinGW) keeps their callers. */
#ifndef BEAM_DRIVER_UNLINKED_STUBS_H
#define BEAM_DRIVER_UNLINKED_STUBS_H

#include <stdlib.h>

/* The bridge marks the PC hook calls of compiled code; a test may set it. */
int g_interp_bridge_pc_hook_aot;

void snes_beam_frame_driver_state_save(struct SaveLoadInfo *sli) { (void)sli; abort(); }
void snes_beam_frame_driver_state_load(struct SaveLoadInfo *sli, uint32_t version) {
  (void)sli; (void)version; abort();
}
void snes_beam_frame_driver_state_loaded(uint32_t version) { (void)version; abort(); }
const char *snes_beam_frame_driver_state_identity(void) { abort(); }
bool snes_beam_frame_driver_state_preflight(const void *data, size_t size) {
  (void)data; (void)size; abort();
}
bool PpuPixelsRequested(void) { abort(); }
/* The compiled-code oracle (snes/aot_oracle.c) is not linked: off. */
bool aot_oracle_frame(const AotOracleFrameOps *ops) { (void)ops; return false; }

#endif
