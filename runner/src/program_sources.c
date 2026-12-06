#include "program_sources.h"

#include <stdio.h>

static const SnesProgramSources *s_sources[SNES_PROGRAM_MODULE_MAX];
static unsigned s_source_count;

int snes_program_sources_register(const SnesProgramSources *sources) {
    if (!sources || !sources->program) {
        fprintf(stderr, "[program-sources] refusing metadata without a program\n");
        return 0;
    }
    for (unsigned i = 0; i < s_source_count; ++i) {
        if (s_sources[i]->program == sources->program) {
            fprintf(stderr, "[program-sources] duplicate program metadata\n");
            return 0;
        }
    }
    if (s_source_count == SNES_PROGRAM_MODULE_MAX) {
        fprintf(stderr, "[program-sources] registry is full\n");
        return 0;
    }
    s_sources[s_source_count++] = sources;
    return 1;
}

const SnesProgramSources *snes_program_sources_find(const SnesProgramModule *program) {
    for (unsigned i = 0; i < s_source_count; ++i)
        if (s_sources[i]->program == program) return s_sources[i];
    return NULL;
}
