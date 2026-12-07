#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct RtlGameInfo;
typedef struct Snes Snes;

/*
 * Platform-neutral machine boot transaction.
 *
 * The host supplies the engine entry points so this unit has no SDL, window,
 * renderer, audio-device, or desktop-loop dependency. ROM ownership remains
 * with the caller, matching the existing SnesInit contract.
 */
typedef struct SnesHostMachineOps {
  void (*register_game)(void *context, const struct RtlGameInfo *game_info);
  void (*set_rom_path)(void *context, const char *rom_path);
  Snes *(*initialize)(void *context, uint8_t *rom, uint32_t rom_size);
} SnesHostMachineOps;

/* Returns NULL when required arguments are missing or engine initialization
 * fails. Calls register_game, set_rom_path, then initialize, in that order. */
Snes *snesrecomp_host_machine_boot(const SnesHostMachineOps *ops,
                                  void *context,
                                  const struct RtlGameInfo *game_info,
                                  const char *rom_path,
                                  uint8_t *rom,
                                  uint32_t rom_size);

#ifdef __cplusplus
}
#endif
