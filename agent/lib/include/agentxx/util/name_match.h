#pragma once

#include "utilxx_base/string_util.h"
#include <map>
#include <string>
#include <string_view>

namespace agentxx {
namespace util {

/// 两个名字是否相等, 只比较 ASCII 字母的大小写
/// - 工具名与参数名都是 ASCII 标识符, 不做 Unicode 折叠 (非 ASCII 字节逐字节比较)
/// - 相关: 忽略大小写与下划线的参数名比较见 [agentxx::util::autoFixToolArgsTypes]
///
/// - `args`:
///     - [left] 一侧名字
///     - [right] 另一侧名字
///
/// - `return` 忽略大小写后是否相等
inline bool isSameNameIgnoreCase(std::string_view left, std::string_view right) {
    return utilxx_base::isIgnoreCaseEqual(left, right);
}

/// 在 `名字 -> 值` 表里按名字找条目: 先精确匹配, 未命中时再忽略大小写找唯一一个
/// - 只有唯一命中才算找到: 表里同时有 `Read` 与 `read` 时, 大小写写错的查询返回未命中
///   (随便挑一个会把调用跑到另一个工具上, 不如让调用方报"工具不存在")
/// - 返回迭代器而不是值: 调用方既要值, 也要登记时的规范名 (日志、结果消息、白名单判断)
/// - 表需用 `std::less<>` 透明比较器, 才能直接传 `string_view` 而不构造临时 string
///
/// - `args`:
///     - [table] 以名字为键的表 (`builtinToolIndex` / `ToolRegistry` 的表都是这个形状)
///     - [name] 要查找的名字
///
/// - `return` 命中的迭代器; 未命中或命中多个返回 `table.end()`
template<typename T>
typename std::map<std::string, T, std::less<>>::const_iterator
    findByNameIgnoreCase(const std::map<std::string, T, std::less<>>& table, std::string_view name) {
    if (name.empty()) {
        return table.end();
    }
    if (auto it = table.find(name); it != table.end()) {
        return it;
    }
    auto hit = table.end();
    for (auto it = table.begin(); it != table.end(); ++it) {
        if (!utilxx_base::isIgnoreCaseEqual(it->first, name)) {
            continue;
        }
        if (hit != table.end()) {
            // 多个名字只有大小写不同: 不猜, 当作未命中
            return table.end();
        }
        hit = it;
    }
    return hit;
}

} // namespace util
} // namespace agentxx
