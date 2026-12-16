# Host audio delivery regression

Run `powershell -File tests/audio_delivery/run.ps1` from an engine checkout.
The default compiler is native MinGW GCC; `-Compiler` overrides its path.
No ROM, SDL audio device, or wall-clock timing is needed. Whole-program LTO
links the production delivery path (`RtlRenderAudio`, recomp-audio-core) and
the DSP FIFO while omitting unrelated host APIs.

Delivery drains the native 32040 Hz FIFO into a recomp-audio-core bridge (GBA
delivery profile) and pulls exactly the device's frames from it; MSU-1 and mod
audio overlays are mixed afterwards at the device rate. The test covers the
startup gate (silence until the ~67 ms cushion has arrived), 32040/44100/48000
Hz output, re-priming after a snapshot-style reset, starvation with bounded
concealment followed by a recovery restart, turbo keeping only the newest
cushion of PCM, console reset, the delivery report, and no guest sample
production by the consumer.

`SNESRECOMP_AUDIO_STATS` and the debug endpoint keep the existing counters:
`output_priming` counts renders behind the startup gate, `output_underflows`
counts renders whose bridge ran short, and `fast_forward_discarded` counts
natives turbo kept out of the bridge. The developer TCP command
`audio_delivery` reports the bridge itself (fill, servo correction, pushed and
pulled frames, underruns, overflow drops, concealment, recoveries).

For real-time regressions, run the game at normal pacing with a device and the
audio stats enabled. Benchmark-audio modes deliberately disable pacing and
cannot establish that rendering keeps up with the audio clock.
