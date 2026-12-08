#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "desktop/host_machine.h"

typedef struct TestContext {
  int sequence;
  const struct RtlGameInfo *registered;
  const char *rom_path;
  uint8_t *rom;
  uint32_t rom_size;
  Snes *machine;
} TestContext;

static void register_game(void *opaque, const struct RtlGameInfo *info) {
  TestContext *ctx = (TestContext *)opaque;
  assert(ctx->sequence++ == 0);
  ctx->registered = info;
}

static void set_rom_path(void *opaque, const char *path) {
  TestContext *ctx = (TestContext *)opaque;
  assert(ctx->sequence++ == 1);
  ctx->rom_path = path;
}

static Snes *initialize(void *opaque, uint8_t *rom, uint32_t size) {
  TestContext *ctx = (TestContext *)opaque;
  assert(ctx->sequence++ == 2);
  ctx->rom = rom;
  ctx->rom_size = size;
  return ctx->machine;
}

int main(void) {
  const struct RtlGameInfo *game_info =
      (const struct RtlGameInfo *)(uintptr_t)1;
  uint8_t rom[] = {0x01, 0x02, 0x03};
  const SnesHostMachineOps ops = {
    register_game, set_rom_path, initialize
  };
  TestContext ctx = {0};
  ctx.machine = (Snes *)(uintptr_t)1;

  assert(snesrecomp_host_machine_boot(NULL, &ctx, game_info, "game.sfc",
                                      rom, sizeof(rom)) == NULL);
  assert(snesrecomp_host_machine_boot(&ops, &ctx, game_info, "game.sfc",
                                      rom, sizeof(rom)) == ctx.machine);
  assert(ctx.sequence == 3);
  assert(ctx.registered == game_info);
  assert(ctx.rom_path != NULL && ctx.rom_path[0] == 'g');
  assert(ctx.rom == rom && ctx.rom_size == sizeof(rom));

  puts("host_machine: all checks passed");
  return 0;
}
