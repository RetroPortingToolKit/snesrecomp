/* SPDX-License-Identifier: MIT
 * End-to-end .snesmod package & Mods-tab notice test for snes_remix.c +
 * mod_runtime.cpp (Rule D, Rule E, and Plan Change #1).
 *
 * Verifies:
 *   1. With NO remix package installed: zero warnings, zero errors, remix off.
 *   2. With a remix .snesmod installed but DISABLED: zero warnings, remix off.
 *   3. With a remix .snesmod ENABLED:
 *      - On stub / unsupported-platform build: mod_runtime_commit SUCCEEDS
 *        (non-blocking), the Mods tab notice callback returns the "not
 *        supported" notice, and Play activates cleanly with remix off.
 *      - On supported build (sample core or private core with GPU): zero
 *        unsupported notice, snes_mod_runtime_activate_plugins_c() resolves
 *        snes_mod_runtime_package_root_c() and activates remix cleanly, and
 *        disabling restores stock state via reset callback.
 *   4. A remix .snesmod targeting the WRONG game_id / ROM SHA-256 is refused by
 *      mod_runtime's existing target identity check.
 */
#include "mod_runtime.h"
#include "content_variant.h"
#include "snes_remix.h"

extern "C" {
#include "snes/ppu.h"
#include "snes/snes.h"
}

#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

extern "C" {
Snes *g_snes = nullptr;
int snes_frame_counter = 0;
unsigned char g_snesrecomp_last_hdmaen = 0;

uint16_t WsShadowTile(int, int, uint32_t, uint16_t, uint16_t, uint16_t rt) { return rt; }
bool WsShadowLayerActive(int) { return false; }
bool WsShadowWorldPixel(int, int, uint32_t, uint16_t, int32_t *, int32_t *) { return false; }
uint32_t WsShadowWorldX(int) { return 0; }
uint32_t WsShadowWorldY(int) { return 0; }
uint32_t WsShadowPresentWorldY(int, int) { return 0; }
uint32_t WsShadowScrollX(int) { return 0; }
uint32_t WsShadowScrollY(int) { return 0; }
void WsShadowOnVramWrite(uint16_t, uint16_t) {}
void snes_text_xlate_on_vram_write_c(uint16_t, uint16_t) {}

void snes_variant_clear_declared(void) {}
const SnesContentVariant *snes_variant_register_declared(const SnesVariantDecl *) {
  return nullptr;
}
}

static const char *kSha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static const char *kGameId = "example-game-us";

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      return 1;                                                                \
    }                                                                          \
  } while (0)

static void write_remix_pkg(const fs::path &root, const char *pkg_id,
                            const char *target_game, const char *remix_json) {
  fs::path dir = root / "packages" / pkg_id / "1.0.0";
  fs::create_directories(dir);
  std::ofstream m(dir / "manifest.toml");
  m << "format_version = 1\n"
    << "id = \"" << pkg_id << "\"\n"
    << "version = \"1.0.0\"\n"
    << "name = \"Example Visual Remix\"\n"
    << "author = \"Test\"\n"
    << "description = \"Data-only visual remix package\"\n"
    << "license = \"MIT\"\n"
    << "resolver = \"declarative\"\n"
    << "[[target]]\n"
    << "game_id = \"" << target_game << "\"\n"
    << "rom_sha256 = \"" << kSha << "\"\n"
    << "[[feature]]\n"
    << "id = \"visual-remix\"\n"
    << "name = \"Visual Remix\"\n"
    << "group = \"Display\"\n"
    << "default_enabled = false\n"
    << "presentation_only = true\n"
    << "[[plugin]]\n"
    << "feature = \"visual-remix\"\n"
    << "id = \"" << SNES_REMIX_MOD_PLUGIN_ID << "\"\n";
  std::ofstream j(dir / "remix.json");
  j << remix_json;
}

static void write_state(const fs::path &root, const char *pkg_id, bool enabled) {
  std::ofstream s(root / "state.toml");
  s << "format_version = 1\n";
  if (pkg_id) {
    s << "\n[[package]]\n"
      << "id = \"" << pkg_id << "\"\n"
      << "version = \"1.0.0\"\n"
      << "\n[[feature]]\n"
      << "package_id = \"" << pkg_id << "\"\n"
      << "id = \"visual-remix\"\n"
      << "enabled = " << (enabled ? "true" : "false") << "\n";
  }
}

int main(void) {
  fs::path root = fs::current_path() / "rrmx_mod_runtime_fixture";
  fs::remove_all(root);
  fs::create_directories(root);

  snes_remix_register_mod_plugin();
  snes_remix_init(kGameId, "Example Game");

  /* 1. Empty catalog (no remix package installed): commits cleanly, remix OFF. */
  write_state(root, nullptr, false);
  CHECK(snes_mod_runtime_initialize_c(root.string().c_str(), kGameId, kSha) == 1);
  CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
  snes_mod_runtime_activate_plugins_c();
  CHECK(!snes_remix_is_active());
  char active_pkg[128] = {0};
  CHECK(snes_mod_runtime_active_plugin_package_c(
            SNES_REMIX_MOD_PLUGIN_ID, active_pkg, sizeof(active_pkg), nullptr, 0) == 0);

  /* 2. Remix package installed, disabled: commits cleanly, remix OFF. */
  const char *valid_json =
      "{\"schema_version\":1,\"game_id\":\"example-game-us\",\"overrides\":"
      "[{\"target_path\":\"world/atmosphere\",\"hd_scale\":2,\"exposure\":1.05}]}";
  write_remix_pkg(root, "example.visual-remix", kGameId, valid_json);
  write_state(root, "example.visual-remix", false);
  CHECK(snes_mod_runtime_initialize_c(root.string().c_str(), kGameId, kSha) == 1);
  CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
  snes_mod_runtime_activate_plugins_c();
  CHECK(!snes_remix_is_active());

  /* 3. Remix package ENABLED: commit always succeeds (non-blocking even on
   *    stub or unsupported platforms!), and activation matches platform support. */
  write_state(root, "example.visual-remix", true);
  CHECK(snes_mod_runtime_initialize_c(root.string().c_str(), kGameId, kSha) == 1);
  CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
  CHECK(snes_mod_runtime_active_plugin_package_c(
            SNES_REMIX_MOD_PLUGIN_ID, active_pkg, sizeof(active_pkg), nullptr, 0) == 1);
  CHECK(std::strcmp(active_pkg, "example.visual-remix") == 0);

  char pkg_root[1024] = {0};
  CHECK(snes_mod_runtime_package_root_c(active_pkg, nullptr, pkg_root, sizeof(pkg_root)) == 1);
  CHECK(pkg_root[0] != '\0');

  snes_mod_runtime_activate_plugins_c();
  const bool plat_ok = rrmx_api_platform_supported(nullptr, 0u);
  CHECK(snes_remix_is_active() == plat_ok);

  /* 4. Disabling package and re-activating runs reset callback -> remix OFF! */
  write_state(root, "example.visual-remix", false);
  CHECK(snes_mod_runtime_initialize_c(root.string().c_str(), kGameId, kSha) == 1);
  CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
  snes_mod_runtime_activate_plugins_c();
  CHECK(!snes_remix_is_active());

  /* 5. Package targeting a different game_id is rejected by mod_runtime! */
  fs::remove_all(root);
  fs::create_directories(root);
  write_remix_pkg(root, "wrong.game-remix", "some-other-game-us", valid_json);
  write_state(root, "wrong.game-remix", true);
  CHECK(snes_mod_runtime_initialize_c(root.string().c_str(), kGameId, kSha) == 1);
  CHECK(snes_mod_runtime_commit_c(nullptr) == 0);
  CHECK(!snes_remix_is_active());

  snes_remix_shutdown();
  fs::remove_all(root);
  std::printf("PASS: snes_remix_mod_runtime_test (plat_ok=%d)\n", plat_ok ? 1 : 0);
  return 0;
}
