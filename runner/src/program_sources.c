#include "program_sources.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sha256.h"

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

typedef struct SourceRequirement { uint32_t offset; const char *entry; } SourceRequirement;
static SourceRequirement s_requirements[256];
static unsigned s_requirement_count;
static struct { uint32_t offset, length; const char *entry; } s_origins[1024];
static unsigned s_origin_count;
static const SnesProgramSources *s_active;
static uint8_t *s_image, *s_span_bad, *s_own_bad, *s_bad;
static size_t s_image_size;
static char (*s_reasons)[96];
static DispatchEntry *s_dispatch;
static AotResumeEntry *s_resumes;
static unsigned s_invalidated, s_last_checks;
static char s_fingerprint[65];

void snes_program_sources_begin(void) {
    /* Stop referring to owned tables before freeing them. */
    if (s_active) {
        const SnesProgramModule *p = s_active->program;
        cpu_select_program(p->dispatch, p->dispatch_count, p->guards, p->guard_count);
        cpu_select_program_resumes(p->resumes, p->resume_count);
    }
    free(s_span_bad); free(s_own_bad); free(s_bad); free(s_reasons);
    free(s_dispatch); free(s_resumes);
    s_span_bad = s_own_bad = s_bad = NULL; s_reasons = NULL;
    s_dispatch = NULL; s_resumes = NULL; s_active = NULL; s_image = NULL;
    s_image_size = 0; s_origin_count = s_requirement_count = s_invalidated = s_last_checks = 0;
    s_fingerprint[0] = 0;
}

static int overlaps(size_t a, size_t n, size_t b, size_t m) {
    return n && m && a < b + m && b < a + n;
}

static int excluded_function(RecompReturn (*fn)(CpuState *)) {
    for (unsigned i = 0; i < s_active->node_count; ++i)
        if (s_bad[i] && s_active->nodes[i].function == fn) return 1;
    return 0;
}

static void select_tables(const uint8_t image_hash[32]) {
    const SnesProgramSources *s = s_active;
    const SnesProgramModule *p = s->program;
    memcpy(s_bad, s_own_bad, s->node_count);
    int changed;
    do {
        changed = 0;
        for (unsigned i = 0; i < s->node_count; ++i) {
            if (s_bad[i]) continue;
            const SnesSourceNode *n = s->nodes + i;
            for (unsigned j = 0; j < n->dependency_count; ++j) {
                unsigned dep = s->dependencies[n->dependency_start + j];
                if (s_bad[dep]) {
                    s_bad[i] = 1; changed = 1;
                    char cause[96]; memcpy(cause, s_reasons[dep], sizeof(cause));
                    snprintf(s_reasons[i], 96, "%.38s via %.48s", cause, s->nodes[dep].name);
                    break;
                }
            }
        }
    } while (changed);
    s_invalidated = 0;
    for (unsigned i = 0; i < s->node_count; ++i)
        if (s_bad[i] && (s->nodes[i].flags & SNES_SOURCE_COMPILED)) ++s_invalidated;
    if (!s_invalidated) {
        /* The unchanged image keeps the very same table pointers. */
        cpu_select_program(p->dispatch, p->dispatch_count, p->guards, p->guard_count);
        cpu_select_program_resumes(p->resumes, p->resume_count);
    } else {
        memcpy(s_dispatch, p->dispatch, p->dispatch_count * sizeof(*s_dispatch));
        for (unsigned i = 0; i < p->dispatch_count; ++i)
            for (unsigned mx = 0; mx < 4; ++mx)
                if (s_dispatch[i].variant[mx] && excluded_function(s_dispatch[i].variant[mx]))
                    s_dispatch[i].variant[mx] = NULL;
        unsigned count = 0;
        for (unsigned i = 0; i < p->resume_count; ++i)
            if (!excluded_function(p->resumes[i].fn)) s_resumes[count++] = p->resumes[i];
        cpu_select_program(s_dispatch, p->dispatch_count, p->guards, p->guard_count);
        cpu_select_program_resumes(s_resumes, count);
    }
    /* Canonical bytes, independent of pointers, host ABI and registration
     * order. The same build, loaded image and required callbacks agree. */
    uint8_t *key = malloc(64 + s->node_count), digest[32];
    if (!key) { fprintf(stderr, "[program-sources] fingerprint allocation failed\n"); abort(); }
    memcpy(key, s->source_digest, 32); memcpy(key + 32, image_hash, 32);
    memcpy(key + 64, s_bad, s->node_count);
    sha256_compute(key, 64 + s->node_count, digest); free(key);
    for (unsigned i = 0; i < 32; ++i) snprintf(s_fingerprint + i * 2, 3, "%02x", digest[i]);
}

static void refresh(const char *entry, const uint8_t *touched) {
    const SnesProgramSources *s = s_active;
    uint8_t hash[32];
    sha256_compute(s_image, s_image_size, hash);
    int whole_bad = s_image_size != s->image_size || memcmp(hash, s->image_sha256, 32);
    s_last_checks = 0;
    for (unsigned i = 0; i < s->span_count; ++i) {
        if (touched && !touched[i]) continue;
        const SnesSourceSpan *span = s->spans + i;
        size_t available = span->offset < s_image_size ? s_image_size - span->offset : 0;
        if (available > span->length) available = span->length;
        uint8_t digest[32];
        sha256_compute(available ? s_image + span->offset : s_image, available, digest);
        s_span_bad[i] = available != span->available || memcmp(digest, span->sha256, 32);
        ++s_last_checks;
    }
    for (unsigned i = 0; i < s->node_count; ++i) {
        const SnesSourceNode *n = s->nodes + i;
        /* A named uncertifiable node is certified by its exact original
         * image, including any virtual analysis-buffer suffix. Those
         * predicates are not predicates on raw cartridge length. */
        if ((n->flags & SNES_SOURCE_WHOLE_IMAGE) && !whole_bad && !s_requirement_count) {
            s_own_bad[i] = 0; s_reasons[i][0] = 0; continue;
        }
        int bad = ((n->flags & SNES_SOURCE_WHOLE_IMAGE) && (whole_bad || s_requirement_count)) ||
            (n->exact_size != UINT32_MAX && n->exact_size != s_image_size);
        const char *why = (n->flags & SNES_SOURCE_WHOLE_IMAGE) && s_requirement_count
            ? s_requirements[0].entry : entry;
        int named = 0;
        for (unsigned j = 0; j < n->span_count; ++j) {
            unsigned id = s->node_spans[n->span_start + j];
            const SnesSourceSpan *span = s->spans + id;
            if (s_span_bad[id]) {
                bad = 1;
                for (unsigned k = 0; !named && k < s_origin_count; ++k)
                    if (overlaps(span->offset, span->length, s_origins[k].offset, s_origins[k].length)) {
                        why = s_origins[k].entry; named = 1;
                    }
            }
            for (unsigned k = 0; k < s_requirement_count; ++k)
                if (overlaps(span->offset, span->length, s_requirements[k].offset, 1)) {
                    bad = 1; why = s_requirements[k].entry;
                }
        }
        for (unsigned j = 0; j < n->bound_count; ++j) {
            const SnesSourceBound *b = s->bounds + n->bound_start + j;
            if ((b->end <= s_image_size) != b->present) bad = 1;
        }
        s_own_bad[i] = (uint8_t)bad;
        if (bad) snprintf(s_reasons[i], 96, "%s", why ? why : "loaded image");
        else s_reasons[i][0] = 0;
    }
    select_tables(hash);
}

int snes_program_sources_apply(const SnesProgramModule *program,
                               uint8_t *image, size_t size, const char *entry) {
    if (!program) program = snes_program_module_find("main");
    const SnesProgramSources *s = snes_program_sources_find(program);
    if (!s || !image || !size) {
        fprintf(stderr, "[program-sources] no complete metadata for selected program\n");
        return 0;
    }
    if (s_active) {
        if (s_active != s || s_image != image || s_image_size != size) return 0;
        refresh(entry, NULL); return 1;
    }
    s_span_bad = calloc(s->span_count ? s->span_count : 1, 1);
    s_own_bad = calloc(s->node_count ? s->node_count : 1, 1);
    s_bad = calloc(s->node_count ? s->node_count : 1, 1);
    s_reasons = calloc(s->node_count ? s->node_count : 1, sizeof(*s_reasons));
    s_dispatch = calloc(program->dispatch_count ? program->dispatch_count : 1, sizeof(*s_dispatch));
    s_resumes = calloc(program->resume_count ? program->resume_count : 1, sizeof(*s_resumes));
    if (!s_span_bad || !s_own_bad || !s_bad || !s_reasons || !s_dispatch || !s_resumes) {
        snes_program_sources_begin(); return 0;
    }
    s_active = s; s_image = image; s_image_size = size;
    refresh(entry, NULL);
    fprintf(stderr, "[program-sources] %s excluded=%u/%u fingerprint=%s\n",
            program->id, s_invalidated, s->node_count, s_fingerprint);
    return 1;
}

int snes_program_sources_require_interpreter(uint32_t offset, const char *entry) {
    for (unsigned i = 0; i < s_requirement_count; ++i)
        if (s_requirements[i].offset == offset) return 1;
    if (s_requirement_count == 256) return 0;
    s_requirements[s_requirement_count++] = (SourceRequirement){offset, entry};
    if (s_active) {
        /* Hook activation changes no bytes, so no span digest is re-read. */
        uint8_t *none = calloc(s_active->span_count ? s_active->span_count : 1, 1);
        if (!none) abort();
        refresh(entry, none); free(none);
    }
    return 1;
}

int snes_program_sources_describe_range(uint32_t offset, uint32_t length, const char *entry) {
    if (!length || !entry || length > UINT32_MAX - offset) return 0;
    for (unsigned i = 0; i < s_origin_count; ++i)
        if (s_origins[i].offset == offset && s_origins[i].length == length &&
            !strcmp(s_origins[i].entry, entry)) return 1;
    if (s_origin_count == 1024) return 0;
    s_origins[s_origin_count].offset = offset;
    s_origins[s_origin_count].length = length;
    s_origins[s_origin_count++].entry = entry;
    return 1;
}

const char *snes_program_sources_fingerprint(void) { return s_fingerprint; }
unsigned snes_program_sources_invalidated(void) { return s_invalidated; }
unsigned snes_program_sources_last_span_checks(void) { return s_last_checks; }
void snes_program_sources_report(FILE *out) {
    if (!s_active) return;
    fprintf(out, "[program-sources] exit excluded=%u fingerprint=%s\n", s_invalidated, s_fingerprint);
    for (unsigned i = 0; i < s_active->node_count; ++i)
        if (s_bad[i] && (s_active->nodes[i].flags & SNES_SOURCE_COMPILED))
            fprintf(out, "[program-sources] invalidated %s: %s\n", s_active->nodes[i].name, s_reasons[i]);
}

int snes_program_sources_capture(const char *prefix) {
    if (!s_active || !prefix || !*prefix) return 0;
    char path[1024];
    if (snprintf(path, sizeof(path), "%s.rom", prefix) >= (int)sizeof(path)) return 0;
    FILE *file = fopen(path, "wb");
    if (!file) return 0;
    int ok = fwrite(s_image, 1, s_image_size, file) == s_image_size;
    if (fclose(file)) ok = 0;
    if (!ok || snprintf(path, sizeof(path), "%s.json", prefix) >= (int)sizeof(path)) return 0;
    file = fopen(path, "wb");
    if (!file) return 0;
    fprintf(file, "{\"module\":\"%s\",\"image_size\":%llu,\"fingerprint\":\"%s\",\"required_offsets\":[",
        s_active->program->id, (unsigned long long)s_image_size, s_fingerprint);
    for (unsigned i = 0; i < s_requirement_count; ++i)
        fprintf(file, "%s%u", i ? "," : "", s_requirements[i].offset);
    fprintf(file, "],\"invalidated\":[");
    unsigned count = 0;
    for (unsigned i = 0; i < s_active->node_count; ++i)
        if (s_bad[i] && (s_active->nodes[i].flags & SNES_SOURCE_COMPILED))
            fprintf(file, "%s\"%06X:M%uX%u\"", count++ ? "," : "",
                s_active->nodes[i].pc24, s_active->nodes[i].mx >> 1, s_active->nodes[i].mx & 1);
    fprintf(file, "]}\n");
    ok = !ferror(file); if (fclose(file)) ok = 0;
    return ok;
}

int snes_image_edit_begin(SnesImageEdit *edit, uint8_t *image, size_t size,
                           const char *entry) {
    memset(edit, 0, sizeof(*edit));
    if (!image || !size) return 0;
    edit->expected = malloc(size); edit->data = malloc(size);
    if (!edit->expected || !edit->data) { snes_image_edit_cancel(edit); return 0; }
    edit->image = image; edit->size = size; edit->entry = entry;
    memcpy(edit->expected, image, size); memcpy(edit->data, image, size);
    return 1;
}

void snes_image_edit_cancel(SnesImageEdit *edit) {
    free(edit->expected); free(edit->data); memset(edit, 0, sizeof(*edit));
}

int snes_image_edit_commit(SnesImageEdit *edit) {
    if (!edit->image || !edit->expected || !edit->data ||
        memcmp(edit->image, edit->expected, edit->size)) {
        fprintf(stderr, "[program-sources] guarded image edit conflict\n");
        snes_image_edit_cancel(edit); return 0;
    }
    uint8_t *touched = NULL;
    int active = s_active && s_image == edit->image;
    if (active) {
        if (s_image_size != edit->size) { snes_image_edit_cancel(edit); return 0; }
        touched = calloc(s_active->span_count ? s_active->span_count : 1, 1);
        if (!touched) { snes_image_edit_cancel(edit); return 0; }
    }
    int changed = 0;
    for (size_t at = 0; at < edit->size;) {
        if (edit->expected[at] == edit->data[at]) { ++at; continue; }
        size_t start = at++;
        while (at < edit->size && edit->expected[at] != edit->data[at]) ++at;
        if (active)
            for (unsigned i = 0; i < s_active->span_count; ++i)
                if (overlaps(s_active->spans[i].offset, s_active->spans[i].length, start, at - start)) touched[i] = 1;
        memcpy(edit->image + start, edit->data + start, at - start);
        changed = 1;
    }
    if (active && changed) refresh(edit->entry, touched);
    else s_last_checks = 0;
    free(touched); snes_image_edit_cancel(edit); return 1;
}
