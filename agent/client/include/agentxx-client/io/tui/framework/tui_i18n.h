#pragma once

#include "fmt/format.h"
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx::client {

/// 界面翻译表条目 (key, 英文列, 简体中文列)
struct TuiI18nEntry {
    std::string_view key;
    std::string_view en;
    std::string_view zh;
};

/// 完整翻译表 (按声明顺序; 测试据此核对 key 唯一、译文非空、占位符一致)
std::span<const TuiI18nEntry> tuiI18nEntries() noexcept;

/// 查词与界面翻译表
///
/// 语言取值定义在 tui_settings.h 的 TuiLanguage (Auto=0 自动 / ZhCn=1 简体中文 /
/// EnUs=2 English), 持久化键 `tui.lang` (global.db), 默认自动选择系统语言。
/// 翻译表与查词实现都在 tui_i18n.cpp。
///
/// 设计约定:
/// - 每条目 = { key, en, zh }: en 列等于原英文界面文本, zh 列是简体中文;
///   键缺失时回退英文列, 仍缺失时返回 key 本身 (便于尽早发现漏配)
/// - 条目文本不带首尾空格: 缩进与相邻文字之间的分隔空格由使用处按版式添加
/// - 消息角色标记 ([Think]/[Tool]/[System]/[Tip]/[Permission]/[Interrupt] 等)
///   随语言切换; 日志前缀与协议字段标签 (role/args:/result:/tool_calls: 等)
///   属技术字段, 保持原样不翻译
/// - 插件提供文本保持原样不翻译
/// - 查询只读当前语言设置并查表, 无锁, 任意线程可调用

/// 查询当前语言下的文本 (返回静态存储的 string_view, 不拷贝; 缺键返回 key 本身)
std::string_view tr(std::string_view key) noexcept;

/// 带格式参数的查询 (占位符 {} 同 fmt 语义, 如 trf("x", count))
template<typename... Args>
std::string trf(std::string_view key, Args&&... args) {
    if (key.empty()) {
        return "";
    }
    return fmt::format(fmt::runtime(tr(key)), std::forward<Args>(args)...);
}

} // namespace agentxx::client
