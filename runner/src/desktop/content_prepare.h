#pragma once
#ifdef __cplusplus
extern "C" {
#endif

/* Run optional source-content preparation before the machine is created.
 * The callback owns content policy/errors; the host owns the responsive UI.
 * Zero means the player closed the loading window; no helper is killed.
 * A missing worker runs on the calling thread; a missing window lets the
 * worker finish without UI. Both return 1, so stock still starts.
 * Reporting callbacks stay quiet until they call the notification below. */
int SnesHostPrepareContent(const char *label, const char *path,
                          void (*prepare)(const char *path), int reports_progress);
/* Called on the preparation worker when generation or cleanup actually starts.
 * Safe to pass as RunContentHelper's work_started callback. */
void SnesHostContentPreparationWorkStarted(void);
#ifdef __cplusplus
}
#endif
