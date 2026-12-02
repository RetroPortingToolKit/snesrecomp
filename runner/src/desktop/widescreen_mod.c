#include "widescreen_mod.h"
#include <stddef.h>

int SnesWidescreenFrameWidth(const SnesWidescreenSettings *settings,
                           int drawable_width, int drawable_height,
                           int native_width, int native_height, int maximum_width) {
  if (!settings || !settings->enabled || native_height <= 0) return native_width;
  double ratio = drawable_width > 0 && drawable_height > 0
      ? (double)drawable_width / drawable_height : 4.0 / 3.0;
  if (settings->aspect == SNES_WIDESCREEN_16_9) ratio = 16.0 / 9.0;
  else if (settings->aspect == SNES_WIDESCREEN_21_9) ratio = 21.0 / 9.0;
  else if (settings->aspect == SNES_WIDESCREEN_32_9) ratio = 32.0 / 9.0;
  if (ratio < 4.0 / 3.0) ratio = 4.0 / 3.0;
  if (ratio > 32.0 / 9.0) ratio = 32.0 / 9.0;
  /* SNES native pixels have the 4:3 display aspect, not square pixels. */
  int width = 2 * (int)(native_width * ratio / (4.0 / 3.0) / 2.0 + 0.5);
  if (width < native_width) width = native_width;
  if (width > maximum_width) width = maximum_width;
  return width;
}


#include "settings_mod.h"
#include <stdio.h>
#include <string.h>

static SnesWidescreenSettings settings(void *ctx) {
  const SnesWidescreenMod *mod = ctx;
  SnesWidescreenSettings result = SNES_WIDESCREEN_DEFAULTS;
  mod->get(mod->context, &result);
  if (result.aspect < 0 || result.aspect > 3) result.aspect = SNES_WIDESCREEN_FIT;
  return result;
}
static int enabled(void *ctx, int index) { (void)index; return settings(ctx).enabled; }
static int enable(void *ctx, int index, int on) {
  (void)index;
  const SnesWidescreenMod *mod = ctx;
  SnesWidescreenSettings current = settings(ctx); current.enabled = on != 0;
  return mod->apply(mod->context, &current);
}
static int read_option(void *ctx, int index, const char *key, char *out, size_t capacity) {
  (void)index;
  SnesWidescreenSettings current = settings(ctx);
  const char *value = !strcmp(key, "aspect") ? kSnesAspectChoices[current.aspect].value
      : current.hud_anchored ? "Edges" : "Center";
  return snprintf(out, capacity, "%s", value) < (int)capacity;
}
static int write_option(void *ctx, int index, const char *key, const char *value) {
  (void)index;
  const SnesWidescreenMod *mod = ctx;
  SnesWidescreenSettings current = settings(ctx);
  if (!strcmp(key, "aspect")) {
    for (int i = 0; i < 4; ++i)
      if (!strcmp(value, kSnesAspectChoices[i].value)) { current.aspect = i; break; }
  } else current.hud_anchored = !strcmp(value, "Edges");
  return mod->apply(mod->context, &current);
}
static int save(void *ctx) {
  const SnesWidescreenMod *mod = ctx;
  return !mod->save || mod->save(mod->context);
}
static const char *error(void *ctx) {
  const SnesWidescreenMod *mod = ctx;
  return mod->last_error ? mod->last_error(mod->context) : "Unable to apply the widescreen setting";
}
const struct RecompLauncherCModProvider *SnesWidescreenModProvider(const SnesWidescreenMod *mod) {
  static const SnesSettingOption options[] = {
    {"aspect", "Aspect ratio", "Fit to screen follows the window between 4:3 and 32:9.", "Fit", kSnesAspectChoices, 4},
    {"hud", "HUD anchoring", "Place the HUD at the screen edges or in the center.", "Edges", kSnesHudChoices, 2},
  };
  static SnesSettingFeature feature;
  static SnesSettingsMod declaration = {
    .features = &feature, .feature_count = 1, .author = "SNESRecomp contributors",
    .source_name = "Built-in presentation", .source_url = "https://github.com/RetroPortingToolKit/snesrecomp",
    .enabled = enabled, .enable = enable, .read = read_option, .write = write_option,
    .save = save, .error = error,
  };
  if (!mod || !mod->get || !mod->apply || !mod->package_id || !mod->feature_id) return NULL;
  feature = (SnesSettingFeature){mod->package_id, mod->feature_id, "Widescreen", "2",
      "Show a wider view. Off restores the native picture.", options, 1 + (mod->hud_option != 0), "Presentation"};
  declaration.context = (void *)mod;
  return SnesSettingsModProvider(&declaration);
}
