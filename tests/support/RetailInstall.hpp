#pragma once

#include <cstdlib>
#include <filesystem>

namespace rm::test {

// Make exports its resolved FA_ROOT. Direct Catch runs use the same override
// and default, so a missing archive is reported against the right install.
[[nodiscard]] inline std::filesystem::path retailInstall() {
    const char* root = std::getenv("RM_FA_ROOT");
    return root && *root ? root : "/Volumes/Samsung_T5/faf/Supreme Commander Forged Alliance";
}

} // namespace rm::test
