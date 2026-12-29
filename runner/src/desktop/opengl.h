#pragma once
#include <stdint.h>
#include "display_aspect.h"

/* The shared desktop OpenGL presenter (desktop/opengl.c). util.h declares
 * OpenGLRenderer_Create itself; this header carries only the presentation
 * policy a host may need to override. */

#ifdef __cplusplus
extern "C" {
#endif

/* Force the swap interval instead of deriving it from config.
 *
 * Call BEFORE the renderer is created. A host that paces presentation on its
 * own clock (an FPS cap, or a split simulation/presentation rate) passes 0,
 * so SDL_GL_SwapWindow does not block on the display as well and fight that
 * pacing. Left unset, the presenter vsyncs unless config's DisableFrameDelay
 * is on. */
/* Swap interval for the GL presenter: 0 immediate, 1 wait for the panel,
 * -1 late-swap-tearing ("Adaptive"). Call before OpenGLRenderer_Create. */
void snesrecomp_opengl_set_vsync(int interval);
void snesrecomp_opengl_capture_frame(uint32_t frame);
void snesrecomp_opengl_set_viewport(void (*compute)(int, int, int, int,
                                                   SnesDisplayViewport *));
/* Physical hi-res dots are half a logical column wide. This affects display
 * geometry only, including custom viewport callbacks, never texture data. */
void snesrecomp_opengl_set_horizontal_scale(int scale);
struct SnesHdGpu;
struct SnesHdGpuImage;
struct SnesHdGpuStats;
void snesrecomp_opengl_video_info(const char **gpu, const char **vendor,
    const char **driver, int *vsync);
int snesrecomp_opengl_hd_stats(struct SnesHdGpuStats *stats);
int snesrecomp_opengl_shader_loaded(void);
void snesrecomp_opengl_set_hd_surface(int (*compose)(struct SnesHdGpu *,
    unsigned, unsigned, unsigned, int, struct SnesHdGpuImage *));
void snesrecomp_opengl_set_hd_observer(void (*observe)(unsigned, unsigned));
void snesrecomp_opengl_set_bypass_hd(int bypass);

/* Capture the next fully composited OpenGL frame to screenshots/, as .bmp. */
void OpenGLRenderer_RequestScreenshot(void);
#if SNESRECOMP_STANDARD_REVIEW
/* Allocated top-down RGBA of the complete swapped client; caller frees it. */
unsigned char *OpenGLRenderer_ReadPresented(unsigned *width, unsigned *height);
#endif

#ifdef __cplusplus
}
#endif
