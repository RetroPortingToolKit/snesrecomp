/* glsl_history_test.c -- a GLSL preset that reads earlier frames (PrevTexture,
 * as motion blur and LCD response presets do), on a pretend OpenGL that keeps
 * one number per texture. The presenter uploads every frame into the same
 * texture, so the frame history must not be that texture. */
#define SNESRECOMP_DESKTOP_SDL_COMPAT_H   /* glsl_shader.c needs only this much of SDL */
typedef int SDL_Keycode, SDL_Keymod;
static char *SDL_GetBasePath(void) { return 0; }
static void SDL_free(void *p) { (void)p; }

#include "../../runner/src/desktop/glsl_shader.c"

Config g_config;
void NORETURN Die(const char *error) { printf("FAIL %s\n", error); exit(1); }

enum { kNames = 64, kPrevTexture = 1, kTexture = 2 };
static struct { int alive, picture; } g_tex[kNames];
static GLuint g_next = 1, g_fbo, g_fbo_tex[kNames], g_unit, g_bound[16], g_sampler[3];
static int g_drawn_prev, g_drawn;

#define GL(ret, name, args) static ret CODEGEN_FUNCPTR fake_##name args; \
  ret (CODEGEN_FUNCPTR *_ptrc_##name) args = fake_##name; static ret CODEGEN_FUNCPTR fake_##name args
#define UNUSED1(a) { (void)a; }
#define UNUSED2(a, b) { (void)a; (void)b; }
#define UNUSED3(a, b, c) { (void)a; (void)b; (void)c; }
#define UNUSED4(a, b, c, d) { (void)a; (void)b; (void)c; (void)d; }

GL(void, glActiveTexture, (GLenum unit)) { g_unit = unit - GL_TEXTURE0; }
GL(void, glBindTexture, (GLenum target, GLuint t)) { (void)target; g_bound[g_unit] = t; }
GL(void, glGenTextures, (GLsizei n, GLuint *out)) { while (n--) { g_tex[g_next].alive = 1; *out++ = g_next++; } }
GL(void, glDeleteTextures, (GLsizei n, const GLuint *t)) { while (n--) g_tex[*t++].alive = 0; }
GL(void, glTexImage2D, (GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border,
                        GLenum format, GLenum type, const void *pixels)) {
  (void)target; (void)level; (void)internal; (void)w; (void)h; (void)border; (void)format; (void)type;
  g_tex[g_bound[g_unit]].picture = pixels ? *(const int *)pixels : 0;
}
GL(void, glCopyTexImage2D, (GLenum target, GLint level, GLenum internal, GLint x, GLint y, GLsizei w,
                            GLsizei h, GLint border)) {
  (void)target; (void)level; (void)internal; (void)x; (void)y; (void)w; (void)h; (void)border;
  g_tex[g_bound[g_unit]].picture = g_tex[g_fbo_tex[g_fbo]].picture;
}
GL(void, glBindFramebuffer, (GLenum target, GLuint f)) { (void)target; g_fbo = f; }
GL(void, glFramebufferTexture2D, (GLenum target, GLenum at, GLenum kind, GLuint t, GLint level)) {
  (void)target; (void)at; (void)kind; (void)level;
  g_fbo_tex[g_fbo] = t;
}
GL(void, glGenFramebuffers, (GLsizei n, GLuint *out)) { while (n--) *out++ = g_next++; }
GL(GLint, glGetUniformLocation, (GLuint program, const GLchar *name)) {
  (void)program;
  return !strcmp(name, "PrevTexture") ? kPrevTexture : !strcmp(name, "Texture") ? kTexture : -1;
}
GL(void, glUniform1i, (GLint location, GLint v)) { g_sampler[location] = (GLuint)v; }
GL(void, glDrawArrays, (GLenum mode, GLint first, GLsizei count)) {
  (void)mode; (void)first; (void)count;
  g_drawn_prev = g_tex[g_bound[g_sampler[kPrevTexture]]].picture;
  g_drawn = g_tex[g_bound[g_sampler[kTexture]]].picture;
}
GL(void, glGetIntegerv, (GLenum what, GLint *v)) { *v = what == GL_FRAMEBUFFER_BINDING ? (GLint)g_fbo : 0; }
GL(void, glGetTexParameteriv, (GLenum target, GLenum what, GLint *v)) { (void)target; (void)what; *v = GL_NEAREST; }
GL(void, glGetShaderiv, (GLuint s, GLenum what, GLint *v)) { (void)s; (void)what; *v = GL_TRUE; }
GL(void, glGetProgramiv, (GLuint p, GLenum what, GLint *v)) { (void)p; (void)what; *v = GL_TRUE; }
GL(GLint, glGetAttribLocation, (GLuint p, const GLchar *name)) { (void)p; (void)name; return -1; }
GL(GLuint, glCreateProgram, (void)) { return 1; }
GL(GLuint, glCreateShader, (GLenum type)) { (void)type; return 1; }
GL(void, glGenBuffers, (GLsizei n, GLuint *out)) { (void)n; *out = 1; }
GL(void, glGenVertexArrays, (GLsizei n, GLuint *out)) { (void)n; *out = 1; }
GL(void, glAttachShader, (GLuint a, GLuint b)) UNUSED2(a, b)
GL(void, glBindBuffer, (GLenum a, GLuint b)) UNUSED2(a, b)
GL(void, glBindVertexArray, (GLuint a)) UNUSED1(a)
GL(void, glBufferData, (GLenum a, GLsizeiptr b, const void *c, GLenum d)) UNUSED4(a, b, c, d)
GL(void, glCompileShader, (GLuint a)) UNUSED1(a)
GL(void, glDeleteBuffers, (GLsizei a, const GLuint *b)) UNUSED2(a, b)
GL(void, glDeleteFramebuffers, (GLsizei a, const GLuint *b)) UNUSED2(a, b)
GL(void, glDeleteProgram, (GLuint a)) UNUSED1(a)
GL(void, glDeleteShader, (GLuint a)) UNUSED1(a)
GL(void, glDeleteVertexArrays, (GLsizei a, const GLuint *b)) UNUSED2(a, b)
GL(void, glDisable, (GLenum a)) UNUSED1(a)
GL(void, glEnable, (GLenum a)) UNUSED1(a)
GL(void, glDisableVertexAttribArray, (GLuint a)) UNUSED1(a)
GL(void, glEnableVertexAttribArray, (GLuint a)) UNUSED1(a)
GL(void, glGenerateMipmap, (GLenum a)) UNUSED1(a)
GL(void, glGetProgramInfoLog, (GLuint a, GLsizei b, GLsizei *c, GLchar *d)) UNUSED4(a, b, c, d)
GL(void, glGetShaderInfoLog, (GLuint a, GLsizei b, GLsizei *c, GLchar *d)) UNUSED4(a, b, c, d)
GL(void, glLinkProgram, (GLuint a)) UNUSED1(a)
GL(void, glScissor, (GLint a, GLint b, GLsizei c, GLsizei d)) UNUSED4(a, b, c, d)
GL(void, glShaderSource, (GLuint a, GLsizei b, const GLchar *const *c, const GLint *d)) UNUSED4(a, b, c, d)
GL(void, glTexParameteri, (GLenum a, GLenum b, GLint c)) UNUSED3(a, b, c)
GL(void, glUniform1f, (GLint a, GLfloat b)) UNUSED2(a, b)
GL(void, glUniform2fv, (GLint a, GLsizei b, const GLfloat *c)) UNUSED3(a, b, c)
GL(void, glUniformMatrix4fv, (GLint a, GLsizei b, GLboolean c, const GLfloat *d)) UNUSED4(a, b, c, d)
GL(void, glUseProgram, (GLuint a)) UNUSED1(a)
GL(void, glVertexAttribPointer, (GLuint a, GLint b, GLenum c, GLboolean d, GLsizei e, const void *f)) {
  (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}
GL(void, glViewport, (GLint a, GLint b, GLsizei c, GLsizei d)) UNUSED4(a, b, c, d)

int main(int argc, char **argv) {
  int failures = 0;
  if (argc < 2) return 2;
  GLuint picture;
  glGenTextures(1, &picture);
  GlslShader *gs = GlslShader_CreateFromFile(argv[1]);
  if (!gs) Die("the preset did not load");
  for (int frame = 1; frame <= 20; frame++) {
    /* What OpenGLRenderer_EndDraw does: upload, then hand over a copy. */
    glBindTexture(GL_TEXTURE_2D, picture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 224, 0, GL_RGBA, GL_UNSIGNED_BYTE, &frame);
    GlTextureWithSize image = { picture, 256, 224 };
    GlslShader_Render(gs, &image, 0, 0, 256, 224);
    if (g_drawn != frame || (frame > 1 && g_drawn_prev != frame - 1)) {
      printf("FAIL frame %d: Texture is frame %d, PrevTexture is frame %d\n", frame, g_drawn, g_drawn_prev);
      failures++;
    }
  }
  GlslShader_Destroy(gs);
  if (!g_tex[picture].alive) {
    printf("FAIL dropping the preset deleted the picture's own texture\n");
    failures++;
  }
  for (GLuint t = 1; t < g_next; t++)
    if (t != picture && g_tex[t].alive) {
      printf("FAIL texture %u was never deleted\n", t);
      failures++;
    }
  puts(failures ? "FAILED" : "PASSED");
  return failures != 0;
}
