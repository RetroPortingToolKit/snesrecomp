#include "host_frame.h"
int snesrecomp_host_frame_execute(const SnesHostFrameOps *ops, void *context,
                                  uint32_t input, uint32_t active_mask) {
  if (!ops || !ops->begin || !ops->run) return -1;
  if (ops->before) ops->before(context);
  uint32_t word = ops->begin(context, input, active_mask);
  int captured = ops->run(context, word) != 0;
  if (ops->end) ops->end(context);
  return captured;
}

int snesrecomp_host_frame_replay(const SnesHostReplayOps *ops, void *context,
                                 uint32_t input) {
  if (!ops || !ops->run) return -1;
  if (ops->begin) ops->begin(context);
  if (ops->before) ops->before(context);
  ops->run(context, input);
  if (ops->raster) ops->raster(context);
  if (ops->end) ops->end(context);
  return 0;
}
