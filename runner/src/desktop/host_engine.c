#include "host_engine.h"

#include <limits.h>
#include <stddef.h>

#include "common_cpu_infra.h"
#include "common_rtl.h"
#include "snes/msu1.h"

Snes *snesrecomp_host_engine_boot(const struct RtlGameInfo *game_info,
                                  const char *rom_path,
                                  uint8_t *rom,
                                  uint32_t rom_size) {
  if (!game_info || !rom_path || !rom || !rom_size || rom_size > INT_MAX)
    return NULL;
  RtlRegisterGame(game_info);
  msu1_set_rom_path(rom_path);
  return SnesInit(rom, (int)rom_size);
}

int snesrecomp_host_engine_run_frame(uint32_t input_word) {
  return RtlRunFrame(input_word) ? 1 : 0;
}
