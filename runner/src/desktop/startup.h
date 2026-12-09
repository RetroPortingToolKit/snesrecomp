#pragma once

/* Retain session logs while preserving inherited output destinations. */
void SnesDesktopStartupLogging(const char *application_id, const char *env_prefix);
/* Drain forwarding and restore inherited streams before relaunch or exit. */
void SnesDesktopFinishLogging(void);
