#pragma once

#include "neograph/api.h"
#include "neograph/types.h"
#include "prompt.h"
#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"
#include <chrono>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace agentxx {
namespace middleware {
class MiddlewareContext;
} // namespace middleware

namespace agent {

/// 规范化语言代码 (不支持 auto, 空串或 "auto" 默认回退 "en")
inline std::string normalizeLanguage(std::string_view lang) noexcept {
    auto s = utilxx_base::toLower(lang);
    if (lang.empty() || s == "auto") {
        return "en";
    }
    return s;
}

/// 权限询问处理模式 (yaml `permission.mode` 指定; 默认 Ask)
///
/// 服务端 CodeAgent 按模式注册文件系统读写默认规则 (见
/// [code_agent.cpp](/agent/lib/src/agent/code_agent.cpp) initMiddleware),
/// 白名单/黑名单路径始终优先于模式默认规则;
/// 客户端 (TUI/CLI) 仅对仍到达的权限 INTERRUPT 询问作回退处理。
///
/// - Ask:    当前工作目录内允许读写, 其他路径询问用户
/// - AllAsk: 所有路径读写均询问用户
/// - Pass:   全部放行, 不询问
/// - Deny:   全部拒绝, 不询问
enum class PermissionMode : int {
    Ask    = 0,
    AllAsk = 1,
    Pass   = 2,
    Deny   = 3,
};

/// 模型连接配置 (端点、密钥、协议与连接超时)
/// - 用于主模型和 subagent 模型的统一描述
/// - 同时作为 OpenAIProvider / AnthropicProvider 的连接配置
struct ModelConnectionConfig {
    /// 模型标识名称（来自配置文件 key）
    std::string name;

    /// 模型类型："openai" / "openai-responses" / "anthropic"
    std::string type = "openai";

    /// API 地址，为空时使用 provider 默认官方地址
    std::string baseUrl;

    /// Api密钥，建议即使不需要验证也指定为 [EMPTY] 等任意字符串而非空字符串
    std::string apiKey = "EMPTY";

    /// 发送请求时的 model 字段值
    std::string modelName = "Agentxx";

    /// Anthropic API version（仅 Anthropic 使用）
    std::string anthropicVersion = "2023-06-01";

    /// 自定义 API 路径（如 "/v1/chat/completions"）
    /// - 为空时使用 provider 默认路径: openai 为 "/chat/completions", codex/responses 为
    /// "/responses"
    /// - 用于适配各种 OpenAI 兼容服务 (DeepSeek/Moonshot/Ollama/Azure 等) 的不同端点路径
    std::string apiPath;

    /// 额外 HTTP 请求头 (如自定义鉴权头/网关原样转发头)
    std::map<std::string, std::string> extraHeaders;

    /// LLM API 连接池: 该模型端点 (baseUrl) 的最大并发连接数 (yaml `max_concurrent_connections`)
    /// - 默认 5; 0 = 不限制 (仍复用空闲连接)
    /// - LLM 请求启用 HTTP keep-alive 连接池, 复用空闲连接并限制并发建连数,
    ///   超过上限的并发请求排队等待空闲连接 (见 HttpClient::RequestConfig)
    size_t maxConcurrentConnections = 5;

    /// 建立Http连接的超时时间 (秒)
    /// - 该时限是 DNS 解析 + TCP 连接 + TLS 握手的**总预算** (各阶段共用)
    /// - 默认 30: 需要覆盖系统自己的 SYN 超时 (Windows 为 21 秒), 否则丢一个 SYN
    ///   就会被本项目提前取消, 且解析出的其余地址一次也试不到
    /// - yaml 键 `model.list[].connect_timeout`
    int connectTimeoutSeconds = 30;

    /// 接收Api响应数据分段时，分段间隔的超时时间
    int readChunkTimeoutSeconds = 60;

    /// 当 api 为 HTTPS 连接时，是否验证 SSL 证书
    std::optional<bool> sslVerify = std::nullopt;

    bool isValid() const;

    bool isOpenaiApi() const;
    bool isOpenaiResponseApi() const;
};

/// 模型请求选项 (请求体参数与流式响应行为)
struct ModelRequestOptions {
    /// 扩展 LLM Api 请求参数，合并到请求 body
    utilxx_base::Json extraConfig;

    /// 流式响应的"无有效输出"上限 (秒, yaml `output_idle_timeout`; 0 = 关闭)
    ///
    /// 块间超时按"这次读有没有收到字节"重置, 上游/网关用保活心跳 (SSE 注释 `: ping`、
    /// Anthropic 的 `{"type":"ping"}`、空 delta 事件) 就能让它永不到期 —— 一次已经没有
    /// 产出的请求会一直挂在 llm 节点上, 既不超时也不重试。本上限只把"解析出正文/思考/
    /// 工具参数分片"算作进展, 超过它就中断本次请求并交由重试流程处理。
    int outputIdleTimeoutSeconds = 600;

    /// 是否在发送 LLM 请求时携带 thinking 内容
    bool sendThinking = false;

    /// 是否请求上游返回思考摘要 (Responses API 请求体 `include` 参数, yaml
    /// `request_reasoning_summary`)
    /// - sendThinking 开启时默认请求 `include: ["reasoning.summary_text"]` 以便回传展示
    ///   思考内容; 部分提供商 (如 opencode-muse-spark / ConsoleGo 网关) 不支持该
    ///   include 变体, 会返回 HTTP 400 (`unknown variant reasoning.summary_text`),
    ///   需设置为 false 关闭
    /// - 关闭后: 不再请求思考摘要, 也不再用消息里的思考文字重建 reasoning 输入
    ///   (模型仍可正常对话, 只是不展示思考过程)
    /// - 也可通过 extra_api_config 显式指定 `include` 数组覆盖 (优先于本开关)
    bool requestReasoningSummary = true;

    /// 是否在请求体里加 prompt 缓存断点 (yaml `cache_control`, 默认关闭)
    /// - 仅 Anthropic 协议生效 (`type: anthropic`): 在**稳定前缀**末尾加
    ///   `cache_control: {type: "ephemeral"}` 断点 (系统提示 / 工具定义 /
    ///   最后一条正文消息), 让上游把这些内容缓存下来, 后续请求命中缓存
    ///   (账单里体现为 cache read, 成本与延迟都更低)
    /// - 默认关闭的原因: 部分 Anthropic 兼容网关不认识 `cache_control` 字段,
    ///   打开后可能被拒; 确认服务端支持时再按模型打开
    /// - OpenAI 侧不需要该开关: 前缀缓存由上游自动根据稳定前缀生效
    bool cacheControl = false;
};

/// 模型能力位 (上下文上限与多模态输入)
struct ModelCapabilities {
    /// 模型支持的最大上下文 token 数
    /// - 0 表示未指定, 此时上下文压缩中间件使用其默认值
    ///   [agentxx::middleware::SummarizationMiddlewareHandle::defaultModelSupportMaxToken]
    size_t modelContextMaxToken = 0;

    /// 是否支持图像输入 (多模态)
    ///
    /// - 客户端据它决定是否展示附件入口 (三者任一为真才显示按钮);
    /// - **服务端也据它过滤附件**: 为 false 时图片不会被投给模型 (上游对不认识的内容块
    ///   通常整轮 400), 改为在用户消息正文里补一行「[附件未传给模型] …」并保留文件名/路径,
    ///   上下文里已有的 `image_urls` 也会在请求前剔掉 (见 [mediaInputEnabled])
    bool imageInput = false;
    /// 是否支持音频输入 (多模态; 服务端过滤同 [imageInput])
    bool audioInput = false;
    /// 是否支持视频输入 (多模态; 服务端过滤同 [imageInput])
    bool videoInput = false;

    /// 是否支持任何一种多模态输入
    bool hasMultimodalInput() const noexcept {
        return imageInput || audioInput || videoInput;
    }
};

/// 模型配置: 连接配置 + 请求选项 + 能力位
/// - 三组用基类组合, 字段名保持原样 (调用方与配置文件都不用改):
///   `mc.baseUrl` 来自 [ModelConnectionConfig], `mc.sendThinking` 来自
///   [ModelRequestOptions], `mc.imageInput` 来自 [ModelCapabilities]
/// - 只关心连接的一方可直接接收 [ModelConnectionConfig]
class ModelConfig : public ModelConnectionConfig,
                    public ModelRequestOptions,
                    public ModelCapabilities {
public:

    static const ModelConfig defaultModelConfig;
};

/// MCP 服务器配置 (yaml `mcp` 列表项; key 为命名空间)
struct McpServerConfig {
    /// MCP 服务器 URL (HTTP/SSE 传输; 与 [command] 二选一)
    std::string url;

    /// stdio 传输: 子进程命令 (yaml `command`; 与 [url] 二选一)
    /// - 填了它就是 stdio 传输: 由主程序启动该子进程, 经 stdin/stdout 收发 JSON-RPC
    ///   (行分隔); 此时 [headers] 不生效
    /// - 命令行按单个参数传入 ([args] 逐项传), 不需要自己加引号
    std::string command;

    /// stdio 传输: 命令参数 (yaml `args`, 字符串列表)
    std::vector<std::string> args;

    /// HTTP 请求头 (仅 http 传输时有效, 如 Authorization: "Bearer ...")
    std::map<std::string, std::string> headers;

    /// MCP 工具调用超时限制 (毫秒)
    /// - 0 表示不限制
    /// - 默认 120 秒; yaml 中按秒配置 (timeout 字段, 0=不限制)
    std::chrono::milliseconds toolTimeout{std::chrono::seconds{120}};

    /// 是否走 stdio 传输 (command 非空且 url 为空)
    bool isStdio() const {
        return !command.empty() && url.empty();
    }
};

/// 插件运行端集合 (配置 `plugin.list[].sides`、FFI / 创建配置的 `sides`)
///
/// 写成一个列表 (取值 `agent` / `client`, 不区分大小写), 只挂列出的那一端;
/// 不写 = 未声明, 两端都允许 (挂载所有端)。
///
/// 生效的端 = 当前主程序支持的端 ∩ 插件清单声明的端 ∩ 这里声明的端:
/// - 当前主程序支持的端: agent 插件管理器只管 agent 端, client 插件管理器只管 client 端;
/// - 插件支持的端: 看 `plugin.yaml` 的 `sides` (清单不写时按导出的入口符号判断);
/// - 配置声明的端: 本类型。两个允许位默认都是 true, 只有排除某一端才会缩小范围。
struct PluginSides {
    bool agent  = true; ///< 允许在 agent 侧挂载
    bool client = true; ///< 允许在 client 侧挂载

    /// 两端都允许 (未声明时的取值)
    bool all() const {
        return agent && client;
    }

    /// 只允许 agent 端
    bool agentOnly() const {
        return agent && !client;
    }

    /// 只允许 client 端
    bool clientOnly() const {
        return client && !agent;
    }
};

/// 解释配置的 `sides` 列表 (取值 `agent` / `client`, 不区分大小写)
///
/// - 列出的端置位; 认不出的取值收集到 `unknown`, 由调用方记一条警告;
/// - 一项都没认出来 (或列表为空): 两端都允许 (按未声明处理)
///
/// - `names`: 配置里写的取值列表
/// - `unknown`: 可空; 不为空时清空后填入认不出的取值
inline PluginSides
    parsePluginSides(const std::vector<std::string>& names, std::vector<std::string>* unknown = nullptr) {
    if (unknown != nullptr) {
        unknown->clear();
    }
    PluginSides out;
    bool        agent  = false;
    bool        client = false;
    for (const auto& raw : names) {
        if (utilxx_base::isIgnoreCaseEqual(raw, "agent")) {
            agent = true;
        } else if (utilxx_base::isIgnoreCaseEqual(raw, "client")) {
            client = true;
        } else if (unknown != nullptr) {
            unknown->push_back(raw);
        }
    }
    // 一项都没认出: 未声明 (两端都允许), 不缩小范围
    if (agent || client) {
        out.agent  = agent;
        out.client = client;
    }
    return out;
}

/// 插件挂载策略 (每个 agent 一份; yaml `plugin.mount`)
/// - all: 把主程序已加载的插件全部挂到本 agent (默认, 与旧行为一致)
/// - none: 不挂任何插件 (子代理 / 插件自己创建的根默认用这个)
/// - listed: 只挂 `pluginMountList` 里列出的那些 (按插件名)
enum class PluginMountPolicy : uint8_t {
    All = 0,
    None,
    Listed,
};

/// 插件配置 (yaml `plugins` 列表项)
struct PluginConfig {
    /// 插件动态库路径 或 插件目录 (目录含 plugin.yaml 时按清单解析)
    /// - 必填: 所有插件统一经 path 外置指定, 不再区分内置/外置插件
    ///   (相对路径按程序工作目录解析为绝对路径)
    ///   特殊前缀 `builtin://<name>` 表示内置编译插件 (无需外部文件,
    ///   直接经内置注册表加载; 如 `builtin://agentxx_filesystem`)
    std::string path;

    /// 是否启用 (默认 true)
    bool enabled = true;

    /// 插件运行端集合 (默认两端都允许 = 未声明; 见 [PluginSides])
    PluginSides sides;

    /// 插件参数 (yaml `args`; 主程序原样保存并整体传递给插件,
    /// 不解析具体字段 —— 参数语义由插件自行定义)
    utilxx_base::Json args;

    /// 插件配置文件所在目录或文件路径 (yaml `config`)
    /// - 可指向文件或目录; 支持 `~` 与 ${VAR} 展开, 相对路径按工作目录解析
    /// - 主程序规范化为绝对路径后保存并原样转给插件 (经
    ///   `agentxx.agent.config` / `agentxx.client.self` 的
    ///   `get_plugin_config_path` 查询)
    /// - 为空表示未指定 (插件使用默认配置加载逻辑)
    std::string configPath;
};

/// 子代理一次性运行的瞬时覆写 (不来自配置、不写盘)
///
/// 由 AgentHost 派生任务或同上下文运行时填入; 与可序列化设置分开存放,
/// 配置加载、校验与写回只读 [AgentSettings]
struct SubagentOverrides {
    /// 保留调用方给的首条 system 消息 (不按本 agent 的提示词重建)
    /// - 用于"复用父会话可缓存前缀"的场合 (上下文压缩): 子代理按自己的配置重建
    ///   system 时缺少运行时段落 (记忆文件/技能清单), 请求前缀在 system 内部就不一致,
    ///   后面整段对话都命中不了缓存
    bool keepProvidedSystemMessage = false;

    /// 继承父会话上一次请求的工具定义 (只用于保持请求前缀一致)
    /// - 子代理自身可能没有工具 (压缩子代理 tools=[]), 但请求里必须带上与父会话
    ///   完全相同的工具定义, provider 的前缀缓存才会命中
    /// - 保持为空表示"用本 agent 自己的工具定义"; 捕获不到 (如进程刚启动、没有历史
    ///   请求) 时也保持为空, 此时不承诺命中
    std::shared_ptr<const std::vector<neograph::ChatTool>> requestToolsOverride = nullptr;

    /// 本次运行不执行任何工具
    /// - 工具定义仍在请求里 (前缀一致), 但不会调用任何工具
    /// - 模型若仍返回 tool_calls, 先写回一条"本次不可调用工具"的工具结果并继续一轮,
    ///   让它改用正文回答; 不设次数上限, 每次都如实回"不可调用", 由模型自己停止调用
    /// - 注意: 不再额外发送 `tool_choice` (各网关兼容性差, 且会改变请求体导致
    ///   前缀缓存不命中); 需要时用模型配置的 `extra_api_config` 显式指定
    bool toolExecutionDisabled = false;

    /// 子代理继承的父会话 worktree 路径 (提示词展示与权限规则注册依据)
    /// - 实际路径解析基准经 workDir 预置为同一值, 使子代理全部工具链自动落入 worktree
    std::string inheritedWorktreePath;

    /// 挂载时剔除的插件名 (运行时注入, 不是 yaml 配置项)
    /// - 在 `All` 与 `Listed` 两种策略下都生效 (剔除后名单为空时退化成 `None`)
    /// - 目前只有后台任务提交快照用它: 插件提交任务时要保证自己不会再被挂到任务
    ///   的 agent 上 (例如 chatbot 的后台任务不该拿到 `chatbot_*` 工具)
    std::vector<std::string> pluginMountExclude{};
};

/// 可序列化的 agent 设置 (yaml / FFI 配置 JSON 的字段集合)
///
/// 配置加载 (config_loader / FFI buildConfigs)、校验 (validateAgentConfig) 与
/// 写回都只面对这部分; 每次运行才有的临时覆写在 [SubagentOverrides] (见 [AgentConfig])
class AgentSettings {
public:

    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节

    /// subagent 模型配置
    /// - 未指定时默认使用主模型 [model]
    std::optional<ModelConfig> subagentModel;

    /// 主模型配置
    ModelConfig model;

    agentxx::agent::AgentPrompt prompt;

    std::string agentName     = "Agentxx";
    std::string agentNameView = "Agentxx";

    /// 会话使用的语言 (yaml `language`, 默认 "en", 不支持 auto)
    /// - 解析优先级: YAML 显式配置 > 客户端 hello 携带的界面语言 > 默认 "en"
    ///   (见 [languageExplicit] 与 HostEndpoint::handleHello)
    std::string language = "en";

    /// `language` 是否由配置显式指定 (yaml / FFI 配置 JSON)
    /// - true 时不再被客户端连接时的界面语言覆盖: 会话语言属于可分发配置,
    ///   客户端界面语言只在本机偏好未配置时回退 (见 docs/zh-cn/design/configuration.md)
    bool languageExplicit = false;

    /// 开发者模式 (yaml `dev_mode` / FFI 配置 JSON `devMode` / 命令行 `--dev`)
    /// - 开启时才收集各种"记录数据": 功能埋点调用统计、通知派发记录、
    ///   功能埋点成功调用的一行 info 日志
    /// - **只控制记录数据的收集, 不改变任何行为**; 启动时镜像到进程级只读标记
    ///   [AgentConfigStatic::devMode] 后冻结 (运行期改配置不生效)
    /// - 关闭时清单里没有 `stat` 段, 热路径只多一次只读布尔判断
    bool devMode = false;

    /// 当前选中的模型显示名称
    /// - 应为 [availableModels] 的 key; 为空时使用 [model]
    std::string currentModelName;

    /// 统一数据根目录 (全局设置/会话/codegraph 索引等数据的存放根)
    /// - 为空表示不持久化: 全局设置/会话/codegraph 等数据仅存内存,
    ///   不写入磁盘 (BaseAgent 初始化时输出警告); 此时会话持久化与
    ///   codegraph 索引自动禁用 (除非显式指定了 sessionStoreDirectory)
    /// - 非空时数据子路径:
    ///   - {dataDir}/sqlite/global.db                     全局设置 (TUI 设置等)
    ///   - {dataDir}/sqlite/sessions/{sessionId}/          会话数据
    ///   - {dataDir}/sqlite/codegraph/<折叠路径>/index.db CodeGraph 索引
    /// - 相对路径按程序工作目录解析为绝对路径 (由 client 启动时解析)
    std::string dataDir;

    /// 会话工作目录 (yaml `work_dir`; FFI config_json "workDir")
    /// - 为空 (默认) 时回退进程当前工作目录, 完全保持旧行为 (见 resolvedWorkDir)
    /// - 非空时应为绝对路径 (client/FFI 加载侧负责把相对路径按进程 cwd 解析),
    ///   作为本 agent 的逻辑工作目录, 摆脱对进程全局 cwd 的隐式依赖:
    ///   - permission Ask 模式默认放行规则 (code_agent initMiddleware)
    ///   - filesystem 工具与权限校验的相对路径解析基准 (toCurrentSystemAbsolutePath)
    ///   - 命令执行子进程的初始工作目录 (execute_command 工具)
    ///   - 插件主程序信息 get_config 的 projectRoot (如 codegraph 默认索引根)
    /// - 用途: 单进程多 agent 实例 (App 嵌入 libagentxx / FFI 多句柄) 各自绑定
    ///   独立项目目录; 也使 server 部署不再要求以项目目录作为启动目录
    std::string workDir;

    /// 会话持久化根目录 (enableSessionStore 开启时生效)
    /// - 为空时使用 {dataDir}/sqlite/sessions/ (要求 dataDir 非空;
    ///   dataDir 为空且 root 未指定时, 会话持久化自动禁用, 不写入磁盘)
    /// - 数据目录结构: {root}/{sessionId}/session.db (单库, 含 store 表)
    std::string sessionStoreDirectory;

    /// 获取 subagent 实际使用的模型配置
    /// - 如果指定了 subagentModel 则返回它，否则返回主模型
    const ModelConfig& getSubagentModel() const;

    /// 配置决定的默认模型条目名 (即 [availableModels] 里的 key)
    /// - 规则: [currentModelName] (yaml `model.use.default`) 命中可用模型 → 用它;
    ///   否则 [model] 的上游名 model_name 恰好是某个条目名 → 用它; 否则取
    ///   字典序第一个条目 (建表按 [availableModels] 顺序注册, 第一个成为默认)
    /// - 与会话里已选模型无关, 只回答"没选过模型时应当用哪一个"
    /// - 用途: `init()` 建模型表时定默认模型; `init()` 之前查询当前模型
    ///   (客户端握手即拉 `WireGetModel`) 时按同一规则回退, 两处结果一致
    /// - 没有可用模型列表时返回主模型的上游名 (那时表里只有它)
    std::string defaultModelName() const;

    /// 工具白名单: 非空时只保留名称在列表里的工具 (空 = 不过滤, 创建全部工具)
    /// - 子代理的 "无工具 / 自定义工具 / 继承父工具" 也用它表达: 无工具用空工具定义
    ///   (`requestToolsOverride`) + 禁止工具执行, 继承父工具用父工具名清单
    /// - 列表中的名称在本 agent 里不存在时自然跳过 (不报错)
    std::vector<std::string> toolWhitelist;
    std::vector<std::string> skillDirPaths{};
    /// 上下文文件路径列表
    /// - 支持绝对路径或相对路径（相对路径按程序工作目录解析）
    /// - 文件内容会在每次模型调用时注入系统提示词
    std::vector<std::string> memoryFilePaths{};
    std::vector<std::string> ragDocsPaths{};

    /// 权限白名单: 始终放行 (ALLOW) 的路径列表 (yaml `permission.whitelist`)
    /// - 最长前缀匹配, 支持 * 通配符; 相对路径按程序工作目录解析为绝对路径
    /// - 优先级高于模式默认规则 (如 Deny 模式下白名单路径仍可访问)
    std::vector<std::string> permissionAllowPaths;

    /// 权限黑名单: 始终拒绝 (DENY) 的路径列表 (yaml `permission.blacklist`)
    /// - 最长前缀匹配, 支持 * 通配符; 相对路径按程序工作目录解析为绝对路径
    /// - 与白名单同路径时黑名单优先 (后注册覆盖)
    std::vector<std::string> permissionDenyPaths;

    /// 插件加载表 (yaml `plugin.list`; 进程内由插件管理器加载一次)
    /// - 插件参数整体存放于 PluginConfig::args (主程序不解析字段语义,
    ///   由插件自行读取, 如 codegraph 插件的 loadPaths/ignorePaths/loadCwd/useGitignore)
    /// - 主程序负责加载 (create/start 各一次); 每个 agent 只决定自己挂载哪些
    ///   (见 [pluginMountPolicy]); dataDir 未配置时依赖数据目录的插件自动跳过
    std::vector<PluginConfig> plugins{};

    /// 本 agent 的插件挂载策略 (yaml `plugin.mount.policy`; 默认 All)
    PluginMountPolicy pluginMountPolicy = PluginMountPolicy::All;

    /// 插件工作池线程数 (yaml `plugin.thread_pool_workers`; 默认 3, 0 也按 3)
    /// - **一个端只有一个池**: 插件阻塞工具、dlopen/dlclose、工具 offload、会话加载
    ///   都共用它; 两端同值 (客户端的插件管理器也读这个键)
    size_t pluginThreadPoolWorkers = 3;

    /// `pluginMountPolicy == Listed` 时要挂的插件名 (yaml `plugin.mount.list`)
    std::vector<std::string> pluginMountList{};

    /// 本 agent 对某个插件的参数覆盖 (yaml `plugin.mount[].args`; 键 = 插件名)
    /// - 与加载表里的 args 合并后交给插件的 `mount` 回调 (挂载级配置)
    utilxx_base::Json pluginMountArgs{};

    /// 同上下文子代理的共享存储: 不再经配置桥接 —— 子代理直接继承父级的
    /// `AgentContext::store` (见 `AgentHost::spawnOneTask`), 读写同一份 id 空间
    /// (旧字段 `sharedShareStoreContext` 已删除)

    /// 可用模型列表 (供运行时切换)
    /// - key: 模型显示名称, value: 模型配置
    /// - 由客户端从配置文件加载填充
    std::map<std::string, ModelConfig> availableModels;

    /// MCP 服务器配置
    /// - key: MCP 命名空间 (每个 MCP 的命名空间应当唯一，作为该服务所有 tool 的名称前缀)
    std::map<std::string, McpServerConfig> mcpServerUrls{};

    /// LLM 节点最大重试次数
    /// - 最多执行 1 + 5(retry) = 6 次
    size_t llmMaxRetry = 5;

    /// 队列输入 (用户发来的消息) 单条过长时的压缩阈值, 单位为 utf8 字符数 (默认 8K)
    /// - 达到该长度时把原文存入会话 share store (模型可用 `agentxx_share_store`
    ///   按行取回), LLM 上下文里只保留开头片段与取回提示, 避免一次粘贴把上下文占满
    /// - 只作用于 LLM 上下文: 展示历史与轮次回显仍是完整原文
    /// - 0 表示不压缩 (输入原样进入上下文)
    /// - 与 toolcall 输出压缩同一套判定与提示格式, 见
    ///   [agentxx::util::offloadShareStoreIfOversized]
    /// - 功能实现见 [agentxx::agent::BaseAgent::runTurnAsync]
    size_t userInputSummaryLimitLength = 8 * 1024;

    /// - 当 toolcall 启用了 [agentxx::tools::XXToolBase::autoSummaryOutput]
    /// 且输出超过限制值 [toolcallSummaryLimitOutputLength] 时压缩
    /// - 前台工具调用与后台工具任务 (`agentxx_async_run` 的 `kind=tool`) 用同一份实现,
    ///   见 [agentxx::util::offloadToolResultIfOversized]
    size_t toolcallSummaryLimitOutputLength = 2 * 1024;

    /// 连续相同调用重复检查阈值 (默认 5 次)
    /// - 当 tool 启用了 [agentxx::tools::XXToolBase::repeatCallCheck] 且同一
    ///   llm <-> tool 交替链内 (无用户消息打断) 连续相同 tool + 相同参数调用
    ///   达到该次数时, ToolcallNode 经 permission 总线发起询问警告用户,
    ///   用户确认后才继续执行, 拒绝则中止本次调用
    /// - 0 表示禁用检查 (即使 tool 启用了 repeatCallCheck)
    /// - 功能实现见 [agentxx::nodes::ToolcallWrapNode::execTool]
    size_t toolcallRepeatCheckThreshold = 5;

    /// 同一条 assistant 消息内**并行安全工具**的最大并发数 (默认 4)
    /// - 只有声明了并行安全的工具 (见 [agentxx::tools::XXToolBase::supportsParallel])
    ///   才会并发; 其余工具保持独占并按声明顺序形成屏障
    /// - 取值被夹到 [1, 128]; 结果始终按声明的 tool_call 顺序写回
    size_t toolParallelMaxConcurrency = 4;

    /// 权限询问处理模式 (yaml `permission.mode`; 见 PermissionMode)
    /// - CodeAgent 启动时按模式注册文件系统读写默认规则:
    ///   Ask=工作目录内允许+其他询问 / AllAsk=全部询问 / Pass=全部放行 / Deny=全部拒绝
    PermissionMode permissionMode = PermissionMode::Ask;

    /// 上下文压缩 (summarization) 中间件开关 (默认 true)
    /// - 子代理默认继承父配置; summarization 发起的压缩子代理显式关闭,
    ///   避免对原样转发的上下文前缀二次压缩 (破坏 KV/prefix cache 一致性)
    bool enableSummarization = true;

    /// 是否启用 subagent 委派 (默认 true)
    /// - false 时 SubagentManagerMiddlewareHandle 不把 `agentxx_subagent`
    ///   工具注入给模型 (模型无法发起子代理委派), 事件总线服务
    ///   service.subagent.execute 仍注册 (程序内部路径如上下文压缩不受影响);
    ///   中断路径 `subagent` 直接返回错误
    /// - 由 yaml `subagent.enable` 配置
    bool enableSubagent = true;

    // -------------------------------------------------------------------
    // 事件中心 (`event.*`; 见 [hub.h](/agent/lib/include/agentxx/event/hub.h))
    // -------------------------------------------------------------------

    /// 事件中心是常驻设施 (没有开关): 每次 init 都会建 hub, `agentxx_async_emit`
    /// 与后台任务查询/取消工具也随之常驻注册 (后者另需 `async_work.enable` 与容器)。

    /// 等待未指定超时时的默认值, 单位毫秒 (插件 `register_wait` 与模型侧的等待都用它)
    /// (yaml `event.wait_timeout_ms`, 默认 0 = 不限)
    int64_t eventWaitTimeoutMs = 0;

    /// 事件中心是否在没有驱动端时自己开一轮 (yaml `event.allow_headless_turn`, 默认 false)
    /// - 默认关闭: 没有人看结果时不应该烧额度 (没有驱动端时只做延迟投递)
    /// - 打开后不看输入来源: 用户输入、事件投递、后台任务结果都照跑
    /// - 端点 (`HostEndpoint`) 默认不因客户端断开而停止会话 (见
    ///   `EndpointConfig::stopWhenAllClientsDisconnected`); 该开关打开时,
    ///   即使端点打开了断线停止, 客户端断开超过宽限期也不取消正在跑的轮次
    /// - 权限询问这类必须人工回答的中断仍按自己的超时处理, 没人回答时该轮以失败结束
    bool eventAllowHeadlessTurn = false;

    /// `watch` 未指定投递模式时的默认值 (yaml `event.delivery`, 默认 `next-step`)
    /// - 取值 next-step / inject / next-turn / none
    std::string eventDelivery = "next-step";

    // -------------------------------------------------------------------
    // 异步任务 (`async_work.*`; 见 [async_work.h](/agent/lib/include/agentxx/agent/async_work.h))
    // -------------------------------------------------------------------

    /// 是否启用异步任务 (yaml `async_work.enable`, 默认 true)
    /// - 开启时: 模型委派 (`agentxx_subagent`) 即提交后台任务, 结果经事件返回;
    ///   插件可提交后台任务; 模型与界面能看到后台任务清单
    /// - 关闭时: 委派同步执行 (阻塞本轮), 插件提交被拒 (`not_enabled`)
    bool enableAsyncWork = true;

    /// 每个队列的并发额度 (yaml `async_work.max_concurrent`, 默认 3)
    /// - 队列默认按创建者分组; 唯一的并发约束 (不设排队条数/嵌套深度/全局上限)
    size_t asyncWorkMaxConcurrent = 3;

    /// 后台任务遇到权限询问/人工中断时的处理策略 (yaml `async_work.interrupt_policy`)
    /// - `bubble` (默认): 冒泡到创建者会话; 创建者已销毁时按拒绝
    /// - `deny`: 一律拒绝; `allow`: 一律允许
    std::string asyncWorkInterruptPolicy = "bubble";

    /// 后台任务的会话是否写入磁盘 (yaml `async_work.session_store`, 默认 true)
    /// - 目录: `{创建者会话目录}/agent/{async_id}`
    /// - 写入磁盘后可以在界面上查看会话列表与占用, 由使用方决定何时删除
    bool asyncWorkSessionStore = true;

    /// 是否启用 git worktree 模式 (yaml `worktree.enable`, 默认关闭)
    /// - 开启后注册 `agentxx_git_worktree` 工具 + 程序初始化时一次性追加
    ///   worktree 行为提示词到 system prompt (提示模型在涉及代码修改的任务
    ///   开始时创建独立 worktree 并绑定会话，实现同仓库多会话并行开发互不影响)；
    ///   进入/退出 worktree 不再修改 system prompt (避免上下文抖动)
    /// - 绑定语义: create 成功即把当前会话的相对路径解析基准切换到 worktree
    ///   (Session::WorktreeBinding), 权限层同步注册隔离边界
    ///   (主检出写 DENY / worktree 读写 ALLOW)
    /// - 子代理经 AgentHost::spawnOneTask 继承父会话绑定
    ///   (workDir 预置为 worktree 路径 + inheritedWorktreePath 标记)
    bool enableWorktree = false;

    /// 是否启用会话 SQLite 持久化 (消息上下文/展示历史/share store)
    /// - 数据目录: {dataDir}/sqlite/sessions/{sessionId}/
    ///   - session.db  展示历史 + LLM 上下文 + 会话元数据 + share store KV (store 表)
    /// - 开启后会话在重启后可恢复历史消息/上下文/模型选择/share store
    /// - 默认关闭 (库使用方按需开启); agentxx 在 buildDefaultConfig 中开启
    bool enableSessionStore            = false;

    /// 展示历史常驻条数上限 (yaml `session.view_window_messages`, 默认 400)
    ///
    /// - 展示历史无论是写入还是重启恢复都不再把全部消息留在内存: 会话只常驻
    ///   末尾 N 条, 更早的消息按需从 `session.db` 的 `view_message` 表按行号区间
    ///   读回来 (界面向下滚动加载更多时经 `WireGetViewMessages` 逐页拉取)
    /// - 0 = 不淘汰 (老行为); 只在启用会话持久化时生效 —— 内存模式下去掉就是
    ///   真的丢了, 所以强制保留全部
    /// - 只按条数不按字节: 单条消息大小差异很大 (带附件/工具长输出),
    ///   按字节封顶会让窗口条数忽大忽小, 分页体验不稳定
    size_t sessionViewWindowMessages = 400;

    /// 在向 llm api 发起请求之前，自动检查 [messages] 是否符合 utf-8 编码、角色顺序等要求
    bool repairMessages = true;

    /// 日志输出控制
    bool logPrintToolcall                       = false;
    bool logPrintMessagesBeforeLLM              = false;
    bool logPrintMessagesBeforeLLMWithSystemMsg = false;
    bool logPrintSummarizationResultTokenCount  = false;

    /// 配置校验 (client 启动时调用, 聚合全部字段合法性)
    /// - 校验 dataDir 相对路径规范化、模型合法性等, 失败返回错误描述, 避免分散告警
    std::expected<void, std::string> validate() const;

    /// 解析后的会话工作目录 (各使用点统一经此取值, 不直接读 workDir)
    /// - workDir 非空: 原样返回 (加载侧负责解析为绝对路径)
    /// - workDir 为空: 回退进程当前工作目录 (旧行为); 获取失败返回空串
    ///   (调用方对空串的默认语义与原 getCurrentWorkPath 一致, 如 permission
    ///   Ask 模式获取失败时不注册默认放行规则)
    std::string resolvedWorkDir() const noexcept;
};

/// agent 配置: 可序列化设置 (继承 [AgentSettings]) + 子代理临时覆写 ([overrides])
/// - 设置字段沿用原成员名 (通过继承直接访问: `config->model` / `config->workDir`)
/// - `overrides` 只放每次运行才有的覆写, 不来自配置也没写回磁盘
class AgentConfig : public AgentSettings {
public:
    SubagentOverrides overrides;
};

} // namespace agent
} // namespace agentxx