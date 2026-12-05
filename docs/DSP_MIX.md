# DSP scheduling and mixing

The named `hle` build selects `SNESRECOMP_DSP_MIX_IMPL=NATIVE` by default on
every host. Both `dsp.c` and `dsp_clock.c` receive that selection: the normal
path actually calls the sample-level DSP and its fused voice mixer. Previously
the native mixer was compiled while a default-on per-clock switch bypassed it.
The retired `SNESRECOMP_DSP_PER_CLOCK` environment override is an error.

A native build can still choose the per-clock S-DSP at configure time:
`-DSNESRECOMP_HLE_DSP_MIX=LLE` gives the `hle` (and `qa-stop`) build the
`lle` build's DSP scheduling and mixing while every other selector stays
native. That is for a title compared against a cycle-accurate emulator: the
sample-level DSP computes a sample at one clock, so audio RAM, the S-DSP
registers (ENDX, ENVX, OUTX) and the output differ from the hardware within
each sample, and a game that reads them back can take another path. The
default stays `NATIVE`.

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
off. A native build with reference clocks is visible in that report.

`tests/audio/run_dsp_mix_test.py` is the existing ROM-free comparison of the
two bus accumulation implementations within the sample-level DSP. It does
not compare or qualify the sample scheduler against the per-clock scheduler.
Source review and compilation alone do not establish audio acceptance.
