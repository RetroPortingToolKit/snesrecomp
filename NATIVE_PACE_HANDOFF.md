# Native Pace handoff (branch worktree-agent-aaa5b0171bfa2b260, base bc8a2be3)

## Status: built, tested, measured. Remaining: review, final full C suite note, report.

## Lag measured (SNESRECOMP_LAGSTAT=1, 3000-frame harness, busy field ends with NMI on)
| Title | Off | On | Holds | Cap hits |
|---|---|---|---|---|
| CT | 33 | 11 | 94 | 5 |
| MMX | 305 | 99 | 213 | 74 (stage-load decompressor $80B2xx) |
| SMW | 57 | 27 | 30 | 27 (overworld/level load $04DAxx) |
| KSS | 710 | 710 | forced off (SA-1) | |
| SMK, FFMQ | 0 | 0 | 0 | 0 |
Logical counters: SMW $13 stalls 443 -> 413 frames (stall at f150: 43 -> 21); MMX $0B9B 127 -> 116.
No crashes with it on (all rc=0).

## Off is identical
npref (git archive bc8a2be3) vs np (this branch), no env: all six titles "trace same" (per-frame WRAM)
and "end same" (12-file end dump incl. master clock). FFMQ run from ROM on the generic input
(NP_FFMQ_GENERIC=1): the default FFMQ point-bridge run crashes (rc=150, interp@$000030) in BOTH
reference and branch -- pre-existing, not this change.

## Built
- runner/src/beam_frame_driver.{c,h}: wait detector, SNESRECOMP_LAGSTAT, Native Pace hold
  (hold point 256 clocks before V=225; a 1364 margin caused ~820 useless holds on CT),
  API set_native_pace / _replay / _wait_flag / _wait_pc / native_pace_active.
- runner/src/common_rtl.{c,h}: rtl_apu_hold_clock (pins SPC time), rtl_native_pace_blocked.
- runner/src/desktop/host_main.c: replay flag for --input-script / replay sessions.
- tests/frame_driver/native_pace_test.c (+ stubs in tests/dma/hdma_timing_test.c, run_c_tests.sh block):
  modes off hostoff env0 on wai flag noflag cap plain -- all PASS. Existing frame_driver + dma tests pass.
- docs/NATIVE_PACE.md, linked from docs/FRAME_MODEL_HOSTS.md.

## Full tests/run_c_tests.sh (CC=clang, Windows)
Passes through Native Pace, interp816, interp_bridge, DSP-1; stops at tests/sa1/timer_span_test.c:
implicit 'setenv' on MinGW -- pre-existing Windows issue, unrelated file. Log was in scratchpad ctests.log.

## Open risks
- A wait loop that writes WRAM (RNG spin) is not detected -> holds to cap each field; port should
  declare wait flag/PC. Watch NATIVE_PACE_STAT cap hits outside loads.
- Cap hits during loads shorten loads (intended timing change).
- KSS (most lag) excluded: SA-1 clock not proven safe.

## Commands (from .local/np; scripts in the session scratchpad, recreate if gone)
- build: NP_JOBS=20 ./np_build.sh np ct kss mmx smk smw ffmq  (npref for reference build)
- off compare: NP_CMP=ref python np_run.py off np ct,kss,mmx,smk,smw
- on: python np_run.py on2 np ct,mmx,smw SNESRECOMP_LAGSTAT=1 SNESRECOMP_NATIVE_PACE=1 SNESRECOMP_NATIVE_PACE_STAT=1

## Next steps
1. Optional: review diff; delete this handoff file before any merge.
2. Send final report to the coordinator (numbers above).
