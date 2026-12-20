#include "config_loader_sections.h"

#include "config_loader_yaml.h"

#include "agentxx/agent/conversation_types.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <cctype>

namespace agentxx {
namespace client {
namespace cfg_sections {

using namespace agentxx::client::cfg_detail;

/// 解析 model 段: model.list 条目与 model.use 用途模型名
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseModelSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 模型列表 (统一结构: `model.list`)
    const auto modelItems = mapChild(mapChild(root, "model"), kSectionItemsKey);
    if (modelItems.IsSequence()) {
        for (const auto& node : modelItems) {
            agent::ModelConfig mc;
            mc.name = resolveEnvVars(node["name"].as<std::string>(""), dotEnvVars, overrideEnvVars);
            mc.type = resolveEnvVars(
                node["type"].as<std::string>("openai"),
                dotEnvVars,
                overrideEnvVars
            );
            mc.baseUrl
                = resolveEnvVars(node["base_url"].as<std::string>(""), dotEnvVars, overrideEnvVars);
            mc.apiKey
                = resolveEnvVars(node["api_key"].as<std::string>(""), dotEnvVars, overrideEnvVars);
            mc.modelName = resolveEnvVars(
                node["model_name"].as<std::string>(""),
                dotEnvVars,
                overrideEnvVars
            );
            mc.apiPath
                = resolveEnvVars(node["api_path"].as<std::string>(""), dotEnvVars, overrideEnvVars);
            if (node["send_thinking"]) {
                mc.sendThinking = resolveEnvVars(
                                      (node["send_thinking"]).as<std::string>("false"),
                                      dotEnvVars,
                                      overrideEnvVars
                                  )
                                  == "true";
            }
            // sendThinking 开启时是否请求上游返回思考摘要 (Responses API 的 include
            // 参数): opencode-muse-spark 等网关不支持 reasoning.summary_text 变体,
            // 需设 false, 否则 API 400 (unknown variant reasoning.summary_text)
            if (node["request_reasoning_summary"]) {
                mc.requestReasoningSummary
                    = resolveEnvVars(
                          (node["request_reasoning_summary"]).as<std::string>("true"),
                          dotEnvVars,
                          overrideEnvVars
                      )
                      == "true";
            }
            if (node["extra_headers"] && node["extra_headers"].IsMap()) {
                for (const auto& kv : node["extra_headers"]) {
                    auto k = kv.first.as<std::string>("");
                    if (k.empty()) {
                        continue;
                    }
                    mc.extraHeaders[k] = resolveEnvVars(
                        kv.second.as<std::string>(""),
                        dotEnvVars,
                        overrideEnvVars
                    );
                }
            }
            if (node["connect_timeout"]) {
                // std::stoi 对非法值抛异常会导致启动崩溃; 用容错解析, 非法时保留默认
                auto val = resolveEnvVars(
                    node["connect_timeout"].as<std::string>("16"),
                    dotEnvVars,
                    overrideEnvVars
                );
                int parsed = mc.connectTimeoutSeconds;
                if (parseFullNumber(val, parsed)) {
                    mc.connectTimeoutSeconds = parsed;
                } else {
                    XX_LOGW(
                        "[Config] Warning: invalid connect_timeout `{}`, keeping default {}",
                        val,
                        mc.connectTimeoutSeconds
                    );
                }
            }
            if (node["read_chunk_timeout"]) {
                // 同上: 容错解析, 避免非法配置导致 std::stoi 抛异常崩溃
                auto val = resolveEnvVars(
                    node["read_chunk_timeout"].as<std::string>("60"),
                    dotEnvVars,
                    overrideEnvVars
                );
                int parsed = mc.readChunkTimeoutSeconds;
                if (parseFullNumber(val, parsed)) {
                    mc.readChunkTimeoutSeconds = parsed;
                } else {
                    XX_LOGW(
                        "[Config] Warning: invalid read_chunk_timeout `{}`, keeping default {}",
                        val,
                        mc.readChunkTimeoutSeconds
                    );
                }
            }
            if (node["output_idle_timeout"]) {
                // 同上: 容错解析, 避免非法配置导致 std::stoi 抛异常崩溃
                auto val = resolveEnvVars(
                    node["output_idle_timeout"].as<std::string>("600"),
                    dotEnvVars,
                    overrideEnvVars
                );
                int parsed = mc.outputIdleTimeoutSeconds;
                if (parseFullNumber(val, parsed)) {
                    mc.outputIdleTimeoutSeconds = parsed;
                } else {
                    XX_LOGW(
                        "[Config] Warning: invalid output_idle_timeout `{}`, keeping default {}",
                        val,
                        mc.outputIdleTimeoutSeconds
                    );
                }
            }
            if (node["ssl_verify"]) {
                auto val = resolveEnvVars(
                    node["ssl_verify"].as<std::string>(""),
                    dotEnvVars,
                    overrideEnvVars
                );
                if (val == "true") {
                    mc.sslVerify = true;
                } else if (val == "false") {
                    mc.sslVerify = false;
                }
            }
            if (node["max_concurrent_connections"]) {
                // 同上: 容错解析, 避免非法配置导致 std::stoull 抛异常崩溃
                auto val = resolveEnvVars(
                    node["max_concurrent_connections"].as<std::string>("5"),
                    dotEnvVars,
                    overrideEnvVars
                );
                unsigned long long parsed = 0;
                if (parseFullNumber(val, parsed)) {
                    mc.maxConcurrentConnections = static_cast<size_t>(parsed);
                } else {
                    XX_LOGW(
                        "[Config] Warning: invalid max_concurrent_connections `{}`, keeping "
                        "default {}",
                        val,
                        mc.maxConcurrentConnections
                    );
                }
            }
            if (node["model_context_max_token"]) {
                // 同上: 容错解析, 避免非法配置导致 std::stoull 抛异常崩溃
                auto val = resolveEnvVars(
                    node["model_context_max_token"].as<std::string>("0"),
                    dotEnvVars,
                    overrideEnvVars
                );
                unsigned long long parsed = 0;
                if (parseFullNumber(val, parsed)) {
                    mc.modelContextMaxToken = static_cast<size_t>(parsed);
                } else {
                    XX_LOGW(
                        "[Config] Warning: invalid model_context_max_token `{}`, keeping "
                        "default {}",
                        val,
                        mc.modelContextMaxToken
                    );
                }
            }
            if (node["image_input"]) {
                mc.imageInput = utilxx_base::toLower(resolveEnvVars(
                                    (node["image_input"]).as<std::string>("false"),
                                    dotEnvVars,
                                    overrideEnvVars
                                ))
                                == "true";
            }
            if (node["audio_input"]) {
                mc.audioInput = utilxx_base::toLower(resolveEnvVars(
                                    (node["audio_input"]).as<std::string>("false"),
                                    dotEnvVars,
                                    overrideEnvVars
                                ))
                                == "true";
            }
            if (node["video_input"]) {
                mc.videoInput = utilxx_base::toLower(resolveEnvVars(
                                    (node["video_input"]).as<std::string>("false"),
                                    dotEnvVars,
                                    overrideEnvVars
                                ))
                                == "true";
            }
            if (node["extra_api_config"]) {
                mc.extraConfig = yamlToJson(node["extra_api_config"]);
            }
            // prompt 缓存断点开关 (yaml `cache_control`, 默认 false)
            // 仅 anthropic 类型生效: 在稳定前缀末尾加 cache_control 断点,
            // 上游把系统提示/工具定义/正文前缀缓存下来供后续请求命中
            if (node["cache_control"]) {
                mc.cacheControl = utilxx_base::toLower(resolveEnvVars(
                                      (node["cache_control"]).as<std::string>("false"),
                                      dotEnvVars,
                                      overrideEnvVars
                                  ))
                                  == "true";
            }
            if (!mc.name.empty()) {
                cfg.models[mc.name] = std::move(mc);
            }
        }
    }

    // 用途 → 模型名 (统一结构: `model.use`; 原顶层 `use_model` 段)
    const auto useModelNode = mapChild(mapChild(root, "model"), kSectionUseKey);
    if (isNodePresent(useModelNode)) {
        auto useValue = [&](std::string_view key) {
            return resolveEnvVars(
                nodeScalarText(mapChild(useModelNode, key)),
                dotEnvVars,
                overrideEnvVars
            );
        };
        cfg.useModelDefault        = useValue("default");
        cfg.useModelSubagent       = useValue("subagent");
        cfg.useModelAcp            = useValue("acp");
        cfg.useModelTrain          = useValue("train");
        cfg.useModelTrainScorer    = useValue("train_scorer");
        cfg.useModelTrainOptimizer = useValue("train_optimizer");
    }
}

/// 解析 mcp 段: mcp.list 服务器条目
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseMcpSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // mcp 列表 (统一结构: `mcp.list`)
    const auto mcpItems = mapChild(mapChild(root, "mcp"), kSectionItemsKey);
    if (mcpItems.IsSequence()) {
        for (const auto& node : mcpItems) {
            auto ns = resolveEnvVars(
                node["namespace"].as<std::string>(""),
                dotEnvVars,
                overrideEnvVars
            );
            auto url = resolveEnvVars(node["url"].as<std::string>(""), dotEnvVars, overrideEnvVars);
            // stdio 传输: command (可执行文件) + args (参数列表)
            auto command = resolveEnvVars(
                node["command"].as<std::string>(""),
                dotEnvVars,
                overrideEnvVars
            );
            if (ns.empty() || (url.empty() && command.empty())) {
                XX_LOGW(
                    R"_([Config] Warning: mcp entry missing `namespace`, or both `url` and `command`, skipped)_"
                );
                continue;
            }
            if (!url.empty() && !command.empty()) {
                XX_LOGW(
                    R"_([Config] Warning: mcp entry has both `url` and `command` (namespace `{}`), `url` wins (HTTP transport)_",
                    ns
                );
            }
            agent::McpServerConfig mcpCfg;
            mcpCfg.url = url;
            if (url.empty()) {
                mcpCfg.command = command;
                // args: 字符串列表 (逐项展开环境变量); 非列表时忽略并告警
                if (node["args"] && node["args"].IsSequence()) {
                    for (const auto& argNode : node["args"]) {
                        mcpCfg.args.push_back(resolveEnvVars(
                            argNode.as<std::string>(""),
                            dotEnvVars,
                            overrideEnvVars
                        ));
                    }
                } else if (node["args"]) {
                    XX_LOGW(
                        R"_([Config] Warning: mcp `args` must be a list of strings (namespace `{}`), ignored)_",
                        ns
                    );
                }
            }
            // 自定义 HTTP 请求头 (仅 http/sse 传输时发送, 如 Authorization 等)
            if (node["headers"] && node["headers"].IsMap()) {
                for (const auto& kv : node["headers"]) {
                    auto hKey
                        = resolveEnvVars(kv.first.as<std::string>(""), dotEnvVars, overrideEnvVars);
                    auto hVal = resolveEnvVars(
                        kv.second.as<std::string>(""),
                        dotEnvVars,
                        overrideEnvVars
                    );
                    if (!hKey.empty()) {
                        mcpCfg.headers[hKey] = hVal;
                    }
                }
            }
            // 工具调用超时 (秒, 0=不限制, 默认 120); 容错解析, 非法时保留默认
            if (node["timeout"]) {
                auto val = resolveEnvVars(
                    node["timeout"].as<std::string>("120"),
                    dotEnvVars,
                    overrideEnvVars
                );
                int parsed = 120;
                if (parseFullNumber(val, parsed)) {
                    mcpCfg.toolTimeout = std::chrono::seconds{std::max(parsed, 0)};
                } else {
                    XX_LOGW(
                        "[Config] Warning: invalid mcp timeout `{}` (namespace `{}`), keeping "
                        "default 120s",
                        val,
                        ns
                    );
                }
            }
            if (cfg.mcpServers.contains(ns)) {
                XX_LOGW(
                    R"_([Config] Warning: duplicate mcp namespace '{}', overriding its config)_",
                    ns
                );
            }
            cfg.mcpServers[ns] = std::move(mcpCfg);
        }
    }
}

/// 解析 skill / memory 两个路径列表段
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parsePathListSections(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 技能目录 (统一结构: `skill.list`)
    const auto skillItems = mapChild(mapChild(root, "skill"), kSectionItemsKey);
    if (skillItems.IsSequence()) {
        for (const auto& node : skillItems) {
            auto p = resolveEnvVars(node.as<std::string>(""), dotEnvVars, overrideEnvVars);
            if (!p.empty()) {
                cfg.skillDirPaths.push_back(std::move(p));
            }
        }
    }

    // 上下文文件 (统一结构: `memory.list`)
    const auto memoryItems = mapChild(mapChild(root, "memory"), kSectionItemsKey);
    if (memoryItems.IsSequence()) {
        for (const auto& node : memoryItems) {
            auto p = resolveEnvVars(node.as<std::string>(""), dotEnvVars, overrideEnvVars);
            if (!p.empty()) {
                cfg.memoryFilePaths.push_back(std::move(p));
            }
        }
    }
}

/// 解析顶层选项: data_dir / work_dir / language / subagent / worktree
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseBasicOptions(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 统一数据根目录 (全局设置/会话/codegraph 索引等数据存放根)
    // - 为空使用默认 ~/.agentxx/; 支持 ${VAR} 展开, `~` 展开由调用方完成
    if (root["data_dir"]) {
        cfg.dataDir
            = resolveEnvVars(root["data_dir"].as<std::string>(""), dotEnvVars, overrideEnvVars);
    }

    // 会话工作目录 (AgentConfig::workDir; 为空 = 使用进程当前工作目录)
    // - 相对路径的解析 (按程序工作目录) 与 `~` 展开由调用方完成, 与 data_dir 一致
    if (root["work_dir"]) {
        cfg.workDir
            = resolveEnvVars(root["work_dir"].as<std::string>(""), dotEnvVars, overrideEnvVars);
    }

    // 会话 (模型提示词) 语言 (yaml `language`, 默认 "en", 不支持 auto)
    // - 属于可分发/团队共享配置, 显式配置后不再被客户端界面语言覆盖
    //   (客户端界面语言见 settings_db 的 `tui.lang`, 两者互不影响)
    // - 空值视为未配置 (保持 AgentConfig 默认 "en")
    if (root["language"]) {
        const auto raw
            = resolveEnvVars(root["language"].as<std::string>(""), dotEnvVars, overrideEnvVars);
        if (!raw.empty()) {
            cfg.language = agent::normalizeLanguage(raw);
        }
    }

    // subagent 开关 (yaml `subagent.enable`, 默认 true)
    if (root["subagent"] && root["subagent"].IsMap() && root["subagent"]["enable"]) {
        auto val = resolveEnvVars(
            root["subagent"]["enable"].as<std::string>("true"),
            dotEnvVars,
            overrideEnvVars
        );
        // 兼容 true/false, 1/0, yes/no, on/off
        std::string low = val;
        std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) {
            return std::tolower(c);
        });
        if (low == "false" || low == "0" || low == "no" || low == "off") {
            cfg.enableSubagent = false;
        } else if (low == "true" || low == "1" || low == "yes" || low == "on") {
            cfg.enableSubagent = true;
        } else {
            XX_LOGW("[Config] Warning: unknown subagent.enable '{}', fallback to true", val);
        }
    }

    // git worktree 模式开关 (yaml `worktree.enable`, 默认 false)
    if (root["worktree"] && root["worktree"].IsMap() && root["worktree"]["enable"]) {
        auto val = resolveEnvVars(
            root["worktree"]["enable"].as<std::string>("false"),
            dotEnvVars,
            overrideEnvVars
        );
        std::string low = val;
        std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) {
            return std::tolower(c);
        });
        if (low == "true" || low == "1" || low == "yes" || low == "on") {
            cfg.worktreeEnable = true;
        } else if (low == "false" || low == "0" || low == "no" || low == "off") {
            cfg.worktreeEnable = false;
        } else {
            XX_LOGW("[Config] Warning: unknown worktree.enable '{}', fallback to false", val);
        }
    }
}

/// 解析 server 段: 监听地址与 /agent 服务凭据
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseServerSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 服务段 (yaml `server`): 监听地址与服务凭据
    // - host: 整个服务的监听地址 (控制面与 `/agent` 共用), 命令行 `--host` 优先
    // - agentServer.public: `/agent` 是否允许非本机连接 (默认 false)
    // - agentServer.password: `/agent` 握手密码, 也是控制面的长期凭据
    //   (空 = 启动时随机生成一枚, 只在日志里出现一次)
    const auto serverNode = mapChild(root, "server");
    if (isNodePresent(serverNode)) {
        const auto hostNode = mapChild(serverNode, "host");
        if (isNodePresent(hostNode)) {
            const auto raw
                = resolveEnvVars(nodeScalarText(hostNode), dotEnvVars, overrideEnvVars);
            if (!raw.empty()) {
                cfg.serverHost = raw;
            }
        }
        const auto agentServerNode = mapChild(serverNode, "agentServer");
        if (isNodePresent(agentServerNode)) {
            const auto publicNode = mapChild(agentServerNode, "public");
            if (isNodePresent(publicNode)) {
                auto        val = resolveEnvVars(nodeScalarText(publicNode), dotEnvVars, overrideEnvVars);
                std::string low = val;
                std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) {
                    return std::tolower(c);
                });
                if (low == "true" || low == "1" || low == "yes" || low == "on") {
                    cfg.serverAgentPublic = true;
                } else if (low == "false" || low == "0" || low == "no" || low == "off") {
                    cfg.serverAgentPublic = false;
                } else {
                    XX_LOGW(
                        "[Config] Warning: unknown server.agentServer.public '{}', fallback to "
                        "false",
                        val
                    );
                }
            }
            const auto passwordNode = mapChild(agentServerNode, "password");
            if (isNodePresent(passwordNode)) {
                cfg.serverAgentPassword = resolveEnvVars(
                    nodeScalarText(passwordNode),
                    dotEnvVars,
                    overrideEnvVars
                );
            }
        }
    }
}

/// 解析 event 段: 事件中心默认值 (watch 超时 / 无驱动端自驱 / 投递模式)
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseEventSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 事件中心 (yaml `event` 块)
    // - 事件中心常驻, 没有 enable 开关
    // - wait_timeout_ms:     watch 的默认超时 (毫秒, 0 = 不限; 默认 0)
    // - allow_headless_turn: 没有驱动端时事件中心自己起一轮 (默认 false)
    // - delivery:            watch 的默认投递模式 (默认 next-step)
    const auto eventNode = mapChild(root, "event");
    if (isNodePresent(eventNode)) {
        auto readNumber = [&](std::string_view key, int64_t& out, int64_t minValue) {
            const auto node = mapChild(eventNode, key);
            if (!isNodePresent(node)) {
                return;
            }
            const auto val    = resolveEnvVars(nodeScalarText(node), dotEnvVars, overrideEnvVars);
            int64_t    parsed = 0;
            if (parseFullNumber(val, parsed) && parsed >= minValue) {
                out = parsed;
            } else {
                XX_LOGW(
                    "[Config] Warning: invalid event.{} '{}' (needs >= {}), keeping default {}",
                    key,
                    val,
                    minValue,
                    out
                );
            }
        };
        readNumber("wait_timeout_ms", cfg.eventWaitTimeoutMs, 0);
        if (const auto node = mapChild(eventNode, "allow_headless_turn"); isNodePresent(node)) {
            const auto val
                = utilxx_base::toLower(resolveEnvVars(nodeScalarText(node), dotEnvVars, overrideEnvVars));
            if (val == "true" || val == "1" || val == "yes" || val == "on") {
                cfg.eventAllowHeadlessTurn = true;
            } else if (val == "false" || val == "0" || val == "no" || val == "off" || val.empty()) {
                cfg.eventAllowHeadlessTurn = false;
            } else {
                XX_LOGW(
                    "[Config] Warning: unknown event.allow_headless_turn '{}', fallback to false",
                    val
                );
            }
        }
        if (const auto node = mapChild(eventNode, "delivery"); isNodePresent(node)) {
            const auto val
                = utilxx_base::toLower(resolveEnvVars(nodeScalarText(node), dotEnvVars, overrideEnvVars));
            if (agentxx::agent::InputDelivery::known(val) && val != "collect") {
                cfg.eventDelivery = val;
            } else {
                XX_LOGW(
                    "[Config] Warning: unknown event.delivery '{}' (next-step|inject|next-turn|none), "
                    "keeping default {}",
                    val,
                    cfg.eventDelivery
                );
            }
        }
    }
}

/// 解析 session 段: 展示历史常驻条数上限
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseSessionSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 会话存储 (yaml `session` 块)
    // - view_window_messages: 展示历史常驻条数上限 (默认 400; 0 = 不淘汰)
    //   只按条数不按字节; 仅在启用会话持久化时生效 (内存模式下数据不在别处)
    const auto sessionNode = mapChild(root, "session");
    if (isNodePresent(sessionNode)) {
        const auto node = mapChild(sessionNode, "view_window_messages");
        if (isNodePresent(node)) {
            const auto val    = resolveEnvVars(nodeScalarText(node), dotEnvVars, overrideEnvVars);
            int64_t    parsed = 0;
            if (parseFullNumber(val, parsed) && parsed >= 0) {
                cfg.sessionViewWindowMessages = parsed;
            } else {
                XX_LOGW(
                    "[Config] Warning: invalid session.view_window_messages '{}' (needs >= 0), "
                    "keeping default {}",
                    val,
                    cfg.sessionViewWindowMessages
                );
            }
        }
    }
}

/// 解析 async_work 段: 后台任务开关 / 并发额度 / 中断策略 / 会话入库
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseAsyncWorkSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 异步任务 (yaml `async_work` 块)
    // - enable:               是否启用后台任务 (默认 true; 关 = 委派同步执行)
    // - max_concurrent:       每队列并发额度 (默认 3; 唯一的并发约束)
    // - interrupt_policy:     权限询问/中断处理策略 bubble|deny|allow (默认 bubble)
    // - session_store:        后台任务会话是否写入磁盘 (默认 false)
    // - session_store_keep_days: 写入磁盘目录保留天数 (默认 0 = 不自动清理)
    // 结果正文与任务条目不再按时间丢弃 (`linger_ms` / `result_max_bytes` 已移除):
    // 正文写入共享存储, 条目只保留引用, 旧配置里的这两个键按未知键忽略
    const auto asyncWorkNode = mapChild(root, "async_work");
    if (isNodePresent(asyncWorkNode)) {
        auto readBool = [&](std::string_view key, bool& out) {
            const auto node = mapChild(asyncWorkNode, key);
            if (!isNodePresent(node)) {
                return;
            }
            const auto val = utilxx_base::toLower(
                resolveEnvVars(nodeScalarText(node), dotEnvVars, overrideEnvVars)
            );
            if (val == "true" || val == "1" || val == "yes" || val == "on") {
                out = true;
            } else if (val == "false" || val == "0" || val == "no" || val == "off"
                       || val.empty()) {
                out = false;
            } else {
                XX_LOGW(
                    "[Config] Warning: unknown async_work.{} '{}', keeping default {}",
                    key,
                    val,
                    out
                );
            }
        };
        auto readNumber = [&](std::string_view key, int64_t& out, int64_t minValue) {
            const auto node = mapChild(asyncWorkNode, key);
            if (!isNodePresent(node)) {
                return;
            }
            const auto val    = resolveEnvVars(nodeScalarText(node), dotEnvVars, overrideEnvVars);
            int64_t    parsed = 0;
            if (parseFullNumber(val, parsed) && parsed >= minValue) {
                out = parsed;
            } else {
                XX_LOGW(
                    "[Config] Warning: invalid async_work.{} '{}' (needs >= {}), keeping "
                    "default {}",
                    key,
                    val,
                    minValue,
                    out
                );
            }
        };
        readBool("enable", cfg.enableAsyncWork);
        readBool("session_store", cfg.asyncWorkSessionStore);
        int64_t maxConcurrent = static_cast<int64_t>(cfg.asyncWorkMaxConcurrent);
        readNumber("max_concurrent", maxConcurrent, 1);
        cfg.asyncWorkMaxConcurrent = static_cast<size_t>(maxConcurrent);
        if (const auto node = mapChild(asyncWorkNode, "interrupt_policy"); isNodePresent(node)) {
            const auto val = utilxx_base::toLower(
                resolveEnvVars(nodeScalarText(node), dotEnvVars, overrideEnvVars)
            );
            if (val == "bubble" || val == "deny" || val == "allow") {
                cfg.asyncWorkInterruptPolicy = val;
            } else {
                XX_LOGW(
                    "[Config] Warning: unknown async_work.interrupt_policy '{}' "
                    "(bubble|deny|allow), keeping default {}",
                    val,
                    cfg.asyncWorkInterruptPolicy
                );
            }
        }
    }
}

/// 解析顶层 dev_mode 开关
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseDevModeOption(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 开发者模式 (yaml `dev_mode`, 默认 false; 顶层标量键)
    // - 开启时才收集"记录数据" (功能埋点调用统计 / 通知派发记录 / 成功调用日志);
    //   启动时读取后冻结, 只控制记录收集, 不改变任何行为
    if (root["dev_mode"]) {
        auto val = utilxx_base::toLower(
            resolveEnvVars(root["dev_mode"].as<std::string>("false"), dotEnvVars, overrideEnvVars)
        );
        if (val == "true" || val == "1" || val == "yes" || val == "on") {
            cfg.devMode = true;
        } else if (val == "false" || val == "0" || val == "no" || val == "off" || val.empty()) {
            cfg.devMode = false;
        } else {
            XX_LOGW("[Config] Warning: unknown dev_mode '{}', fallback to false", val);
        }
    }
}

/// 解析 permission 段: 询问处理模式与白名单/黑名单
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parsePermissionSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 权限配置 (permission 块: mode / whitelist / blacklist)
    // - mode:      询问处理模式 (ask/all_ask/pass/deny; 忽略大小写, 非法值警告回退 ask)
    // - whitelist/blacklist: 始终放行/拒绝的路径列表 (段结构 `list:` + `overwrite:`)
    const auto permissionNode = mapChild(root, "permission");
    if (isNodePresent(permissionNode)) {
        const auto permissionModeNode = mapChild(permissionNode, "mode");
        if (isNodePresent(permissionModeNode)) {
            auto val
                = resolveEnvVars(nodeScalarText(permissionModeNode), dotEnvVars, overrideEnvVars);
            if (utilxx_base::isIgnoreCaseEqual(val, "pass")) {
                cfg.permissionMode = agent::PermissionMode::Pass;
            } else if (utilxx_base::isIgnoreCaseEqual(val, "all_ask")) {
                cfg.permissionMode = agent::PermissionMode::AllAsk;
            } else if (utilxx_base::isIgnoreCaseEqual(val, "deny")) {
                cfg.permissionMode = agent::PermissionMode::Deny;
            } else if (utilxx_base::isIgnoreCaseEqual(val, "ask")) {
                cfg.permissionMode = agent::PermissionMode::Ask;
            } else {
                XX_LOGW("[Config] Warning: unknown permission.mode '{}', fallback to 'ask'", val);
            }
        }
        // 白/黑名单 (统一结构: `permission.whitelist.list` / `blacklist.list`)
        const auto whitelistItems
            = mapChild(mapChild(permissionNode, "whitelist"), kSectionItemsKey);
        if (whitelistItems.IsSequence()) {
            for (const auto& node : whitelistItems) {
                auto p = resolveEnvVars(node.as<std::string>(""), dotEnvVars, overrideEnvVars);
                if (!p.empty()) {
                    cfg.permissionAllowPaths.push_back(std::move(p));
                }
            }
        }
        const auto blacklistItems
            = mapChild(mapChild(permissionNode, "blacklist"), kSectionItemsKey);
        if (blacklistItems.IsSequence()) {
            for (const auto& node : blacklistItems) {
                auto p = resolveEnvVars(node.as<std::string>(""), dotEnvVars, overrideEnvVars);
                if (!p.empty()) {
                    cfg.permissionDenyPaths.push_back(std::move(p));
                }
            }
        }
    }
}

/// 解析 plugin 段: plugin.list 条目、thread_pool_workers 与 plugin.mount
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parsePluginSections(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 插件配置 (yaml `plugin.list` 条目: path / enabled / sides / args / config)
    // - path: 插件动态库路径 或 插件目录 (含 plugin.yaml 时按清单分派加载);
    //   必填 (所有插件统一经 path 外置指定, 不区分内置/外置)
    //   特殊前缀 `builtin://<name>` 表示内置编译插件 (无需外部文件,
    //   直接经内置注册表加载; 如 `builtin://agentxx_filesystem`);
    //   兼容 `name` 字段简写: `{name: foo}` 等价于 `{path:
    //   "builtin://foo"}` (仅当 path 缺省且 name 对应内置插件时)
    // - enabled: 默认 true; sides: 运行端列表 (agent / client; 不写 = 两端都挂载)
    // - args: 插件参数 (整体传递给插件, 主程序不解析)
    // - config: 插件配置文件所在目录或文件路径 (可指向文件/目录;
    //   支持 `~`/`${VAR}`/相对路径, 由加载侧解析为绝对路径后原样转给插件)
    // 插件列表 (统一结构: `plugin.list`)
    const auto pluginItems = mapChild(mapChild(root, "plugin"), kSectionItemsKey);
    if (pluginItems.IsSequence()) {
        for (const auto& node : pluginItems) {
            if (!node.IsMap()) {
                XX_LOGW(R"_([Config] Warning: plugins entry must be a map, skipped)_");
                continue;
            }
            auto p = resolveEnvVars(node["path"].as<std::string>(""), dotEnvVars, overrideEnvVars);
            auto n = resolveEnvVars(node["name"].as<std::string>(""), dotEnvVars, overrideEnvVars);
            // 内置简写兼容: 仅 name 无 path 时, 若 name 对应内置插件则自动补为
            // builtin://<name> (与 path: builtin://<name> 等价)
            if (p.empty() && !n.empty()) {
                p = std::string("builtin://") + n;
            }
            agent::PluginConfig pc;
            pc.path = std::move(p);
            if (pc.path.empty()) {
                XX_LOGW(
                    R"_([Config] Warning: plugin entry missing required `path` (or `name` for builtin), skipped)_"
                );
                continue;
            }
            if (node["enabled"]) {
                auto val = resolveEnvVars(
                    node["enabled"].as<std::string>("true"),
                    dotEnvVars,
                    overrideEnvVars
                );
                pc.enabled = val == "true";
            }
            // sides: 插件运行端集合 (列表; 取值 agent / client, 不区分大小写)
            // - 只挂列出的那一端; 不写 = 未声明, 两端都允许 (挂载所有端)
            // - 生效端 = 当前主程序支持的端 ∩ 插件清单声明的端 ∩ 本配置声明的端
            // - 写成标量或写了不认识的取值: 记警告并忽略 (按未声明处理)
            if (node["sides"]) {
                if (!node["sides"].IsSequence()) {
                    XX_LOGW(
                        R"_([Config] Warning: plugin `{}` `sides` must be a list of `agent` / `client` (e.g. `sides: [agent]`), ignored; mount all sides)_",
                        pc.path
                    );
                } else {
                    std::vector<std::string> names;
                    for (const auto& item : node["sides"]) {
                        if (!item.IsScalar()) {
                            XX_LOGW(
                                R"_([Config] Warning: plugin `{}` `sides` item must be `agent` or `client`, ignored)_",
                                pc.path
                            );
                            continue;
                        }
                        names.push_back(resolveEnvVars(
                            item.as<std::string>(""),
                            dotEnvVars,
                            overrideEnvVars
                        ));
                    }
                    std::vector<std::string> unknown;
                    pc.sides = agent::parsePluginSides(names, &unknown);
                    for (const auto& bad : unknown) {
                        XX_LOGW(
                            R"_([Config] Warning: plugin `{}` invalid sides value `{}` (expected agent / client), ignored)_",
                            pc.path,
                            bad
                        );
                    }
                }
            }
            if (node["args"]) {
                // 插件参数整体传递 (主程序不解析字段语义); 标量递归展开 ${VAR}
                pc.args = yamlToJsonResolveEnv(node["args"], dotEnvVars, overrideEnvVars);
            }
            if (node["config"]) {
                // 插件配置文件所在目录或文件路径 (可指向文件/目录);
                // 支持 ${VAR} 展开 (路径规范化与绝对化由加载侧完成)
                auto c = resolveEnvVars(
                    node["config"].as<std::string>(""),
                    dotEnvVars,
                    overrideEnvVars
                );
                pc.configPath = std::move(c);
            }
            cfg.plugins.push_back(std::move(pc));
        }
    }

    // 工作池线程数 (yaml `plugin.thread_pool_workers`): 一个端只有一个池,
    // 插件阻塞工作 / dlopen / 工具 offload / 会话加载共用; 两端同值
    if (const auto workersNode = mapChild(mapChild(root, "plugin"), "thread_pool_workers");
        isNodePresent(workersNode)) {
        const auto raw = resolveEnvVars(
            workersNode.as<std::string>(""),
            dotEnvVars,
            overrideEnvVars
        );
        int parsed = static_cast<int>(cfg.pluginThreadPoolWorkers);
        if (parseFullNumber(raw, parsed) && parsed > 0) {
            cfg.pluginThreadPoolWorkers = static_cast<size_t>(parsed);
        } else {
            XX_LOGW(
                "[Config] Warning: plugin.thread_pool_workers invalid value `{}`, using {}",
                raw,
                cfg.pluginThreadPoolWorkers
            );
        }
    }

    // 挂载策略 (yaml `plugin.mount`): 本 agent 挂哪些插件、各自的挂载级参数
    // - 列表写法 `mount: [{name, args}]`: 只挂列出的插件 (= policy listed)
    // - 映射写法 `mount: {policy: all|none|listed, list: [名字], plugins: [{name, args}]}`
    // 子代理 / 插件创建的头默认 none, 由创建方显式给 listed / all
    const auto mountNode = mapChild(mapChild(root, "plugin"), "mount");
    if (isNodePresent(mountNode)) {
        auto readMountEntry = [&](const YAML::Node& node) {
            if (!node.IsMap()) {
                return;
            }
            const auto name = resolveEnvVars(node["name"].as<std::string>(""), dotEnvVars, overrideEnvVars);
            if (name.empty()) {
                return;
            }
            if (std::find(cfg.pluginMountList.begin(), cfg.pluginMountList.end(), name)
                == cfg.pluginMountList.end()) {
                cfg.pluginMountList.push_back(name);
            }
            if (node["args"] && node["args"].IsMap()) {
                cfg.pluginMountArgs[name]
                    = yamlToJsonResolveEnv(node["args"], dotEnvVars, overrideEnvVars);
            }
        };
        if (mountNode.IsSequence()) {
            cfg.pluginMountPolicy = agent::PluginMountPolicy::Listed;
            for (const auto& node : mountNode) {
                readMountEntry(node);
            }
        } else if (mountNode.IsMap()) {
            if (mountNode["policy"]) {
                const auto val = resolveEnvVars(
                    mountNode["policy"].as<std::string>("all"),
                    dotEnvVars,
                    overrideEnvVars
                );
                if (utilxx_base::isIgnoreCaseEqual(val, "none")) {
                    cfg.pluginMountPolicy = agent::PluginMountPolicy::None;
                } else if (utilxx_base::isIgnoreCaseEqual(val, "listed")) {
                    cfg.pluginMountPolicy = agent::PluginMountPolicy::Listed;
                } else if (utilxx_base::isIgnoreCaseEqual(val, "all")) {
                    cfg.pluginMountPolicy = agent::PluginMountPolicy::All;
                } else {
                    XX_LOGW(
                        R"_([Config] Warning: plugin.mount invalid policy `{}`, fallback to all)_",
                        val
                    );
                }
            }
            const auto listNode = mountNode["list"];
            if (listNode && listNode.IsSequence()) {
                for (const auto& node : listNode) {
                    const auto name = resolveEnvVars(
                        node.as<std::string>(""),
                        dotEnvVars,
                        overrideEnvVars
                    );
                    if (!name.empty()
                        && std::find(
                               cfg.pluginMountList.begin(),
                               cfg.pluginMountList.end(),
                               name
                           )
                               == cfg.pluginMountList.end()) {
                        cfg.pluginMountList.push_back(name);
                    }
                }
            }
            const auto entries = mountNode["plugins"];
            if (entries && entries.IsSequence()) {
                for (const auto& node : entries) {
                    readMountEntry(node);
                }
            }
        }
    }
}

} // namespace cfg_sections
} // namespace client
} // namespace agentxx
