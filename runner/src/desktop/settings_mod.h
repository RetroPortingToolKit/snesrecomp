#pragma once
#include <stddef.h>
#ifdef RECOMP_LAUNCHER
#include "recomp_launcher.h"
#endif

typedef struct SnesSettingChoice { const char *value, *label; } SnesSettingChoice;
typedef struct SnesSettingOption {
  const char *id, *label, *description, *default_value;
  const SnesSettingChoice *choices;
  int choice_count;
} SnesSettingOption;
typedef struct SnesSettingFeature {
  const char *package_id, *feature_id, *name, *version, *description;
  const SnesSettingOption *options;
  int option_count;
  const char *group;
} SnesSettingFeature;
typedef struct SnesSettingsMod {
  const SnesSettingFeature *features;
  int feature_count;
  const char *author;
  const char *source_name, *source_url;
  void *context;
  int (*enabled)(void *, int feature);
  int (*enable)(void *, int feature, int on);
  int (*read)(void *, int feature, const char *option, char *value, size_t capacity);
  int (*write)(void *, int feature, const char *option, const char *value);
  int (*save)(void *);
  const char *(*error)(void *);
#ifdef RECOMP_LAUNCHER
  int (*resource_count)(void *, int feature);
  int (*resource_get)(void *, int feature, int index, RecompLauncherCModResource *out);
  int (*resource_set_path)(void *, int feature, const char *resource_id, const char *path);
  RecompLauncherCModProvider provider;
#endif
} SnesSettingsMod;

extern const SnesSettingChoice kSnesAspectChoices[4];
extern const SnesSettingChoice kSnesPresentationRates[8];
extern const SnesSettingChoice kSnesHudChoices[2];
struct RecompLauncherCModProvider *SnesSettingsModProvider(SnesSettingsMod *declaration);
