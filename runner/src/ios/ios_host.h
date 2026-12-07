#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* run_frame reports the simulation result, not application liveness. A held
 * co-op frame is STALLED and must not terminate the app or advance its count. */
typedef enum SnesIOSHostFrameResult {
  SNES_IOS_FRAME_ERROR = -1,
  SNES_IOS_FRAME_STALLED = 0,
  SNES_IOS_FRAME_ADVANCED = 1
} SnesIOSHostFrameResult;

typedef struct SnesIOSHostCallbacks {
  int (*start)(void *context);
  int (*run_frame)(void *context, uint32_t player1, uint32_t player2);
  void (*present)(void *context);
  void (*set_active)(void *context, int active);
  void (*stop)(void *context);
} SnesIOSHostCallbacks;
typedef struct SnesIOSHostGame {
  const char *display_name;
  void *context;
  SnesIOSHostCallbacks callbacks;
} SnesIOSHostGame;
typedef struct SnesIOSHostState {
  const SnesIOSHostGame *game;
  uint32_t touch[2], controller[2];
  uint64_t simulation_frames;
  int started, active, running;
} SnesIOSHostState;
int snesrecomp_ios_host_start(SnesIOSHostState *, const SnesIOSHostGame *);
void snesrecomp_ios_host_set_active(SnesIOSHostState *, int active);
int snesrecomp_ios_host_iterate(SnesIOSHostState *);
void snesrecomp_ios_host_set_touch(SnesIOSHostState *, int player, uint32_t buttons);
void snesrecomp_ios_host_set_controller(SnesIOSHostState *, int player, uint32_t buttons);
void snesrecomp_ios_host_stop(SnesIOSHostState *);
#ifdef __cplusplus
}
#endif
