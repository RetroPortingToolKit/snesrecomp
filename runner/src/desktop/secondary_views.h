#pragma once
#include <stdbool.h>
#include "frame_views.h"
#include "sdl_compat.h"
bool SnesSecondaryViewsPresent(SDL_Window *primary, const uint8_t *field,
    int width, int height, SnesSecondaryViewCallback *describe);
bool SnesSecondaryViewsEvent(const SDL_Event *event);
void SnesSecondaryViewsDestroy(void);
