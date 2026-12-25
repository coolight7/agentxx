#pragma once

#include "agentxx-client/config_loader.h"
#include "utilxx_base/json.h"
#include "yaml-cpp/yaml.h"
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace client {

/// config_loader 的 YAML / .env 底层辅助 (文件读取、${VAR} 内置变量、YAML 转 JSON、
/// 只读节点访问); 只给 config_loader*.cpp 使用
namespace cfg_detail {

// ---------------------------------------------------------------------------
// .env / yaml 文件读取
// ---------------------------------------------------------------------------


/// 打开文本文件输入流 (经 utf8ToPath: Windows 下非 ASCII 路径安全; 文本模式,
/// 与 yaml-cpp LoadFile / 原 std::ifstream 行为一致)
std::ifstream openFileForRead(std::string_view path);

/// 加载 yaml 文件为根节点 (与 YAML::LoadFile 等价, 但打开文件走 utf8ToPath,
/// 兼容 Windows 非 ASCII 路径)
/// - 文件无法打开时抛出 std::runtime_error; 内容非法时抛出 yaml-cpp 解析异常
YAML::Node loadYamlFile(std::string_view path);

bool parseEnvLine(std::string& line, std::string& key, std::string& value);

/// 解析程序内置环境变量; 非内置变量返回 nullopt
/// - AGENTXX_WORK_DIR: 程序启动后的工作目录
///   (main 入口注入; 未注入时惰性回退 current_path())
/// - AGENTXX_EXEC_DIR: 可执行程序所在目录
///   (仅 main 入口注入; 未注入时无法惰性推导, 返回 nullopt 保留 ${VAR} 原样)
std::optional<std::string> resolveBuiltinEnvVar(std::string_view varName);

/// 解析数字标量: 要求**完整读取**文本
///
/// `std::from_chars` 对 "0.7" / "16abc" 这类文本会成功读取前缀 (整数分支得到 0 /
/// 16) 并返回空 `ec`, 只判 `ec` 会把小数截断成整数、把带后缀的值当合法值
/// (例如 `extra_api_config: {temperature: 0.7}` 会被写成 0)。这里同时要求
/// 读到字符串末尾, 不满足即视为非法 (调用方改用默认值并告警)。
template<typename T>
inline bool parseFullNumber(std::string_view text, T& out) {
    const auto result = utilxx_base::parseNumberFromString(text, out);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}
// ---------------------------------------------------------------------------
// YAML → JSON
// ---------------------------------------------------------------------------

/// YAML → JSON 并递归展开 ${VAR}
/// - 标量先经 resolveEnvVars 展开再判断类型 (true/false/数字/字符串)
/// - 与 yamlToJson 语义一致, 仅多了 env 展开步骤
/// - 整份配置只在 parseYamlConfigNode 里调用一次, 各段解析共用结果;
///   再调一次会重新展开每个标量, 缺失变量的警告会跟着重复
utilxx_base::Json yamlToJsonResolveEnv(
    const YAML::Node&                         node,
    const std::map<std::string, std::string>& dotEnvVars,
    const std::map<std::string, std::string>& overrideEnvVars
);

utilxx_base::Json yamlToJson(const YAML::Node& node);

// ---------------------------------------------------------------------------
// 配置节点访问辅助与段结构常量
// ---------------------------------------------------------------------------

// 只读访问一律经下方辅助函数: yaml-cpp 的非 const `operator[]` 会在键不存在时
// 就地插入空节点 (污染后续遍历), const 访问则返回未定义节点, 因此这里统一
// 使用 "取子节点失败返回未定义节点" 的只读语义。

/// 节点是否存在 (已定义且非 null; 默认构造的空节点同样视为不存在)
bool isNodePresent(const YAML::Node& node);

/// 读取映射子节点 (只读访问: 键不存在/非映射时返回未定义节点, 不修改传入节点)
/// - 必须先判 isNodePresent: 对未定义节点调用 IsMap()/Type() 会抛 InvalidNode
YAML::Node mapChild(const YAML::Node& node, std::string_view key);

/// 取标量文本 (未定义/非标量返回空串)
std::string nodeScalarText(const YAML::Node& node);

/// 节点指纹 (列表去重用: 标量取文本, 其他取序列化文本; 未定义节点为空指纹)
std::string nodeFingerprint(const YAML::Node& node);

/// 列表段 (`list:`) 与策略块 (`overwrite:`) 的键名
inline constexpr std::string_view kSectionItemsKey     = "list";      ///< 段内条目
inline constexpr std::string_view kSectionOverwriteKey = "overwrite"; ///< 段内合并策略
inline constexpr std::string_view kSectionModeKey      = "mode";      ///< 策略: merge/replace
inline constexpr std::string_view kSectionRemoveKey    = "remove";    ///< 策略: 剔除条目
inline constexpr std::string_view kSectionUseKey       = "use"; ///< model 段: 用途模型名

} // namespace cfg_detail
} // namespace client
} // namespace agentxx
