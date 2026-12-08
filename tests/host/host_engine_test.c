#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "desktop/host_engine.h"

static int sequence;
static const struct RtlGameInfo *registered_game;
static const char *registered_rom_path;
static const uint8_t *initialized_rom;
static uint32_t initialized_rom_size;
static int guest_frames;
static uint32_t last_input;
static bool admit_frame = true;
static Snes *machine = (Snes *)(uintptr_t)1;

void RtlRegisterGame(const struct RtlGameInfo *game_info) {
  assert(sequence++ == 0);
  registered_game = game_info;
}
void msu1_set_rom_path(const char *rom_path) {
  assert(sequence++ == 1);
  registered_rom_path = rom_path;
}
Snes *SnesInit(const uint8_t *rom, int rom_size) {
  assert(sequence++ == 2);
  initialized_rom = rom;
  initialized_rom_size = (uint32_t)rom_size;
  return machine;
}
bool RtlRunFrame(uint32_t inputs) {
  guest_frames++;
  last_input = inputs;
  return admit_frame;
}
int main(void) {
  const struct RtlGameInfo *game_info =
      (const struct RtlGameInfo *)(uintptr_t)1;
  uint8_t rom[] = {1, 2, 3};
  assert(!snesrecomp_host_engine_boot(NULL, "game.sfc", rom, sizeof(rom)));
  assert(!snesrecomp_host_engine_boot(game_info, NULL, rom, sizeof(rom)));
  assert(!snesrecomp_host_engine_boot(game_info, "game.sfc", NULL, sizeof(rom)));
  assert(!snesrecomp_host_engine_boot(game_info, "game.sfc", rom, 0));
  assert(sequence == 0);
  assert(snesrecomp_host_engine_boot(game_info, "game.sfc", rom,
                                     sizeof(rom)) == machine);
  assert(sequence == 3 && registered_game == game_info);
  assert(registered_rom_path && strcmp(registered_rom_path, "game.sfc") == 0);
  assert(initialized_rom == rom && initialized_rom_size == sizeof(rom));
  assert(snesrecomp_host_engine_run_frame(0x12345678u) == 1);
  assert(guest_frames == 1 && last_input == 0x12345678u);
  admit_frame = false;
  assert(snesrecomp_host_engine_run_frame(0x87654321u) == 0);
  assert(guest_frames == 2 && last_input == 0x87654321u);
  puts("host_engine: all checks passed");
  return 0;
}
