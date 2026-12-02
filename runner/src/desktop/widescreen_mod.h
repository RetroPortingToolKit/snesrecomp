#ifndef SNESRECOMP_WIDESCREEN_MOD_H
#define SNESRECOMP_WIDESCREEN_MOD_H

#ifdef __cplusplus
extern "C" {
#endif

enum SnesWidescreenAspect {
  SNES_WIDESCREEN_FIT, SNES_WIDESCREEN_16_9,
  SNES_WIDESCREEN_21_9, SNES_WIDESCREEN_32_9
};
typedef struct SnesWidescreenSettings {
  int enabled, aspect, hud_anchored;
} SnesWidescreenSettings;

/* A title supplies its settings and game-specific application rule; the host
 * owns the visible mod, choices and width calculation. Fresh settings use
 * SNES_WIDESCREEN_DEFAULTS. Existing player choices remain authoritative. */
#define SNES_WIDESCREEN_DEFAULTS {1, SNES_WIDESCREEN_FIT, 1}
typedef struct SnesWidescreenMod {
  const char *package_id, *feature_id;
  void *context;
  int hud_option;
  void (*get)(void *context, SnesWidescreenSettings *out);
  int (*apply)(void *context, const SnesWidescreenSettings *settings);
  int (*save)(void *context);
  const char *(*last_error)(void *context);
} SnesWidescreenMod;

struct RecompLauncherCModProvider;
const struct RecompLauncherCModProvider *SnesWidescreenModProvider(const SnesWidescreenMod *mod);
int SnesWidescreenFrameWidth(const SnesWidescreenSettings *settings,
                           int drawable_width, int drawable_height,
                           int native_width, int native_height, int maximum_width);

#ifdef __cplusplus
}
#endif

#endif
