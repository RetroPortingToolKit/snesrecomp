#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ios/ios_host.h"

typedef struct TestContext {
  int starts, frames, presents, activations, stops;
} TestContext;

static int start(void *opaque) {
  TestContext *ctx = (TestContext *)opaque;
  ++ctx->starts;
  return 0;
}
static int run_frame(void *opaque, uint32_t p1, uint32_t p2) {
  TestContext *ctx = (TestContext *)opaque;
  assert(p1 == 0x12u && p2 == 0x34u);
  ++ctx->frames;
  if (ctx->frames == 1) return SNES_IOS_FRAME_STALLED;
  if (ctx->frames == 2) return SNES_IOS_FRAME_ADVANCED;
  return SNES_IOS_FRAME_ERROR;
}
static void present(void *opaque) {
  ++((TestContext *)opaque)->presents;
}
static void set_active(void *opaque, int active) {
  (void)active;
  ++((TestContext *)opaque)->activations;
}
static void stop(void *opaque) {
  ++((TestContext *)opaque)->stops;
}
static int fail_start(void *opaque) {
  (void)opaque;
  return -1;
}

int main(void) {
  TestContext ctx = {0};
  SnesIOSHostGame game = {
    "test", &ctx, {start, run_frame, present, set_active, stop}
  };
  SnesIOSHostState state;
  memset(&state, 0, sizeof(state));
  assert(snesrecomp_ios_host_start(&state, &game) == 0);
  assert(ctx.starts == 1 && ctx.activations == 1);
  snesrecomp_ios_host_set_touch(&state, 0, 0x12u);
  snesrecomp_ios_host_set_controller(&state, 1, 0x34u);
  assert(snesrecomp_ios_host_iterate(&state) == 1);
  assert(state.simulation_frames == 0 && ctx.presents == 1);
  assert(snesrecomp_ios_host_iterate(&state) == 1);
  assert(state.simulation_frames == 1 && ctx.presents == 2);
  assert(snesrecomp_ios_host_iterate(&state) == 0);
  assert(state.simulation_frames == 1 && ctx.presents == 2);
  snesrecomp_ios_host_stop(&state);
  assert(ctx.stops == 1);

  game.callbacks.start = fail_start;
  assert(snesrecomp_ios_host_start(&state, &game) == -1);
  assert(ctx.stops == 2);
  puts("ios_host: all checks passed");
  return 0;
}
