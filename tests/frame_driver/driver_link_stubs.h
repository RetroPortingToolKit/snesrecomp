/* Link stubs for tests that #include beam_frame_driver.c on its own. Its
 * game_info wires the save-state callbacks (beam_frame_driver_state.c) and
 * its draw paths ask the PPU whether pixels are wanted (ppu.c); neither file
 * is part of these scripted-CPU builds, and none of these tests reaches
 * them. Include after beam_frame_driver.c. */
#ifndef SNESRECOMP_TEST_DRIVER_LINK_STUBS_H
#define SNESRECOMP_TEST_DRIVER_LINK_STUBS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

void snes_beam_frame_driver_state_save(struct SaveLoadInfo *sli) { (void)sli; abort(); }
void snes_beam_frame_driver_state_load(struct SaveLoadInfo *sli, uint32_t version) {
  (void)sli; (void)version; abort();
}
void snes_beam_frame_driver_state_loaded(uint32_t version) { (void)version; abort(); }
const char *snes_beam_frame_driver_state_identity(void) { return "test"; }
bool snes_beam_frame_driver_state_preflight(const void *data, size_t size) {
  (void)data; (void)size; return false;
}
bool PpuPixelsRequested(void) { return false; }
#endif
