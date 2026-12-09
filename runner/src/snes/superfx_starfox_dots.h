#ifndef SNESRECOMP_SUPERFX_STARFOX_DOTS_H
#define SNESRECOMP_SUPERFX_STARFOX_DOTS_H

#include "superfx.h"
#include "superfx_semantic_timing.h"

/* Whole original semantic grid/dust output, with original decisions retained
 * for the separately composed logical timing. Private result only. */
bool superfx_starfox_grid(SuperFxSemanticOutput *out,
                         SuperFxGridPointTiming points[225]);
bool superfx_starfox_dust(SuperFxSemanticOutput *out,
                         SuperFxDustTrialTiming *trials, uint32_t trial_capacity,
                         uint32_t *trial_count, SuperFxDustPointTiming points[120]);

#endif
