# DSP scheduling and mixing

The named `hle` build selects `SNESRECOMP_DSP_MIX_IMPL=NATIVE` by default on
every host. Both DSP implementations receive the same build selection. Native
synthesis computes each output sample and its fused dry/echo buses directly;
the linked reference DSP does not run alongside it. The retired
`SNESRECOMP_DSP_PER_CLOCK` environment override is an error. The named `lle`
build deliberately selects reference clock scheduling and synthesis.

## Live BRR changes in the native mixer

Native predecodes a sixteen-sample block, while the reference decoder fetches
four samples at a time. At each voice's consume point, after its actual pitch
(including the current PMON source voice) is known, native polls the current
block's nine bytes. The reference import uses the same group arithmetic:
`g = floor((next_sample - 3) / 4) * 4`; groups already read are
`clamp((g + 8) / 4, 0, 4)`. Key-on delay is excluded.

A release-mode voice with envelope zero refreshes provenance only. Its cached
history, end/loop flags and pending ENDX are left untouched, retaining native
behaviour. Other changed blocks stay native too: re-decode exactly the unread
four-sample groups from live bytes and the live header, preserving every
already-read/played sample. The two samples preceding the tail seed the same
native BRR arithmetic used for initial block decode. After an ordinary decode,
`old`/`older` equal history samples 15/14. Key-on can clear the interpolation
prefix without clearing those predictors, but the first current-block group is
already read at this poll; every unread tail therefore has valid seeds inside
the current block. No extra per-group seed state is needed.

Re-latch end/loop flags only if a group remained unread. An END bit change
updates pending ENDX without clearing a bit the SPC already observed or
re-arming an unchanged END flag. Once all four groups were read, only refresh
provenance: output, predictors and flags are unchanged.

Native is exact for these live current-block sample changes at its own
**one-sample granularity**. A write and a decode inside the same sample are
ordered as the native scheduler orders them today. This is not a hardware
cycle/PCM equality promise. A known remaining limit is the reverse window:
hardware may read the first groups of the **next** block before native enters
it. A write after that early hardware read but before native entry is seen by
native. This change documents that window; it does not implement it.

## Counted reference handover

No current-block live-BRR case remains undetermined: checking per voice after
PMON resolves its group position. Such changes do not request handover. The
general queued unsupported-coverage path remains in sample dispatch, with its
linked state import, both APU schedulers, timed register access and real clock
synthesis. A fixture-only forced reason exercises it; `SNESRECOMP_DSP_TESTING`
is defined only by the test compiler command, not by player build options,
CLI, configuration or environment. No player switch or return-to-native path
is provided. A future unsupported provider can use the queued coverage state.

The import preserves interpolation history/cursor/next group, envelope and
remaining key-on delay, shared rate/noise phase and FIR/echo state. A terminal
one-shot preserves release after its decoder passes the end block. Its bootstrap
skips already-completed echo-tail writes. Reference owns the instance until
reset or loading native-era state. RTLS v14 rejects older snapshots; provider,
provenance, sample index and queued miss data travel with current-build
snapshots and the digest. Output suppression and presentation voice routing
remain separate host policy.

## Reports and focused qualification

Normal exit reports native sample calls, actual reference clocks, committed
`transitions`, `silent_brr_refreshes` and `live_brr_refreshes`. Live refresh is
native work and never increments `native_service_fallbacks`. An actual coverage
handover does increment that shared service total.

The first sixteen live refreshes and first sixteen misses, plus totals, are
always recorded. Existing stderr lines (flushed immediately) and exit JSON
include sample index since reset, frame, voice, block, all nine old/new bytes,
groups already read, mode/envelope and flags before/after. The arrays are
bounded first records, not a running ring. Refresh totals/records count native work only at its unsuppressed execution
point. Suppressed run-ahead/rollback work does not increment them. A real
execution after loading an earlier state is a new event, even if it reuses an
old sample index; no serial high-water can hide a different change. Host
records and frames stay outside the guest digest. The one-way handover retains
its separate reporting latch: new reference activation carried by replay is
reported once when it joins live state; already-reported activation is not
repeated. A miss restored from another process without a local occurrence frame
uses frame -1 rather than inventing one. Actual reference clocks still count
speculative work. Reset starts a new per-instance sample epoch; process totals
remain cumulative.

The existing focused DSP snapshot fixture covers sounding unread-group data
changes, unchanged read history/played output, all-groups-read changes, live END
behaviour and native output against a full decode of the new bytes. A cheap
same-state reference import actually fetches/decodes the first changed group
and compares those four decoded samples. It also retains the real forced
handover/one-shot, echo/noise, suppressed/replayed reporting, mid-sample snapshot,
independent-instance and reset checks. This is current-build continuation and
requested group-data qualification, not a native-versus-LLE cycle or full-PCM
equality gate. Source/fixture checks do not grant subjective title audio acceptance.
