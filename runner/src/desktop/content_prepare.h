#pragma once

/* Run optional source-content preparation before the machine is created.
 * The callback owns content policy/errors; the host owns the responsive UI.
 * Zero means the player closed the loading window; no helper is killed. */
int SnesHostPrepareContent(const char *label, const char *path,
                          void (*prepare)(const char *path));
