#include "secondary_views.h"
#include <string.h>

typedef struct ViewWindow {
  SDL_Window *window;
  SDL_Renderer *renderer;
  SDL_Texture *texture;
  int width, height, closed;
} ViewWindow;
static ViewWindow s_views[7];
static void destroy(ViewWindow *view) {
  if (!view->window && !view->renderer && !view->texture) { memset(view,0,sizeof(*view)); return; }
  SDL_Window *previous_window = SDL_GL_GetCurrentWindow();
  SDL_GLContext previous_context = SDL_GL_GetCurrentContext();
  if (previous_window == view->window) { previous_window = NULL; previous_context = NULL; }
  if (view->texture) SDL_DestroyTexture(view->texture);
  if (view->renderer) SDL_DestroyRenderer(view->renderer);
  if (view->window) SDL_DestroyWindow(view->window);
  memset(view, 0, sizeof(*view));
  if (SDL_GL_GetCurrentWindow() != previous_window || SDL_GL_GetCurrentContext() != previous_context)
    SDL_GL_MakeCurrent(previous_window, previous_context);
}
static void deactivate(ViewWindow *view) {
  int closed = view->closed;
  destroy(view);
  view->closed = closed;
}
static void arrange(SDL_Window *primary, SDL_Window *secondary, int width, int height) {
  if (SDL_GetWindowFlags(primary) & SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP) return;
  SDL_Rect bounds;
  if (!snesrecomp_sdl_get_display_usable_bounds(primary, &bounds)) return;
  int maximum_width = (bounds.w - 36) / 2, maximum_height = bounds.h - 72;
  if (maximum_width < 1 || maximum_height < 1) return;
  if (width > maximum_width) { height = height * maximum_width / width; width = maximum_width; }
  if (height > maximum_height) { width = width * maximum_height / height; height = maximum_height; }
  if (width < 1 || height < 1) return;
  int y = bounds.y + (bounds.h - height) / 2;
  SDL_SetWindowSize(primary, width, height);
  SDL_SetWindowSize(secondary, width, height);
  SDL_SetWindowPosition(primary, bounds.x + 12, y);
  SDL_SetWindowPosition(secondary, bounds.x + bounds.w - width - 12, y);
}
static bool present_views(SDL_Window *primary, const uint8_t *field,
    int width, int height, SnesSecondaryViewCallback *describe) {
  if (!describe) return true;
  for (unsigned i = 0; i < 7; ++i) {
    ViewWindow *view = &s_views[i];
    SnesSecondaryView job = {0};
    if (!describe || !describe(field, width, height, i, 0, 0, &job)) {
      deactivate(view); continue;
    }
    if (view->closed) continue;
    if (!view->window) {
      int w = job.initial_width > 0 ? job.initial_width : 768;
      int h = job.initial_height > 0 ? job.initial_height : 288;
      uint64_t flags = SDL_WINDOW_RESIZABLE | (SDL_GetWindowFlags(primary) & SDL_WINDOW_HIDDEN);
      view->window = snesrecomp_sdl_create_window(job.title ? job.title : "Player view", w, h, flags);
      if (!view->window) return false;
      view->renderer = snesrecomp_sdl_create_renderer(view->window, false, false);
      if (!view->renderer) return false;
      arrange(primary, view->window, w, h);
    }
    int dw, dh;
    snesrecomp_sdl_get_render_output_size(view->renderer, &dw, &dh);
    if (dw <= 0 || dh <= 0) continue;
    if (!describe(field, width, height, i, dw, dh, &job)) { deactivate(view); continue; }
    const SnesDesktopPresentSurface *surface = &job.view.surface;
    if (!surface->pixels || surface->width <= 0 || surface->height <= 0 ||
        surface->pitch < (size_t)surface->width * 4 || surface->pitch > INT32_MAX) return false;
    if (!view->texture || view->width != surface->width || view->height != surface->height) {
      if (view->texture) SDL_DestroyTexture(view->texture);
      view->texture = SDL_CreateTexture(view->renderer, SDL_PIXELFORMAT_ARGB8888,
          SDL_TEXTUREACCESS_STREAMING, surface->width, surface->height);
      if (!view->texture) return false;
      view->width = surface->width; view->height = surface->height;
      snesrecomp_sdl_set_texture_linear(view->texture, false);
      snesrecomp_sdl_set_texture_opaque(view->texture);
    }
    if (SDL_UpdateTexture(view->texture, NULL, surface->pixels, (int)surface->pitch)
#if SNESRECOMP_SDL3
        == false
#else
        != 0
#endif
    ) return false;
    SDL_Rect src = {job.view.source.x, job.view.source.y,
        job.view.source.width, job.view.source.height};
    SDL_Rect dst = {job.view.destination.x, job.view.destination.y,
        job.view.destination.width, job.view.destination.height};
    SDL_SetRenderDrawColor(view->renderer, 0, 0, 0, 255);
    SDL_RenderClear(view->renderer);
    snesrecomp_sdl_render_texture(view->renderer, view->texture, &src, &dst);
    SDL_RenderPresent(view->renderer);
  }
  return true;
}
bool SnesSecondaryViewsPresent(SDL_Window *primary, const uint8_t *field,
    int width, int height, SnesSecondaryViewCallback *describe) {
  if (!describe) return true;
  SDL_Window *previous_window = SDL_GL_GetCurrentWindow();
  SDL_GLContext previous_context = SDL_GL_GetCurrentContext();
  bool ok = present_views(primary, field, width, height, describe);
  if (SDL_GL_GetCurrentWindow() != previous_window || SDL_GL_GetCurrentContext() != previous_context)
    SDL_GL_MakeCurrent(previous_window, previous_context);
  return ok;
}
bool SnesSecondaryViewsEvent(const SDL_Event *event) {
#if SNESRECOMP_SDL3
  if (event->type != SDL_EVENT_WINDOW_CLOSE_REQUESTED) return false;
#else
  if (event->type != SDL_WINDOWEVENT || event->window.event != SDL_WINDOWEVENT_CLOSE) return false;
#endif
  for (unsigned i = 0; i < 7; ++i) {
    ViewWindow *view = &s_views[i];
    if (view->window && SDL_GetWindowID(view->window) == event->window.windowID) {
      destroy(view); view->closed = 1; return true;
    }
  }
  return false;
}
void SnesSecondaryViewsDestroy(void) { for (unsigned i = 0; i < 7; ++i) destroy(&s_views[i]); }
