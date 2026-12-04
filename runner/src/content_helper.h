#pragma once
#include <filesystem>
#include <vector>

namespace snesrecomp {
/* Source-built content helpers only. Capture output without a visible console;
 * wait for completion without an elapsed-time kill cutoff. */
int RunContentHelper(const std::filesystem::path& executable,
                     const std::vector<std::filesystem::path>& arguments,
                     const std::filesystem::path& directory,
                     const std::filesystem::path& log);
}
