// 本文件由 tools/gen_ui.dart 生成，请勿手工修改。
// 定义来源：schema/ui.def.json + 客户端块定义（agent/schema/agentxx-ui-kit.def.json + agent/schema/agentxx-ui-blocks.def.json）

#pragma once

// 客户端专属块与追加的枚举取值：组件名、降级规则、展开字段、纯文本配方。
// 字段解析与回写按下面的字段表完成（见 pluginxx/ui/client.h）。

#include <pluginxx/ui/client.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx {
namespace ui {
namespace blocks {

/// 客户端命名空间（能力名 / 变量名 / 块名前缀）
inline constexpr std::string_view kClientNamespace = "agentxx";

/// 字段声明（解析与回写按它来）
inline constexpr pluginxx::ui::ClientFieldMeta kClientFields[] = {
    // agentxx.Diff
    {"path", "string", "", ""},
    {"oldStr", "string", "", ""},
    {"newStr", "string", "", ""},
    // agentxx.Diagram
    {"mermaid", "string", "", ""},
};

/// 客户端专属块（顺序与定义文件一致）
inline constexpr pluginxx::ui::ClientBlockMeta kClientBlocks[] = {
    {"agentxx.Diff", "agentxx", pluginxx::ui::AdaptRule::PlainTextMono, "", pluginxx::ui::ClientPlainTextKind::Fallback, "", "", kClientFields + 0, 3},
    {"agentxx.Diagram", "agentxx", pluginxx::ui::AdaptRule::PlainTextMono, "", pluginxx::ui::ClientPlainTextKind::Fallback, "", "", kClientFields + 3, 1},
};
inline constexpr std::size_t kClientBlockCount =
    sizeof(kClientBlocks) / sizeof(kClientBlocks[0]);

/// 追加的枚举取值（枚举名 / 取值）
inline constexpr pluginxx::ui::ClientEnumValue kClientEnums[] = {
    {"color", "tool"},
    {"color", "thinking"},
    {"color", "user"},
    {"color", "assistant"},
    {"color", "system"},
};
inline constexpr std::size_t kClientEnumCount =
    sizeof(kClientEnums) / sizeof(kClientEnums[0]);

/// 安装这份定义
///
/// 解析、回写、适配、纯文本都按这张表来；插件进程里用 kit 拼界面时也会走
/// `parseBlock`，所以要在用到之前装好（下面自动装一次）。
inline void installClientBlocks() {
    pluginxx::ui::ClientDefinition definition;
    definition.host.assign(kClientNamespace);
    definition.blocks.assign(kClientBlocks, kClientBlocks + kClientBlockCount);
    for (const pluginxx::ui::ClientEnumValue& entry : kClientEnums) {
        definition.enums[std::string(entry.enumName)].emplace_back(entry.value);
    }
    pluginxx::ui::installClientDefinition(std::move(definition));
}

namespace detail {

/// 包含本头文件即安装（inline 变量：整个程序里只构造一次）
struct ClientBlocksInstaller {
    ClientBlocksInstaller() {
        installClientBlocks();
    }
};
inline const ClientBlocksInstaller kClientBlocksInstaller;

} // namespace detail

} // namespace blocks
} // namespace ui
} // namespace agentxx
