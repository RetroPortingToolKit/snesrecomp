/*
 * host_clock_test.c — the desktop host's pacing clock (runner/src/desktop/
 * host_clock.c), checked in isolation.
 *
 * These cases came up from SuperMetroidRecomp with the clock itself. Each one
 * is a bug that shipped: a lag frame that made the next N frames burst, a
 * paused window whose wall-time debt was repaid as a sprint, a loader whose
 * 18 hardware periods were counted a second time as 17 extra iterations.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "host_clock.h"

#ifdef SNES_TEST_REFERENCE_CLOCK
#define COMPLETE(c, start, now, debt, periods) \
  ((void)(start), snes_host_clock_simulation_done(c, now, debt, periods))
#else
#define COMPLETE snes_host_clock_simulation_done_from_start
#endif

static void completed_work_is_not_idle(double work, double present) {
  SnesHostClock c;
  snes_host_clock_reset(&c, 0, SNES_HOST_NTSC_HZ, 60);
  double now=0, idle=0;
  for(unsigned i=0;i<120;++i) {
    if(now<c.next_simulation) {idle+=c.next_simulation-now;now=c.next_simulation;}
    double started=now;now+=work;
    COMPLETE(&c,started,now,false,1);now+=present;
  }
  printf("host work=%.3f present=%.3f: wall=%.6f idle=%.6f fps=%.3f\n",
      work,present,now,idle,120/now);
  assert(idle<1e-9 && fabs(now-120*(work+present))<1e-9);
}

/* Each picture advances the game by the same amount, however uneven the work:
 * the host loop with drawing costs from `least` to `most` seconds. */
static void pictures_move_evenly(double hz, double least, double most) {
  SnesHostClock c;
  snes_host_clock_reset(&c, 0, SNES_HOST_NTSC_HZ, hz);
  double now = 0, last = -1;
  unsigned seed = 1;
  while (c.presentations < 2000) {
    if (snes_host_clock_simulation_due(&c, now) && !snes_host_clock_presentation_first(&c, now)) {
      double started = now;
      snes_host_clock_simulation_done_from_start(&c, started, now += 0.0012, false, 1);
    }
    if (snes_host_clock_presentation_due(&c, now)) {
      double at = (double)c.simulation_frames +
                  snes_host_clock_alpha(&c, snes_host_clock_presentation_time(&c, now));
      if (last >= 0) assert(fabs(at - last - SNES_HOST_NTSC_HZ / hz) < 1e-6);
      last = at;
      snes_host_clock_presentation_done(&c, now);
      seed = seed * 1103515245u + 12345u;
      now += least + (most - least) * ((seed >> 16) & 0x7fff) / 32767.0;
    } else {
      now = fmax(now, snes_host_clock_next_deadline(&c));
    }
  }
  assert(c.missed_presentations == 0);
}

int main(void) {
  pictures_move_evenly(119.89, 0.004, 0.008);
  pictures_move_evenly(90, 0.002, 0.010);
  pictures_move_evenly(143.98, 0.003, 0.006);
  /* Slow CPU work and serial guest/presentation work must run at their real
   * capacity; re-anchoring after completion adds an artificial idle period. */
  completed_work_is_not_idle(0.018,0);
  completed_work_is_not_idle(0.011,0.008);
  const double sim = SNES_HOST_NTSC_HZ;
  const unsigned rates[] = {60, 90, 120, 144, 165, 240, 360};
  for (unsigned r = 0; r < sizeof(rates) / sizeof(rates[0]); ++r) {
    SnesHostClock clock;
    snes_host_clock_reset(&clock, 0, sim, rates[r]);
    for (int ms = 0; ms <= 10000; ++ms) {
      double now = ms / 1000.0;
      while (snes_host_clock_simulation_due(&clock, now))
        snes_host_clock_simulation_done(&clock, now, false, 1);
      if (snes_host_clock_presentation_due(&clock, now))
        snes_host_clock_presentation_done(&clock, now);
      double alpha = snes_host_clock_alpha(&clock, now);
      assert(alpha >= 0 && alpha <= 1);
    }
    /* Ten seconds of NTSC frames, whatever the presentation rate. */
    assert(clock.simulation_frames == 601);
    assert(clock.presentations >= rates[r] * 10 - 1 &&
           clock.presentations <= rates[r] * 10 + 1);
  }

  /* Realtime play must discard stalled wall-time debt: five seconds without
   * a simulated frame is one frame, not three hundred. */
  SnesHostClock stalled;
  snes_host_clock_reset(&stalled, 0, sim, 144);
  snes_host_clock_presentation_done(&stalled, 5);
  assert(stalled.simulation_frames == 0 && snes_host_clock_simulation_due(&stalled, 5));
  while (snes_host_clock_simulation_due(&stalled, 5))
    snes_host_clock_simulation_done(&stalled, 5, false, 1);
  assert(stalled.simulation_frames == 1);
  SnesHostClock dispatch;
  snes_host_clock_reset(&dispatch,0,sim,144);
  COMPLETE(&dispatch,5,5,false,1);
  assert(dispatch.simulation_frames==1 && !snes_host_clock_simulation_due(&dispatch,5));
  /* Dropping a late dispatch cannot throw away genuine multi-period guest
   * work; preserve-debt loading still retains its original clock phase. */
  snes_host_clock_reset(&dispatch,0,sim,144);
  COMPLETE(&dispatch,5,5.1,false,18);
  assert(fabs(dispatch.next_simulation-(5+18/sim))<1e-9);
  snes_host_clock_reset(&dispatch,0,sim,144);
  COMPLETE(&dispatch,5,5.1,true,18);
  assert(fabs(dispatch.next_simulation-18/sim)<1e-9);

  /* Steps held up for less than a period lose no game time. */
  snes_host_clock_reset(&dispatch,0,sim,120);
  for (int i = 0; i < 600; ++i) {
    double started = dispatch.next_simulation + 0.9/sim;
    COMPLETE(&dispatch,started,started+0.2/sim,false,1);
  }
  assert(fabs(dispatch.next_simulation-600/sim)<1e-9);

  /* A title may ask to PRESERVE the debt (a loading phase that refills a
   * guest-driven audio queue) -- then the backlog is repaid in full. */
  SnesHostClock loading;
  snes_host_clock_reset(&loading, 0, sim, 144);
  while (snes_host_clock_simulation_due(&loading, 5))
    snes_host_clock_simulation_done(&loading, 5, true, 1);
  assert(loading.simulation_frames == 301);

  /* A frame that spanned 18 hardware periods already generated their audio.
   * Waiting those periods must not trigger 17 extra game iterations. */
  SnesHostClock extended;
  snes_host_clock_reset(&extended, 0, sim, 165);
  snes_host_clock_simulation_done(&extended, 0.23, true, 18);
  assert(fabs(extended.next_simulation - 18 / sim) < 1e-9);
  assert(!snes_host_clock_simulation_due(&extended, 0.29));
  snes_host_clock_simulation_done(&extended, 18 / sim, false, 1);
  assert(fabs(extended.next_simulation - 19 / sim) < 1e-9);

  /* A PAL title passes its own rate; nothing in the clock is NTSC. */
  SnesHostClock pal;
  snes_host_clock_reset(&pal, 0, 50.0, 50.0);
  for (int ms = 0; ms <= 1000; ++ms) {
    double now = ms / 1000.0;
    while (snes_host_clock_simulation_due(&pal, now))
      snes_host_clock_simulation_done(&pal, now, false, 1);
  }
  assert(pal.simulation_frames >= 50 && pal.simulation_frames <= 51); /* 1.0 vs 50 x 0.02 in floating point */

  /* Presentation-rate policy: an explicit supported fps wins, otherwise the
   * display's refresh, clamped; garbage falls back to 60. */
  assert(snes_host_valid_fps(0) && snes_host_valid_fps(144) && !snes_host_valid_fps(100));
  assert(snes_host_presentation_hz(0, 165) == 165);
  assert(snes_host_presentation_hz(0, 1000) == 360);
  assert(snes_host_presentation_hz(0, NAN) == 60);
  assert(snes_host_presentation_hz(120, 165) == 120);
  assert(snes_host_presentation_hz(100, 165) == 165);

  puts("host_clock: all checks passed");
  return 0;
}
