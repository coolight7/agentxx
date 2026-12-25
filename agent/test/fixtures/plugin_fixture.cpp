#include "agentxx-test/fixtures/plugin_fixture.h"

#include "agentxx-test/test_framework.h"

#include <filesystem>
#include <vector>

namespace agentxx {
namespace test {

std::string findPluginDir(std::string_view pluginName, bool allowManifestOnly) {
    namespace fs = std::filesystem;
    const std::string     name{pluginName};
    std::error_code       ec;
    std::vector<fs::path> candidates;
    if (auto exeDir = executableDir()) {
        candidates.push_back(*exeDir / "plugins" / name);
    }
    candidates.push_back(fs::current_path(ec) / "plugins" / name);
    auto looksLikePlugin = [allowManifestOnly](const fs::path& dir) {
        std::error_code                     ec2;
        std::filesystem::directory_iterator it(dir, ec2);
        std::filesystem::directory_iterator end;
        bool                                hasScript   = false;
        bool                                hasManifest = false;
        for (; it != end; it.increment(ec2)) {
            const auto ext = it->path().extension().string();
            if (ext == ".so" || ext == ".dll" || ext == ".dylib") {
                return true;
            }
            if (it->path().filename() == "plugin.js") {
                hasScript = true;
            }
            if (it->path().filename() == "plugin.yaml") {
                hasManifest = true;
            }
        }
        if (hasScript && hasManifest) {
            return true;
        }
        return allowManifestOnly && hasManifest;
    };
    for (const auto& c : candidates) {
        if (fs::is_directory(c, ec) && looksLikePlugin(c)) {
            return c.string();
        }
    }
    return {};
}

} // namespace test
} // namespace agentxx
