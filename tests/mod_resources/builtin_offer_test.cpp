// Driver of tests/test_builtin_offer.py: what one mods folder gives an
// executable, whose built-in mods are `test.plugin.*` below. Prints the
// installed packages, the features and options in force once every feature is
// enabled (state.toml), and the plugins that ran.
//   builtin_offer_test <mods root> [<archive to install> ...]
#include "mod_runtime.h"
#include "content_variant.h"
#include "sha256.h"
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
extern "C" void snes_variant_clear_declared(void) {}
extern "C" const SnesContentVariant *snes_variant_register_declared(const SnesVariantDecl *) { return nullptr; }

template <int N> static void ran() { std::printf("ran %s\n", N == 0 ? "kept" : N == 1 ? "gone" : "shared"); }

int main(int argc, char **argv) {
  if (argc < 2 || !snes_mod_register_activation_plugin("test.plugin.kept", ran<0>) ||
      !snes_mod_register_activation_plugin("test.plugin.gone", ran<1>) ||
      !snes_mod_register_activation_plugin("test.plugin.shared", ran<2>))
    return 2;
  const std::string digest(64, '0');
  if (!snes_mod_runtime_initialize_c(argv[1], "test", digest.c_str())) {
    std::printf("error %s\n", snes_mod_runtime_last_error_c());
    return 0;
  }
  for (int i = 2; i < argc; ++i) {
    std::ifstream file(argv[i], std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), {});
    uint8_t sum[32];
    sha256_compute(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), sum);
    char hex[65], id[128], version[64], why[512];
    for (int n = 0; n < 32; ++n) std::snprintf(hex + n * 2, 3, "%02x", sum[n]);
    if (snes_mod_runtime_install_blob_c(reinterpret_cast<const uint8_t *>(bytes.data()), (uint32_t)bytes.size(), hex,
                                        id, sizeof(id), version, sizeof(version), why, sizeof(why)))
      std::printf("installed %s\nnotice %s\n", id, snes_mod_runtime_install_notice_c());
    else
      std::printf("refused %s\n", why);
  }
  SnesModPkgRow rows[32];
  for (int i = 0, n = snes_mod_runtime_installed_rows_c(rows, 32); i < n; ++i) std::printf("package %s\n", rows[i].id);
  for (int i = 0, n = snes_mod_runtime_plan_rows_c(rows, 32); i < n; ++i)
    std::printf("on %s: %s\n", rows[i].id, rows[i].features);
  for (const char *option : {"kept", "gone", "mode"}) {
    char value[64];
    if (snes_mod_runtime_feature_option_value_c("test.partly", "kept", option, value, sizeof(value)))
      std::printf("option %s=%s\n", option, value);
  }
  std::printf("offered %d%d%d\n", snes_mod_runtime_builtin_offered_c("test.partly", "kept"),
              snes_mod_runtime_builtin_offered_c("test.partly", "gone"),
              snes_mod_runtime_builtin_offered_c("other.mod", "gone"));
  if (!snes_mod_runtime_commit_c(nullptr)) std::printf("commit %s\n", snes_mod_runtime_last_error_c());
  snes_mod_runtime_activate_plugins_c();
  return 0;
}
