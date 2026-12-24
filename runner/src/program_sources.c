#include "program_sources.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sha256.h"
#include "snes/exhirom.h"
#include "common_cpu_infra.h"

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
/* Exclusion reasons: room for a span, its edit origin and a routine name. */
#define SOURCE_REASON_LEN 192
static uint8_t *s_image, *s_span_bad, *s_own_bad, *s_bad;
static size_t s_image_size;
static char (*s_reasons)[SOURCE_REASON_LEN];
static DispatchEntry *s_dispatch;
static AotResumeEntry *s_resumes;
static unsigned s_invalidated, s_last_checks;
static char s_fingerprint[65];
static uint8_t s_image_hash[32];
/* The digest the first selection after _begin saw: the image as loaded. */
static uint8_t s_loaded_hash[32];
static int s_loaded_known;
static const SnesProgramModule *s_selected_program;
static unsigned s_last_image_hashes, s_unsafe_commits, s_selection_generation;
/* Host cache lifetime only; never reset to a reused machine's initial value. */
static uint64_t s_image_data_generation;
static unsigned s_dropped_labels;
static int s_forced_interpreter, s_program_bad, s_warned;
static char s_fallback_reason[SOURCE_REASON_LEN], s_program_reason[SOURCE_REASON_LEN];
static char (*s_span_reasons)[SOURCE_REASON_LEN];
/* Byte-derived exclusion only (no interpreter-callback requirements); the
 * own verdict feeds snes_program_sources_code_state, with a coverage index
 * built on first use (program_source_cover.c). */
static uint8_t *s_image_own_bad;
static char (*s_image_reasons)[SOURCE_REASON_LEN];
static SnesSourceCoverIndex *s_cover;
/* Process-lifetime: not cleared by snes_program_sources_begin. */
static SnesImageEditObserver s_observers[8];
static unsigned s_observer_count;
static const DispatchEntry interpreter_dispatch[1] = {{0}};
static const AotResumeEntry interpreter_resumes[1] = {{0}};
static const RamRoutineGuard interpreter_guards[1] = {{0}};
static int native_callers(void) {
    /* The diagnostic stack also contains interpreter attribution scopes and
     * host stubs. Only a generated native frame can hold the old C body. */
    for (int i = 0; i < g_recomp_stack_top; ++i) {
        uint16_t entry_s; uint8_t hrv; int tail;
        if (cpu_entry_frame(i, &entry_s, &hrv, &tail)) return 1;
    }
    return 0;
}

static void warning(const char *reason) {
    if (!s_warned) {
        fprintf(stderr, "[program-sources] %s; using counted interpreter fallback\n", reason);
        s_warned = 1;
    }
}

static void image_hash(void) {
    static const uint8_t empty;
    sha256_compute(s_image ? s_image : &empty, s_image ? s_image_size : 0, s_image_hash);
    ++s_last_image_hashes;
}

static void interpreter_tables(const char *reason) {
    cpu_select_program(interpreter_dispatch, 0, interpreter_guards, 0);
    cpu_select_program_resumes(interpreter_resumes, 0);
    s_invalidated = 0;
    if (s_active) for (unsigned i = 0; i < s_active->node_count; ++i) {
        if (s_bad) { if (!s_bad[i]) ++s_selection_generation; s_bad[i] = 1; }
        if (s_reasons) snprintf(s_reasons[i], SOURCE_REASON_LEN, "%s", reason);
        if (s_active->nodes[i].flags & SNES_SOURCE_COMPILED) ++s_invalidated;
    }
    uint8_t key[96] = {0}, digest[32];
    if (s_active) memcpy(key, s_active->source_digest, 32);
    else if (s_selected_program && s_selected_program->id)
        sha256_compute((const uint8_t *)s_selected_program->id, strlen(s_selected_program->id), key);
    memcpy(key + 32, s_image_hash, 32);
    sha256_compute((const uint8_t *)"interpreter-only", 16, key + 64);
    sha256_compute(key, sizeof(key), digest);
    for (unsigned i = 0; i < 32; ++i) snprintf(s_fingerprint + i * 2, 3, "%02x", digest[i]);
}

void snes_program_sources_interpreter_only(const char *reason) {
    if (!s_forced_interpreter)
        snprintf(s_fallback_reason, sizeof(s_fallback_reason), "%s", reason ? reason : "source metadata unavailable");
    s_forced_interpreter = 1;
    warning(s_fallback_reason);
    interpreter_tables(s_fallback_reason);
}

void snes_program_sources_begin(void) {
    ++s_image_data_generation;
    /* Stop referring to owned tables before freeing them. */
    if (s_selected_program) {
        const SnesProgramModule *p = s_selected_program;
        cpu_select_program(p->dispatch, p->dispatch_count, p->guards, p->guard_count);
        cpu_select_program_resumes(p->resumes, p->resume_count);
    }
    free(s_span_bad); free(s_own_bad); free(s_bad); free(s_reasons);
    free(s_dispatch); free(s_resumes); free(s_span_reasons);
    free(s_image_own_bad); free(s_image_reasons); snes_source_cover_index_free(s_cover);
    s_image_own_bad = NULL; s_image_reasons = NULL;
    s_cover = NULL;
    s_span_bad = s_own_bad = s_bad = NULL; s_reasons = NULL;
    s_dispatch = NULL; s_resumes = NULL; s_active = NULL; s_image = NULL;
    s_selected_program = NULL; s_span_reasons = NULL;
    s_image_size = 0; s_origin_count = s_requirement_count = s_invalidated = s_last_checks = 0;
    s_fingerprint[0] = 0;
    memset(s_image_hash, 0, sizeof(s_image_hash));
    s_loaded_known = 0;
    s_last_image_hashes = s_unsafe_commits = s_selection_generation = s_dropped_labels = 0;
    s_forced_interpreter = s_program_bad = s_warned = 0;
    s_fallback_reason[0] = s_program_reason[0] = 0;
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
    if (s_forced_interpreter || s_program_bad) {
        interpreter_tables(s_forced_interpreter ? s_fallback_reason : s_program_reason);
        return;
    }
    uint8_t old_mask[32], new_mask[32];
    sha256_compute(s_bad, s->node_count, old_mask);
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
                    char cause[SOURCE_REASON_LEN]; memcpy(cause, s_reasons[dep], sizeof(cause));
                    snprintf(s_reasons[i], SOURCE_REASON_LEN, "%.100s via %.48s", cause, s->nodes[dep].name);
                    break;
                }
            }
        }
    } while (changed);
    sha256_compute(s_bad, s->node_count, new_mask);
    if (memcmp(old_mask, new_mask, 32)) ++s_selection_generation;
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
    if (!key) { snes_program_sources_interpreter_only("fingerprint allocation failed"); return; }
    memcpy(key, s->source_digest, 32); memcpy(key + 32, image_hash, 32);
    memcpy(key + 64, s_bad, s->node_count);
    sha256_compute(key, 64 + s->node_count, digest); free(key);
    for (unsigned i = 0; i < 32; ++i) snprintf(s_fingerprint + i * 2, 3, "%02x", digest[i]);
}

static uint8_t program_byte(size_t at) { return at < s_image_size ? s_image[at] : 0; }
static unsigned program_word(size_t at) { return program_byte(at) | (unsigned)program_byte(at + 1) << 8; }

static int header_score(size_t base, unsigned nibble, size_t logical_size) {
    if (base + 0x40 > logical_size) return -1;
    int score = (program_byte(base + 0x15) & 15) == nibble ? 4 : 0;
    unsigned reset = program_word(base + 0x3c);
    if (reset >= 0x8000 && reset != 0xffff) score += 2;
    if ((program_word(base + 0x1c) ^ program_word(base + 0x1e)) == 0xffff) score += 2;
    return score;
}

static void check_program_facts(void) {
    const SnesProgramFacts *facts = s_active->facts;
    /* Materialized RAM captures are fixed generator inputs, not cartridge
     * growth. Only the available header bytes and resulting decisions matter. */
    size_t logical_size = s_image_size > facts->mapping_buffer_size ? s_image_size : facts->mapping_buffer_size;
    unsigned mapping = 0;
    if (plain_exhirom_header(s_image, s_image_size)) mapping = 4;
    else if (logical_size >= 0x8000 && program_byte(0x7fd5) == 0x23 &&
        (program_byte(0x7fd6) == 0x34 || program_byte(0x7fd6) == 0x35)) mapping = 3;
    else if (header_score(0xffc0, 1, logical_size) > header_score(0x7fc0, 0, logical_size)) mapping = 1;
    else if (logical_size > 0x400000) mapping = 2;
    s_program_bad = 0; s_program_reason[0] = 0;
    if (mapping == 4 && s_image_size != s_active->image_size) {
        s_program_bad = 1;
        snprintf(s_program_reason, SOURCE_REASON_LEN, "ExHiROM image size changed physical mirrors");
    } else if (mapping != facts->mapping) {
        s_program_bad = 1;
        snprintf(s_program_reason, SOURCE_REASON_LEN, "program mapping changed (%u -> %u)", facts->mapping, mapping);
    } else {
        static const unsigned relative[] = {0x1c, 0x0a, 0x0e, 0x1a, 0x1e};
        size_t base = mapping == 4 ? 0x40ffe0 : mapping == 1 ? 0xffe0 : 0x7fe0;
        for (unsigned i = 0; i < 5; ++i) {
            unsigned pc = base + relative[i] + 2 <= s_image_size ? program_word(base + relative[i]) : 0;
            if (pc == 0xffff) pc = 0;
            if (pc != facts->vectors[i]) {
                s_program_bad = 1;
                snprintf(s_program_reason, SOURCE_REASON_LEN, "program vector/root at 0x%lx changed (%04x -> %04x)",
                         (unsigned long)(base + relative[i]), facts->vectors[i], pc);
                break;
            }
        }
    }
    if (s_program_bad) warning(s_program_reason);
}

static void refresh(const char *entry, const uint8_t *touched, int bytes_changed) {
    const SnesProgramSources *s = s_active;
    s_last_image_hashes = 0;
    if (bytes_changed) { image_hash(); check_program_facts(); }
    int whole_bad = s_image_size != s->image_size || memcmp(s_image_hash, s->image_sha256, 32);
    s_last_checks = 0;
    for (unsigned i = 0; i < s->span_count; ++i) {
        if (touched && !touched[i]) continue;
        const SnesSourceSpan *span = s->spans + i;
        size_t available = span->offset < s_image_size ? s_image_size - span->offset : 0;
        if (available > span->length) available = span->length;
        uint8_t digest[32];
        sha256_compute(available ? s_image + span->offset : s_image, available, digest);
        int bad = available != span->available || memcmp(digest, span->sha256, 32);
        if (!bad) s_span_reasons[i][0] = 0;
        else if (!s_span_bad[i]) {
            const char *origin = NULL;
            for (unsigned k = 0; k < s_origin_count; ++k)
                if (overlaps(span->offset, span->length, s_origins[k].offset, s_origins[k].length)) {
                    origin = s_origins[k].entry; break;
                }
            snprintf(s_span_reasons[i], SOURCE_REASON_LEN, "span 0x%x+0x%x differs%s%.110s", span->offset, span->length,
                     origin ? ": " : "", origin ? origin : "");
        }
        s_span_bad[i] = (uint8_t)bad;
        ++s_last_checks;
    }
    for (unsigned i = 0; i < s->node_count; ++i) {
        const SnesSourceNode *n = s->nodes + i;
        s_own_bad[i] = 0; s_reasons[i][0] = 0;
        const char *callback = NULL;
        for (unsigned k = 0; k < s_requirement_count && !callback; ++k) {
            /* A postprocessed/out-of-tree native body has no trustworthy
             * instruction footprint. Proof-only nodes are not such bodies. */
            if ((n->flags & (SNES_SOURCE_COMPILED | SNES_SOURCE_UNKNOWN_INSTRUCTIONS)) && !n->instruction_count)
                callback = s_requirements[k].entry;
            for (unsigned j = 0; j < n->instruction_count && !callback; ++j) {
                const SnesSourceInstruction *instruction = s->instructions + n->instruction_start + j;
                if (overlaps(instruction->offset, instruction->length, s_requirements[k].offset, 1))
                    callback = s_requirements[k].entry;
            }
        }
        /* The image's own verdict, independent of interpreter callbacks
         * (snes_program_sources_code_state reports only this one). */
        char *why = s_image_reasons[i];
        why[0] = 0;
        int bad = 0;
        /* Virtual analysis-buffer predicates of a WHOLE node need not hold
         * on raw cartridge length when its original image is unchanged. */
        if ((n->flags & SNES_SOURCE_WHOLE_IMAGE) && !whole_bad) {
            /* unchanged */
        } else {
            if ((n->flags & SNES_SOURCE_WHOLE_IMAGE) && whole_bad) {
                bad = 1;
                snprintf(why, SOURCE_REASON_LEN, "whole-image dependency: %.130s",
                         n->reason && *n->reason ? n->reason : "uncertified body; image changed");
            } else if (n->exact_size != UINT32_MAX && n->exact_size != s_image_size) {
                bad = 1;
                snprintf(why, SOURCE_REASON_LEN, "exact image size changed (%u -> %llu)",
                         n->exact_size, (unsigned long long)s_image_size);
            }
            for (unsigned j = 0; j < n->span_count; ++j) {
                unsigned id = s->node_spans[n->span_start + j];
                if (s_span_bad[id] && !bad) { bad = 1; snprintf(why, SOURCE_REASON_LEN, "%s", s_span_reasons[id]); }
            }
            for (unsigned j = 0; j < n->bound_count; ++j) {
                const SnesSourceBound *b = s->bounds + n->bound_start + j;
                if ((b->end <= s_image_size) != b->present && !bad) {
                    bad = 1;
                    snprintf(why, SOURCE_REASON_LEN, "image bound 0x%x changed (%s -> %s)", b->end,
                             b->present ? "present" : "absent", b->end <= s_image_size ? "present" : "absent");
                }
            }
        }
        s_image_own_bad[i] = (uint8_t)bad;
        if (callback) {
            s_own_bad[i] = 1;
            snprintf(s_reasons[i], SOURCE_REASON_LEN, "interpreter instruction callback: %.120s", callback);
            continue;
        }
        s_own_bad[i] = (uint8_t)bad;
        if (bad) memcpy(s_reasons[i], why, SOURCE_REASON_LEN);
    }
    (void)entry;
    select_tables(s_image_hash);
}

static int apply_selection(const SnesProgramModule *program,
                           uint8_t *image, size_t size, const char *entry) {
    if (!program) program = snes_program_module_find("main");
    s_selected_program = program;
#if SNESRECOMP_TRACE
    /* Developer-only reference selection. It uses the same named, counted
     * floor as a failed source certificate; it never disables the interpreter
     * or exposes a player setting, and is absent from release builds. */
    const char *reference = getenv("SNESRECOMP_PROGRAM_FALLBACK");
    if (!s_forced_interpreter && reference && !strcmp(reference, "interpreter"))
        snes_program_sources_interpreter_only("developer reference: interpreter");
#endif
    const SnesProgramSources *s = snes_program_sources_find(program);
    if (!s || !s->facts || !image || !size) {
        s_image = image; s_image_size = size; image_hash();
        snes_program_sources_interpreter_only("no complete metadata for selected program");
        return 1;
    }
    if (s_active) {
        if (s_active != s || s_image != image || s_image_size != size) {
            s_image = image; s_image_size = size; image_hash();
            snes_program_sources_interpreter_only("program/image pointer or size changed after selection");
            return 1;
        }
        if (s_forced_interpreter) { image_hash(); interpreter_tables(s_fallback_reason); return 1; }
        refresh(entry, NULL, 1); return 1;
    }
    s_span_bad = calloc(s->span_count ? s->span_count : 1, 1);
    s_own_bad = calloc(s->node_count ? s->node_count : 1, 1);
    s_bad = calloc(s->node_count ? s->node_count : 1, 1);
    s_reasons = calloc(s->node_count ? s->node_count : 1, sizeof(*s_reasons));
    s_span_reasons = calloc(s->span_count ? s->span_count : 1, sizeof(*s_span_reasons));
    s_dispatch = calloc(program->dispatch_count ? program->dispatch_count : 1, sizeof(*s_dispatch));
    s_resumes = calloc(program->resume_count ? program->resume_count : 1, sizeof(*s_resumes));
    s_image_own_bad = calloc(s->node_count ? s->node_count : 1, 1);
    s_image_reasons = calloc(s->node_count ? s->node_count : 1, sizeof(*s_image_reasons));
    s_active = s; s_image = image; s_image_size = size;
    if (!s_span_bad || !s_own_bad || !s_bad || !s_reasons || !s_span_reasons || !s_dispatch || !s_resumes ||
        !s_image_own_bad || !s_image_reasons) {
        image_hash(); snes_program_sources_interpreter_only("source selection allocation failed"); return 1;
    }
    if (s_forced_interpreter) { image_hash(); interpreter_tables(s_fallback_reason); return 1; }
    refresh(entry, NULL, 1);
    fprintf(stderr, "[program-sources] %s excluded=%u/%u fingerprint=%s\n",
            program->id, s_invalidated, s->node_count, s_fingerprint);
    return 1;
}

int snes_program_sources_apply(const SnesProgramModule *program,
                               uint8_t *image, size_t size, const char *entry) {
    int applied = apply_selection(program, image, size, entry);
    if (!s_loaded_known) {
        memcpy(s_loaded_hash, s_image_hash, sizeof(s_loaded_hash));
        s_loaded_known = 1;
    }
    return applied;
}

int snes_program_sources_require_interpreter(uint32_t offset, const char *entry) {
    for (unsigned i = 0; i < s_requirement_count; ++i)
        if (s_requirements[i].offset == offset) return 1;
    if (s_requirement_count == 256) {
        snes_program_sources_interpreter_only("interpreter requirement capacity exceeded"); return 1;
    }
    s_requirements[s_requirement_count++] = (SourceRequirement){offset, entry};
    if (s_active && !s_forced_interpreter) {
        /* Hook activation changes no bytes, so no span digest is re-read. */
        uint8_t *none = calloc(s_active->span_count ? s_active->span_count : 1, 1);
        if (!none) { snes_program_sources_interpreter_only("requirement selection allocation failed"); return 1; }
        refresh(entry, none, 0); free(none);
    }
    return 1;
}

int snes_program_sources_describe_range(uint32_t offset, uint32_t length, const char *entry) {
    if (!length || !entry || length > UINT32_MAX - offset) return 1;
    for (unsigned i = 0; i < s_origin_count; ++i)
        if (s_origins[i].offset == offset && s_origins[i].length == length &&
            !strcmp(s_origins[i].entry, entry)) return 1;
    if (s_origin_count == 1024) { ++s_dropped_labels; return 1; }
    s_origins[s_origin_count].offset = offset;
    s_origins[s_origin_count].length = length;
    s_origins[s_origin_count++].entry = entry;
    return 1;
}

/* A node's own certified bytes changed (feature verdict). A whole-image node
 * has no certified equivalence, but its spans are still its own bytes.
 * `accept` (may be NULL) may take a span that differs; anything else that
 * makes a node bad (image size, bounds) cannot be taken. */
static int node_code_changed(unsigned i, SnesSourceSpanAccept accept, void *context,
                             char *reason, size_t cap) {
    const SnesSourceNode *n = s_active->nodes + i;
    const char *name = n->name ? n->name : "routine";
    const int whole = (n->flags & SNES_SOURCE_WHOLE_IMAGE) != 0;
    if (!whole && !s_image_own_bad[i]) return 0;
    if (!whole) {
        int bytes_only = n->exact_size == UINT32_MAX || n->exact_size == s_image_size;
        for (unsigned j = 0; j < n->bound_count && bytes_only; ++j) {
            const SnesSourceBound *b = s_active->bounds + n->bound_start + j;
            bytes_only = (b->end <= s_image_size) == b->present;
        }
        if (!accept || !bytes_only) {
            snprintf(reason, cap, "%s: %s", name, s_image_reasons[i]);
            return 1;
        }
    }
    for (unsigned j = 0; j < n->span_count; ++j) {
        unsigned id = s_active->node_spans[n->span_start + j];
        const SnesSourceSpan *span = s_active->spans + id;
        if (!s_span_bad[id]) continue;
        /* Only bytes the image has can be compared by the caller. */
        if (accept && span->offset <= s_image_size && span->length <= s_image_size - span->offset &&
            accept(context, span->offset, span->length)) continue;
        snprintf(reason, cap, "%s: %s", name, s_span_reasons[id]);
        return 1;
    }
    return 0;
}

int snes_program_sources_loaded_image_is(const uint8_t sha256[32]) {
    return s_loaded_known ? !memcmp(s_loaded_hash, sha256, 32) : -1;
}

int snes_program_sources_image_is(const uint8_t *image, size_t size, const uint8_t sha256[32]) {
    /* s_image is set together with its digest, by apply only. */
    if (!s_image || image != s_image || size != s_image_size) return -1;
    return !memcmp(s_image_hash, sha256, 32);
}

int snes_program_sources_code_state(uint32_t pc24, uint32_t offset, char *reason, size_t cap) {
    return snes_program_sources_code_state_accepting(pc24, offset, NULL, NULL, reason, cap);
}

int snes_program_sources_code_state_accepting(uint32_t pc24, uint32_t offset,
                                              SnesSourceSpanAccept accept, void *context,
                                              char *reason, size_t cap) {
    char none[1];
    if (!reason || !cap) { reason = none; cap = sizeof(none); }
    reason[0] = 0;
    /* A forced interpreter fallback stops refreshing the verdict: unknown. */
    if (s_forced_interpreter) {
        snprintf(reason, cap, "no source certificate (%s)", s_fallback_reason);
        return -1;
    }
    if (!s_active) {
        snprintf(reason, cap, "no program selected yet");
        return -2;
    }
    if (!s_image_own_bad) {
        snprintf(reason, cap, "no source certificate (selection incomplete)");
        return -1;
    }
    if (s_program_bad) { snprintf(reason, cap, "%s", s_program_reason); return 0; }
    if (!s_cover && !(s_cover = snes_source_cover_index_build(s_active))) {
        snprintf(reason, cap, "coverage index allocation failed");
        return -1;
    }
    uint32_t local[64], *nodes = local;
    unsigned count = snes_source_cover_lookup(s_cover, pc24, offset, local, 64);
    if (count > 64) {
        nodes = malloc(count * sizeof(*nodes));
        if (!nodes) { snprintf(reason, cap, "coverage allocation failed"); return -1; }
        count = snes_source_cover_lookup(s_cover, pc24, offset, nodes, count);
    }
    int result = count ? 1 : -3;
    for (unsigned k = 0; k < count && result == 1; ++k)
        if (node_code_changed(nodes[k], accept, context, reason, cap)) result = 0;
    if (nodes != local) free(nodes);
    if (result == -3)
        snprintf(reason, cap, "no certified routine starts at or covers $%06X", (unsigned)pc24);
    return result;
}

const char *snes_program_sources_fingerprint(void) { return s_fingerprint; }
unsigned snes_program_sources_invalidated(void) { return s_invalidated; }
unsigned snes_program_sources_last_span_checks(void) { return s_last_checks; }
unsigned snes_program_sources_last_image_hashes(void) { return s_last_image_hashes; }
unsigned snes_program_sources_unsafe_commits(void) { return s_unsafe_commits; }
uint64_t snes_loaded_image_generation(void) { return s_image_data_generation; }

static int node_invalidated(unsigned i) {
    return (s_forced_interpreter || s_program_bad || (s_bad && s_bad[i])) && (s_active->nodes[i].flags & SNES_SOURCE_COMPILED);
}
static const char *invalidation_reason(unsigned i) { return s_reasons ? s_reasons[i] : s_fallback_reason; }

/* A reason's own cause: without the callers it reached the routine through. */
typedef struct ReportCause { const char *text; size_t length; unsigned routines; } ReportCause;
static int cause_by_text(const void *left, const void *right) {
    const ReportCause *a = left, *b = right;
    int order = memcmp(a->text, b->text, a->length < b->length ? a->length : b->length);
    return order ? order : (a->length > b->length) - (a->length < b->length);
}
static int cause_by_count(const void *left, const void *right) {
    const ReportCause *a = left, *b = right;
    return a->routines != b->routines ? (a->routines < b->routines) - (a->routines > b->routines) : cause_by_text(a, b);
}

enum { REPORT_TOP = 8 };

/* The invalidated routines in a few lines, however many there are (a changed
 * image can exclude thousands): which set it is (a digest of their addresses
 * and widths, to compare two runs by), the first names and the main causes. */
static void report_invalidated_summary(FILE *out, unsigned count) {
    uint8_t *set = malloc((size_t)count * 4);
    ReportCause *causes = malloc(count * sizeof(*causes));
    unsigned n = 0, shown = 0;
    if (!set || !causes) { free(set); free(causes); return; }
    for (unsigned i = 0; i < s_active->node_count && n < count; ++i) {
        if (!node_invalidated(i)) continue;
        const SnesSourceNode *node = &s_active->nodes[i];
        const char *reason = invalidation_reason(i), *via = strstr(reason, " via ");
        set[n * 4] = (uint8_t)node->pc24; set[n * 4 + 1] = (uint8_t)(node->pc24 >> 8);
        set[n * 4 + 2] = (uint8_t)(node->pc24 >> 16); set[n * 4 + 3] = node->mx;
        causes[n++] = (ReportCause){ reason, via ? (size_t)(via - reason) : strlen(reason), 1 };
    }
    uint8_t digest[32];
    sha256_compute(set, (size_t)n * 4, digest);
    fprintf(out, "[program-sources] invalidated routines=%u set=", n);
    for (unsigned i = 0; i < 16; ++i) fprintf(out, "%02x", digest[i]);
    for (unsigned i = 0; i < s_active->node_count && shown < REPORT_TOP; ++i)
        if (node_invalidated(i))
            fprintf(out, "%s%.60s", shown++ ? ", " : " first: ", s_active->nodes[i].name ? s_active->nodes[i].name : "routine");
    fprintf(out, "\n");
    qsort(causes, n, sizeof(*causes), cause_by_text);
    unsigned distinct = 0, rest = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (distinct && !cause_by_text(&causes[distinct - 1], &causes[i])) ++causes[distinct - 1].routines;
        else causes[distinct++] = causes[i];
    }
    qsort(causes, distinct, sizeof(*causes), cause_by_count);
    for (unsigned i = 0; i < distinct; ++i) {
        if (i < REPORT_TOP)
            fprintf(out, "[program-sources] invalidated %ux: %.*s\n", causes[i].routines,
                    causes[i].length < 120 ? (int)causes[i].length : 120, causes[i].text);
        else rest += causes[i].routines;
    }
    if (rest) fprintf(out, "[program-sources] invalidated %ux: %u other causes (" SNES_PROGRAM_SOURCES_REPORT_ENV
                      "=full lists every routine)\n", rest, distinct - REPORT_TOP);
    free(set); free(causes);
}

void snes_program_sources_report(FILE *out) {
    if (!s_active) {
        if (s_forced_interpreter) fprintf(out, "[program-sources] interpreter-only: %s\n", s_fallback_reason);
        return;
    }
    fprintf(out, "[program-sources] exit excluded=%u fingerprint=%s\n", s_invalidated, s_fingerprint);
    fprintf(out, "[program-sources] native-depth selection-flipping commits=%u dropped-labels=%u\n",
            s_unsafe_commits, s_dropped_labels);
    unsigned count = 0;
    for (unsigned i = 0; i < s_active->node_count; ++i) count += node_invalidated(i);
    if (!count) return;
    report_invalidated_summary(out, count);
    const char *detail = getenv(SNES_PROGRAM_SOURCES_REPORT_ENV);
    if (!detail || strcmp(detail, "full")) return;
    for (unsigned i = 0; i < s_active->node_count; ++i)
        if (node_invalidated(i))
            fprintf(out, "[program-sources] invalidated %s: %s\n", s_active->nodes[i].name, invalidation_reason(i));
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
        if (node_invalidated(i))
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
    edit->allocated_size = size;
    memcpy(edit->expected, image, size); memcpy(edit->data, image, size);
    return 1;
}

void snes_image_edit_cancel(SnesImageEdit *edit) {
    free(edit->expected); free(edit->data); memset(edit, 0, sizeof(*edit));
}

int snes_image_edit_is_data_only(const SnesImageEdit *edit) {
    if (!edit->expected || !edit->data || edit->size != edit->allocated_size) return 0;
    if (!s_active || s_forced_interpreter) return s_forced_interpreter && !native_callers();
    for (size_t at = 0; at < edit->size;) {
        if (edit->expected[at] == edit->data[at]) { ++at; continue; }
        size_t start = at++;
        while (at < edit->size && edit->expected[at] != edit->data[at]) ++at;
        size_t length = at - start;
        if (overlaps(start, length, 0x7fc0, 64) || overlaps(start, length, 0xffc0, 64) ||
            overlaps(start, length, 0x40ffc0, 64)) return 0;
        for (unsigned i = 0; i < s_active->node_count; ++i) {
            const SnesSourceNode *n = s_active->nodes + i;
            if ((n->flags & (SNES_SOURCE_COMPILED | SNES_SOURCE_UNKNOWN_INSTRUCTIONS)) && !n->instruction_count) return 0;
            for (unsigned j = 0; j < n->instruction_count; ++j) {
                const SnesSourceInstruction *instruction = s_active->instructions + n->instruction_start + j;
                if (overlaps(start, length, instruction->offset, instruction->length)) return 0;
            }
            if (s_bad[i]) continue;
            if (n->flags & SNES_SOURCE_WHOLE_IMAGE) return 0;
            for (unsigned j = 0; j < n->span_count; ++j) {
                const SnesSourceSpan *span = s_active->spans + s_active->node_spans[n->span_start + j];
                if (overlaps(start, length, span->offset, span->length)) return 0;
            }
        }
    }
    return 1;
}

int snes_image_edit_commit(SnesImageEdit *edit) {
    unsigned previous_generation = s_selection_generation;
    if (edit->size != edit->allocated_size ||
        (s_active && (s_image != edit->image || s_image_size != edit->allocated_size))) {
        s_image = edit->image; s_image_size = edit->allocated_size; image_hash();
        snes_program_sources_interpreter_only("image edit pointer or size differs from selected image");
        edit->size = edit->allocated_size;
    }
    if (!edit->image || !edit->expected || !edit->data ||
        memcmp(edit->image, edit->expected, edit->size)) {
        fprintf(stderr, "[program-sources] guarded image edit conflict\n");
        snes_image_edit_cancel(edit); return 0;
    }
    uint8_t *touched = NULL;
    int active = s_active && !s_forced_interpreter && s_image == edit->image;
    if (active) {
        touched = calloc(s_active->span_count ? s_active->span_count : 1, 1);
        if (!touched) { snes_program_sources_interpreter_only("image overlap allocation failed"); active = 0; }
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
    if (changed) ++s_image_data_generation;
    if (active && changed) refresh(edit->entry, touched, 1);
    else if (s_forced_interpreter && changed) {
        s_last_image_hashes = 0; image_hash(); interpreter_tables(s_fallback_reason);
    }
    else s_last_checks = 0;
    if (previous_generation != s_selection_generation && native_callers()) ++s_unsafe_commits;
    const char *entry = edit->entry;
    free(touched); snes_image_edit_cancel(edit);
    if (changed)
        for (unsigned i = 0; i < s_observer_count; ++i) s_observers[i](entry);
    return 1;
}

int snes_image_edit_add_observer(SnesImageEditObserver observer) {
    if (!observer) return 0;
    for (unsigned i = 0; i < s_observer_count; ++i)
        if (s_observers[i] == observer) return 1;
    if (s_observer_count == sizeof(s_observers) / sizeof(s_observers[0])) return 0;
    s_observers[s_observer_count++] = observer;
    return 1;
}
