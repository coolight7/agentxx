#pragma once

/// 内置插件清单 (跨 TU 导出声明)
///
/// 只有"查询内置插件表"这一项能力: 需要它的地方 (包括客户端) 只包含本头，
/// 不必拉进整个 plugin_manager.h 的加载器与挂载实现。
/// - 表由 agent/plugins/builtin_plugins.cpp.in 在编译时收集, 实现函数一起生成
/// - `PluginxxBuiltinInfo` / `PluginxxBuiltinManifest` 的字段见 pluginxx/api/abi.h
#include "pluginxx/api/abi.h"
#include <cstdint>

namespace agentxx {
namespace plugin {

/// 内置插件表 (count 返回条目数; 没有内置插件时返回空数组也算一张表)
const PluginxxBuiltinInfo*     get_builtin_plugins(uint64_t* count);
const PluginxxBuiltinManifest* get_builtin_manifests(uint64_t* count);

} // namespace plugin
} // namespace agentxx
