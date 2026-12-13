/// 一份界面自己的信息（求值时的作用域链）
///
/// 表达式里的名字只有两个来源：
/// - 文档 `broadcasts` 表（名字 → 广播 id），值由 [UiVariableReader] 按 id 取；
/// - 作用域（`pluginxx::ui::UiScope`）：主程序给这份界面的信息、参数与
///   插件给的常量数据，插件用 `scope:agentxx.*` 取值。
///
/// 两件事分开的原因：前者随广播变化，后者在界面生命周期内不变。内容 / overlay /
/// 工具装饰 / 工具行四种界面共用这一套，各自只是 `values` 里的键不同。
///
/// | 界面 | `values` 里的键（都带 `scope:agentxx.` 前缀） | `args` |
/// |---|---|---|
/// | 内容 | surface / plugin / id / slot / title / order | 空 |
/// | overlay | surface / plugin / title | 空 |
/// | 工具装饰 | surface / plugin / id | 空 |
/// | 工具行 | surface / plugin / id / part | `{"tool": …}` |
///
/// 插件给的常量数据一律在 `scope:agentxx.data`。
#ifndef AGENTXX_PLUGIN_UI_VARIABLES_H
#define AGENTXX_PLUGIN_UI_VARIABLES_H

#include "pluginxx/host/broadcast_registry.h"
#include "pluginxx/ui/scope.h"
#include "utilxx_base/json.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx {
namespace plugin {

/// 界面类型（`scope:agentxx.surface` 的取值）
inline constexpr std::string_view kUiSurfaceContent = "content";
inline constexpr std::string_view kUiSurfaceOverlay = "overlay";
inline constexpr std::string_view kUiSurfaceDecor   = "decor";
inline constexpr std::string_view kUiSurfaceTool    = "tool";

/// 作用域 id 前缀（必须与客户端命名空间一致）
///
/// 这个命名空间由客户端定义（`agentxx_ui_blocks.g.h` 的 `kClientNamespace`）定下，
/// 插件文档里的写法是 `scope:agentxx.<名字>`。共享库只认前缀与后缀，不关心名字。
inline constexpr std::string_view kUiScopePrefix = "scope:agentxx.";

/// 变量读取：按变量 id 取当前值
///
/// 界面求值只经这里取值，不直接读广播表 —— 下一任务接主程序变量
/// （`agentxx.*`）与插槽作用域（`scope:agentxx.*`）时只换实现，四处界面不用改。
/// 本端没有这个 id 的当前值时返回空（绑定读到 `null`）。
class UiVariableReader {
public:

    virtual ~UiVariableReader() = default;

    virtual std::optional<utilxx_base::Json> read(std::string_view id) const = 0;
};

/// 广播 id 的读取器：只对 `cache: latest` 的广播有值，事件类广播读到空
class BroadcastVariableReader final : public UiVariableReader {
public:

    explicit BroadcastVariableReader(std::shared_ptr<pluginxx::BroadcastRegistry> registry) :
        registry_(std::move(registry)) {}

    std::optional<utilxx_base::Json> read(std::string_view id) const override;

private:

    std::shared_ptr<pluginxx::BroadcastRegistry> registry_;
};

/// 一份界面自己的信息（表达式里的作用域）
///
/// 四个工厂对应四种界面；`shared()` 是求值用的作用域（`args` / `values` / `data`），
/// `generationContext()` 是生成函数看到的 `local` 对象（与求值作用域分开，不参与文档求值）。
class UiScope {
public:

    /// 注册内容（面板 / Info / 状态栏 / 工具行插槽）
    static UiScope content(
        std::string                  plugin,
        std::string                  id,
        std::string                  slot,
        std::string                  title,
        utilxx_base::Json            data,
        std::int32_t                 order
    );

    /// 通用 overlay
    static UiScope overlay(std::string plugin, std::string title, utilxx_base::Json data);

    /// 工具消息装饰
    static UiScope decor(std::string plugin, std::string id, utilxx_base::Json data);

    /// 工具行（`part` = `summary` / `body`）
    static UiScope tool(
        std::string                  plugin,
        std::string                  id,
        std::string                  part,
        utilxx_base::Json            tool,
        utilxx_base::Json            data
    );

    /// 求值作用域（文档里的 `scope:agentxx.*` 按它取值）
    const pluginxx::ui::UiScope& shared() const noexcept {
        return shared_;
    }

    /// 生成函数看到的这份界面的信息（上下文里的 `local` 对象）
    const utilxx_base::Json& generationContext() const noexcept {
        return context_;
    }

    std::string_view surface() const noexcept {
        return surface_;
    }

    bool empty() const noexcept {
        return surface_.empty();
    }

private:

    pluginxx::ui::UiScope shared_;
    utilxx_base::Json     context_ = utilxx_base::Json::object();
    std::string           surface_;
};

} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_UI_VARIABLES_H */
