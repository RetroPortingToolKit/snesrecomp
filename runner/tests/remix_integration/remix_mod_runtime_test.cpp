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

#ifdef _WIN32
#include <process.h>
#define RRMX_MOD_GETPID _getpid
#else
#include <unistd.h>
#define RRMX_MOD_GETPID getpid
#endif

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

static void write_remix_pkg_with_plugin(const fs::path &root, const char *pkg_id,
                                        const char *target_game, const char *plugin_id,
                                        const char *remix_json) {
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
    << "id = \"" << plugin_id << "\"\n";
  if (remix_json) {
    std::ofstream j(dir / "remix.json");
    j << remix_json;
  }
}

static void write_remix_pkg(const fs::path &root, const char *pkg_id,
                            const char *target_game, const char *remix_json) {
  write_remix_pkg_with_plugin(root, pkg_id, target_game, SNES_REMIX_MOD_PLUGIN_ID, remix_json);
}

static void dummy_other_presentation_plugin(void) {}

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
  fs::path root = fs::current_path() /
                  ("rrmx_mod_runtime_fixture_" +
                   std::to_string((unsigned long)RRMX_MOD_GETPID()));
  fs::remove_all(root);
  fs::create_directories(root);

  snes_remix_register_mod_plugin();
  snes_mod_register_presentation_plugin("example.other_presentation",
                                        dummy_other_presentation_plugin);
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
  char warn_buf[512] = {0};
  int has_warn = snes_mod_runtime_warning_c("example.visual-remix", warn_buf, sizeof(warn_buf));
  if (!plat_ok) {
    CHECK(has_warn == 1 && warn_buf[0] != '\0');
  } else {
    CHECK(has_warn == 0 && warn_buf[0] == '\0');
  }
  /* Asking for the notices again changes nothing while the remix state is
   * unchanged, and leaves the committed plan alone. */
  {
    char again[512] = {0};
    snes_mod_runtime_refresh_notices_c();
    CHECK(snes_mod_runtime_warning_c("example.visual-remix", again, sizeof(again)) == has_warn);
    CHECK(std::strcmp(again, warn_buf) == 0);
    CHECK(snes_remix_is_active() == plat_ok);
    CHECK(snes_mod_runtime_active_plugin_package_c(
              SNES_REMIX_MOD_PLUGIN_ID, active_pkg, sizeof(active_pkg), nullptr, 0) == 1);
  }

  /* 3b. Netplay presentation-only admissibility for remix data files:
   *     manifest.toml + remix.json + .vox + .rmdn IS admissible (appears in
   *     unapproved cosmetics when no allowlist grant is set). */
  {
    fs::path pkg_dir = root / "packages" / "example.visual-remix" / "1.0.0";
    fs::create_directories(pkg_dir / "models");
    fs::create_directories(pkg_dir / "textures");
    { std::ofstream f(pkg_dir / "models" / "hero.vox", std::ios::binary); f << "VOX "; }
    { std::ofstream f(pkg_dir / "textures" / "tile.rmdn", std::ios::binary); f << "RMDN"; }
    snes_mod_runtime_set_cosmetic_allow_c(nullptr);
    CHECK(snes_mod_runtime_initialize_c(root.string().c_str(), kGameId, kSha) == 1);
    CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
    char unapproved[256] = {0};
    CHECK(snes_mod_runtime_unapproved_cosmetics_c(unapproved, sizeof(unapproved)) > 0);
    CHECK(std::strstr(unapproved, "example.visual-remix@1.0.0/visual-remix") != nullptr);

    /* Adding an extra .lua file refuses the presentation-only claim! */
    { std::ofstream f(pkg_dir / "extra.lua"); f << "print(1)\n"; }
    CHECK(snes_mod_runtime_initialize_c(root.string().c_str(), kGameId, kSha) == 1);
    CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
    unapproved[0] = '\0';
    CHECK(snes_mod_runtime_unapproved_cosmetics_c(unapproved, sizeof(unapproved)) == 0);
    char eff[256] = {0};
    CHECK(snes_mod_runtime_effective_set_c(eff, sizeof(eff)) > 0);
    CHECK(std::strstr(eff, "example.visual-remix@1.0.0/visual-remix") != nullptr);
    fs::remove(pkg_dir / "extra.lua");

    /* Adding a .toml file also refuses the presentation-only claim! */
    { std::ofstream f(pkg_dir / "strings.toml"); f << "a = 1\n"; }
    CHECK(snes_mod_runtime_initialize_c(root.string().c_str(), kGameId, kSha) == 1);
    CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
    unapproved[0] = '\0';
    CHECK(snes_mod_runtime_unapproved_cosmetics_c(unapproved, sizeof(unapproved)) == 0);
    fs::remove(pkg_dir / "strings.toml");
  }

  /* 3c. A package with remix.json claiming a non-remix presentation plugin fails
   *     admissibility. */
  {
    fs::path non_remix_root = root / "non_remix_case";
    fs::create_directories(non_remix_root);
    write_remix_pkg_with_plugin(non_remix_root, "example.other-remix", kGameId,
                                "example.other_presentation", valid_json);
    write_state(non_remix_root, "example.other-remix", true);
    CHECK(snes_mod_runtime_initialize_c(non_remix_root.string().c_str(), kGameId, kSha) == 1);
    CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
    char unapproved[256] = {0};
    CHECK(snes_mod_runtime_unapproved_cosmetics_c(unapproved, sizeof(unapproved)) == 0);
  }

  /* 3d. Pre-Play warning on malformed/mismatched remix.json (before activate)
   *     and clearing stale warning when switching back to a valid package. */
  if (plat_ok) {
    fs::path bad_root = root / "bad_notice_case";
    fs::create_directories(bad_root);
    write_remix_pkg(bad_root, "bad.json-remix", kGameId, "{\"schema_version\":1,\"game_id\":\"example-game-us\"");
    write_state(bad_root, "bad.json-remix", true);
    CHECK(snes_mod_runtime_initialize_c(bad_root.string().c_str(), kGameId, kSha) == 1);
    CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
    warn_buf[0] = '\0';
    /* Checked BEFORE snes_mod_runtime_activate_plugins_c() runs! */
    CHECK(snes_mod_runtime_warning_c("bad.json-remix", warn_buf, sizeof(warn_buf)) == 1);
    CHECK(std::strstr(warn_buf, "Malformed remix.json") != nullptr);

    /* Activate bad package to populate cached notice, then reset and enable valid pkg. */
    snes_mod_runtime_activate_plugins_c();
    CHECK(!snes_remix_is_active());

    write_remix_pkg(bad_root, "good.json-remix", kGameId, valid_json);
    write_state(bad_root, "good.json-remix", true);
    CHECK(snes_mod_runtime_initialize_c(bad_root.string().c_str(), kGameId, kSha) == 1);
    CHECK(snes_mod_runtime_commit_c(nullptr) == 1);
    warn_buf[0] = '\0';
    CHECK(snes_mod_runtime_warning_c("bad.json-remix", warn_buf, sizeof(warn_buf)) == 0);
    CHECK(snes_mod_runtime_warning_c("good.json-remix", warn_buf, sizeof(warn_buf)) == 0);
    snes_mod_runtime_activate_plugins_c();
    CHECK(snes_remix_is_active());
  }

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
