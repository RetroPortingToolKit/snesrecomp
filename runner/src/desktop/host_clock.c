/* host_clock.c — see host_clock.h.
 *
 * Both cadences are recomp-presentation-core RetroFramePacers. The guest's
 * deadline policy stays here: a frame that spanned several hardware periods
 * advances that many periods, an on-time or debt-preserving frame keeps its
 * phase, and an ordinary frame dispatched a whole period late restarts the
 * cadence instead of bursting to repay the debt. */
#include "host_clock.h"

#include <math.h>

#define SNES_HOST_CLOCK_TICKS_PER_SECOND 1e12

static uint64_t to_ticks(const SnesHostClock *c, double seconds) {
  double ticks = (seconds - c->origin) * SNES_HOST_CLOCK_TICKS_PER_SECOND;
  if (!(ticks > 0)) return 0;
  if (ticks >= 18446744073709551615.0) return UINT64_MAX;
  return (uint64_t)(ticks + 0.5);
}

static double to_seconds(const SnesHostClock *c, uint64_t ticks) {
  return c->origin + (double)ticks / SNES_HOST_CLOCK_TICKS_PER_SECOND;
}

/* Guest frames may span fractional hardware periods (RtlLastFramePeriods), so
 * the simulation cadence steps in 1/64-period units; the remainder carries to
 * the next frame and the long-run rate stays exact. */
#define SNES_HOST_CLOCK_SUBPERIODS 64

/* The deadline `steps` cadence units after `current`. */
static uint64_t advance(RetroFramePacer *p, uint64_t current, uint64_t steps) {
  uint64_t deadline = current;
  for (uint64_t i = 0; i < steps; ++i)
    deadline = retro_frame_pacer_deadline(p, p->next);
  return deadline;
}

static void start_presentation(SnesHostClock *c, uint64_t at) {
  retro_frame_pacer_init(&c->presentation, (uint64_t)SNES_HOST_CLOCK_TICKS_PER_SECOND,
                         c->presentation_hz);
  c->presentation_deadline = retro_frame_pacer_deadline(&c->presentation, at);
  c->next_presentation = to_seconds(c, c->presentation_deadline);
}

void snes_host_clock_reset(SnesHostClock *c, double now,
                           double simulation_hz, double presentation_hz) {
  *c = (SnesHostClock){
      .origin = now,
      .simulation_hz = isfinite(simulation_hz) && simulation_hz > 0
                           ? simulation_hz : SNES_HOST_NTSC_HZ,
      .presentation_hz = isfinite(presentation_hz) && presentation_hz > 0
                             ? presentation_hz : 60};
  retro_frame_pacer_init(&c->simulation, (uint64_t)SNES_HOST_CLOCK_TICKS_PER_SECOND,
                         c->simulation_hz * SNES_HOST_CLOCK_SUBPERIODS);
  c->simulation_deadline = retro_frame_pacer_deadline(&c->simulation, 0);
  c->next_simulation = to_seconds(c, c->simulation_deadline);
  start_presentation(c, 0);
}

bool snes_host_clock_simulation_due(const SnesHostClock *c, double now) {
  return now >= c->next_simulation;
}

static void simulation_done(SnesHostClock *c, double now, bool preserve_debt,
                            double elapsed_periods, bool from_dispatch,
                            double started_at) {
  double units = c->period_carry +
      (isfinite(elapsed_periods) && elapsed_periods > 0 ? elapsed_periods : 0) *
      SNES_HOST_CLOCK_SUBPERIODS;
  const uint64_t steps = (uint64_t)floor(units);
  /* Keep ordinary sub-frame scheduling jitter on the original phase. A
   * loader may preserve its backlog so its non-interactive frames refill the
   * guest-driven audio queue; all ordinary gameplay drops stale work. */
  RetroFramePacer kept = c->simulation;
  uint64_t deadline = advance(&kept, c->simulation_deadline, steps);
  if (preserve_debt || to_ticks(c, now) <= deadline) {
    c->simulation = kept;
    c->period_carry = units - (double)steps;
  } else if (from_dispatch) {
    /* Completed work counts toward this frame's periods instead of adding an
     * idle wait: restart the cadence at the dispatch. */
    retro_frame_pacer_reset(&c->simulation);
    const uint64_t start = to_ticks(c, started_at);
    (void)retro_frame_pacer_deadline(&c->simulation, start);
    deadline = advance(&c->simulation, start, steps);
    c->period_carry = units - (double)steps;
  } else {
    /* Without a dispatch time the next frame is due a period after now. */
    retro_frame_pacer_reset(&c->simulation);
    const uint64_t start = to_ticks(c, now);
    (void)retro_frame_pacer_deadline(&c->simulation, start);
    deadline = advance(&c->simulation, start, SNES_HOST_CLOCK_SUBPERIODS);
    c->period_carry = 0;
  }
  c->simulation_deadline = deadline;
  c->next_simulation = to_seconds(c, deadline);
  ++c->simulation_frames;
}

void snes_host_clock_simulation_done(SnesHostClock *c, double now,
                                     bool preserve_debt, double elapsed_periods) {
  simulation_done(c, now, preserve_debt, elapsed_periods, false, now);
}

void snes_host_clock_simulation_done_from_start(SnesHostClock *c,
    double started_at, double now, bool preserve_debt, double elapsed_periods) {
  /* Work already consumed time in this frame. Dropping stale scheduling debt
   * must not add another full period after that work finished. Genuine guest
   * lag periods still count. A dispatch less than a period late (behind a
   * present that waited for the display) keeps its phase; a later one starts
   * fresh. */
  const bool jitter = started_at < c->next_simulation + 1.0 / c->simulation_hz;
  simulation_done(c, now, preserve_debt || jitter, elapsed_periods, true, started_at);
}

bool snes_host_clock_presentation_due(const SnesHostClock *c, double now) {
  return now >= c->next_presentation;
}

void snes_host_clock_set_presentation_hz(SnesHostClock *c, double now,
                                         double presentation_hz) {
  if (!isfinite(presentation_hz) || presentation_hz <= 0) return;
  c->presentation_hz = presentation_hz;
  start_presentation(c, to_ticks(c, now));
}

bool snes_host_clock_presentation_first(const SnesHostClock *c, double now) {
  return snes_host_clock_presentation_due(c, now) &&
         c->next_presentation < c->next_simulation;
}

/* The display deadline of a picture drawn at `now`: the last one not after it.
 * Leaves `pacer` there and counts the deadlines it passed. */
static uint64_t presentation_slot(const SnesHostClock *c, double now,
                                  RetroFramePacer *pacer, uint64_t *missed) {
  const uint64_t at = to_ticks(c, now);
  uint64_t slot = c->presentation_deadline;
  *pacer = c->presentation;
  for (*missed = 0; pacer->period && pacer->next <= at; ++*missed)
    slot = retro_frame_pacer_deadline(pacer, pacer->next);
  return slot;
}

double snes_host_clock_presentation_time(const SnesHostClock *c, double now) {
  RetroFramePacer pacer;
  uint64_t missed;
  return to_seconds(c, presentation_slot(c, now, &pacer, &missed));
}

void snes_host_clock_presentation_done(SnesHostClock *c, double now) {
  /* Overdue display deadlines are dropped, never presented as a burst: the
   * next deadline is the first one after `now`, on the original phase. */
  RetroFramePacer pacer;
  uint64_t missed;
  (void)presentation_slot(c, now, &pacer, &missed);
  c->presentation = pacer;
  c->missed_presentations += missed;
  c->presentation_deadline = retro_frame_pacer_deadline(&c->presentation, c->presentation.next);
  c->next_presentation = to_seconds(c, c->presentation_deadline);
  ++c->presentations;
}

double snes_host_clock_alpha(const SnesHostClock *c, double now) {
  return fmax(0, fmin(1, 1 - (c->next_simulation - now) * c->simulation_hz));
}

double snes_host_clock_next_deadline(const SnesHostClock *c) {
  return fmin(c->next_simulation, c->next_presentation);
}

bool snes_host_valid_fps(unsigned fps) {
  return fps == 0 || fps == 60 || fps == 90 || fps == 120 || fps == 144 ||
         fps == 165 || fps == 240 || fps == 360;
}

double snes_host_presentation_hz(unsigned fps, double display_refresh) {
  if (!snes_host_valid_fps(fps)) fps = 0;
  if (fps) return fps;
  if (!isfinite(display_refresh) || display_refresh < 1) return 60;
  return fmin(display_refresh, 360);
}
