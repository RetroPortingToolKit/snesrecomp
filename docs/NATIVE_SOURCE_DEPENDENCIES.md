# Native source dependency metadata

Generation writes `source_reads.json` and `source_reads_v2.c` beside each
program module. These contain offsets, lengths, SHA-256 digests and proof
dependencies, with no cartridge bytes. The runner registers the typed data
through `program_sources.h`. Each new machine selects native bodies once
against its loaded image, before guest execution. The desktop host finalizes
the selection again after trusted activation plugins have run.

The existing instruction bodies and dispatch/resume tables are emitted by
the same code paths. The module's existing generator identity changes when
generator inputs change; the new source dependency digest identifies the
dependency graph separately. No image digest is checked on a guest call.

## Certification

The native analyzer takes one uncached pass over its converged state. Each
retained decode graph must reproduce exactly. Within each node's recording,
the analyzer repeats helper, inline-argument, code-target, table and vector
probes, including negative answers. Exit equations are solved again without
seeding the inferred answers being certified. Facts whose producers are no
longer reachable get proof-only producer nodes.

Mapping and architectural vector results are program-level facts. Selection
checks the resulting mapping and roots, rather than treating header checksum
bytes as dependencies of every body. A changed mapping or root selects the
counted interpreter for the module. An opaque nonlocal exit sentinel is not
an image address; a genuine `$FF:FFFF` address still records its mapped read.

Discovery witnesses remain in the JSON proof data, outside runtime dependency
edges. Decode entry state consists of PC and M/X; the decoder starts with an
empty PHP/PLP stack and receives global configuration and final image-derived
facts. A title removing a discovery path does not change an otherwise identical
body for that entry key. Positive helpers compiled into callers retain their
instruction footprints and dependency edges; negative helper probes do not
become instruction footprints.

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

## Applying a plan

`SnesInit` begins a new selection, runs the title's initialization, then
compares recorded spans and length predicates with the actual loaded image.
Changed producers exclude all transitive consumers, including direct C
callers. The selector preserves known dispatch rows while clearing unsafe
slots, and removes every resume row owned by an excluded body. The linked
interpreter handles those entries through the ordinary counted fallback.
An unchanged image with no interpreter-only callback requirement retains the
original table pointers. A named whole-image node is retained on an exact
original image, including when its analysis used a virtual RAM suffix.

A title registers an existing interpreter-only callback through
`snes_program_sources_require_hook`. The cartridge mapper resolves its image
offset, and bodies that could bypass it are excluded with a named reason.
These requirements intersect compiled instruction ranges, including positive
helper instructions synthesized into a caller. A whole-image dependency alone
does not make a negative probe a compiled instruction. A native body whose
instruction footprint is unknown remains conservative for every requirement.
Use declared `mod_hook` and `mod_operand` for behavior supported in native C;
those sites need no interpreter-only exclusion. Requirements are reset at
each new machine. They are title data, not an engine default for other games.

For later image changes, create a `SnesImageEdit` at a quiescent guest
boundary, edit its private `data` buffer and commit. Commit checks that the
original image still matches the expected snapshot before changing anything.
Only changed ranges are published; only overlapping source-span digests are
read again. Cached producer results propagate through dependencies, and
whole-image nodes observe any image change. A failed guard leaves the image
and selection untouched. Cancel frees an abandoned edit.
An actual byte commit also hashes the entire loaded image once for the plan
fingerprint and whole-image dependencies. Callback registration reuses that
image digest and does not rehash source spans. Immediate callback data edits
can use `snes_image_edit_is_data_only`; any instruction or selected source
dependency overlap requires deferring the edit to the frame boundary.
Selection-flipping commits with native callers on the stack are counted in
the exit report. That report stays bounded on an image that excludes
thousands of bodies: `excluded=N fingerprint=...`, a digest of the excluded
set (`set=`, the same for the same routines and widths) with the first eight
names, and the eight most frequent causes with their counts.
`SNESRECOMP_PROGRAM_SOURCES_REPORT=full` adds one line per excluded routine
with its whole cause. The shared text translation and Lua cartridge writes use the
same guarded interface.

Host-called entry aliases (`I_NMI`, `I_RESET`, `I_IRQ` and every other
unsuffixed `void Name(CpuState *)`) follow the same selection. An alias caches
its row's four exact-variant pointers from the active table and refreshes them
only when `g_cpu_program_generation` changes (every `cpu_select_program`), so
the per-call cost is one compare and compiled bodies carry no guard. A slot the
selection cleared runs the interpreter tier with the compiled body's own
contract: an interrupt root ends at the RTI that consumes its frame
(`interp_tier_dispatch_interrupt`); any other root ends at RTS/RTL past entry
or where its compiled body hands control to the host -- arrival in a cfg
`exclude_range` of its bank (e.g. a reset handler reaching the main loop the
host drives, which compiled code lowers to `return`) or a tail jump into an
`hle_func` entry, whose registered body runs first
(`interp_tier_dispatch_host_root`). WRAM aliases resolve per call through the
RAM routine guard. `tests/v2/test_source_selection.py` mutates one byte of an
NMI callee and proves the stale compiled NMI is not executed (beads-8wg.2.289);
`tests/v2/test_host_root_fallback.py` runs the real interpreter for an excluded
reset root, an hle_func exit and an ordinary root.

Consequence for every title: a guarded image edit (translation, Lua cartridge
write, ROM-hack image) that touches a host-called root's dependency chain makes
that root interpreted from then on. Regression runs measure it through the exit
execution record.

A committed edit that changed bytes also runs the observers registered with
`snes_image_edit_add_observer`. The desktop host registers the `mod_hook` and
`mod_operand` expected-byte revalidation there (docs/MOD_HOOK.md).

`hle_func` and `hle_spc_upload` stubs carry the replaced routine's analyzed
bytes as certified spans, so editing that routine excludes the stub. They
record no instruction footprint, and ROM data that the hand-written helper
itself reads is not part of any span.

Missing metadata, a changed image identity, a full callback requirement table,
or an edit-size mismatch selects a named interpreter-only fallback with one
warning. A full diagnostic label table drops the label and preserves play.

Quick trace builds accept `SNESRECOMP_PROGRAM_FALLBACK=interpreter` for a
developer reference run. This selects that same named, counted fallback for
the selected program, including its resume table. It is compiled out of
release builds and is not a launcher option. The existing always-on CPU ring
also records interpreted instruction states, compiled bridge entry/exit, and
dispatch misses; observing these records needs no arm, pause or stepping.
The packed P in CPU-ring records is reconstructed from the live flag mirrors.
Compiled exit records distinguish an unwind from a completed return; unwind
PCs name the actual suspended instruction. Pending caller resumes bind the PC
and stack pointer of the executed return, including mixed JSR/RTL frames.

An additional `title.json` native module can declare title-relative `profiles`
for observations captured from that exact module image. The build entry passes
them as `--profile-manifest` and includes their content in generation inputs.

The selection fingerprint hashes the source graph, loaded image and ordered
node mask using canonical bytes. The shared effective mod set includes it as
`native-source=<digest>`. Plan entry labels describe changed spans in the
exit report; labels never decide eligibility or enter the fingerprint.

While the TCP debugger has parked the guest, `native_plan_capture <prefix>`
writes a private loaded-image copy and JSON with the selected module,
callback offsets, fingerprint and exclusions. This supports independent
comparison with that module's generated certificate. These captures are
debug evidence and do not belong in source or release packages.
