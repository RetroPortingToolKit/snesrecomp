/*
 * Which certified routines cover an image byte (program_sources.h).
 *
 * The generator emits each node's compiled instruction footprint as merged
 * ranges of any length (recompiler/v2/source_graph.py merged_ranges), and its
 * own source spans as the byte ranges its certificate covers. A byte is covered
 * by a node when
 *   - the node's entry is the queried pc (bank bit 7 folded), or
 *   - one of its compiled instruction ranges contains the byte, or
 *   - one of its own spans runs contiguously from the node's entry through
 *     the byte (entry in the same bank, at or before the queried pc): the
 *     routine's own code as the certificate read it, also for nodes the
 *     interpreter runs (no compiled instruction ranges).
 * A span that merely contains the byte (a data read of another routine) does
 * not cover it. Interval lookup: entries sorted by start with a running
 * maximum end, so any length and any overlap is found.
 */
#include "program_sources.h"

#include <stdlib.h>
#include <string.h>

typedef struct CoverEntry { uint32_t start, end, node; uint8_t span; } CoverEntry;
typedef struct PcEntry { uint32_t pc, node; } PcEntry;

struct SnesSourceCoverIndex {
    const SnesProgramSources *sources;
    CoverEntry *entries;
    uint32_t *max_end;
    size_t count;
    PcEntry *pcs;
    size_t pc_count;
    /* Per-node mark of the current lookup, so each covering node counts once
     * whatever `cap` is (a lookup mutates only these). */
    uint32_t *mark, epoch;
};

static int compare_entry(const void *a, const void *b) {
    const CoverEntry *x = a, *y = b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    if (x->node != y->node) return x->node < y->node ? -1 : 1;
    return (int)x->span - (int)y->span;
}

static int compare_pc(const void *a, const void *b) {
    const PcEntry *x = a, *y = b;
    if (x->pc != y->pc) return x->pc < y->pc ? -1 : 1;
    return x->node < y->node ? -1 : x->node > y->node;
}

void snes_source_cover_index_free(SnesSourceCoverIndex *index) {
    if (!index) return;
    free(index->entries); free(index->max_end); free(index->pcs); free(index->mark); free(index);
}

SnesSourceCoverIndex *snes_source_cover_index_build(const SnesProgramSources *s) {
    if (!s) return NULL;
    SnesSourceCoverIndex *index = calloc(1, sizeof(*index));
    if (!index) return NULL;
    index->sources = s;
    size_t total = 0;
    for (uint32_t i = 0; i < s->node_count; ++i)
        total += (size_t)s->nodes[i].instruction_count + s->nodes[i].span_count;
    index->entries = malloc((total ? total : 1) * sizeof(*index->entries));
    index->max_end = malloc((total ? total : 1) * sizeof(*index->max_end));
    index->pcs = malloc((s->node_count ? s->node_count : 1) * sizeof(*index->pcs));
    index->mark = calloc(s->node_count ? s->node_count : 1, sizeof(*index->mark));
    if (!index->entries || !index->max_end || !index->pcs || !index->mark) { snes_source_cover_index_free(index); return NULL; }
    size_t k = 0;
    for (uint32_t i = 0; i < s->node_count; ++i) {
        const SnesSourceNode *n = s->nodes + i;
        for (uint32_t j = 0; j < n->instruction_count; ++j) {
            const SnesSourceInstruction *in = s->instructions + n->instruction_start + j;
            if (!in->length) continue;
            index->entries[k++] = (CoverEntry){in->offset, in->offset + in->length, i, 0};
        }
        for (uint32_t j = 0; j < n->span_count; ++j) {
            const SnesSourceSpan *sp = s->spans + s->node_spans[n->span_start + j];
            if (!sp->length) continue;
            index->entries[k++] = (CoverEntry){sp->offset, sp->offset + sp->length, i, 1};
        }
        index->pcs[i] = (PcEntry){n->pc24 & 0x7FFFFFu, i};
    }
    index->count = k;
    index->pc_count = s->node_count;
    qsort(index->entries, k, sizeof(*index->entries), compare_entry);
    qsort(index->pcs, index->pc_count, sizeof(*index->pcs), compare_pc);
    uint32_t m = 0;
    for (size_t i = 0; i < k; ++i) { if (index->entries[i].end > m) m = index->entries[i].end; index->max_end[i] = m; }
    return index;
}

static unsigned add(SnesSourceCoverIndex *index, uint32_t *out, unsigned cap, unsigned found, uint32_t node) {
    if (index->mark[node] == index->epoch) return found;
    index->mark[node] = index->epoch;
    if (found < cap) out[found] = node;
    return found + 1;
}

unsigned snes_source_cover_lookup(SnesSourceCoverIndex *index, uint32_t pc24, uint32_t offset,
                                  uint32_t *out, unsigned cap) {
    if (!index) return 0;
    const SnesProgramSources *s = index->sources;
    unsigned found = 0;
    if (++index->epoch == 0) {   /* wrapped: clear the marks */
        memset(index->mark, 0, (s->node_count ? s->node_count : 1) * sizeof(*index->mark));
        index->epoch = 1;
    }
    const uint32_t pc = pc24 & 0x7FFFFFu;
    /* Entries at pc24. */
    size_t lo = 0, hi = index->pc_count;
    while (lo < hi) { size_t mid = lo + (hi - lo) / 2; if (index->pcs[mid].pc < pc) lo = mid + 1; else hi = mid; }
    for (size_t i = lo; i < index->pc_count && index->pcs[i].pc == pc; ++i)
        found = add(index, out, cap, found, index->pcs[i].node);
    if (offset == UINT32_MAX) return found;
    /* Ranges containing offset: the last start <= offset, walking back while
     * an earlier range can still reach it. */
    lo = 0; hi = index->count;
    while (lo < hi) { size_t mid = lo + (hi - lo) / 2; if (index->entries[mid].start <= offset) lo = mid + 1; else hi = mid; }
    for (size_t i = lo; i-- > 0 && index->max_end[i] > offset;) {
        const CoverEntry *e = index->entries + i;
        if (e->end <= offset) continue;
        if (!e->span) { found = add(index, out, cap, found, e->node); continue; }
        const uint32_t entry = s->nodes[e->node].pc24 & 0x7FFFFFu;
        if (((entry ^ pc) & 0x7F0000u) || (entry & 0xFFFFu) > (pc & 0xFFFFu)) continue;
        const uint32_t back = (pc & 0xFFFFu) - (entry & 0xFFFFu);
        if (back > offset || offset - back < e->start) continue;   /* span does not start by the entry */
        found = add(index, out, cap, found, e->node);
    }
    return found;
}
