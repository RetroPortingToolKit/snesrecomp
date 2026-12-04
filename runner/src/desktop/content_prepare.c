#include "content_prepare.h"
#include "sdl_compat.h"
#include <stdlib.h>
#include <stdio.h>

#if SNESRECOMP_SDL3
typedef SDL_AtomicInt PrepareAtomic;
#define PrepareSet SDL_SetAtomicInt
#define PrepareGet SDL_GetAtomicInt
#else
typedef SDL_atomic_t PrepareAtomic;
#define PrepareSet SDL_AtomicSet
#define PrepareGet SDL_AtomicGet
#endif

typedef struct {
  const char *path;
  void (*prepare)(const char *);
  PrepareAtomic done;
} PrepareWork;

static int PrepareThread(void *opaque) {
  PrepareWork *work = opaque;
  work->prepare(work->path);
  PrepareSet(&work->done, 1);
  return 0;
}

/* No window or worker: prepare on this thread so stock still starts. */
static int PrepareWithoutWindow(const char *label, const char *path,
                                void (*prepare)(const char *)) {
  fprintf(stderr, "[content] preparation window unavailable (%s); preparing without it\n",
          SDL_GetError());
  fprintf(stderr, "[content] %s\n", label);
  prepare(path);
  return 1;
}

int SnesHostPrepareContent(const char *label, const char *path,
                          void (*prepare)(const char *)) {
  if (!prepare) return 1;
  if (!label || !*label) label = "Preparing content";
  unsigned flags = getenv("SNESRECOMP_WINDOW_HIDDEN") ? SDL_WINDOW_HIDDEN : 0;
  SDL_Window *window = snesrecomp_sdl_create_window(label, 480, 112, flags);
  if (!window) return PrepareWithoutWindow(label, path, prepare);
#if SNESRECOMP_SDL3
  SDL_Renderer *renderer = SDL_CreateRenderer(window, NULL);
#else
  SDL_Renderer *renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
#endif
  PrepareWork work = {.path=path, .prepare=prepare};
  PrepareSet(&work.done, 0);
  SDL_Thread *thread = SDL_CreateThread(PrepareThread, "content-preparation", &work);
  if (!thread) {
    if (renderer) SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    return PrepareWithoutWindow(label, path, prepare);
  }
  fprintf(stderr, "[content] %s\n", label);
  int closed = 0;
  while (!PrepareGet(&work.done)) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
#if SNESRECOMP_SDL3
      if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
#else
      if (event.type == SDL_QUIT || (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE))
#endif
      { closed = 1; SDL_HideWindow(window); }
    }
    if (renderer && !closed) {
      SDL_SetRenderDrawColor(renderer, 22, 22, 30, 255);
      SDL_RenderClear(renderer);
#if SNESRECOMP_SDL3 && SDL_VERSION_ATLEAST(3, 2, 0)
      SDL_SetRenderDrawColor(renderer, 235, 235, 245, 255);
      SDL_RenderDebugText(renderer, 24, 48, label);
#endif
      SDL_RenderPresent(renderer);
    }
    SDL_Delay(16);
  }
  SDL_WaitThread(thread, NULL);
  if (renderer) SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  return !closed;
}
