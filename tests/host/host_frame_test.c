#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "desktop/host_frame.h"

typedef struct FrameTestContext {
  int sequence;
  uint32_t prepared_word;
  int captured;
} FrameTestContext;

static void before(void *opaque) {
  FrameTestContext *ctx = (FrameTestContext *)opaque;
  assert(ctx->sequence++ == 0);
}
static uint32_t begin(void *opaque, uint32_t input, uint32_t active_mask) {
  FrameTestContext *ctx = (FrameTestContext *)opaque;
  assert(ctx->sequence++ == 1);
  ctx->prepared_word = input | active_mask;
  return ctx->prepared_word;
}
static int run(void *opaque, uint32_t input_word) {
  FrameTestContext *ctx = (FrameTestContext *)opaque;
  assert(ctx->sequence++ == 2);
  assert(input_word == ctx->prepared_word);
  return ctx->captured;
}
static void end(void *opaque) {
  FrameTestContext *ctx = (FrameTestContext *)opaque;
  assert(ctx->sequence++ == 3);
}

int main(void) {
  const SnesHostFrameOps ops = {before, begin, run, end};
  FrameTestContext ctx = {0};
  ctx.captured = 1;
  assert(snesrecomp_host_frame_execute(&ops, &ctx, 0x10u, 0x03u) == 1);
  assert(ctx.sequence == 4 && ctx.prepared_word == 0x13u);
  ctx.sequence = 0;
  ctx.captured = 0;
  assert(snesrecomp_host_frame_execute(&ops, &ctx, 0x20u, 0x04u) == 0);
  assert(ctx.sequence == 4 && ctx.prepared_word == 0x24u);
  assert(snesrecomp_host_frame_execute(NULL, &ctx, 0, 0) == -1);
  puts("host_frame: all checks passed");
  return 0;
}
