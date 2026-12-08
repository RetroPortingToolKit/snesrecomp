#include "host_machine.h"

Snes *snesrecomp_host_machine_boot(const SnesHostMachineOps *ops,
                                  void *context,
                                  const struct RtlGameInfo *game_info,
                                  const char *rom_path,
                                  uint8_t *rom,
                                  uint32_t rom_size) {
  if (!ops || !ops->register_game || !ops->set_rom_path ||
      !ops->initialize || !game_info || !rom_path || !rom || !rom_size)
    return 0;

  ops->register_game(context, game_info);
  ops->set_rom_path(context, rom_path);
  return ops->initialize(context, rom, rom_size);
}
