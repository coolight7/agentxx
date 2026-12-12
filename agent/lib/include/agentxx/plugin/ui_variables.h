/// 界面求值用的变量来源与"这份界面自己的数据"
///
/// 插件交上来的界面文档里，表达式的名字只有两个来源：
/// - 文档 `broadcasts` 表（名字 → 广播 id），值由 [UiVariableReader] 按 id 取；
/// - 保留名 `local`，由主程序在求值前填好（这份界面是什么、插件给了什么常量数据）。
///
/// 两件事分开的原因：前者随广播变化，后者在界面生命周期内不变。内容 / overlay /
/// 工具装饰 / 工具行四种界面共用这一套，各自只是 `local` 的字段不同。
#ifndef AGENTXX_PLUGIN_UI_VARIABLES_H
#define AGENTXX_PLUGIN_UI_VARIABLES_H

#include "pluginxx/host/broadcast_registry.h"
#include "utilxx_base/json.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx {
namespace plugin {

/// 界面类型（`local.surface` 的取值）
inline constexpr std::string_view kUiSurfaceContent = "content";
inline constexpr std::string_view kUiSurfaceOverlay = "overlay";
inline constexpr std::string_view kUiSurfaceDecor   = "decor";
inline constexpr std::string_view kUiSurfaceTool    = "tool";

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

/// 一份界面自己的信息（表达式里的 `local`）
///
/// | 界面 | 字段 |
/// |---|---|
/// | 内容 | surface / plugin / id / slot / title / order / data |
/// | overlay | surface / plugin / title / data |
/// | 工具装饰 | surface / plugin / id / data |
/// | 工具行 | surface / plugin / id / part / tool / data |
///
/// `data` 是插件给的常量数据（不随广播变），`tool` 是这次工具调用的数据（主程序填）。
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

    /// 表达式里 `local` 的对象形态
    utilxx_base::Json toJson() const;

    /// 按名字取一项（目前只有 `local` 自己用；留给下一任务的 `scope:agentxx.*`）
    std::optional<utilxx_base::Json> read(std::string_view name) const;

    std::string_view surface() const noexcept {
        return surface_;
    }

    bool empty() const noexcept {
        return surface_.empty();
    }

private:

    std::string       surface_;
    std::string       plugin_;
    std::string       id_;
    std::string       slot_;
    std::string       title_;
    std::string       part_;
    std::int32_t      order_    = 0;
    bool              hasOrder_ = false;
    utilxx_base::Json data_     = utilxx_base::Json::object();
    utilxx_base::Json tool_     = utilxx_base::Json{};
};

} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_UI_VARIABLES_H */
