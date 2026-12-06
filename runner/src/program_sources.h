#ifndef SNESRECOMP_PROGRAM_SOURCES_H
#define SNESRECOMP_PROGRAM_SOURCES_H

#include <stddef.h>
#include <stdint.h>
#include "program_module.h"

/* Generated metadata is separate from instruction bodies and original
 * dispatch/resume tables. Dependencies include proof-only producer nodes. */
typedef struct SnesSourceSpan {
    uint32_t offset, length, available;
    uint8_t sha256[32];
} SnesSourceSpan;

typedef struct SnesSourceBound {
    uint32_t end;
    uint8_t present;
} SnesSourceBound;

enum { SNES_SOURCE_COMPILED = 1, SNES_SOURCE_WHOLE_IMAGE = 2 };

typedef struct SnesSourceNode {
    uint32_t pc24;
    uint32_t span_start, span_count;
    uint32_t bound_start, bound_count;
    uint32_t dependency_start, dependency_count;
    uint32_t exact_size; /* UINT32_MAX: no exact-length constraint */
    uint8_t mx, flags;
    const char *name;
    RecompReturn (*function)(CpuState *);
} SnesSourceNode;

typedef struct SnesProgramSources {
    const SnesProgramModule *program;
    const SnesSourceNode *nodes;
    uint32_t node_count;
    const SnesSourceSpan *spans;
    uint32_t span_count;
    const uint32_t *node_spans;
    const SnesSourceBound *bounds;
    const uint32_t *dependencies;
    uint32_t image_size;
    uint8_t image_sha256[32], source_digest[32];
} SnesProgramSources;

#ifdef __cplusplus
extern "C" {
#endif

/* Registration stores the program pointer without reading its constructor-
 * initialized fields. Module/source constructor ordering is immaterial. */
int snes_program_sources_register(const SnesProgramSources *sources);
const SnesProgramSources *snes_program_sources_find(const SnesProgramModule *program);

#ifdef __cplusplus
}
#endif
#endif
