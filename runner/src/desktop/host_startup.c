#include "host_startup.h"

#include <stdio.h>
#include <string.h>

#include "host_clock.h"

int snesrecomp_host_startup_prepare(const SnesDesktopHostGame *game,
                                    SnesHostStartupInfo *out) {
  if (!game || !out || !game->game_info || !game->display_name ||
      !game->display_name[0])
    return 0;

  memset(out, 0, sizeof(*out));
  if (game->window_title && game->window_title[0])
    snprintf(out->window_title, sizeof(out->window_title), "%s",
             game->window_title);
  else
    snprintf(out->window_title, sizeof(out->window_title), "%s (Recompiled)",
             game->display_name);

  if (game->launcher_title && game->launcher_title[0])
    snprintf(out->launcher_title, sizeof(out->launcher_title), "%s",
             game->launcher_title);
  else
    snprintf(out->launcher_title, sizeof(out->launcher_title),
             "%s \xE2\x80\x94 Launcher", game->display_name);

  out->build_version = game->build_version ? game->build_version : "dev";
  out->simulation_hz = game->simulation_hz > 0
      ? game->simulation_hz : SNES_HOST_NTSC_HZ;
  out->frame_width = game->frame_width > 0 ? game->frame_width : 256;
  out->frame_height = game->frame_height > 0 ? game->frame_height : 224;
  return 1;
}
