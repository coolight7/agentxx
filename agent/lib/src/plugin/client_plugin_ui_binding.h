/// 界面文档的求值与引用收集（内容 / overlay / 工具装饰 / 工具行共用）
///
/// 一份界面 = 文档 JSON + 广播表 + 这份界面的作用域（[UiScope]）：
/// - 求值：按共享库的值层（`pluginxx::ui::applyValues`）把值位置换成当前值 ——
///   `{"var": …}`、`{"$bind": …}`、字符串里的 `{<值 id>}` 都走同一条路；
/// - 作用域：主程序给这份界面的信息在 `scope:agentxx.*`，插件给的常量数据在
///   `scope:agentxx.data`，工具行的调用数据在 `args.tool`；
/// - 引用：`refsOfDocument()` 给出这份界面读哪些广播（all）与哪些要触发重算（live）。
///
/// 这里不做任何缓存：调用方每次都用原文重算，求值结果只用于"和上一次比较"。
/// 内容走内容运行时（`ContentRuntime`）时用共享库的默认管线（`DefaultContentPipeline`）：
/// 由运行时按 `rev`、它引用到的值与作用域决定要不要重算。
#ifndef AGENTXX_PLUGIN_CLIENT_PLUGIN_UI_BINDING_H
#define AGENTXX_PLUGIN_CLIENT_PLUGIN_UI_BINDING_H

#include "agentxx/plugin/ui_variables.h"

#include "pluginxx/ui/item.h"
#include "pluginxx/ui/parse.h"
#include "pluginxx/ui/runtime.h"
#include "pluginxx/ui/value.h"
#include "utilxx_base/json.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace plugin {
namespace ui {

/// 求值一份界面文档
///
/// - `json`：文档文本（`{title, subtitle, broadcasts, blocks}` 或裸块数组）；
/// - `scope`：这份界面的作用域（`scope:agentxx.*` 与 `args`）；
/// - `inherited`：先放的广播表（内容注册时声明的那张），文档表覆盖同名项；
/// - `what`：日志前缀（`overlay` / `content …`），只用于告警。
///
/// 文本不是合法 JSON 时返回 null；其余情况返回与原文同形态的求值结果。
utilxx_base::Json resolveUiDocument(
    const UiVariableReader&             reader,
    std::string_view                    json,
    const UiScope&                      scope,
    const pluginxx::ui::BroadcastTable& inherited = {},
    std::string_view                    what      = {}
);

/// 求值一组块（工具装饰的 `items`、工具行的 `blocks`）
utilxx_base::Json resolveUiBlocks(
    const UiVariableReader&             reader,
    const utilxx_base::Json&            blocks,
    const pluginxx::ui::BroadcastTable& broadcasts,
    const UiScope&                      scope,
    std::string_view                    what = {}
);

/// 一份文档引用到的值
pluginxx::ui::ValueRefs refsOfDocument(
    std::string_view                    json,
    const pluginxx::ui::BroadcastTable& inherited = {}
);

/// 一组块引用到的值
pluginxx::ui::ValueRefs refsOfBlocks(
    const utilxx_base::Json&            blocks,
    const pluginxx::ui::BroadcastTable& broadcasts
);

/// 界面载荷 → 块数组（`payload.blocks` 或裸数组；不认识的形态给空数组）
utilxx_base::Json blocksOf(const utilxx_base::Json& payload);

/// 界面载荷里的 `broadcasts` 表（没写给空表；非法项记日志后忽略）
///
/// 对端可能稍后才声明广播，这里不因为"登记表里还没有这个 id"拒绝。
/// 旧键 `vars` 仍能读（与共享库的解析规则一致）。
pluginxx::ui::BroadcastTable broadcastsOf(const utilxx_base::Json& payload, std::string_view what);

/// 界面载荷里的 `data`（没写给空对象）
utilxx_base::Json dataOf(const utilxx_base::Json& payload);

/// 逐条打日志（同一份界面一次求值的告警）
void logBindWarnings(std::string_view what, const std::vector<std::string>& warnings);

} // namespace ui
} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_CLIENT_PLUGIN_UI_BINDING_H */
