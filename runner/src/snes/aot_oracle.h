/* Compiled-code oracle: compiled code checked against the interpreter while a
 * game runs, per call (SNESRECOMP_ORACLE=1) or per frame
 * (SNESRECOMP_ORACLE_FRAMES=1). See docs/ORACLE.md. */
#ifndef SNESRECOMP_AOT_ORACLE_H
#define SNESRECOMP_AOT_ORACLE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* How the frame driver runs one frame and keeps its own state (at most 256
 * bytes; the first `compared` bytes are the frame's result: where the CPU
 * resumes). */
typedef struct AotOracleFrameOps {
    void (*run)(void);
    void (*save)(void *out);
    void (*restore)(const void *in);
    size_t size;
    size_t compared;
} AotOracleFrameOps;

/* Called by the frame driver once per frame, in place of running it. Starts
 * the oracle on first use. Returns true when it ran the frame (per-frame
 * mode); false means the driver runs the frame itself. */
bool aot_oracle_frame(const AotOracleFrameOps *ops);

#ifdef __cplusplus
}
#endif

#endif
