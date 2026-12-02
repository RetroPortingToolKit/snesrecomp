/* mod_provider_compose.c — see mod_provider_compose.h. */

#include "mod_provider_compose.h"

/* The provider type is recomp-ui's; a mods build without the launcher has
 * nothing to compose. */
#if defined(RECOMP_LAUNCHER)

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "recomp_launcher.h"

typedef const RecompLauncherCModProvider Provider;

typedef struct Composition {
  Provider *first, *second, *failed;
  RecompLauncherCModProvider provider;
} Composition;
static Composition s_chain[16];
static unsigned s_chain_count;

static int PackageCount(Provider *p) {
  return p && p->package_count ? p->package_count(p->ctx) : 0;
}
static int FeatureCount(Provider *p) {
  return p && p->feature_count ? p->feature_count(p->ctx) : 0;
}
static int CatalogDiagnosticCount(Provider *p) {
  return p && p->catalog_diagnostic_count ? p->catalog_diagnostic_count(p->ctx) : 0;
}

/* A provider lists a package through either surface; a feature-only provider
 * may leave the package callbacks NULL. */
static int Lists(Provider *p, const char *package_id) {
  if (!p || !package_id) return 0;
  for (int i = 0, n = PackageCount(p); i < n; ++i) {
    RecompLauncherCModPackage pkg;
    memset(&pkg, 0, sizeof(pkg));
    if (p->package_get(p->ctx, i, &pkg) && !strcmp(pkg.id, package_id)) return 1;
  }
  for (int i = 0, n = FeatureCount(p); i < n; ++i) {
    RecompLauncherCModFeature feature;
    memset(&feature, 0, sizeof(feature));
    if (p->feature_get(p->ctx, i, &feature) && !strcmp(feature.package_id, package_id))
      return 1;
  }
  return 0;
}

static Provider *Owner(void *ctx, const char *package_id) {
  Composition *pair = ctx;
  if (Lists(pair->first, package_id)) return pair->first;
  if (Lists(pair->second, package_id)) return pair->second;
  return NULL;
}

static int Track(void *ctx, Provider *p, int ok) {
  Composition *pair = ctx;
  if (!ok) pair->failed = p;
  return ok;
}

/* ── package surface ─────────────────────────────────────────────────── */

static int CPackageCount(void *ctx) {
  Composition *pair = ctx;
  return PackageCount(pair->first) + PackageCount(pair->second);
}
static int CPackageGet(void *ctx, int index, RecompLauncherCModPackage *out) {
  Composition *pair = ctx;
  int n = PackageCount(pair->first);
  if (index < 0) return 0;
  if (index < n) return pair->first->package_get(pair->first->ctx, index, out);
  if (index - n < PackageCount(pair->second))
    return pair->second->package_get(pair->second->ctx, index - n, out);
  return 0;
}
static int COptionGet(void *ctx, const char *package_id, int index,
                      RecompLauncherCModOption *out) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->option_get ? p->option_get(p->ctx, package_id, index, out) : 0;
}
static int CChoiceGet(void *ctx, const char *package_id, const char *option_id,
                      int index, RecompLauncherCModChoice *out) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->choice_get ? p->choice_get(p->ctx, package_id, option_id, index, out) : 0;
}
static int CVersionCount(void *ctx, const char *package_id) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->version_count ? p->version_count(p->ctx, package_id) : 0;
}
static int CVersionGet(void *ctx, const char *package_id, int index,
                       RecompLauncherCModVersion *out) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->version_get ? p->version_get(p->ctx, package_id, index, out) : 0;
}
static int CInstallArchive(void *ctx, const char *archive_path) {
  Composition *pair = ctx;
  Provider *p = pair->second && pair->second->install_archive ? pair->second : pair->first;
  if (!p || !p->install_archive) return 0;
  return Track(ctx, p, p->install_archive(p->ctx, archive_path));
}
static int CRemovePackage(void *ctx, const char *package_id, const char *version) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  if (!p || !p->remove_package) return 0;
  return Track(ctx, p, p->remove_package(p->ctx, package_id, version));
}
static int CSetEnabled(void *ctx, const char *package_id, int enabled) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  if (!p || !p->set_enabled) return 0;
  return Track(ctx, p, p->set_enabled(p->ctx, package_id, enabled));
}
static int CSelectVersion(void *ctx, const char *package_id, const char *version) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  if (!p || !p->select_version) return 0;
  return Track(ctx, p, p->select_version(p->ctx, package_id, version));
}
static int CSetOption(void *ctx, const char *package_id, const char *option_id,
                      const char *value) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  if (!p || !p->set_option) return 0;
  return Track(ctx, p, p->set_option(p->ctx, package_id, option_id, value));
}

/* Both always run: a failure in one must not leave the other's staged
 * selection unpersisted. */
static int CCommit(void *ctx, const char *image_path) {
  Composition *pair = ctx;
  int ok = 1;
  if (pair->first && pair->first->commit && !Track(ctx, pair->first, pair->first->commit(pair->first->ctx, image_path)))
    ok = 0;
  if (pair->second && pair->second->commit && !Track(ctx, pair->second, pair->second->commit(pair->second->ctx, image_path)))
    ok = 0;
  return ok;
}
static int CCommitNetplay(void *ctx, const char *image_path) {
  Composition *pair = ctx;
  int ok = 1;
  if (pair->first && pair->first->commit_netplay &&
      !Track(ctx, pair->first, pair->first->commit_netplay(pair->first->ctx, image_path)))
    ok = 0;
  if (pair->second && pair->second->commit_netplay &&
      !Track(ctx, pair->second, pair->second->commit_netplay(pair->second->ctx, image_path)))
    ok = 0;
  return ok;
}
static const char *CLastError(void *ctx) {
  Composition *pair = ctx;
  Provider *p = pair->failed;
  const char *error = p && p->last_error ? p->last_error(p->ctx) : NULL;
  return error ? error : "";
}

/* ── feature surface ─────────────────────────────────────────────────── */

static int CFeatureCount(void *ctx) {
  Composition *pair = ctx;
  return FeatureCount(pair->first) + FeatureCount(pair->second);
}
static int CFeatureGet(void *ctx, int index, RecompLauncherCModFeature *out) {
  Composition *pair = ctx;
  int n = FeatureCount(pair->first);
  if (index < 0) return 0;
  if (index < n) return pair->first->feature_get(pair->first->ctx, index, out);
  if (index - n < FeatureCount(pair->second))
    return pair->second->feature_get(pair->second->ctx, index - n, out);
  return 0;
}
static int CFeatureOptionGet(void *ctx, const char *package_id, const char *feature_id,
                             int index, RecompLauncherCModOption *out) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->feature_option_get
      ? p->feature_option_get(p->ctx, package_id, feature_id, index, out) : 0;
}
static int CFeatureChoiceGet(void *ctx, const char *package_id, const char *feature_id,
                             const char *option_id, int index, RecompLauncherCModChoice *out) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->feature_choice_get
      ? p->feature_choice_get(p->ctx, package_id, feature_id, option_id, index, out) : 0;
}
static int CFeatureEnable(void *ctx, const char *package_id, const char *feature_id,
                          int enabled) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  if (!p || !p->feature_enable) return 0;
  return Track(ctx, p, p->feature_enable(p->ctx, package_id, feature_id, enabled));
}
static int CFeatureSetOption(void *ctx, const char *package_id, const char *feature_id,
                             const char *option_id, const char *value) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  if (!p || !p->feature_set_option) return 0;
  return Track(ctx, p, p->feature_set_option(p->ctx, package_id, feature_id, option_id, value));
}
static int CDiagnosticCount(void *ctx, const char *package_id, const char *feature_id) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->diagnostic_count ? p->diagnostic_count(p->ctx, package_id, feature_id) : 0;
}
static int CDiagnosticGet(void *ctx, const char *package_id, const char *feature_id,
                          int index, RecompLauncherCModDiagnostic *out) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->diagnostic_get
      ? p->diagnostic_get(p->ctx, package_id, feature_id, index, out) : 0;
}
static int CResourceCount(void *ctx, const char *package_id, const char *feature_id) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->feature_resource_count
      ? p->feature_resource_count(p->ctx, package_id, feature_id) : 0;
}
static int CResourceGet(void *ctx, const char *package_id, const char *feature_id,
                        int index, RecompLauncherCModResource *out) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  return p && p->feature_resource_get
      ? p->feature_resource_get(p->ctx, package_id, feature_id, index, out) : 0;
}
static int CResourceSetPath(void *ctx, const char *package_id, const char *feature_id,
                            const char *resource_id, const char *path) {
  (void)ctx;
  Provider *p = Owner(ctx, package_id);
  if (!p || !p->feature_resource_set_path) return 0;
  return Track(ctx, p, p->feature_resource_set_path(p->ctx, package_id, feature_id,
                                               resource_id, path));
}
static int CCatalogDiagnosticCount(void *ctx) {
  Composition *pair = ctx;
  return CatalogDiagnosticCount(pair->first) + CatalogDiagnosticCount(pair->second);
}
static int CCatalogDiagnosticGet(void *ctx, int index, RecompLauncherCModDiagnostic *out) {
  Composition *pair = ctx;
  int n = CatalogDiagnosticCount(pair->first);
  if (index < 0) return 0;
  if (index < n) return pair->first->catalog_diagnostic_get(pair->first->ctx, index, out);
  if (index - n < CatalogDiagnosticCount(pair->second))
    return pair->second->catalog_diagnostic_get(pair->second->ctx, index - n, out);
  return 0;
}

const RecompLauncherCModProvider *snes_mod_provider_compose(Provider *first,
                                                            Provider *second) {
  if (!first) return second;
  if (!second) return first;
  /* Starting a new page discards the preceding chain. Appending a provider
   * keeps each earlier adapter and its callback context intact. */
  int continues = 0;
  for (unsigned i = 0; i < s_chain_count; ++i)
    if (first == &s_chain[i].provider || second == &s_chain[i].provider)
      continues = 1;
  if (!continues) s_chain_count = 0;
  if (s_chain_count == sizeof(s_chain) / sizeof(s_chain[0])) {
    fputs("Too many composed Mods providers\n", stderr);
    abort();
  }
  Composition *pair = &s_chain[s_chain_count++];
  memset(pair, 0, sizeof(*pair));
  pair->first = first;
  pair->second = second;
  pair->provider.ctx = pair;
  pair->provider.package_count = CPackageCount;
  pair->provider.package_get = CPackageGet;
  pair->provider.option_get = COptionGet;
  pair->provider.choice_get = CChoiceGet;
  pair->provider.version_count = CVersionCount;
  pair->provider.version_get = CVersionGet;
  pair->provider.install_archive = CInstallArchive;
  pair->provider.remove_package = CRemovePackage;
  pair->provider.set_enabled = CSetEnabled;
  pair->provider.select_version = CSelectVersion;
  pair->provider.set_option = CSetOption;
  pair->provider.commit = CCommit;
  pair->provider.last_error = CLastError;
  pair->provider.feature_count = CFeatureCount;
  pair->provider.feature_get = CFeatureGet;
  pair->provider.feature_option_get = CFeatureOptionGet;
  pair->provider.feature_choice_get = CFeatureChoiceGet;
  pair->provider.feature_enable = CFeatureEnable;
  pair->provider.feature_set_option = CFeatureSetOption;
  pair->provider.diagnostic_count = CDiagnosticCount;
  pair->provider.diagnostic_get = CDiagnosticGet;
  pair->provider.archive_extension =
      second->archive_extension ? second->archive_extension : first->archive_extension;
  pair->provider.archive_description =
      second->archive_description ? second->archive_description : first->archive_description;
  /* NULL means "skip commit for a netplay launch"; keep that when neither
   * provider has one. */
  if (first->commit_netplay || second->commit_netplay)
    pair->provider.commit_netplay = CCommitNetplay;
  pair->provider.feature_resource_count = CResourceCount;
  pair->provider.feature_resource_get = CResourceGet;
  pair->provider.feature_resource_set_path = CResourceSetPath;
  pair->provider.catalog_diagnostic_count = CCatalogDiagnosticCount;
  pair->provider.catalog_diagnostic_get = CCatalogDiagnosticGet;
  return &pair->provider;
}

#endif  /* RECOMP_LAUNCHER */
