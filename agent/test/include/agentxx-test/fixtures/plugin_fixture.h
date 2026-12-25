#pragma once

/// 测试共用的插件目录定位
///
/// 优先在测试程序同目录的 `plugins/<name>` 查找, 其次当前工作目录的 `plugins/<name>`。
/// 目录必须含动态库 (`.so` / `.dll` / `.dylib`), 或含 `plugin.js` 与 `plugin.yaml`
/// (纯脚本插件); 只有 `plugin.yaml` 的源码目录不算, 避免 cwd 在仓库根时误命中。
/// 找不到返回空串, 由调用方断言或跳过。

#include <string>
#include <string_view>

namespace agentxx {
namespace test {

/// 查找已构建插件目录; allowManifestOnly 为 true 时只有 plugin.yaml 的目录也算
/// (内置合并模式的测试插件)
std::string findPluginDir(std::string_view pluginName, bool allowManifestOnly = false);

} // namespace test
} // namespace agentxx
