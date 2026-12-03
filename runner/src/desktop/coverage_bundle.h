#pragma once
#include <stdbool.h>
/* Shared normal-play capture. The title supplies only its visible mod predicate. */
bool SnesCoverageBundleStart(const char *title, const char *prefix);
void SnesCoverageBundleFinish(unsigned frames);
