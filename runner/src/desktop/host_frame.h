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
#ifdef __cplusplus
}
#endif
