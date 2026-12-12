/* Per-function differential tester (SNESRECOMP_FUNCDIFF, docs/FUNC_DIFF.md). */
#ifndef SNESRECOMP_AOT_FUNCDIFF_H
#define SNESRECOMP_AOT_FUNCDIFF_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Called by the frame driver at each frame boundary, before the frame runs.
 * With SNESRECOMP_FUNCDIFF set, runs the trials at the chosen boundary and
 * exits the process with 0 (no failure), 1 (a failure) or 2 (bad setup).
 * Otherwise returns false and costs one branch. */
bool aot_funcdiff_frame(void);

#ifdef __cplusplus
}
#endif

#endif
