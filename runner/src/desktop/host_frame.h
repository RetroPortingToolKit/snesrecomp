#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct SnesHostFrameOps {
  void (*before)(void *context);
  uint32_t (*begin)(void *context, uint32_t input, uint32_t active_mask);
  int (*run)(void *context, uint32_t input_word);
  void (*end)(void *context);
} SnesHostFrameOps;
int snesrecomp_host_frame_execute(const SnesHostFrameOps *ops, void *context,
                                  uint32_t input, uint32_t active_mask);

/* Rollback replay advances guest state without publishing a normal frame.
 * begin/end bracket platform-specific replay state and pixel suppression;
 * the shared transaction guarantees before -> guest -> raster -> restore. */
typedef struct SnesHostReplayOps {
  void (*begin)(void *context);
  void (*before)(void *context);
  void (*run)(void *context, uint32_t input);
  void (*raster)(void *context);
  void (*end)(void *context);
} SnesHostReplayOps;
int snesrecomp_host_frame_replay(const SnesHostReplayOps *ops, void *context,
                                 uint32_t input);
#ifdef __cplusplus
}
#endif
