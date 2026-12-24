#ifndef SNESRECOMP_PROGRAM_SOURCES_H
#define SNESRECOMP_PROGRAM_SOURCES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "program_module.h"

#define SNES_PROGRAM_SOURCES_FORMAT 2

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

typedef struct SnesSourceInstruction { uint32_t offset, length; } SnesSourceInstruction;

/* Results of the program-level mapping/root decisions, rather than copies of
 * checksum/vector bytes in every node's dependency set. */
typedef struct SnesProgramFacts {
    uint32_t mapping, mapping_buffer_size;
    uint16_t vectors[5]; /* reset, native NMI/IRQ, emulation NMI/IRQ; invalid=0 */
} SnesProgramFacts;

enum { SNES_SOURCE_COMPILED = 1, SNES_SOURCE_WHOLE_IMAGE = 2,
       SNES_SOURCE_UNKNOWN_INSTRUCTIONS = 4 };

typedef struct SnesSourceNode {
    uint32_t pc24;
    uint32_t span_start, span_count;
    uint32_t bound_start, bound_count;
    uint32_t dependency_start, dependency_count;
    uint32_t instruction_start, instruction_count;
    uint32_t exact_size; /* UINT32_MAX: no exact-length constraint */
    uint8_t mx, flags;
    const char *name;
    const char *reason;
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
    const SnesSourceInstruction *instructions;
    const SnesProgramFacts *facts;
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

/* Machine/plan boundaries only. No guest call performs an image check. */
void snes_program_sources_begin(void);
int snes_program_sources_apply(const SnesProgramModule *program,
                               uint8_t *image, size_t size, const char *entry);
/* An existing interpreter-only callback must not be bypassed by native C.
 * The title declares its image offset; ordinary declared mod_hook sites do
 * not need this exclusion. Register again for each new machine. */
int snes_program_sources_require_interpreter(uint32_t offset, const char *entry);
/* Diagnostic names for the selected plan's image writes. These describe
 * provenance only; bytes/digests alone decide native eligibility. */
int snes_program_sources_describe_range(uint32_t offset, uint32_t length,
                                        const char *entry);
/* Register an existing interpreter-only hook and its native exclusion.
 * Uses the loaded cartridge's mapper, including mirrored banks. */
void snes_program_sources_require_hook(uint32_t pc,
    void (*hook)(CpuState *, uint32_t), const char *entry);
/* Which certified routines cover an image byte (program_source_cover.c): a
 * node whose entry is pc24 (bank bit 7 folded); when `offset` is not
 * UINT32_MAX, also every node with a compiled instruction range containing
 * offset and every node whose own span runs contiguously from its entry (same
 * bank, entry <= pc24) through offset. Ranges may have any length and overlap.
 * Lookup over a generated table (not thread-safe: it marks nodes in the
 * index); writes up to `cap` node indexes and returns how many cover the
 * byte, each node counted once. */
typedef struct SnesSourceCoverIndex SnesSourceCoverIndex;
SnesSourceCoverIndex *snes_source_cover_index_build(const SnesProgramSources *s);
void snes_source_cover_index_free(SnesSourceCoverIndex *index);
unsigned snes_source_cover_lookup(SnesSourceCoverIndex *index, uint32_t pc24, uint32_t offset,
                                  uint32_t *out, unsigned cap);
/* Is the original code at pc24 unchanged in the loaded image, by the source
 * certificate? Covering nodes as snes_source_cover_lookup. Each is judged on
 * its OWN certified bytes (its spans; for a normal node also its bounds and
 * exact size): a change elsewhere that only reaches it through a dependency
 * does not count, and neither do the whole-image flags of nodes the generator
 * could not certify (only their spans do). That is the feature verdict; what
 * runs natively is still decided through the dependency closure. Callers that
 * rely on a callee's behaviour declare that callee themselves.
 * Returns 1 unchanged; 0 changed, -1 no certificate, -2 no program selected
 * yet, -3 no certified routine starts at or covers it, each with the reason in
 * `reason`. Mod feature groups use it (mod_group.h). */
int snes_program_sources_code_state(uint32_t pc24, uint32_t offset, char *reason, size_t cap);
/* The same question for a caller that knows which differences it can live
 * with: a covering routine whose own bytes changed still counts as unchanged
 * when `accept` takes every one of its certified spans that differ (offset and
 * length in the image). Changes that are not bytes of a span (image size,
 * bounds, mapping, vectors) are never offered. Same results as
 * snes_program_sources_code_state, with its reason for the first span that
 * was not taken. */
typedef bool (*SnesSourceSpanAccept)(void *context, uint32_t offset, uint32_t length);
int snes_program_sources_code_state_accepting(uint32_t pc24, uint32_t offset,
                                              SnesSourceSpanAccept accept, void *context,
                                              char *reason, size_t cap);
/* Is the image this machine was loaded with -- before any mod edited it --
 * the one with this SHA-256? 1 or 0; -1 when no selection has seen one. */
int snes_program_sources_loaded_image_is(const uint8_t sha256[32]);
/* Is `image` the selected machine's loaded image and its SHA-256 `sha256`?
 * Answered from the digest every selection and edit computes anyway: 1 or 0;
 * -1 when no selection has seen this image. */
int snes_program_sources_image_is(const uint8_t *image, size_t size, const uint8_t sha256[32]);
const char *snes_program_sources_fingerprint(void);
/* The selection in a few bounded lines, however many routines the image
 * excludes. SNESRECOMP_PROGRAM_SOURCES_REPORT=full adds one line per excluded
 * routine (thousands, on an image far from the program's own). */
#define SNES_PROGRAM_SOURCES_REPORT_ENV "SNESRECOMP_PROGRAM_SOURCES_REPORT"
void snes_program_sources_report(FILE *out);
/* Debug proof capture; caller holds the guest paused. Writes the loaded
 * image and selection description to prefix.rom / prefix.json. */
int snes_program_sources_capture(const char *prefix);
unsigned snes_program_sources_invalidated(void);
unsigned snes_program_sources_last_span_checks(void);
unsigned snes_program_sources_last_image_hashes(void);
unsigned snes_program_sources_unsafe_commits(void);
/* Host data caches key the loaded image by this epoch as well as pointer/size.
 * It changes on a new machine and successful edits that actually change bytes;
 * compiled-source selection need not change for a valid data-only edit. */
uint64_t snes_loaded_image_generation(void);
/* Soft failure: preserve the game and all image writes on counted fallback. */
void snes_program_sources_interpreter_only(const char *reason);

/* A mod edits a private image, then commits at a quiescent guest boundary.
 * Commit guards the entire original, applies only changed ranges and checks
 * only source spans overlapping those ranges. Failure leaves the image and
 * dispatch selection untouched. The original on-disk image is never used. */
typedef struct SnesImageEdit {
    uint8_t *image, *expected, *data;
    size_t size;
    size_t allocated_size;
    const char *entry;
} SnesImageEdit;
int snes_image_edit_begin(SnesImageEdit *edit, uint8_t *image, size_t size,
                           const char *entry);
int snes_image_edit_commit(SnesImageEdit *edit);
/* For an immediate callback edit: no compiled instruction, program decision,
 * or currently selected source dependency may change. Otherwise defer it. */
int snes_image_edit_is_data_only(const SnesImageEdit *edit);
void snes_image_edit_cancel(SnesImageEdit *edit);

/* Called after every commit that changed bytes, once the image and selection
 * are updated. The desktop host registers the mod_hook / mod_operand
 * expected-byte revalidation here (beads-8wg.2.291), so a hook or operand
 * whose site an edit overwrote stops applying. Registration is idempotent;
 * returns 0 when the fixed observer table is full. */
typedef void (*SnesImageEditObserver)(const char *entry);
int snes_image_edit_add_observer(SnesImageEditObserver observer);

#ifdef __cplusplus
}
#endif
#endif
