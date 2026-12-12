#pragma once
/*
 * pad_poller.h -- the controller polling thread's hand-off (opt-in).
 *
 * By default SDL updates controllers inside SDL_PollEvent on the main thread,
 * once per frame. A slow driver stalls that frame: on a Steam Deck, SDL's
 * HIDAPI driver was measured holding the main thread ~8 ms every 3.4 s.
 * With [General] ControllerThread = 1 (or SNESRECOMP_CONTROLLER_THREAD=1) the
 * host sets SDL_HINT_AUTO_UPDATE_JOYSTICKS=0 and a dedicated thread calls
 * SDL_UpdateJoysticks (documented safe from any thread, SDL 3.2+). SDL posts
 * the resulting controller events to its queue as before, and the main loop
 * drains them at the same fixed point of each frame, so the guest still reads
 * one input word per frame, assembled where it always was. Replays, run-ahead,
 * rollback, netplay and RetroAchievements consume that recorded word and do
 * not see the thread.
 *
 * The two host readers that query device state directly (title action
 * bindings, the state-menu controller chord) would otherwise take SDL's
 * joystick lock and wait out a slow update. They read a snapshot instead: the
 * poller publishes one after each update, and the main loop latches the newest
 * at its event-drain point, so every reader in a frame sees the same one.
 *
 * This file is the hand-off only: no SDL, so it is unit tested
 * (tests/test_host_pad_poller.py). A triple buffer: the writer never waits for
 * the reader, the reader never waits for the writer, and the reader always
 * gets a complete snapshot, never a mix of two.
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { kSnesPadPollDevices = 16, kSnesPadPollAxes = 6 };

typedef struct SnesPadPollDevice {
  int32_t id;          /* SDL joystick instance id */
  uint8_t gamepad;     /* 1: buttons/axes read through the gamepad API */
  uint32_t buttons;    /* gamepad: bit b is gamepad button b */
  int16_t axes[kSnesPadPollAxes];
} SnesPadPollDevice;

typedef struct SnesPadPollSnapshot {
  uint64_t serial;     /* 0 = nothing published yet */
  unsigned count;
  SnesPadPollDevice device[kSnesPadPollDevices];
} SnesPadPollSnapshot;

enum { kSnesPadPollFresh = 4 };
typedef struct SnesPadPollExchange {
  SnesPadPollSnapshot slot[3];
  atomic_uint middle;  /* slot index, | kSnesPadPollFresh when unread */
  unsigned back;       /* writer's slot */
  unsigned front;      /* reader's slot */
  uint64_t published;  /* writer-owned counter */
} SnesPadPollExchange;

static inline void SnesPadPollExchange_Init(SnesPadPollExchange *x) {
  memset(x->slot, 0, sizeof(x->slot));
  x->back = 0;
  atomic_store(&x->middle, 1u);
  x->front = 2;
  x->published = 0;
}

/* Writer: fill this, then publish it. */
static inline SnesPadPollSnapshot *SnesPadPollExchange_Back(SnesPadPollExchange *x) {
  return &x->slot[x->back];
}

static inline void SnesPadPollExchange_Publish(SnesPadPollExchange *x) {
  x->slot[x->back].serial = ++x->published;
  x->back = atomic_exchange_explicit(&x->middle, x->back | kSnesPadPollFresh,
                                     memory_order_acq_rel) & 3u;
}

/* Reader: the newest published snapshot (serial 0 before the first). */
static inline const SnesPadPollSnapshot *SnesPadPollExchange_Latest(SnesPadPollExchange *x) {
  if (atomic_load_explicit(&x->middle, memory_order_acquire) & kSnesPadPollFresh)
    x->front = atomic_exchange_explicit(&x->middle, x->front, memory_order_acq_rel) & 3u;
  return &x->slot[x->front];
}

static inline const SnesPadPollDevice *SnesPadPollSnapshot_Find(
    const SnesPadPollSnapshot *s, int32_t id) {
  for (unsigned i = 0; s && i < s->count && i < kSnesPadPollDevices; ++i)
    if (s->device[i].id == id) return &s->device[i];
  return NULL;
}
