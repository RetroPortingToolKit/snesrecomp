// A host started with --data-dir keeps the mod root (state.toml, installed
// packages) in the launcher's data folder while the packages the build staged
// stay in the install. The runtime must list both, prefer the player's copy,
// write nothing into the install, and refuse to delete a shipped package.
// Built with and without -DRECOMP_LAUNCHER: removal is only reachable through
// recomp-ui's provider.
#include "mod_runtime.h"
#include "content_variant.h"
#if defined(RECOMP_LAUNCHER)
#include "recomp_launcher.h"
#endif
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;
extern "C" void snes_variant_clear_declared(void) {}
extern "C" const SnesContentVariant *snes_variant_register_declared(const SnesVariantDecl *) {
    return nullptr;
}

static const char *digest = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

static void require(bool ok, const std::string& what) {
    if (!ok) throw std::runtime_error(what);
}

static void write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file << text;
    require(bool(file), "cannot write " + path.u8string());
}

static void package(const fs::path& root, const std::string& id,
                    const std::string& version, const std::string& name) {
    write(root / "packages" / id / version / "manifest.toml",
          "format_version = 1\nid = \"" + id + "\"\nversion = \"" + version + "\"\n"
          "name = \"" + name + "\"\nresolver = \"declarative\"\n"
          "[[target]]\ngame_id = \"test\"\nrom_sha256 = \"" + std::string(digest) + "\"\n"
          "[[feature]]\nid = \"on\"\nname = \"On\"\ndefault_enabled = false\n");
}

static std::set<std::string> listing(const fs::path& root) {
    std::set<std::string> out;
    for (const auto& entry : fs::recursive_directory_iterator(root))
        out.insert(entry.path().lexically_relative(root).generic_u8string());
    return out;
}

static std::string root_of(const char *id, const char *version) {
    char out[4096]{};
    require(snes_mod_runtime_package_root_c(id, version, out, sizeof out) != 0,
            std::string("no root for ") + id);
    return out;
}

static std::string name_of(const char *id) {
    char name[256]{};
    snes_mod_runtime_have_package_c(id, nullptr, name, sizeof name);
    return name;
}

static void run(const fs::path& base) {
    const fs::path shipped = base / "install" / "mods" / "preloaded";
    const fs::path user = base / "data" / "mods" / "preloaded";
    package(shipped, "test.shipped", "1.0.0", "Shipped copy");
    package(user, "test.user", "2.0.0", "Installed by the player");
    const auto shipped_before = listing(base / "install");

    snes_mod_runtime_set_shipped_root_c(shipped.u8string().c_str());
    require(snes_mod_runtime_initialize_c(user.u8string().c_str(), "test", digest) != 0,
            std::string("initialize: ") + snes_mod_runtime_last_error_c());
    require(snes_mod_runtime_have_package_c("test.shipped", "1.0.0", nullptr, 0) == 1,
            "the shipped package is not listed");
    require(snes_mod_runtime_have_package_c("test.user", "2.0.0", nullptr, 0) == 1,
            "the player's package is not listed beside the shipped one");
    require(fs::u8path(root_of("test.shipped", "1.0.0")) ==
                shipped / "packages" / "test.shipped" / "1.0.0",
            "the shipped package is not read from the install");

    require(snes_mod_runtime_save_preferences_c() != 0, "state.toml was not saved");
    require(fs::is_regular_file(user / "state.toml"), "state.toml is not in the data folder");
    require(listing(base / "install") == shipped_before, "the runtime wrote into the install");

    // The same id and version installed by the player wins.
    package(user, "test.shipped", "1.0.0", "Player's copy");
    require(snes_mod_runtime_initialize_c(user.u8string().c_str(), "test", digest) != 0,
            "re-initialize with an override");
    require(name_of("test.shipped") == "Player's copy" &&
                fs::u8path(root_of("test.shipped", "1.0.0")) ==
                    user / "packages" / "test.shipped" / "1.0.0",
            "the player's copy did not replace the shipped one");

#if defined(RECOMP_LAUNCHER)
    const RecompLauncherCModProvider *provider = snes_mod_runtime_launcher_provider_c();
    require(provider && provider->remove_package, "no launcher provider");
    // Removing the player's copy uncovers the shipped one...
    require(provider->remove_package(provider->ctx, "test.shipped", "1.0.0") == 1,
            std::string("removing the player's copy: ") + snes_mod_runtime_last_error_c());
    require(name_of("test.shipped") == "Shipped copy",
            "the shipped package did not come back after removing the override");
    // ...which itself cannot be removed.
    require(provider->remove_package(provider->ctx, "test.shipped", "1.0.0") == 0,
            "a shipped package was removed");
    require(listing(base / "install") == shipped_before, "removal touched the install");
    std::puts("shipped_root_test: removal checked");
#endif

    // Without a shipped root, root is the only catalog, as it always was.
    snes_mod_runtime_set_shipped_root_c(nullptr);
    fs::remove_all(user / "packages" / "test.shipped");
    require(snes_mod_runtime_initialize_c(user.u8string().c_str(), "test", digest) != 0,
            "initialize without a shipped root");
    require(snes_mod_runtime_have_package_c("test.shipped", nullptr, nullptr, 0) == -1,
            "the shipped root outlived being cleared");
    require(snes_mod_runtime_have_package_c("test.user", "2.0.0", nullptr, 0) == 1,
            "the player's package went missing without a shipped root");
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const fs::path base = fs::absolute(fs::u8path(argv[1])) /
        ("shipped-root-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        run(base);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "shipped_root_test: FAIL: %s\n", error.what());
        return 1;
    }
    std::error_code ignored;
    fs::remove_all(base, ignored);
    std::puts("shipped_root_test: PASS");
    return 0;
}
