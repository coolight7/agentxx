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
/// 内容走内容运行时（`ContentRuntime`）时用 [ContentRenderPipeline]：由运行时按
/// `rev` 与值指纹决定要不要重算。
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

/// 块树里有没有正在跑的加载动画（`Spinner.active` / `Collapse.loading`）
///
/// 界面线程按它决定要不要按帧重绘；容器范围与求值一致（子块、列表项自定义内容、
/// 列表头尾、工具条、插槽回退块、客户端专属块的块字段）。
bool hasUiAnimation(const utilxx_base::Json& node);

/// 同 [hasUiAnimation]，直接按解析后的文档判定（快照里的文档不再回到 JSON）
bool hasUiAnimation(const pluginxx::ui::Document& document);

/// 逐条打日志（同一份界面一次求值的告警）
void logBindWarnings(std::string_view what, const std::vector<std::string>& warnings);

/// 内容的求值管线：把生成结果换成可渲染文档（与 [resolveUiDocument] 同一套规则）
///
/// 交给内容运行时用（`ContentRuntime::setPipeline`）：运行时按 `rev` 与它引用到的值
/// 的指纹记忆化，所以只有"内容或它引用到的值变了"时才调它。管线同时把求值后的 JSON
/// 文本留下来：快照的 `json` 字段（FFI 与界面都读）与"内容变没变"的比较都要用它，
/// 不必为同一份内容再求值一遍。
class ContentRenderPipeline final : public pluginxx::ui::ContentPipeline {
public:

    /// `values` 是运行时按这条内容读到的完整 id → 当前值；`scope` 是这份内容的作用域
    std::optional<pluginxx::ui::Document> render(
        const utilxx_base::Json&     json,
        const utilxx_base::Json&     values,
        const pluginxx::ui::UiScope* scope,
        std::vector<std::string>*    missing
    ) override;

    /// 最近一次 render 求值后的 JSON 文本（与原文相同、或还没求值时为空串）
    ///
    /// 内容运行时按 `rev` 与值指纹记忆化：真的调了 render（[calls] 变了）才说明文本是
    /// 刚算出来的。调用方在 `ContentRuntime::render` 返回新文档后立刻读。
    const std::string& resolvedText() const noexcept {
        return resolvedText_;
    }

    /// render 一共被调了几次（调用方拿它判断“这次渲染是不是真的重算过”）
    std::uint64_t calls() const noexcept {
        return calls_;
    }

private:

    std::string   resolvedText_;
    std::uint64_t calls_ = 0;
};

} // namespace ui
} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_CLIENT_PLUGIN_UI_BINDING_H */
