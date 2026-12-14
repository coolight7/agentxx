#include "client_ui_surface.h"

#include "client_plugin_ui_binding.h"

#include <utility>

namespace agentxx {
namespace plugin {
namespace ui {

ClientUiSurfaceValue evaluateUiSurfaceDocument(
    const UiVariableReader&             reader,
    const std::string_view              json,
    const UiScope&                      scope,
    const std::string_view              what,
    const pluginxx::ui::BroadcastTable& inherited
) {
    ClientUiSurfaceValue out;
    out.resolved     = resolveUiDocument(reader, json, scope, inherited, what);
    out.text         = out.resolved.dump();
    out.hasAnimation = pluginxx::ui::runsAnimation(out.resolved);
    return out;
}

ClientUiSurfaceValue evaluateUiSurfaceBlocks(
    const UiVariableReader&             reader,
    const utilxx_base::Json&            blocks,
    const pluginxx::ui::BroadcastTable& broadcasts,
    const UiScope&                      scope,
    const std::string_view              what
) {
    ClientUiSurfaceValue out;
    out.resolved     = resolveUiBlocks(reader, blocks, broadcasts, scope, what);
    out.text         = out.resolved.dump();
    out.hasAnimation = pluginxx::ui::runsAnimation(out.resolved);
    return out;
}

bool commitUiSurfaceValue(
    ClientUiSurfaceValue& next,
    utilxx_base::Json&    current,
    bool*                 hasAnimation
) {
    // 值变了但显示结果一样也算没变: 上一次的结果不动, 版本也不换
    if (next.text == current.dump()) {
        return false;
    }
    current = std::move(next.resolved);
    if (hasAnimation != nullptr) {
        *hasAnimation = next.hasAnimation;
    }
    return true;
}

} // namespace ui
} // namespace plugin
} // namespace agentxx
