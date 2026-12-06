# Native source dependency metadata

Generation writes `source_reads.json` and `source_reads_v2.c` beside each
program module. These contain offsets, lengths, SHA-256 digests and proof
dependencies, with no cartridge bytes. The runner registers the typed data
through `program_sources.h`. Runtime plan application and dispatch/resume
filtering are not connected yet.

The existing instruction bodies and dispatch/resume tables are emitted by
the same code paths. The module's existing generator identity changes when
generator inputs change; the new source dependency digest identifies the
dependency graph separately.

## Certification

The native analyzer takes one uncached pass over its converged state. Each
retained decode graph must reproduce exactly. Within each node's recording,
the analyzer repeats helper, inline-argument, code-target, table and vector
probes, including negative answers. Exit equations are solved again without
seeding the inferred answers being certified. Facts whose producers are no
longer reachable get proof-only producer nodes.

An independently uncertifiable result is named in `reasons` and carries a
whole-image dependency. Nothing is silently omitted. Synthetic RAM capture
inputs are conservative too; the existing runtime RAM guards remain required.

Python records image reads before pruning and records the resulting native
body's instructions and direct generated-C callees. Dependencies also include
shared emitted tails. Each discovered non-root node has one deterministic
root-path witness, so changes that remove an otherwise unchanged body from
discovery are covered. Cycles close over the whole component.

The SDK finalizes metadata after project postprocessing. It records final
direct C calls and treats bodies modified outside the emitter's recording as
whole-image consumers. A removed, unreferenced body remains proof-only and
does not create a new linker reference. Resume owners must have metadata.
This finalization writes only the two new metadata files.

## Representation

Each source span preserves its requested length, the number of bytes that
were present and the digest of those bytes. A failed read cannot be replaced
by a digest of an empty slice alone: later image growth may change its answer.
Length predicates retain their domain, threshold and answer. The original
cartridge length and a materialized analysis buffer are distinct domains.

The JSON includes own reads, direct dependencies and transitive dependencies
for inspection. The C data stores own spans and dependency indices, allowing
a later plan-time evaluator to propagate invalidation without checking image
bytes at every guest call. Module constructors register pointers without
reading another constructor's initialized fields.

## Focused proofs

`tests/v2/test_source_provenance.py` mutates instructions, helper bodies,
inline-argument helpers, negative helper probes, callee exit modes, jump
tables, shared tails, discovery paths and unread data. It compares changed
generated bodies/table rows with recorded dependencies. Additional cases
cover postprocess calls, removed bodies and a forced host-compiler inlining
witness. The original on-disk input is never modified.
