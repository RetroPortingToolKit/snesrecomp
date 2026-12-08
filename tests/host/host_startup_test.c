#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "desktop/host_startup.h"
#include "desktop/host_clock.h"

static const struct RtlGameInfo *dummy_game_info(void) {
  return (const struct RtlGameInfo *)(uintptr_t)1;
}

int main(void) {
  SnesDesktopHostGame game = {0};
  SnesHostStartupInfo info;

  assert(!snesrecomp_host_startup_prepare(NULL, &info));
  assert(!snesrecomp_host_startup_prepare(&game, NULL));
  assert(!snesrecomp_host_startup_prepare(&game, &info));

  game.game_info = dummy_game_info();
  game.display_name = "Super Mario World";
  assert(snesrecomp_host_startup_prepare(&game, &info));
  assert(strcmp(info.window_title, "Super Mario World (Recompiled)") == 0);
  assert(strcmp(info.launcher_title, "Super Mario World — Launcher") == 0);
  assert(strcmp(info.build_version, "dev") == 0);
  assert(info.simulation_hz == SNES_HOST_NTSC_HZ);
  assert(info.frame_width == 256 && info.frame_height == 224);

  game.window_title = "SMW iPad";
  game.launcher_title = "SMW Online";
  game.build_version = "1.2.3";
  game.simulation_hz = 50.0;
  game.frame_width = 512;
  game.frame_height = 448;
  assert(snesrecomp_host_startup_prepare(&game, &info));
  assert(strcmp(info.window_title, "SMW iPad") == 0);
  assert(strcmp(info.launcher_title, "SMW Online") == 0);
  assert(strcmp(info.build_version, "1.2.3") == 0);
  assert(info.simulation_hz == 50.0);
  assert(info.frame_width == 512 && info.frame_height == 448);

  game.window_title = "";
  game.launcher_title = "";
  game.build_version = NULL;
  game.simulation_hz = -1.0;
  game.frame_width = 0;
  game.frame_height = -1;
  assert(snesrecomp_host_startup_prepare(&game, &info));
  assert(strcmp(info.window_title, "Super Mario World (Recompiled)") == 0);
  assert(strcmp(info.launcher_title, "Super Mario World — Launcher") == 0);
  assert(strcmp(info.build_version, "dev") == 0);
  assert(info.simulation_hz == SNES_HOST_NTSC_HZ);
  assert(info.frame_width == 256 && info.frame_height == 224);

  game.display_name = "";
  assert(!snesrecomp_host_startup_prepare(&game, &info));
  puts("host_startup: all checks passed");
  return 0;
}
