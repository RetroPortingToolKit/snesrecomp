#pragma once

/* Run optional source-content preparation before the machine is created.
 * The callback owns content policy/errors; the host owns the responsive UI.
 * Zero means the player closed the loading window; no helper is killed.
 * If the window or worker cannot be created, it prepares on the calling
 * thread without a window and returns 1, so stock still starts. */
int SnesHostPrepareContent(const char *label, const char *path,
                          void (*prepare)(const char *path));
