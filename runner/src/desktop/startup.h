#pragma once

/* Preserve inherited redirection; otherwise use logging.ini or session logs. */
void SnesDesktopStartupLogging(const char *application_id, const char *env_prefix);
