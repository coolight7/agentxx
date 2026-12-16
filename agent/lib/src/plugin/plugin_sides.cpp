/// 插件清单端声明的解释 (见 agentxx/plugin/plugin_sides.h)
#include "agentxx/plugin/plugin_sides.h"

#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"

namespace agentxx {
namespace plugin {

PluginDeclaredSides parsePluginDeclaredSides(
    const pluginxx::PluginManifestSides& sides,
    std::string_view                     hint
) {
    PluginDeclaredSides out;
    for (const auto& raw : sides.names) {
        if (raw.empty()) {
            continue;
        }
        if (utilxx_base::isIgnoreCaseEqual(raw, "agent")) {
            out.agent = true;
        } else if (utilxx_base::isIgnoreCaseEqual(raw, "client")) {
            out.client = true;
        } else {
            XX_LOGW(
                "Plugin `{}` manifest `sides` has unknown value `{}` "
                "(expected agent / client), ignored",
                hint,
                raw
            );
        }
    }
    out.declared = out.agent || out.client;
    return out;
}

} // namespace plugin
} // namespace agentxx
