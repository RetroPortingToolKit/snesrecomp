#define SDL_MAIN_USE_CALLBACKS
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "ios_host.h"
#include "ios_sdl_app.h"
typedef struct SnesIOSApp { SnesIOSHostState host; } SnesIOSApp;
SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv) {
  (void)argc; (void)argv;
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) { SDL_Log("SDL_Init: %s", SDL_GetError()); return SDL_APP_FAILURE; }
  const SnesIOSHostGame *game = snesrecomp_ios_game();
  if (!game) { SDL_Log("iOS game adapter returned no descriptor"); SDL_Quit(); return SDL_APP_FAILURE; }
  SnesIOSApp *app = (SnesIOSApp *)SDL_calloc(1, sizeof(*app));
  if (!app) { SDL_Quit(); return SDL_APP_FAILURE; }
  if (snesrecomp_ios_host_start(&app->host, game) != 0) { SDL_free(app); SDL_Quit(); return SDL_APP_FAILURE; }
  *appstate = app; return SDL_APP_CONTINUE;
}
SDL_AppResult SDL_AppIterate(void *appstate) {
  SnesIOSApp *app = (SnesIOSApp *)appstate;
  return app && snesrecomp_ios_host_iterate(&app->host) ? SDL_APP_CONTINUE : SDL_APP_SUCCESS;
}
SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event) {
  SnesIOSApp *app = (SnesIOSApp *)appstate;
  if (!app || !event) return SDL_APP_CONTINUE;
  switch (event->type) {
    case SDL_EVENT_WILL_ENTER_BACKGROUND: snesrecomp_ios_host_set_active(&app->host, 0); break;
    case SDL_EVENT_DID_ENTER_FOREGROUND: snesrecomp_ios_host_set_active(&app->host, 1); break;
    case SDL_EVENT_QUIT: return SDL_APP_SUCCESS;
    default: break;
  }
  return SDL_APP_CONTINUE;
}
void SDL_AppQuit(void *appstate, SDL_AppResult result) {
  (void)result; SnesIOSApp *app = (SnesIOSApp *)appstate;
  if (!app) { SDL_Quit(); return; }
  snesrecomp_ios_host_stop(&app->host); SDL_free(app); SDL_Quit();
}
