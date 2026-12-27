/// 配置键名与配置项读取 (yaml 配置与 FFI 的 config_json / model_json 共用)
///
/// 同一批配置项在两种格式里各有一套写法:
/// - yaml: 下划线键名 + 段结构 (`permission.mode` / `skill.list` / `plugin.list[]` ...)
/// - FFI:  驼峰别名 + 扁平结构 (`permissionMode` / `skills` / `plugins[]` ...)
/// 这里把"哪个键对应哪个字段、什么类型、非法值怎么处理"写成一份, 两种格式只保留
/// 各自读值的差异 (yaml 先把节点转成 JSON 值并展开 ${VAR}, FFI 直接用 JSON 值)。
///
/// 约定:
/// - 键名表里 `yaml` 是规范名, `json` 是 FFI 的别名; JSON 侧找不到驼峰别名时
///   也接受 yaml 名字 (旧调用方写 `image_input` 也能读到)
/// - 各读取函数只覆盖文档里出现的键, 没出现的字段保持调用方给的值 (默认值在结构体里)
/// - 非法值记警告并当没写 (保留现有值), 不抛异常
#pragma once

#include "agentxx/agent/config.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// 配置键名的两种写法
enum class ConfigKeyStyle {
    Yaml, ///< yaml 配置: 下划线键名 + 段结构 (点分路径按段下钻)
    Json, ///< FFI 的 config_json / model_json: 驼峰别名 + 扁平键
};

/// 布尔取值的宽松程度
enum class ConfigBoolRule {
    Strict,  ///< 只认 true / false (不区分大小写)
    Lenient, ///< 另认 1 / 0, yes / no, on / off (yaml 顶层开关的旧取值)
};

/// 一个配置键在两种格式里的名字 (空 = 该格式没有这个键)
struct ConfigKeyName {
    std::string_view yaml;
    std::string_view json;
};

/// 共用键名表
/// - 顶层与段的键用点分路径写 yaml 位置 (`permission.mode`), json 列是 FFI 的扁平键名
/// - 条目里的键 (模型 / 插件 / mcp) 两边都是条目的直接子键, 只差名字写法
namespace config_keys {

// ---- 顶层与段 ----
inline constexpr ConfigKeyName kDataDir{"data_dir", "dataDir"};
inline constexpr ConfigKeyName kWorkDir{"work_dir", "workDir"};
inline constexpr ConfigKeyName kLanguage{"language", "language"};
inline constexpr ConfigKeyName kDevMode{"dev_mode", "devMode"};
inline constexpr ConfigKeyName kPermissionMode{"permission.mode", "permissionMode"};
inline constexpr ConfigKeyName kPermissionAllowPaths{
    "permission.whitelist.list",
    "permissionAllowPaths"
};
inline constexpr ConfigKeyName kPermissionDenyPaths{
    "permission.blacklist.list",
    "permissionDenyPaths"
};
inline constexpr ConfigKeyName kSkillDirs{"skill.list", "skills"};
inline constexpr ConfigKeyName kMemoryFiles{"memory.list", "memoryFiles"};
inline constexpr ConfigKeyName kPluginList{"plugin.list", "plugins"};
inline constexpr ConfigKeyName kMcpList{"mcp.list", "mcpServers"};

// ---- yaml 专有键 (FFI 的 config_json 没有对应项; json 列留空) ----
inline constexpr ConfigKeyName kSubagentEnable{"subagent.enable", ""};
inline constexpr ConfigKeyName kWorktreeEnable{"worktree.enable", ""};
inline constexpr ConfigKeyName kServerHost{"server.host", ""};
inline constexpr ConfigKeyName kServerAgentPublic{"server.agentServer.public", ""};
inline constexpr ConfigKeyName kServerAgentPassword{"server.agentServer.password", ""};
inline constexpr ConfigKeyName kEventWaitTimeoutMs{"event.wait_timeout_ms", ""};
inline constexpr ConfigKeyName kEventAllowHeadlessTurn{"event.allow_headless_turn", ""};
inline constexpr ConfigKeyName kEventDelivery{"event.delivery", ""};
inline constexpr ConfigKeyName kVerifyCheckLevel{"verify.check_level", ""};
inline constexpr ConfigKeyName kVerifyOnFail{"verify.on_fail", ""};
inline constexpr ConfigKeyName kSessionViewWindowMessages{"session.view_window_messages", ""};
inline constexpr ConfigKeyName kAsyncWorkEnable{"async_work.enable", ""};
inline constexpr ConfigKeyName kAsyncWorkMaxConcurrent{"async_work.max_concurrent", ""};
inline constexpr ConfigKeyName kAsyncWorkInterruptPolicy{"async_work.interrupt_policy", ""};
inline constexpr ConfigKeyName kAsyncWorkSessionStore{"async_work.session_store", ""};
inline constexpr ConfigKeyName kPluginThreadPoolWorkers{"plugin.thread_pool_workers", ""};
inline constexpr ConfigKeyName kModelUseDefault{"model.use.default", ""};
inline constexpr ConfigKeyName kModelUseSubagent{"model.use.subagent", ""};
inline constexpr ConfigKeyName kModelUseAcp{"model.use.acp", ""};
inline constexpr ConfigKeyName kModelUseTrain{"model.use.train", ""};
inline constexpr ConfigKeyName kModelUseTrainScorer{"model.use.train_scorer", ""};
inline constexpr ConfigKeyName kModelUseTrainOptimizer{"model.use.train_optimizer", ""};

// ---- 插件条目 ----
inline constexpr ConfigKeyName kPluginPath{"path", "path"};
inline constexpr ConfigKeyName kPluginName{"name", "name"};
inline constexpr ConfigKeyName kPluginEnabled{"enabled", "enabled"};
inline constexpr ConfigKeyName kPluginSides{"sides", "sides"};
inline constexpr ConfigKeyName kPluginArgs{"args", "args"};
inline constexpr ConfigKeyName kPluginConfig{"config", "config"};

// ---- MCP 条目 ----
inline constexpr ConfigKeyName kMcpNamespace{"namespace", "namespace"};
inline constexpr ConfigKeyName kMcpUrl{"url", "url"};
inline constexpr ConfigKeyName kMcpCommand{"command", "command"};
inline constexpr ConfigKeyName kMcpArgs{"args", "args"};
inline constexpr ConfigKeyName kMcpHeaders{"headers", "headers"};
inline constexpr ConfigKeyName kMcpTimeout{"timeout", "timeoutSec"};

// ---- 模型条目 ----
inline constexpr ConfigKeyName kModelName{"name", "name"};
inline constexpr ConfigKeyName kModelType{"type", "type"};
inline constexpr ConfigKeyName kModelBaseUrl{"base_url", "baseUrl"};
inline constexpr ConfigKeyName kModelApiKey{"api_key", "apiKey"};
inline constexpr ConfigKeyName kModelModelName{"model_name", "modelName"};
inline constexpr ConfigKeyName kModelApiPath{"api_path", "apiPath"};
inline constexpr ConfigKeyName kModelAnthropicVersion{"", "anthropicVersion"};
inline constexpr ConfigKeyName kModelSendThinking{"send_thinking", "sendThinking"};
inline constexpr ConfigKeyName kModelRequestReasoningSummary{
    "request_reasoning_summary",
    "requestReasoningSummary"
};
inline constexpr ConfigKeyName kModelCacheControl{"cache_control", "cacheControl"};
inline constexpr ConfigKeyName kModelConnectTimeout{"connect_timeout", "connectTimeoutSeconds"};
inline constexpr ConfigKeyName kModelReadChunkTimeout{
    "read_chunk_timeout",
    "readChunkTimeoutSeconds"
};
inline constexpr ConfigKeyName kModelOutputIdleTimeout{
    "output_idle_timeout",
    "outputIdleTimeoutSeconds"
};
inline constexpr ConfigKeyName kModelSslVerify{"ssl_verify", "sslVerify"};
inline constexpr ConfigKeyName kModelMaxConcurrentConnections{
    "max_concurrent_connections",
    "maxConcurrentConnections"
};
inline constexpr ConfigKeyName kModelContextMaxToken{
    "model_context_max_token",
    "modelContextMaxToken"
};
inline constexpr ConfigKeyName kModelImageInput{"image_input", "imageInput"};
inline constexpr ConfigKeyName kModelAudioInput{"audio_input", "audioInput"};
inline constexpr ConfigKeyName kModelVideoInput{"video_input", "videoInput"};
inline constexpr ConfigKeyName kModelExtraHeaders{"extra_headers", "extraHeaders"};
inline constexpr ConfigKeyName kModelExtraConfig{"extra_api_config", "extraConfig"};

} // namespace config_keys

/// 按键名取配置值; 键不存在或值为 null 返回 nullptr
/// - Yaml: 按点分路径逐层下钻 (每段都必须是对象)
/// - Json: 先查驼峰别名 (单键), 找不到再按 yaml 的点分路径试一次
const utilxx_base::Json* findConfigValue(
    const utilxx_base::Json& doc,
    const ConfigKeyName&     key,
    ConfigKeyStyle           style
);

/// 读字符串: 字符串原样, 数字/布尔转成文本; 键不存在或不是标量返回 nullopt
std::optional<std::string>
    configString(const utilxx_base::Json& doc, const ConfigKeyName& key, ConfigKeyStyle style);

/// 读布尔: 按 rule 解析; 键不存在或认不出返回 nullopt
/// - `what`: 记警告时用的键名 (空 = 认不出时不记警告)
std::optional<bool> configBool(
    const utilxx_base::Json& doc,
    const ConfigKeyName&     key,
    ConfigKeyStyle           style,
    ConfigBoolRule           rule = ConfigBoolRule::Strict,
    std::string_view         what = {}
);

/// 读整数: 整数原样, 数字文本完整解析; 小数 / 其它值 / 小于 minValue 记警告并返回 nullopt
std::optional<int64_t> configInt(
    const utilxx_base::Json& doc,
    const ConfigKeyName&     key,
    ConfigKeyStyle           style,
    std::string_view         what,
    int64_t                  minValue = INT64_MIN
);

/// 读字符串列表: 非数组返回空; 元素是标量的取文本, 对象 / 数组元素跳过
std::vector<std::string>
    configStringList(const utilxx_base::Json& doc, const ConfigKeyName& key, ConfigKeyStyle style);

/// 读字符串映射 (请求头一类): 非对象返回空; 值不是标量的条目跳过
std::map<std::string, std::string>
    configStringMap(const utilxx_base::Json& doc, const ConfigKeyName& key, ConfigKeyStyle style);

/// 权限模式文本 → 枚举 (ask / all_ask / pass / deny, 不区分大小写); 认不出返回 nullopt
std::optional<PermissionMode> permissionModeFromText(std::string_view text);

/// 顶层共用标量 (data_dir / work_dir / language / dev_mode)
struct AgentBasicKeys {
    std::optional<std::string> dataDir;
    std::optional<std::string> workDir;
    std::optional<std::string> language; ///< 键出现就带值 (可能是空串)
    std::optional<bool>        devMode;
};

AgentBasicKeys readAgentBasicKeys(const utilxx_base::Json& doc, ConfigKeyStyle style);

/// 权限段: mode / whitelist / blacklist
struct AgentPermissionKeys {
    std::optional<PermissionMode> mode;
    std::vector<std::string>      allowPaths;
    std::vector<std::string>      denyPaths;
};

AgentPermissionKeys readAgentPermissionKeys(const utilxx_base::Json& doc, ConfigKeyStyle style);

/// 技能目录与上下文文件列表
struct AgentPathKeys {
    std::vector<std::string> skillDirs;
    std::vector<std::string> memoryFiles;
};

AgentPathKeys readAgentPathKeys(const utilxx_base::Json& doc, ConfigKeyStyle style);

/// 读一个插件条目; 返回 false = 缺 path (也没有 name 简写), 被跳过 (已记警告)
bool readPluginEntry(PluginConfig& pc, const utilxx_base::Json& entry, ConfigKeyStyle style);

/// 插件列表 (yaml `plugin.list` / FFI `plugins`; 格式里没有这个键时返回空列表)
std::vector<PluginConfig> readAgentPlugins(const utilxx_base::Json& doc, ConfigKeyStyle style);

/// 读一个 MCP 条目的字段 (url / command / args / headers / timeout)
/// - `ns`: 命名空间, 只用于日志
/// - url 非空时不再读 command / args (http 传输优先, 与 yaml 解释一致)
void readMcpEntry(
    McpServerConfig&         mc,
    const utilxx_base::Json& entry,
    ConfigKeyStyle           style,
    std::string_view         ns
);

/// MCP 服务器表
/// - yaml: `mcp.list` 是列表, 命名空间取条目的 `namespace` 字段
/// - FFI: `mcpServers` 是对象, 键就是命名空间
std::map<std::string, McpServerConfig>
    readAgentMcpServers(const utilxx_base::Json& doc, ConfigKeyStyle style);

/// 读一个模型条目的字段 (yaml `model.list[]` 条目 / FFI 的 model_json 对象)
/// - 没出现的键不改 `mc` 里原有的值 (调用方可以先填上自己的默认值)
void readModelEntry(ModelConfig& mc, const utilxx_base::Json& entry, ConfigKeyStyle style);

} // namespace agent
} // namespace agentxx
