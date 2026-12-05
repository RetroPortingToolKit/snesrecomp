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
  PrepareAtomic needed;
} PrepareWork;

static _Thread_local PrepareWork *s_work;

void SnesHostContentPreparationWorkStarted(void) {
  if (s_work) PrepareSet(&s_work->needed, 1);
}

static int PrepareThread(void *opaque) {
  PrepareWork *work = opaque;
  s_work = work;
  work->prepare(work->path);
  s_work = NULL;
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
                          void (*prepare)(const char *), int reports_progress) {
  if (!prepare) return 1;
  if (!label || !*label) label = "Preparing content";
  unsigned flags = getenv("SNESRECOMP_WINDOW_HIDDEN") ? SDL_WINDOW_HIDDEN : 0;
  SDL_Window *window = NULL;
  SDL_Renderer *renderer = NULL;
  PrepareWork work = {.path=path, .prepare=prepare};
  PrepareSet(&work.done, 0);
  PrepareSet(&work.needed, !reports_progress);
  SDL_Thread *thread = SDL_CreateThread(PrepareThread, "content-preparation", &work);
  if (!thread) {
    return PrepareWithoutWindow(label, path, prepare);
  }
  int closed = 0, attempted = 0;
  while (!PrepareGet(&work.done)) {
    if (!attempted && PrepareGet(&work.needed)) {
      attempted = 1;
      char caption[512];
      snprintf(caption, sizeof(caption), "%s - work finishes before exit if closed", label);
      window = snesrecomp_sdl_create_window(caption, 480, 112, flags);
      if (window) {
#if SNESRECOMP_SDL3
        renderer = SDL_CreateRenderer(window, NULL);
#else
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
#endif
        fprintf(stderr, "[content] showing preparation window: %s\n", label);
      } else {
        fprintf(stderr, "[content] preparation window unavailable (%s); continuing without it\n",
                SDL_GetError());
      }
    }
    SDL_Event event;
    while (window && SDL_PollEvent(&event)) {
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
      SDL_RenderDebugText(renderer, 24, 80,
                         "Closing hides this window; work finishes before exit.");
#endif
      SDL_RenderPresent(renderer);
    }
    SDL_Delay(16);
  }
  SDL_WaitThread(thread, NULL);
  if (renderer) SDL_DestroyRenderer(renderer);
  if (window) SDL_DestroyWindow(window);
  if (!attempted)
    fprintf(stderr, "[content] preparation completed without a window\n");
  return !closed;
}
