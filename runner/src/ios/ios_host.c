#include "ios_host.h"
#include <string.h>
int snesrecomp_ios_host_start(SnesIOSHostState *s, const SnesIOSHostGame *g) {
  if (!s || !g || !g->display_name || !g->callbacks.run_frame) return -1;
  memset(s, 0, sizeof(*s)); s->game = g; s->running = s->active = 1;
  if (g->callbacks.start && g->callbacks.start(g->context) != 0) {
    if (g->callbacks.stop) g->callbacks.stop(g->context);
    s->running = 0;
    return -1;
  }
  s->started = 1;
  if (g->callbacks.set_active) g->callbacks.set_active(g->context, 1);
  return 0;
}
void snesrecomp_ios_host_set_active(SnesIOSHostState *s, int active) {
  if (!s || !s->started || !s->running) return;
  active = active != 0; if (s->active == active) return;
  s->active = active;
  if (s->game->callbacks.set_active) s->game->callbacks.set_active(s->game->context, active);
}
int snesrecomp_ios_host_iterate(SnesIOSHostState *s) {
  if (!s || !s->started || !s->running) return 0;
  if (s->active) {
    uint32_t p1 = s->touch[0] | s->controller[0];
    uint32_t p2 = s->touch[1] | s->controller[1];
    int result = s->game->callbacks.run_frame(s->game->context, p1, p2);
    if (result < SNES_IOS_FRAME_STALLED) { s->running = 0; return 0; }
    if (result == SNES_IOS_FRAME_ADVANCED) ++s->simulation_frames;
  }
  if (s->game->callbacks.present) s->game->callbacks.present(s->game->context);
  return s->running;
}
void snesrecomp_ios_host_set_touch(SnesIOSHostState *s, int p, uint32_t b) {
  if (s && p >= 0 && p < 2) s->touch[p] = b;
}
void snesrecomp_ios_host_set_controller(SnesIOSHostState *s, int p, uint32_t b) {
  if (s && p >= 0 && p < 2) s->controller[p] = b;
}
void snesrecomp_ios_host_stop(SnesIOSHostState *s) {
  if (!s || !s->started) return;
  s->running = 0;
  if (s->game->callbacks.stop) s->game->callbacks.stop(s->game->context);
  s->started = s->active = 0;
}
