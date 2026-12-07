#include "host_engine.h"
#include "snes/msu1.h"
#include <stdbool.h>

/* Keep the legacy engine entry points behind this platform-neutral boundary. */
extern void RtlRegisterGame(const struct RtlGameInfo *game_info);
extern Snes *SnesInit(uint8_t *rom, uint32_t rom_size);
extern bool RtlRunFrame(uint32_t inputs);

Snes *snesrecomp_host_engine_boot(const struct RtlGameInfo *game_info,
                                  const char *rom_path,
                                  uint8_t *rom,
                                  uint32_t rom_size) {
  if (!game_info || !rom_path || !rom || !rom_size)
    return 0;
  RtlRegisterGame(game_info);
  msu1_set_rom_path(rom_path);
  return SnesInit(rom, rom_size);
}

int snesrecomp_host_engine_run_frame(uint32_t input_word) {
  return RtlRunFrame(input_word) ? 1 : 0;
}
