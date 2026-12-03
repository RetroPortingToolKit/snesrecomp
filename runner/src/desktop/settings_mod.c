#include "settings_mod.h"
#include <stdio.h>
#include <string.h>

const SnesSettingChoice kSnesAspectChoices[4] = {
  {"Fit", "Fit to screen"}, {"16:9", "16:9"}, {"21:9", "21:9"}, {"32:9", "32:9"},
};
const SnesSettingChoice kSnesPresentationRates[8] = {
  {"Auto", "Auto"}, {"60", "60"}, {"90", "90"}, {"120", "120"},
  {"144", "144"}, {"165", "165"}, {"240", "240"}, {"360", "360"},
};
const SnesSettingChoice kSnesHudChoices[2] = {{"Edges", "Edges"}, {"Center", "Center"}};

#ifdef RECOMP_LAUNCHER
#define COPY(field, value) snprintf(field, sizeof(field), "%s", (value) ? (value) : "")
static int count(void *ctx) { return ((SnesSettingsMod *)ctx)->feature_count; }
static const SnesSettingFeature *feature(SnesSettingsMod *mod, int index) {
  return index >= 0 && index < mod->feature_count ? &mod->features[index] : NULL;
}
static int identity(SnesSettingsMod *mod, const char *package, const char *id) {
  if (package && id)
    for (int i = 0; i < mod->feature_count; ++i)
      if (!strcmp(package, mod->features[i].package_id) && !strcmp(id, mod->features[i].feature_id)) return i;
  return -1;
}
static const SnesSettingOption *option(const SnesSettingFeature *f, const char *id) {
  if (f && id)
    for (int i = 0; i < f->option_count; ++i)
      if (!strcmp(id, f->options[i].id)) return &f->options[i];
  return NULL;
}
static int package_get(void *ctx, int index, RecompLauncherCModPackage *out) {
  SnesSettingsMod *mod = ctx;
  const SnesSettingFeature *f = feature(mod, index);
  if (!f || !out) return 0;
  memset(out, 0, sizeof(*out));
  COPY(out->id, f->package_id); COPY(out->name, f->name); COPY(out->version, f->version);
  COPY(out->author, mod->author); COPY(out->description, f->description);
  COPY(out->source_name, mod->source_name); COPY(out->source_url, mod->source_url);
  out->enabled = mod->enabled(mod->context, index);
  return 1;
}
static int feature_get(void *ctx, int index, RecompLauncherCModFeature *out) {
  SnesSettingsMod *mod = ctx;
  const SnesSettingFeature *f = feature(mod, index);
  if (!f || !out) return 0;
  memset(out, 0, sizeof(*out));
  COPY(out->id, f->feature_id); COPY(out->package_id, f->package_id);
  COPY(out->package_name, f->name); COPY(out->package_version, f->version);
  COPY(out->name, f->name); COPY(out->group, f->group ? f->group : "Presentation");
  COPY(out->author, mod->author); COPY(out->description, f->description);
  COPY(out->source_name, mod->source_name); COPY(out->source_url, mod->source_url);
  out->enabled = mod->enabled(mod->context, index); out->option_count = f->option_count;
  COPY(out->status, out->enabled ? "Enabled" : "Disabled");
  return 1;
}
static int option_get(void *ctx, const char *package, const char *id, int index,
                      RecompLauncherCModOption *out) {
  SnesSettingsMod *mod = ctx;
  int kind = identity(mod, package, id);
  const SnesSettingFeature *f = feature(mod, kind);
  if (!f || !out || index < 0 || index >= f->option_count) return 0;
  const SnesSettingOption *o = &f->options[index];
  memset(out, 0, sizeof(*out)); out->type = RECOMP_MOD_OPTION_CHOICE; out->step = 1;
  COPY(out->id, o->id); COPY(out->label, o->label); COPY(out->description, o->description);
  COPY(out->default_value, o->default_value); out->choice_count = o->choice_count;
  return mod->read && mod->read(mod->context, kind, o->id, out->value, sizeof(out->value));
}
static int choice_get(void *ctx, const char *package, const char *id, const char *key,
                      int index, RecompLauncherCModChoice *out) {
  SnesSettingsMod *mod = ctx;
  const SnesSettingOption *o = option(feature(mod, identity(mod, package, id)), key);
  if (!o || !out || index < 0 || index >= o->choice_count) return 0;
  memset(out, 0, sizeof(*out)); COPY(out->value, o->choices[index].value);
  COPY(out->label, o->choices[index].label);
  return 1;
}
static int enable(void *ctx, const char *package, const char *id, int on) {
  SnesSettingsMod *mod = ctx;
  int kind = identity(mod, package, id);
  return kind >= 0 && mod->enable(mod->context, kind, on != 0);
}
static int write_option(void *ctx, const char *package, const char *id, const char *key, const char *value) {
  SnesSettingsMod *mod = ctx;
  int kind = identity(mod, package, id);
  const SnesSettingOption *o = option(feature(mod, kind), key);
  if (o && value && mod->write)
    for (int i = 0; i < o->choice_count; ++i)
      if (!strcmp(value, o->choices[i].value)) return mod->write(mod->context, kind, key, value);
  return 0;
}
static int commit(void *ctx, const char *image) {
  (void)image;
  SnesSettingsMod *mod = ctx;
  return !mod->save || mod->save(mod->context);
}
static const char *error(void *ctx) {
  SnesSettingsMod *mod = ctx;
  return mod->error ? mod->error(mod->context) : "Unable to save the setting";
}
static int resource_count(void *ctx,const char *package,const char *id) {
  SnesSettingsMod *mod=ctx;
  int kind=identity(mod,package,id);
  return kind>=0 && mod->resource_count ? mod->resource_count(mod->context,kind) : 0;
}
static int resource_get(void *ctx,const char *package,const char *id,int index,
    RecompLauncherCModResource *out) {
  SnesSettingsMod *mod=ctx;
  int kind=identity(mod,package,id);
  return kind>=0 && mod->resource_get ? mod->resource_get(mod->context,kind,index,out) : 0;
}
static int resource_set(void *ctx,const char *package,const char *id,
    const char *resource,const char *path) {
  SnesSettingsMod *mod=ctx;
  int kind=identity(mod,package,id);
  return kind>=0 && mod->resource_set_path ?
      mod->resource_set_path(mod->context,kind,resource,path) : 0;
}
struct RecompLauncherCModProvider *SnesSettingsModProvider(SnesSettingsMod *mod) {
  if (!mod || !mod->features || mod->feature_count < 1 || !mod->enabled || !mod->enable) return NULL;
  RecompLauncherCModProvider *p = &mod->provider;
  memset(p, 0, sizeof(*p)); p->ctx = mod;
  p->package_count = count; p->package_get = package_get;
  p->feature_count = count; p->feature_get = feature_get;
  p->feature_option_get = option_get; p->feature_choice_get = choice_get;
  p->feature_enable = enable; p->feature_set_option = write_option;
  p->commit = commit; p->last_error = error;
  p->feature_resource_count = resource_count;
  p->feature_resource_get = resource_get;
  p->feature_resource_set_path = resource_set;
  p->archive_extension = ".snesmod"; p->archive_description = "SNESRecomp mod package (.snesmod)";
  return p;
}
#else
struct RecompLauncherCModProvider *SnesSettingsModProvider(SnesSettingsMod *mod) {
  (void)mod; return NULL;
}
#endif
