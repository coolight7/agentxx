#pragma once

/// 可按值重算的界面：求值结果与“变了才写回”的比较（overlay / 工具装饰共用）
///
/// 一份界面 = 插件给的原文 + 这份界面的作用域 + 它动过的广播表。求值本身在
/// [client_plugin_ui_binding.h]（`resolveUiDocument` / `resolveUiBlocks`）；这里收着
/// 求值之后的那一段：
/// - **比较**：按求值后的 JSON 文本比 —— 值变了但显示结果一样也算没变，不打扰界面
///   （弹窗不重建、消息块不重建）；
/// - **写回**：变了才换掉上一次的结果与动画标记；版本号由调用方按自己的计数换。
///
/// 另外两套界面不走这里：
/// - 内容走内容运行时（`ContentRuntime` 按 `rev` 与值指纹记忆化求值与比较）；
/// - 工具行每次调用按输入各生成一份，结果到达就写进缓存，版本由缓存按写入序号给
///   （广播命中是丢掉条目让界面重新请求，不是就地重算）。
#ifndef AGENTXX_PLUGIN_CLIENT_UI_SURFACE_H
#define AGENTXX_PLUGIN_CLIENT_UI_SURFACE_H

#include "agentxx/plugin/client/ui_variables.h"

#include "pluginxx/ui/value.h"
#include "utilxx_base/json.h"

#include <string>
#include <string_view>

namespace agentxx {
namespace plugin {
namespace ui {

/// 一次求值的结果：求值后的 JSON、它的文本、有没有正在跑的加载动画
struct ClientUiSurfaceValue {
    utilxx_base::Json resolved; ///< 求值结果（文档或块数组）
    /// 求值结果的 JSON 文本：与上一次比较、交给界面都读它（只序列化一次）
    std::string text;
    /// 里面有没有正在跑的加载动画（界面按它决定要不要按帧重绘）
    bool hasAnimation = false;
};

/// 求值一份界面文档（overlay）
ClientUiSurfaceValue evaluateUiSurfaceDocument(
    const UiVariableReader&             reader,
    std::string_view                    json,
    const UiScope&                      scope,
    std::string_view                    what,
    const pluginxx::ui::BroadcastTable& inherited = {}
);

/// 求值一组块（工具装饰）
ClientUiSurfaceValue evaluateUiSurfaceBlocks(
    const UiVariableReader&             reader,
    const utilxx_base::Json&            blocks,
    const pluginxx::ui::BroadcastTable& broadcasts,
    const UiScope&                      scope,
    std::string_view                    what
);

/// 这次求值结果与上一次（`current`）比变没变；变了才写回并返回 true
///
/// 比较按求值后的文本：值变了但显示结果一样也算没变（`current` 与 `hasAnimation`
/// 都不改）。`hasAnimation` 可空（工具装饰不看动画）。版本号由调用方换：
/// overlay 每个弹窗自己递增，工具装饰用全局序号。
bool commitUiSurfaceValue(
    ClientUiSurfaceValue& next,
    utilxx_base::Json&    current,
    bool*                 hasAnimation = nullptr
);

} // namespace ui
} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_CLIENT_UI_SURFACE_H */
