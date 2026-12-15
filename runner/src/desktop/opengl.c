/*
 * opengl.c — the shared desktop OpenGL presenter.
 *
 * util.h has declared `OpenGLRenderer_Create(struct RendererFuncs *)` for a
 * long time, and mmx23_host_main.inc calls it, but the framework shipped no
 * implementation: every port carried its own copy. Seven of them did, at
 * ~225 lines each, differing only in the name of a per-game viewport helper.
 *
 * That is the shape a shared fix cannot reach, and the cost was already on
 * the board: one port's copy computed
 *
 *     int viewport_y = (viewport_height - viewport_height) >> 1;
 *
 * which is zero for every window size, so its picture never centred
 * vertically. Six other copies had the line right. Nothing could tell them
 * apart because nothing compared them.
 *
 * Presentation policy comes from the framework's own config (`display_aspect`,
 * `ignore_aspect_ratio`, `linear_filtering`, `shader`) via
 * SnesDisplayAspect_ComputeViewport, which already handles all three pixel
 * aspects, integer scaling and seam suppression — the per-game helpers this
 * replaces mostly hardcoded 7:6.
 *
 * Vendored originally from snesrev/smw's src/opengl.c (MIT, (c) 2023 snesrev,
 * (c) 2021 elzo_d); see THIRD_PARTY_ATTRIBUTION.md.
 */

#include "gl_core_3_1.h"
#include "sdl_compat.h"

#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "types.h"
#include "util.h"
#include "glsl_shader.h"
#include "slang_shader.h"
#include "blur_borders.h"
#include "config.h"
#include "display_aspect.h"
#include "hd_gpu.h"
#include "headless_capture.h"
#include "host_report.h"
#include "present_shader.h"
#include "shader_warmup.h"
#if SNESRECOMP_SDL3
#define DeleteGlContext SDL_GL_DestroyContext
#else
#define DeleteGlContext SDL_GL_DeleteContext
#endif

#define CODE(...) #__VA_ARGS__

static SDL_Window *g_window;
static uint8 *g_screen_buffer;
static size_t g_screen_buffer_size;
static uint8 *g_capture_pixels;
static size_t g_capture_pixels_size;
static uint32_t g_capture_frame;
static int g_draw_width, g_draw_height;
static int g_horizontal_scale = 1;
void snesrecomp_opengl_set_horizontal_scale(int scale) {
  g_horizontal_scale = scale == 2 ? 2 : 1;
}
static unsigned int g_program, g_flash_program, g_VAO;
static GlTextureWithSize g_texture;
static GLuint g_blur_texture;

/* Blurred borders: see blur_borders.h. */
static void DrawBlurredBorders(const uint32_t *src, int w, int h, int dw, int dh) {
  if (!src || w <= 0 || h <= 0) return;
  uint32_t out[kBlurH][kBlurW];
  SnesBlurBorders_Compute(src, w, w, h, out);
  if (!g_blur_texture) glGenTextures(1, &g_blur_texture);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, g_blur_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kBlurW, kBlurH, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, out);
  glViewport(0, 0, dw, dh);
  glUseProgram(g_program);
  glUniform1i(glGetUniformLocation(g_program, "exactNearest"), 0);
  glBindVertexArray(g_VAO);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static GlslShader *g_glsl_shader;
int snesrecomp_opengl_shader_loaded(void) {return g_glsl_shader!=NULL || SnesSlang_Active();}
static SnesHdGpu *g_hd_gpu;
static bool g_hd_tried;
static uint g_hd_surface_osd;
static int (*g_hd_surface)(SnesHdGpu *, unsigned, unsigned, unsigned, int, SnesHdGpuImage *);
static void (*g_hd_observer)(unsigned, unsigned);
void snesrecomp_opengl_set_hd_observer(void (*observe)(unsigned,unsigned)) {g_hd_observer=observe;}
void snesrecomp_opengl_video_info(const char **gpu,const char **vendor,
    const char **driver,int *vsync) {
  *gpu=(const char *)glGetString(GL_RENDERER);
  *vendor=(const char *)glGetString(GL_VENDOR);
  *driver=(const char *)glGetString(GL_VERSION);
#if SNESRECOMP_SDL3
  SDL_GL_GetSwapInterval(vsync);
#else
  *vsync=SDL_GL_GetSwapInterval();
#endif
}
int snesrecomp_opengl_hd_stats(SnesHdGpuStats *stats) {
  return g_hd_gpu && SnesHdGpuReadStats(g_hd_gpu,false,stats);
}
void snesrecomp_opengl_set_hd_surface(int (*compose)(SnesHdGpu *,
    unsigned, unsigned, unsigned, int, SnesHdGpuImage *)) { g_hd_surface = compose; }
static const SnesHdFrame *g_hd_frame;
static const uint32_t *g_hd_overlay;
static size_t g_hd_overlay_pitch;
void snesrecomp_opengl_set_hd(const SnesHdFrame *frame,
                            const uint32_t *overlay, size_t pitch) {
  g_hd_frame = frame; g_hd_overlay = overlay; g_hd_overlay_pitch = pitch;
}
static bool g_want_screenshot;
static double g_screenshot_flash_start_time = -1.0;
static const double kScreenshotFlashSeconds = 0.15;

void snesrecomp_opengl_capture_frame(uint32_t frame) {
  g_capture_frame = frame;
}

extern void MkDir(const char *s);

/* -1 = decide from config at init. A host that paces presentation itself
 * (an FPS cap, a simulation/presentation split) sets 0 so the swap does not
 * also block; one that wants the driver to pace it sets 1. */
/* -1 is a legal interval (adaptive), so "did the host say anything?" needs
 * its own flag rather than a sentinel value. */
static int g_vsync_override;
static bool g_vsync_set;
static void (*g_compute_viewport)(int, int, int, int, SnesDisplayViewport *);

void snesrecomp_opengl_set_viewport(void (*compute)(int, int, int, int,
                                                   SnesDisplayViewport *)) {
  g_compute_viewport = compute;
}

/* interval: 0 immediate, 1 wait for the panel, -1 late-swap-tearing
 * ("Adaptive"). Stored as-is; OpenGLRenderer_Init applies it. */
void snesrecomp_opengl_set_vsync(int interval) {
  g_vsync_override = interval;
  g_vsync_set = true;
}

static void GL_APIENTRY MessageCallback(GLenum source,
                GLenum type,
                GLuint id,
                GLenum severity,
                GLsizei length,
                const GLchar *message,
                const void *userParam) {
  (void)source; (void)id; (void)length; (void)userParam;
  if (type == GL_DEBUG_TYPE_OTHER)
    return;

  fprintf(stderr, "GL CALLBACK: %s type = 0x%x, severity = 0x%x, message = %s\n",
          (type == GL_DEBUG_TYPE_ERROR ? "** GL ERROR **" : ""),
          type, severity, message);
  if (type == GL_DEBUG_TYPE_ERROR)
    Die("OpenGL error!\n");
}

static SDL_GLContext g_context;
/* The shader path that is loaded (or that failed to load), so Reconfigure
 * reloads only when the setting actually changed. */
static char g_shader_path[1024];
static bool g_shader_resolved;

static void ApplySwapInterval(void) {
  int interval = g_vsync_set ? g_vsync_override
                             : (g_config.disable_frame_delay ? 0 : 1);
  /* Not every driver has EXT_swap_control_tear; fall back to an ordinary
   * wait rather than to immediate, which is what the player did not ask
   * for. SDL2 returns 0 on success, SDL3 returns true. */
#if SNESRECOMP_SDL3
  bool ok = SDL_GL_SetSwapInterval(interval);
#else
  bool ok = SDL_GL_SetSwapInterval(interval) == 0;
#endif
  if (!ok && interval < 0) SDL_GL_SetSwapInterval(1);
}

static void LogGlContext(SDL_Window *window) {
  const char *vendor = (const char *)glGetString(GL_VENDOR);
  const char *renderer = (const char *)glGetString(GL_RENDERER);
  const char *version = (const char *)glGetString(GL_VERSION);
  int interval = 0;
#if SNESRECOMP_SDL3
  const char *query = SDL_GL_GetSwapInterval(&interval) ? "ok" : "failed";
#else
  interval = SDL_GL_GetSwapInterval();
  const char *query = "sdl2-value";
#endif
#if SNESRECOMP_SDL3
  SDL_DisplayID display = SDL_GetDisplayForWindow(window);
  const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(display);
#else
  int display = SDL_GetWindowDisplayIndex(window);
  SDL_DisplayMode current_mode;
  const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(display, &current_mode) == 0
      ? &current_mode : NULL;
#endif
  const char *display_name = SDL_GetDisplayName(display);
  host_report_breadcrumb("video GL display: %s width=%d height=%d refresh_hz=%.3f",
      display_name ? display_name : "<unavailable>", mode ? mode->w : 0,
      mode ? mode->h : 0, mode ? (double)mode->refresh_rate : 0.0);
  unsigned long long flags = (unsigned long long)SDL_GetWindowFlags(window);
  host_report_breadcrumb("video GL vendor: %s", vendor ? vendor : "<unavailable>");
  host_report_breadcrumb("video GL renderer: %s", renderer ? renderer : "<unavailable>");
  host_report_breadcrumb("video GL version: %s", version ? version : "<unavailable>");
  host_report_breadcrumb("video GL window: swap_interval=%d swap_query=%s "
      "window_flags=0x%llx visible=%u minimized=%u focused=%u",
      interval, query, flags,
      (flags & SDL_WINDOW_HIDDEN) ? 0u : 1u,
      (flags & SDL_WINDOW_MINIMIZED) ? 1u : 0u,
      (flags & SDL_WINDOW_INPUT_FOCUS) ? 1u : 0u);
}

static double GlSeconds(void) {
  return (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency();
}

/* glShaderSource with the cache-bust line (shader_warmup.h) after #version. */
static void GlShaderSource(GLuint shader, const char *code) {
  const char *bust = SnesShaderCacheBust();
  const GLint version = (GLint)SnesShaderVersionLineLength(code);
  const GLchar *parts[3] = { code, bust, code + version };
  const GLint lengths[3] = { version, (GLint)strlen(bust), (GLint)strlen(code + version) };
  glShaderSource(shader, 3, parts, lengths);
}

/* True when the preset changed (loaded, replaced or dropped). *build_ms gets
 * the time spent creating it. */
static bool LoadShaderFromConfig(double *build_ms) {
  const char *want = g_config.shader ? g_config.shader : "";
  if (g_shader_resolved && strcmp(want, g_shader_path) == 0)
    return false;
  const double start = GlSeconds();
  if (g_glsl_shader) {
    GlslShader_Destroy(g_glsl_shader);
    g_glsl_shader = NULL;
  }
  SnesSlang_Unload();
  snprintf(g_shader_path, sizeof(g_shader_path), "%s", want);
  g_shader_resolved = true;
  /* A .slangp preset runs through librashader (slang_shader.c); on any
   * failure it reports why and the plain picture is drawn. */
  if (want[0] && SnesSlang_IsPresetPath(want))
    SnesSlang_Load(want);
  else if (want[0])
    g_glsl_shader = GlslShader_CreateFromFile(want);
  if (build_ms) *build_ms += (GlSeconds() - start) * 1000.0;
  return true;
}

/* Every GPU program the current settings can use is built, then drawn once
 * off-screen, before the frame that needs it (shader_warmup.h): the base and
 * flash programs at start-up, the preset whenever it changes, and the HD Mode 7
 * programs as soon as HD Mode 7 is on -- not on the first Mode 7 frame, which
 * can arrive in the middle of play. What is drawn here lands in the back buffer
 * and is cleared before anything is presented. glFinish makes the driver's
 * deferred work complete now rather than inside the next real frame. */
static void WarmPrograms(const char *reason, bool base, bool preset, double build_ms) {
  const double start = GlSeconds();
  double hd_build_ms = 0;
  bool hd_new = false;
  if (g_config.mode7.enabled && !g_hd_tried) {
    g_hd_gpu = SnesHdGpuCreate();
    g_hd_tried = true;
    hd_new = g_hd_gpu != NULL;
    hd_build_ms = (GlSeconds() - start) * 1000.0;
  }
  if (!base && !(preset && g_glsl_shader) && !hd_new) return;
  const double draw_start = GlSeconds();
  int width = 0, height = 0;
  snesrecomp_sdl_get_drawable_size(g_window, &width, &height);
  if (width <= 0 || height <= 0) width = 256, height = 224;
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glViewport(0, 0, width, height);
  if (base) {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_texture.gl_texture);
    glBindVertexArray(g_VAO);
    glUseProgram(g_program);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glUseProgram(g_flash_program);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glUseProgram(0);
  }
  if (preset && g_glsl_shader) GlslShader_Warm(g_glsl_shader, width, height);
  const unsigned hd_programs = hd_new ? SnesHdGpuWarm(g_hd_gpu) : 0;
  glViewport(0, 0, width, height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glFinish();
  host_report_breadcrumb("video warm-up (%s): base=%d preset_passes=%d hd_programs=%u "
      "build_ms=%.1f hd_build_ms=%.1f draw_ms=%.1f", reason, base ? 2 : 0,
      preset ? GlslShader_PassCount(g_glsl_shader) : 0, hd_programs,
      build_ms, hd_build_ms, (GlSeconds() - draw_start) * 1000.0);
}

static bool OpenGLRenderer_Init(SDL_Window *window) {
  g_window = window;
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
  g_context = SDL_GL_CreateContext(window);
  if (!g_context) {
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    g_context = SDL_GL_CreateContext(window);
  }
  if (!g_context) return false;

  ApplySwapInterval();
  ogl_LoadFunctions();

  if (!ogl_IsVersionGEQ(3, 3)) {
    DeleteGlContext(g_context); g_context = NULL;
    return false;
  }
  LogGlContext(window);

  if (kDebugFlag) {
    glEnable(GL_DEBUG_OUTPUT);
    glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
    glDebugMessageCallback(MessageCallback, 0);
  }

  glGenTextures(1, &g_texture.gl_texture);

  static const float kVertices[] = {
    // positions          // texture coords
    -1.0f,  1.0f, 0.0f,   0.0f, 0.0f, // top left
    -1.0f, -1.0f, 0.0f,   0.0f, 1.0f, // bottom left
     1.0f,  1.0f, 0.0f,   1.0f, 0.0f, // top right
     1.0f, -1.0f, 0.0f,   1.0f, 1.0f, // bottom right
  };

  // create a vertex buffer object
  unsigned int vbo;
  glGenBuffers(1, &vbo);

  // vertex array object
  glGenVertexArrays(1, &g_VAO);
  // 1. bind Vertex Array Object
  glBindVertexArray(g_VAO);
  // 2. copy our vertices array in a buffer for OpenGL to use
  glBindBuffer(GL_ARRAY_BUFFER, vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof(kVertices), kVertices, GL_STATIC_DRAW);
  // position attribute
  glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *)0);
  glEnableVertexAttribArray(0);
  // texture coord attribute
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *)(3 * sizeof(float)));
  glEnableVertexAttribArray(1);

  // vertex shader
  const GLchar *vs_code = "#version 330 core\n" CODE(
  layout(location = 0) in vec3 aPos;
  layout(location = 1) in vec2 aTexCoord;
  out vec2 TexCoord;
  void main(void) {
    gl_Position = vec4(aPos, 1.0);
    TexCoord = vec2(aTexCoord.x, aTexCoord.y);
  }
);

  const double build_start = GlSeconds();
  unsigned int vs = glCreateShader(GL_VERTEX_SHADER);
  GlShaderSource(vs, vs_code);
  glCompileShader(vs);

  int success;
  char infolog[512];
  glGetShaderiv(vs, GL_COMPILE_STATUS, &success);
  if (!success) {
    glGetShaderInfoLog(vs, 512, NULL, infolog);
    printf("%s\n", infolog);
  }

  // fragment shader
  const GLchar *fs_code = SnesGlPresentFragmentShader();

  unsigned int fs = glCreateShader(GL_FRAGMENT_SHADER);
  GlShaderSource(fs, fs_code);
  glCompileShader(fs);

  glGetShaderiv(fs, GL_COMPILE_STATUS, &success);
  if (!success) {
    glGetShaderInfoLog(fs, 512, NULL, infolog);
    printf("%s\n", infolog);
  }

  // create program
  int program = g_program = glCreateProgram();
  glAttachShader(program, vs);
  glAttachShader(program, fs);
  glLinkProgram(program);
  glGetProgramiv(program, GL_LINK_STATUS, &success);

  if (!success) {
    glGetProgramInfoLog(program, 512, NULL, infolog);
    printf("%s\n", infolog);
  }

  const GLchar *flash_fs_code = "#version 330 core\n" CODE(
  out vec4 FragColor;
  uniform vec4 color;
  void main(void) {
    FragColor = color;
  }
);
  unsigned int flash_fs = glCreateShader(GL_FRAGMENT_SHADER);
  GlShaderSource(flash_fs, flash_fs_code);
  glCompileShader(flash_fs);
  glGetShaderiv(flash_fs, GL_COMPILE_STATUS, &success);
  if (!success) {
    glGetShaderInfoLog(flash_fs, 512, NULL, infolog);
    printf("%s\n", infolog);
  }
  g_flash_program = glCreateProgram();
  glAttachShader(g_flash_program, vs);
  glAttachShader(g_flash_program, flash_fs);
  glLinkProgram(g_flash_program);
  glGetProgramiv(g_flash_program, GL_LINK_STATUS, &success);
  if (!success) {
    glGetProgramInfoLog(g_flash_program, 512, NULL, infolog);
    printf("%s\n", infolog);
  }

  double build_ms = (GlSeconds() - build_start) * 1000.0;
  LoadShaderFromConfig(&build_ms);
  if (SnesShaderWarmupEnabled(g_config.shader_warmup))
    WarmPrograms("start-up", true, true, build_ms);

  return true;
}

/* After another GL context was current (the in-game launcher's), or a
 * presentation setting changed under the live window. Filtering and aspect
 * are read every frame and need nothing here. */
static void OpenGLRenderer_Reconfigure(void) {
  if (g_context) SDL_GL_MakeCurrent(g_window, g_context);
  ApplySwapInterval();
  double build_ms = 0;
  const bool preset = LoadShaderFromConfig(&build_ms);
  /* A preset or HD Mode 7 switched on in a menu is built here, at the switch,
   * rather than on a later frame of play. Unchanged settings cost nothing. */
  if (SnesShaderWarmupEnabled(g_config.shader_warmup) &&
      (preset || (g_config.mode7.enabled && !g_hd_tried)))
    WarmPrograms("settings change", false, preset, build_ms);
}

static void OpenGLRenderer_Destroy(void) {
  SnesHdGpuDestroy(g_hd_gpu); g_hd_gpu = NULL; g_hd_tried = false;
  if (g_hd_surface_osd) glDeleteTextures(1, &g_hd_surface_osd);
  g_hd_surface_osd = 0;
  if (g_glsl_shader) GlslShader_Destroy(g_glsl_shader);
  g_glsl_shader = NULL; g_shader_resolved = false;
  SnesSlang_Unload();
  glDeleteTextures(1, &g_texture.gl_texture); memset(&g_texture, 0, sizeof(g_texture));
  glDeleteProgram(g_program); glDeleteProgram(g_flash_program);
  glDeleteVertexArrays(1, &g_VAO);
  free(g_screen_buffer); g_screen_buffer = NULL; g_screen_buffer_size = 0;
  free(g_capture_pixels); g_capture_pixels = NULL; g_capture_pixels_size = 0;
  DeleteGlContext(g_context); g_context = NULL;
}

static void OpenGLRenderer_GetOutputSize(int *width, int *height) {
  snesrecomp_sdl_get_drawable_size(g_window, width, height);
}

void OpenGLRenderer_RequestScreenshot(void) {
  g_want_screenshot = true;
}

static double MonotonicSeconds(void) {
  return (double)SDL_GetPerformanceCounter() / SDL_GetPerformanceFrequency();
}

static void SaveScreenshotBmp(int width, int height) {
  size_t pixel_size = (size_t)width * (size_t)height * 4;
  uint8 *pixels = (uint8 *)malloc(pixel_size);
  if (!pixels)
    return;

  glReadPixels(0, 0, width, height, GL_BGRA, GL_UNSIGNED_BYTE, pixels);

  MkDir("screenshots");

  time_t t = time(NULL);
  struct tm tm_snapshot;
  struct tm *local = localtime(&t);
  if (local)
    tm_snapshot = *local;
  else
    memset(&tm_snapshot, 0, sizeof(tm_snapshot));

  char path[256];
  snprintf(path, sizeof(path),
           "screenshots/screenshot_%04d%02d%02d_%02d%02d%02d.bmp",
           tm_snapshot.tm_year + 1900, tm_snapshot.tm_mon + 1,
           tm_snapshot.tm_mday, tm_snapshot.tm_hour, tm_snapshot.tm_min,
           tm_snapshot.tm_sec);

  FILE *f = fopen(path, "wb");
  if (f) {
    uint32 pixel_data_size = (uint32)pixel_size;
    uint32 file_size = 14 + 40 + pixel_data_size;
    uint32 pixel_offset = 14 + 40;
    uint32 dib_size = 40;
    int32 w = width;
    int32 h = height;
    uint16 planes = 1;
    uint16 bits = 32;
    uint32 zero = 0;

    fwrite("BM", 1, 2, f);
    fwrite(&file_size, 4, 1, f);
    fwrite(&zero, 4, 1, f);
    fwrite(&pixel_offset, 4, 1, f);
    fwrite(&dib_size, 4, 1, f);
    fwrite(&w, 4, 1, f);
    fwrite(&h, 4, 1, f);
    fwrite(&planes, 2, 1, f);
    fwrite(&bits, 2, 1, f);
    fwrite(&zero, 4, 1, f);
    fwrite(&pixel_data_size, 4, 1, f);
    fwrite(&zero, 4, 1, f);
    fwrite(&zero, 4, 1, f);
    fwrite(&zero, 4, 1, f);
    fwrite(&zero, 4, 1, f);
    fwrite(pixels, 1, pixel_size, f);
    fclose(f);
    printf("Screenshot saved: %s\n", path);
    g_screenshot_flash_start_time = MonotonicSeconds();
  } else {
    fprintf(stderr, "Screenshot: couldn't open '%s' for writing\n", path);
  }

  free(pixels);
}

static bool DrawScreenshotFlash(double elapsed_seconds) {
  if (elapsed_seconds >= kScreenshotFlashSeconds)
    return false;

  float alpha = 0.5f * (float)(1.0 - elapsed_seconds / kScreenshotFlashSeconds);
  glEnable(GL_BLEND);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glUseProgram(g_flash_program);
  glUniform4f(glGetUniformLocation(g_flash_program, "color"), 1.0f, 1.0f, 1.0f, alpha);
  glBindVertexArray(g_VAO);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisable(GL_BLEND);
  return true;
}

static void OpenGLRenderer_BeginDraw(int width, int height, uint8 **pixels, int *pitch) {
  g_hd_frame = NULL; g_hd_overlay = NULL; g_hd_overlay_pitch = 0;
  size_t size = (size_t)width * (size_t)height;

  if (size > g_screen_buffer_size) {
    g_screen_buffer_size = size;
    free(g_screen_buffer);
    g_screen_buffer = (uint8 *)malloc(size * 4);
  }

  g_draw_width = width;
  g_draw_height = height;
  *pixels = g_screen_buffer;
  *pitch = width * 4;
}

static void CaptureBackBuffer(int width, int height, uint32_t frame) {
  int wanted_width, wanted_height;
  HeadlessCapture_OutputSize(&wanted_width, &wanted_height);
  if (width == wanted_width && height == wanted_height) {
    const size_t bytes = (size_t)width * (size_t)height * 4;
    if (bytes > g_capture_pixels_size) {
      uint8 *grown = realloc(g_capture_pixels, bytes);
      if (grown) {
        g_capture_pixels = grown;
        g_capture_pixels_size = bytes;
      }
    }
    if (g_capture_pixels_size >= bytes) {
      glReadPixels(0, 0, width, height, GL_BGRA, GL_UNSIGNED_BYTE, g_capture_pixels);
      if (glGetError() == GL_NO_ERROR) {
        const int pitch = width * 4;
        HeadlessCapture_Present(g_capture_pixels + bytes - pitch, -pitch,
                               width, height, 0, 0, width, height, frame);
        return;
      }
    }
  }
  HeadlessCapture_Present(NULL, 0, 0, 0, 0, 0, 0, 0, frame);
}

static void OpenGLRenderer_EndDraw(void) {
  int drawable_width, drawable_height;

  snesrecomp_sdl_get_drawable_size(g_window, &drawable_width, &drawable_height);

  /* The framework's own aspect maths, rather than a per-game copy: it knows
   * all three pixel aspects the config offers, and centres on both axes. */
  SnesDisplayViewport viewport;
  SnesDisplayAspect_ComputeViewport(
      g_draw_width / g_horizontal_scale, g_draw_height, drawable_width, drawable_height,
      SnesDisplayAspect_Clamp(g_config.display_aspect),
      g_config.ignore_aspect_ratio, false, &viewport);
  if (g_compute_viewport)
    g_compute_viewport(g_draw_width / g_horizontal_scale, g_draw_height,
                       drawable_width, drawable_height, &viewport);
  if (g_config.integer_scaling)
    SnesDisplayAspect_ApplyIntegerScaling(g_draw_width / g_horizontal_scale,
        g_draw_height, SnesDisplayAspect_Clamp(g_config.display_aspect), &viewport);

  GlTextureWithSize image = g_texture;
  SnesHdGpuImage hd_image;
  bool enhanced = false;
  bool custom_hd = false;
  if (g_config.mode7.enabled && (g_hd_surface || g_hd_frame)) {
    if (!g_hd_tried) { g_hd_gpu = SnesHdGpuCreate(); g_hd_tried = true; }
    if (g_hd_gpu && g_hd_surface)
      custom_hd = enhanced = g_hd_surface(g_hd_gpu, g_config.mode7.scale,
          (unsigned)viewport.width, (unsigned)viewport.height,
          !g_config.linear_filtering && !g_glsl_shader && !SnesSlang_Active(), &hd_image) != 0;
    if (!enhanced && g_hd_frame) {
      enhanced = SnesHdGpuRender(g_hd_gpu, g_hd_frame, g_config.mode7.scale,
        (unsigned)viewport.width, (unsigned)viewport.height,
        !g_config.linear_filtering && !g_glsl_shader && !SnesSlang_Active(), 128u * 1024u * 1024u,
        (const uint32_t *)g_screen_buffer, g_draw_width * 4,
        g_hd_overlay, g_hd_overlay_pitch, &hd_image);
    }
    if (enhanced) image = (GlTextureWithSize){hd_image.texture, hd_image.width, hd_image.height};
  }
  if (g_hd_observer) g_hd_observer(g_config.mode7.scale,
      enhanced ? (hd_image.visible_samples ? g_config.mode7.scale : hd_image.width / (unsigned)g_draw_width) : 0);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, enhanced ? image.gl_texture : g_texture.gl_texture);
  if (!enhanced) {
  if (g_draw_width == g_texture.width && g_draw_height == g_texture.height) {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g_draw_width, g_draw_height, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, g_screen_buffer);
  } else {
    g_texture.width = g_draw_width;
    g_texture.height = g_draw_height;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_draw_width, g_draw_height, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, g_screen_buffer);
  }
    image = g_texture;
  }

  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  if (g_config.blur_borders &&
      (viewport.width < drawable_width || viewport.height < drawable_height)) {
    DrawBlurredBorders((const uint32_t *)g_screen_buffer, g_draw_width, g_draw_height,
                       drawable_width, drawable_height);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, image.gl_texture);
  }

  if (SnesSlang_Active() &&
      SnesSlang_Render(image.gl_texture, image.width, image.height,
                       viewport.x, viewport.y, viewport.width, viewport.height)) {
    /* drawn into the viewport rectangle */
  } else if (g_glsl_shader == NULL) {
    glViewport(viewport.x, viewport.y, viewport.width, viewport.height);
    glUseProgram(g_program);
    glUniform1i(glGetUniformLocation(g_program,"exactNearest"),enhanced && !g_config.linear_filtering);
    glUniform4i(glGetUniformLocation(g_program,"nearestViewport"),viewport.x,viewport.y,viewport.width,viewport.height);
    int filter = g_config.linear_filtering ? GL_LINEAR : GL_NEAREST;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glBindVertexArray(g_VAO);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  } else {
    GlslShader_Render(g_glsl_shader, &image, viewport.x, viewport.y,
                      viewport.width, viewport.height);
  }

  /* A custom camera atlas already contains its title foregrounds. Retain the
   * common OSD as a transparent layer over it, including with display filters. */
  if (custom_hd && g_hd_overlay) {
    if (!g_hd_surface_osd) glGenTextures(1, &g_hd_surface_osd);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, g_hd_surface_osd);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(g_hd_overlay_pitch / 4));
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_draw_width, g_draw_height,
        0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, g_hd_overlay);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glViewport(viewport.x, viewport.y, viewport.width, viewport.height);
    glUseProgram(g_program); glUniform1i(glGetUniformLocation(g_program,"exactNearest"),0);
    glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBindVertexArray(g_VAO); glDrawArrays(GL_TRIANGLE_STRIP,0,4); glDisable(GL_BLEND);
  }

  if (g_capture_frame) {
    const uint32_t frame = g_capture_frame;
    g_capture_frame = 0;
    if (HeadlessCapture_FrameWanted(frame))
      CaptureBackBuffer(drawable_width, drawable_height, frame);
  }

  if (g_want_screenshot) {
    g_want_screenshot = false;
    SaveScreenshotBmp(drawable_width, drawable_height);
  }
  if (g_screenshot_flash_start_time >= 0.0) {
    double now = MonotonicSeconds();
    glViewport(0, 0, drawable_width, drawable_height);
    if (!DrawScreenshotFlash(now - g_screenshot_flash_start_time))
      g_screenshot_flash_start_time = -1.0;
  }

  SDL_GL_SwapWindow(g_window);
}

#if SNESRECOMP_STANDARD_REVIEW
unsigned char *OpenGLRenderer_ReadPresented(unsigned *width, unsigned *height) {
  int w=0,h=0;
  snesrecomp_sdl_get_drawable_size(g_window,&w,&h);
  if(!g_context||w<=0||h<=0||(uint64_t)w*h>16000000u)return NULL;
  SDL_GL_MakeCurrent(g_window,g_context);
  size_t pitch=(size_t)w*4,bytes=pitch*(size_t)h;
  unsigned char *rgba=malloc(bytes),*row=malloc(pitch);
  if(!rgba||!row){free(rgba);free(row);return NULL;}
  GLint fbo,buffer,pack,alignment,length,rows,pixels;
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&fbo);glGetIntegerv(GL_READ_BUFFER,&buffer);
  glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING,&pack);glGetIntegerv(GL_PACK_ALIGNMENT,&alignment);
  glGetIntegerv(GL_PACK_ROW_LENGTH,&length);glGetIntegerv(GL_PACK_SKIP_ROWS,&rows);glGetIntegerv(GL_PACK_SKIP_PIXELS,&pixels);
  glBindFramebuffer(GL_READ_FRAMEBUFFER,0);glReadBuffer(GL_FRONT);glBindBuffer(GL_PIXEL_PACK_BUFFER,0);
  glPixelStorei(GL_PACK_ALIGNMENT,1);glPixelStorei(GL_PACK_ROW_LENGTH,0);
  glPixelStorei(GL_PACK_SKIP_ROWS,0);glPixelStorei(GL_PACK_SKIP_PIXELS,0);
  glReadPixels(0,0,w,h,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
  GLenum error=glGetError();
  glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo);glReadBuffer(buffer);glBindBuffer(GL_PIXEL_PACK_BUFFER,pack);
  glPixelStorei(GL_PACK_ALIGNMENT,alignment);glPixelStorei(GL_PACK_ROW_LENGTH,length);
  glPixelStorei(GL_PACK_SKIP_ROWS,rows);glPixelStorei(GL_PACK_SKIP_PIXELS,pixels);
  if(error!=GL_NO_ERROR){free(rgba);free(row);return NULL;}
  for(int y=0;y<h/2;++y){unsigned char *a=rgba+(size_t)y*pitch,*b=rgba+(size_t)(h-1-y)*pitch;
    memcpy(row,a,pitch);memcpy(a,b,pitch);memcpy(b,row,pitch);}
  free(row);*width=(unsigned)w;*height=(unsigned)h;return rgba;
}
#endif
static const struct RendererFuncs kOpenGLRendererFuncs = {
  &OpenGLRenderer_Init,
  &OpenGLRenderer_Destroy,
  &OpenGLRenderer_GetOutputSize,
  &OpenGLRenderer_BeginDraw,
  &OpenGLRenderer_EndDraw,
  &OpenGLRenderer_Reconfigure,
};

void OpenGLRenderer_Create(struct RendererFuncs *funcs) {
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
  *funcs = kOpenGLRendererFuncs;
}
