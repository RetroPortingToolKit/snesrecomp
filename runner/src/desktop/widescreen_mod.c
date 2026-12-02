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

#ifdef RECOMP_LAUNCHER
#include "recomp_launcher.h"
#include <stdio.h>
#include <string.h>

static const char *const aspects[] = {"Fit", "16:9", "21:9", "32:9"};
#define COPY(field, value) snprintf(field, sizeof(field), "%s", (value))
static const SnesWidescreenMod *declaration(void *ctx) { return ctx; }
static SnesWidescreenSettings settings(void *ctx) {
  SnesWidescreenSettings result = SNES_WIDESCREEN_DEFAULTS;
  const SnesWidescreenMod *mod = declaration(ctx);
  mod->get(mod->context, &result);
  if (result.aspect < 0 || result.aspect > 3) result.aspect = SNES_WIDESCREEN_FIT;
  return result;
}
static int count(void *ctx) { (void)ctx; return 1; }
static int matches(void *ctx, const char *package, const char *feature) {
  const SnesWidescreenMod *mod = declaration(ctx);
  return package && feature && !strcmp(package, mod->package_id) && !strcmp(feature, mod->feature_id);
}
static int package_get(void *ctx, int index, RecompLauncherCModPackage *out) {
  if (index || !out) return 0;
  const SnesWidescreenMod *mod = declaration(ctx);
  memset(out, 0, sizeof(*out));
  COPY(out->id, mod->package_id); COPY(out->name, "Widescreen"); COPY(out->version, "2");
  COPY(out->author, "SNESRecomp contributors"); COPY(out->source_name, "Built-in presentation");
  COPY(out->source_url, "https://github.com/RetroPortingToolKit/snesrecomp");
  COPY(out->description, "Show a wider view. Off restores the native picture.");
  out->enabled = settings(ctx).enabled;
  return 1;
}
static int feature_get(void *ctx, int index, RecompLauncherCModFeature *out) {
  if (index || !out) return 0;
  const SnesWidescreenMod *mod = declaration(ctx);
  memset(out, 0, sizeof(*out));
  COPY(out->id, mod->feature_id); COPY(out->package_id, mod->package_id);
  COPY(out->package_name, "Widescreen"); COPY(out->package_version, "2");
  COPY(out->name, "Widescreen"); COPY(out->group, "Presentation");
  COPY(out->author, "SNESRecomp contributors"); COPY(out->source_name, "Built-in presentation");
  COPY(out->source_url, "https://github.com/RetroPortingToolKit/snesrecomp");
  COPY(out->description, "Show a wider view. Off restores the native picture.");
  out->enabled = settings(ctx).enabled; out->option_count = 1 + (mod->hud_option != 0);
  COPY(out->status, out->enabled ? "Enabled" : "Disabled");
  return 1;
}
static int option_get(void *ctx, const char *package, const char *feature,
                      int index, RecompLauncherCModOption *out) {
  const SnesWidescreenMod *mod = declaration(ctx);
  if (!matches(ctx, package, feature) || !out || index < 0 || index > (mod->hud_option != 0)) return 0;
  SnesWidescreenSettings current = settings(ctx);
  memset(out, 0, sizeof(*out)); out->type = RECOMP_MOD_OPTION_CHOICE; out->step = 1;
  COPY(out->id, index ? "hud" : "aspect");
  COPY(out->label, index ? "HUD anchoring" : "Aspect ratio");
  COPY(out->description, index ? "Place the HUD at the screen edges or in the center."
      : "Fit to screen follows the window between 4:3 and 32:9.");
  COPY(out->value, index ? (current.hud_anchored ? "Edges" : "Center") : aspects[current.aspect]);
  COPY(out->default_value, index ? "Edges" : "Fit");
  out->choice_count = index ? 2 : 4;
  return 1;
}
static int choice_get(void *ctx, const char *package, const char *feature,
                      const char *option, int index, RecompLauncherCModChoice *out) {
  if (!matches(ctx, package, feature) || !out || !option || index < 0) return 0;
  const int hud = !strcmp(option, "hud") && declaration(ctx)->hud_option;
  if ((!hud && strcmp(option, "aspect")) || index >= (hud ? 2 : 4)) return 0;
  const char *value = hud ? (index ? "Center" : "Edges") : aspects[index];
  memset(out, 0, sizeof(*out)); COPY(out->value, value);
  COPY(out->label, !hud && !index ? "Fit to screen" : value);
  return 1;
}
static int enable(void *ctx, const char *package, const char *feature, int on) {
  if (!matches(ctx, package, feature)) return 0;
  SnesWidescreenSettings current = settings(ctx); current.enabled = on != 0;
  const SnesWidescreenMod *mod = declaration(ctx);
  return mod->apply(mod->context, &current);
}
static int set_option(void *ctx, const char *package, const char *feature,
                      const char *option, const char *value) {
  if (!matches(ctx, package, feature) || !option || !value) return 0;
  SnesWidescreenSettings current = settings(ctx);
  if (!strcmp(option, "aspect")) {
    int index;
    for (index = 0; index < 4 && strcmp(value, aspects[index]); ++index) {}
    if (index == 4) return 0;
    current.aspect = index;
  } else if (!strcmp(option, "hud") && declaration(ctx)->hud_option) {
    if (strcmp(value, "Edges") && strcmp(value, "Center")) return 0;
    current.hud_anchored = !strcmp(value, "Edges");
  } else return 0;
  const SnesWidescreenMod *mod = declaration(ctx);
  return mod->apply(mod->context, &current);
}
static int commit(void *ctx, const char *image) {
  (void)image;
  const SnesWidescreenMod *mod = declaration(ctx);
  return !mod->save || mod->save(mod->context);
}
static const char *last_error(void *ctx) {
  const SnesWidescreenMod *mod = declaration(ctx);
  return mod->last_error ? mod->last_error(mod->context) : "Unable to apply the widescreen setting";
}
const struct RecompLauncherCModProvider *SnesWidescreenModProvider(const SnesWidescreenMod *mod) {
  static RecompLauncherCModProvider provider;
  if (!mod || !mod->get || !mod->apply || !mod->package_id || !mod->feature_id) return NULL;
  memset(&provider, 0, sizeof(provider)); provider.ctx = (void *)mod;
  provider.package_count = count; provider.package_get = package_get;
  provider.feature_count = count; provider.feature_get = feature_get;
  provider.feature_option_get = option_get; provider.feature_choice_get = choice_get;
  provider.feature_enable = enable; provider.feature_set_option = set_option;
  provider.commit = commit; provider.last_error = last_error;
  return &provider;
}
#else
const struct RecompLauncherCModProvider *SnesWidescreenModProvider(const SnesWidescreenMod *mod) {
  (void)mod; return NULL;
}
#endif
