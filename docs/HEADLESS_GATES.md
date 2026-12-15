# Headless gates

A gate checks a port with scripted headless runs of the game, compared
against a reference: the all-interpreter build, an oracle emulator, or a
stored result. This page is for whoever writes or runs one, agents
included. A gate that ignores it can take hours; the same checks done
this way take minutes.

## 1. Run unpaced

The desktop host paces every run to real time unless told otherwise. An
input script, `--exit-at-frame` and dummy SDL drivers do not change that;
only capture mode does. Pass `--unpaced`, or write `DisableFrameDelay = 1`
into the job's `config.ini`. Pacing is host presentation: the guest runs
the same frames either way.

Measured on one FFMQ sweep point (2026-12-06): about 1,970 frames of boot,
Continue and a walk pattern.

| Build | Paced | Unpaced |
|---|---|---|
| Native | 32.8 s | 5.2 s |
| All-interpreter | 32.8 s | 9.0 s |

End WRAM was byte-identical in all four runs. A gate of about 380 such
points, run on both builds at six jobs, took 80-120 minutes paced;
unpaced, it is about 15.

The host prints a `[pacing]` line when a scripted run under a dummy or
offscreen video driver is still paced. Presentation benchmarks
([BENCHMARKING.md](BENCHMARKING.md)) stay paced on purpose.

A scripted run under those drivers also skips the SDL renderer's clear,
scale and present: nobody can see the window, and on the dummy driver the
software scaler took about a fifth of the main thread. Frame dumps, the
debug server and capture mode still get every frame.
Measured on the same kind of FFMQ point (3,121 frames, unpaced, four
interleaved pairs): 19-29% less wall time, with WRAM byte-identical every
frame across the 17 boss fights. `SNESRECOMP_HEADLESS_PRESENT=1` keeps
presenting, for debugging the presenter itself.

## 2. Use the cores

A paced run mostly sleeps, so a job count chosen for paced runs is far too
low. An unpaced run keeps one main thread busy, plus audio. Run about as
many jobs as the machine has physical cores, and leave headroom for
whatever else is running.

## 3. Do not re-run a reference that has not changed

The reference side changes far less often than the build under test.
Cache its results, keyed on everything that determines them:

- the reference executable's hash;
- the input (save or state bytes, and the script);
- the frame count.

Re-run only on a miss. In a native-against-interpreter gate this removes
more than half the work. A second pass over the same points with a
different native option then needs only the native side.

## 4. Keep two tiers

- **Quick gate, while iterating:** the points that cover what changed,
  plus a handful of representative ones (a boss, a menu, a room or two).
  Minutes.
- **Full gate, once:** before a push or merge.

Do not restart a full gate because a commit landed; first check whether
it touches what the gate measures. A change to one subsystem needs that
subsystem's points. Re-running every point after every edit is the most
common way a gate eats a day.

## 5. Start near the work

Booting and menuing to each point costs the same every run: about 760 of
the 1,970 frames above. Where the builds being compared load the same
snapshot, save a state at the point once, start each run from it with
`--load-state`, and invalidate those states when the snapshot identity
changes.

## 6. Stop at the answer

Exit as soon as the comparison is decided. Keep only the artifacts the
comparison or a human will read; copying an executable and writing every
dump for hundreds of runs adds up.
