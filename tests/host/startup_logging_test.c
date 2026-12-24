/* Session log of the desktop host (runner/src/desktop/startup.c): one line
 * through the production logger. Built and run by
 * tests/v2/test_startup_logging.py, which looks for the files. */
#include <stdio.h>
#include "desktop/startup.h"

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    SnesDesktopStartupLogging("StartupLoggingFixture", "FIXTURE");
    fprintf(stderr, "err from %s\n", argv[1]);
    SnesDesktopFinishLogging();
    return 0;
}
