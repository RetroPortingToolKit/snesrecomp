# DSP scheduling and mixing

The named `hle` build selects `SNESRECOMP_DSP_MIX_IMPL=NATIVE` by default on
every host. Both `dsp.c` and `dsp_clock.c` receive that selection: the normal
path actually calls the sample-level DSP and its fused voice mixer. Previously
the native mixer was compiled while a default-on per-clock switch bypassed it.
The retired `SNESRECOMP_DSP_PER_CLOCK` environment override is an error.

The native pass computes each voice's scaled stereo contribution once and
accumulates dry and enabled echo buses in voice order, saturating after each
voice. The optional output-voice mirror uses the same fusion. BRR decoding,
interpolation, envelopes, register/status updates, FIR, echo RAM writes and PCM
publication occur through the sample-level DSP. SPC700 execution, CPU/SPC port
ordering, output-rate conversion and host audio consumption remain separate.

The named `lle` build selects per-clock reference DSP scheduling and reference
mixing together. It retains the hardware register-read schedule within each
sample. The sample and per-clock schedules need not have identical cycles,
internal bytes or PCM to satisfy the native path's player-facing contract.
Current-build state/load, rewind and rollback remain required. There is no
old-state migration contract.

Startup identifies `native-sample-mixer` or `reference-per-clock`. Normal exit
reports sample calls and reference clocks even when diagnostic histories are
off. It also reports committed fallback transitions by reason and silent BRR
coverage refreshes in `silent_brr_refreshes`. DSP fallback is included in the
shared `native_service_fallbacks` total. A native build with reference clocks
is visible in that report.

The native decoder prefetches a complete 16-sample BRR block. Its coverage
requires those nine source bytes to stay unchanged while prefetched by a voice
that can sound. For a voice already in release at envelope zero, a changed block
only refreshes its coverage record and stays native. Its decoded history, END
flags and pending ENDX timing are left untouched, preserving native behaviour.
A later key-on clears that voice's coverage and starts the new sample. Key-on
delay remains excluded from the poll. Other changed live blocks are automatic,
counted `changed_brr_block` misses. At the next sample
boundary the engine imports each voice's interpolation history, next compressed
group, fractional cursor, envelope and remaining key-on delay into the linked
reference DSP. It also transfers the shared rate/noise phase and FIR/echo history
and cursor. Passing the terminal block of a one-shot preserves its release;
the handoff cannot sustain the envelope at the sample's loop target.
Reference synthesis then owns that instance, including access timing
and native APU spans, until reset. No reference clocks run alongside the native
provider, and there is no player switch or environment override for the fallback.

The provider, source provenance and complete imported pipeline are current-build
snapshot state. Loading a snapshot before a miss restores native operation;
loading one after it resumes reference operation. RTLS v13 rejects older states.
Output suppression and the presentation-only voice/echo mask still apply. The
handoff preserves a running voice rather than restarting it; the two provider
schedules retain their different sample/clock timing and arithmetic.

Transition counts and their stderr/service reports are published only on the
committed timeline. Speculative execution still synthesizes reference audio
when required, so its actual reference clocks remain visible, but it does not
repeat the transition report. A host reporting latch outside the guest snapshot
also prevents rollback replay from re-counting an already reported transition.
When replay first carries a new fallback onto the live timeline, ending output
suppression reports it once. Silent refresh counts likewise exclude discarded
speculation. Reset clears the instance latch; normal committed execution after
restoring a native-era state can report a new transition.

`tests/audio/run_dsp_mix_test.py` is the existing ROM-free comparison of the
two bus accumulation implementations within the sample-level DSP. It does
not compare or qualify the sample scheduler against the per-clock scheduler.
Source review and compilation alone do not establish audio acceptance.
The existing DSP snapshot check also exercises a real live-block mutation,
actual reference-clock work, a terminal one-shot, silent-source refresh with
unchanged native ENDX, speculative/replayed reporting, a delayed second key-on,
mid-sample reference save/load, independent instances and reset. This proves
current-build continuation, not subjective sound quality in a title.
