#pragma once

#include "host_main.h"

/*
 * Platform-neutral normalization of the shared host's title descriptor.
 * Keep policy defaults here so platform entry points do not independently
 * invent window identity, simulation rate, or SNES field dimensions.
 */
typedef struct SnesHostStartupInfo {
  char window_title[128];
  char launcher_title[160];
  const char *build_version;
  double simulation_hz;
  int frame_width;
  int frame_height;
} SnesHostStartupInfo;

/* Returns zero for an incomplete descriptor; otherwise fills every field. */
int snesrecomp_host_startup_prepare(const SnesDesktopHostGame *game,
                                    SnesHostStartupInfo *out);
