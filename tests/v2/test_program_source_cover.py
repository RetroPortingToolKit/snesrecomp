"""Coverage lookup over generator-shaped source certificates
(runner/src/program_source_cover.c).

The generator emits each node's compiled footprint as MERGED instruction
ranges of any length (recompiler/v2/source_graph.py merged_ranges) and its
own source spans; ranges of different nodes overlap freely. The lookup must
find every node covering a byte regardless of range length or overlap, by
entry pc, by compiled range, or by an own span that runs from the node's
entry through the byte -- and must NOT count a span of another routine that
merely contains the byte (a data read).
"""
import os
import pathlib
import subprocess

import pytest

REPO = pathlib.Path(__file__).resolve().parents[2]

_MAIN = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "program_sources.h"

static const SnesSourceSpan k_spans[] = {
  { 0x1000, 0x200, 0x200, {0} },  /* 0 Long: its whole 512-byte routine */
  { 0x1080, 0x40, 0x40, {0} },    /* 1 Inner: nested inside Long's bytes */
  { 0x3000, 0x80, 0x80, {0} },    /* 2 Interp: interpreter-only routine (no compiled ranges) */
  { 0x1100, 0x20, 0x20, {0} },    /* 3 Reader: a table it reads inside Long's bytes */
  { 0x4000, 0x10, 0x10, {0} },    /* 4 Reader's own code */
  { 0x2F00, 0x180, 0x180, {0} },  /* 5 Before: a span that starts before Interp's entry */
};
static const uint32_t k_node_spans[] = { 0, 1, 2, 4, 3, 5 };
static const SnesSourceInstruction k_instr[] = {
  { 0x1000, 0x1F0 },              /* Long: one merged range of 496 bytes */
  { 0x1080, 0x30 },               /* Inner */
  { 0x4000, 0x10 },               /* Reader */
};
static const SnesSourceNode k_nodes[] = {
  { 0x828000u, 0, 1, 0, 0, 0, 0, 0, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "Long", NULL, NULL },
  { 0x828080u, 1, 1, 0, 0, 0, 0, 1, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "Inner", NULL, NULL },
  { 0x82B000u, 2, 1, 0, 0, 0, 0, 0, 0, UINT32_MAX, 0, 0, "Interp", NULL, NULL },
  { 0x88C000u, 3, 2, 0, 0, 0, 0, 2, 1, UINT32_MAX, 0, SNES_SOURCE_COMPILED, "Reader", NULL, NULL },
  { 0x82AF00u, 5, 1, 0, 0, 0, 0, 0, 0, UINT32_MAX, 0, 0, "Before", NULL, NULL },
};
static SnesProgramSources k_sources = {
  NULL, k_nodes, 5, k_spans, 6, k_node_spans, NULL, NULL, k_instr, NULL, 0x8000, {0}, {0} };

static int has(const uint32_t *v, unsigned n, uint32_t node) {
  for (unsigned i = 0; i < n; ++i) if (v[i] == node) return 1;
  return 0;
}

int main(void) {
  SnesSourceCoverIndex *ix = snes_source_cover_index_build(&k_sources);
  assert(ix);
  uint32_t out[8];
  unsigned n;
  /* 0x1E0 bytes into Long's single merged range (the old 3-byte look-back
   * found nothing here). */
  n = snes_source_cover_lookup(ix, 0x8281E0u, 0x11E0, out, 8);
  assert(n == 1 && out[0] == 0);
  /* Nested ranges: both Long and Inner cover 0x1090; Reader's table span
   * there does not make Reader cover it (not contiguous from its entry). */
  n = snes_source_cover_lookup(ix, 0x828090u, 0x1090, out, 8);
  assert(n == 2 && has(out, n, 0) && has(out, n, 1));
  n = snes_source_cover_lookup(ix, 0x828110u, 0x1110, out, 8);
  assert(n == 1 && out[0] == 0 && !has(out, n, 3));
  /* Past the compiled range but inside Long's own span from its entry. */
  n = snes_source_cover_lookup(ix, 0x8281F8u, 0x11F8, out, 8);
  assert(n == 1 && out[0] == 0);
  /* An interpreter-only routine: covered by its own span from its entry;
   * Before's span holds the byte and runs from Before's entry, so it counts
   * too (the same bytes are Before's code as certified). */
  n = snes_source_cover_lookup(ix, 0x82B040u, 0x3040, out, 8);
  assert(n == 2 && has(out, n, 2) && has(out, n, 4));
  /* Entry pc alone (no offset), with the bank mirror folded. */
  n = snes_source_cover_lookup(ix, 0x02B000u, UINT32_MAX, out, 8);
  assert(n == 1 && out[0] == 2);
  /* Nothing covers. */
  assert(snes_source_cover_lookup(ix, 0x82C000u, 0x4000 + 0x1000, out, 8) == 0);
  /* cap smaller than the result: the count is still exact. */
  assert(snes_source_cover_lookup(ix, 0x828090u, 0x1090, out, 1) == 2);
  snes_source_cover_index_free(ix);
  puts("ok");
  return 0;
}
'''


def test_cover_lookup_handles_merged_and_nested_ranges(tmp_path):
    import test_hle_func_seam as seam
    cc = seam._compiler()
    if not cc:
        pytest.skip('C compiler required')
    source = tmp_path / 'cover.c'
    source.write_text(_MAIN, encoding='utf-8')
    runner = REPO / 'runner/src'
    exe = tmp_path / ('cover.exe' if os.name == 'nt' else 'cover')
    build = subprocess.run(
        [cc, '-std=c11', '-O1', '-UNDEBUG', '-Wall', '-Wextra', '-Werror', '-I', str(runner),
         '-I', str(runner / 'snes'), str(source), str(runner / 'program_source_cover.c'), '-o', str(exe)],
        capture_output=True, text=True, timeout=300)
    assert build.returncode == 0, build.stdout + build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert run.returncode == 0 and run.stdout.strip() == 'ok', run.stdout + run.stderr
