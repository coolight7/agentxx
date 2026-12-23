#include "config_loader_sections.h"

#include "config_loader_yaml.h"

#include "agentxx/agent/config_fragments.h"
#include "agentxx/agent/config_map.h"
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
    // 模型列表 (统一结构: `model.list`): 条目字段由共用的映射层读取 (见 config_map.h)
    const auto modelItems = mapChild(mapChild(root, "model"), kSectionItemsKey);
    if (modelItems.IsSequence()) {
        for (const auto& node : modelItems) {
            agent::ModelConfig mc;
            // yaml 里没写 api_key / model_name 时取空串 (与 ModelConfig 的 "EMPTY" / "Agentxx" 不同)
            mc.apiKey.clear();
            mc.modelName.clear();
            agent::readModelEntry(
                mc,
                yamlToJsonResolveEnv(node, dotEnvVars, overrideEnvVars),
                agent::ConfigKeyStyle::Yaml
            );
            if (!mc.name.empty()) {
                cfg.model.list[mc.name] = std::move(mc);
            }
        }
    }

    // 用途 → 模型名 (统一结构: `model.use`; 原顶层 `use_model` 段), 键名在 config_map.h
    const auto doc = yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars);
    cfg.model.useDefault = agent::configString(
                              doc,
                              agent::config_keys::kModelUseDefault,
                              agent::ConfigKeyStyle::Yaml
                          )
                              .value_or("");
    cfg.model.useSubagent = agent::configString(
                               doc,
                               agent::config_keys::kModelUseSubagent,
                               agent::ConfigKeyStyle::Yaml
                           )
                               .value_or("");
    cfg.model.useAcp = agent::configString(
                          doc,
                          agent::config_keys::kModelUseAcp,
                          agent::ConfigKeyStyle::Yaml
                      )
                          .value_or("");
    cfg.model.useTrain = agent::configString(
                            doc,
                            agent::config_keys::kModelUseTrain,
                            agent::ConfigKeyStyle::Yaml
                        )
                            .value_or("");
    cfg.model.useTrainScorer = agent::configString(
                                  doc,
                                  agent::config_keys::kModelUseTrainScorer,
                                  agent::ConfigKeyStyle::Yaml
                              )
                                  .value_or("");
    cfg.model.useTrainOptimizer = agent::configString(
                                     doc,
                                     agent::config_keys::kModelUseTrainOptimizer,
                                     agent::ConfigKeyStyle::Yaml
                                 )
                                     .value_or("");
}

/// 解析 mcp 段: mcp.list 服务器条目
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseMcpSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // mcp 列表 (统一结构: `mcp.list`): 条目字段由共用的映射层读取 (见 config_map.h)
    cfg.mcp.list = agent::readAgentMcpServers(
        yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars),
        agent::ConfigKeyStyle::Yaml
    );
}

/// 解析 skill / memory 两个路径列表段
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parsePathListSections(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 技能目录 (`skill.list`) 与上下文文件 (`memory.list`)
    const auto paths = agent::readAgentPathKeys(
        yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars),
        agent::ConfigKeyStyle::Yaml
    );
    cfg.paths.skillDirs   = paths.skillDirs;
    cfg.paths.memoryFiles = paths.memoryFiles;
}

/// 解析顶层选项: data_dir / work_dir / language / subagent / worktree
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseBasicOptions(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // data_dir / work_dir / language 由共用的映射层读取 (见 config_map.h)
    const auto rootJson = yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars);
    const auto basic    = agent::readAgentBasicKeys(rootJson, agent::ConfigKeyStyle::Yaml);
    // 统一数据根目录 (全局设置/会话/codegraph 索引等数据存放根)
    // - 为空使用默认 ~/.agentxx/; 支持 ${VAR} 展开, `~` 展开由调用方完成
    if (basic.dataDir.has_value()) {
        cfg.basic.dataDir = *basic.dataDir;
    }
    // 会话工作目录 (AgentConfig::workDir; 为空 = 使用进程当前工作目录)
    // - 相对路径的解析 (按程序工作目录) 与 `~` 展开由调用方完成, 与 data_dir 一致
    if (basic.workDir.has_value()) {
        cfg.basic.workDir = *basic.workDir;
    }
    // 会话 (模型提示词) 语言 (yaml `language`, 默认 "en", 不支持 auto)
    // - 属于可分发/团队共享配置, 显式配置后不再被客户端界面语言覆盖
    //   (客户端界面语言见 settings_db 的 `tui.lang`, 两者互不影响)
    // - 空值视为未配置 (保持 AgentConfig 默认 "en")
    if (basic.language.has_value() && !basic.language->empty()) {
        cfg.basic.language = agent::normalizeLanguage(*basic.language);
    }

    // subagent 开关 (yaml `subagent.enable`, 默认 true) 与 worktree 开关
    // (yaml `worktree.enable`, 默认 false): 布尔宽松档 (兼容 true/false, 1/0, yes/no, on/off)
    if (const auto v = agent::configBool(
            rootJson,
            agent::config_keys::kSubagentEnable,
            agent::ConfigKeyStyle::Yaml,
            agent::ConfigBoolRule::Lenient,
            "subagent.enable"
        );
        v.has_value()) {
        cfg.basic.enableSubagent = *v;
    }
    if (const auto v = agent::configBool(
            rootJson,
            agent::config_keys::kWorktreeEnable,
            agent::ConfigKeyStyle::Yaml,
            agent::ConfigBoolRule::Lenient,
            "worktree.enable"
        );
        v.has_value()) {
        cfg.basic.worktreeEnable = *v;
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
    const auto doc = yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars);
    if (const auto host = agent::configString(
            doc,
            agent::config_keys::kServerHost,
            agent::ConfigKeyStyle::Yaml
        );
        host.has_value() && !host->empty()) {
        cfg.server.host = *host;
    }
    if (const auto pub = agent::configBool(
            doc,
            agent::config_keys::kServerAgentPublic,
            agent::ConfigKeyStyle::Yaml,
            agent::ConfigBoolRule::Lenient,
            "server.agentServer.public"
        );
        pub.has_value()) {
        cfg.server.agentPublic = *pub;
    }
    if (const auto password = agent::configString(
            doc,
            agent::config_keys::kServerAgentPassword,
            agent::ConfigKeyStyle::Yaml
        );
        password.has_value()) {
        cfg.server.agentPassword = *password;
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
    const auto doc = yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars);
    if (const auto v = agent::configInt(
            doc,
            agent::config_keys::kEventWaitTimeoutMs,
            agent::ConfigKeyStyle::Yaml,
            "event.wait_timeout_ms",
            0
        );
        v.has_value()) {
        cfg.event.waitTimeoutMs = *v;
    }
    if (const auto v = agent::configBool(
            doc,
            agent::config_keys::kEventAllowHeadlessTurn,
            agent::ConfigKeyStyle::Yaml,
            agent::ConfigBoolRule::Lenient,
            "event.allow_headless_turn"
        );
        v.has_value()) {
        cfg.event.allowHeadlessTurn = *v;
    }
    if (const auto delivery = agent::configString(
            doc,
            agent::config_keys::kEventDelivery,
            agent::ConfigKeyStyle::Yaml
        );
        delivery.has_value()) {
        const auto val = utilxx_base::toLower(*delivery);
        if (agentxx::agent::InputDelivery::known(val) && val != "collect") {
            cfg.event.delivery = val;
        } else {
            XX_LOGW(
                "[Config] Warning: unknown event.delivery '{}' (next-step|inject|next-turn|none), "
                "keeping default {}",
                val,
                cfg.event.delivery
            );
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
    const auto doc = yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars);
    if (const auto v = agent::configInt(
            doc,
            agent::config_keys::kSessionViewWindowMessages,
            agent::ConfigKeyStyle::Yaml,
            "session.view_window_messages",
            0
        );
        v.has_value()) {
        cfg.session.viewWindowMessages = *v;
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
    // 异步任务 (yaml `async_work` 块):
    // - enable:               是否启用后台任务 (默认 true; 关 = 委派同步执行)
    // - max_concurrent:       每队列并发额度 (默认 3; 唯一的并发约束)
    // - interrupt_policy:     权限询问/中断处理策略 bubble|deny|allow (默认 bubble)
    // - session_store:        后台任务会话是否写入磁盘 (默认 false)
    // 开关与数字的取值规则在 config_map.h (布尔宽松档 / 整数带下限), 告警带字段名
    const auto doc = yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars);
    if (const auto v = agent::configBool(
            doc,
            agent::config_keys::kAsyncWorkEnable,
            agent::ConfigKeyStyle::Yaml,
            agent::ConfigBoolRule::Lenient,
            "async_work.enable"
        );
        v.has_value()) {
        cfg.asyncWork.enable = *v;
    }
    if (const auto v = agent::configBool(
            doc,
            agent::config_keys::kAsyncWorkSessionStore,
            agent::ConfigKeyStyle::Yaml,
            agent::ConfigBoolRule::Lenient,
            "async_work.session_store"
        );
        v.has_value()) {
        cfg.asyncWork.sessionStore = *v;
    }
    if (const auto v = agent::configInt(
            doc,
            agent::config_keys::kAsyncWorkMaxConcurrent,
            agent::ConfigKeyStyle::Yaml,
            "async_work.max_concurrent",
            1
        );
        v.has_value()) {
        cfg.asyncWork.maxConcurrent = static_cast<size_t>(*v);
    }
    if (const auto policyText = agent::configString(
            doc,
            agent::config_keys::kAsyncWorkInterruptPolicy,
            agent::ConfigKeyStyle::Yaml
        );
        policyText.has_value()) {
        const auto val = utilxx_base::toLower(*policyText);
        if (val == "bubble" || val == "deny" || val == "allow") {
            cfg.asyncWork.interruptPolicy = val;
        } else {
            XX_LOGW(
                "[Config] Warning: unknown async_work.interrupt_policy '{}' "
                "(bubble|deny|allow), keeping default {}",
                val,
                cfg.asyncWork.interruptPolicy
            );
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
    // 开发者模式 (yaml `dev_mode`, 默认 false; 顶层标量键): 与 FFI 的 devMode 共用映射层
    // - 开启时才收集"记录数据" (功能埋点调用统计 / 通知派发记录 / 成功调用日志);
    //   启动时读取后冻结, 只控制记录收集, 不改变任何行为
    const auto basic = agent::readAgentBasicKeys(
        yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars),
        agent::ConfigKeyStyle::Yaml
    );
    if (basic.devMode.has_value()) {
        cfg.basic.devMode = *basic.devMode;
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
    // 权限配置 (permission 块: mode / whitelist / blacklist):
    // 与 FFI 的 permissionMode / permissionAllowPaths / permissionDenyPaths 共用映射层
    const auto perm = agent::readAgentPermissionKeys(
        yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars),
        agent::ConfigKeyStyle::Yaml
    );
    if (perm.mode.has_value()) {
        cfg.permission.mode = *perm.mode;
    }
    cfg.permission.whitelist = perm.allowPaths;
    cfg.permission.blacklist  = perm.denyPaths;
}

/// 解析 plugin 段: plugin.list 条目、thread_pool_workers 与 plugin.mount
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parsePluginSections(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
) {
    // 插件条目与 thread_pool_workers 由共用的映射层读取 (见 config_map.h):
    // - 条目字段与 FFI 的 plugins 同一张键名表: path 必填 (builtin://<name> 为内置编译插件;
    //   只写 name 时等价 builtin://<name>), enabled 默认 true, sides 不写 = 两端都挂载,
    //   args 原样保存 (标量已展开 ${VAR}), config 为插件配置文件/目录
    // - thread_pool_workers: 一个端只有一个池, 插件阻塞工作 / dlopen / 工具 offload /
    //   会话加载共用; 两端同值 (>= 1)
    const auto doc = yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars);
    cfg.plugin.list    = agent::readAgentPlugins(doc, agent::ConfigKeyStyle::Yaml);
    if (const auto workers = agent::configInt(
            doc,
            agent::config_keys::kPluginThreadPoolWorkers,
            agent::ConfigKeyStyle::Yaml,
            "plugin.thread_pool_workers",
            1
        );
        workers.has_value()) {
        cfg.plugin.threadPoolWorkers = static_cast<size_t>(*workers);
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
            if (std::find(cfg.plugin.mountList.begin(), cfg.plugin.mountList.end(), name)
                == cfg.plugin.mountList.end()) {
                cfg.plugin.mountList.push_back(name);
            }
            if (node["args"] && node["args"].IsMap()) {
                cfg.plugin.mountArgs[name]
                    = yamlToJsonResolveEnv(node["args"], dotEnvVars, overrideEnvVars);
            }
        };
        if (mountNode.IsSequence()) {
            cfg.plugin.mountPolicy = agent::PluginMountPolicy::Listed;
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
                if (const auto policy = agent::pluginMountPolicyFromText(val); policy.has_value()) {
                    cfg.plugin.mountPolicy = *policy;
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
                               cfg.plugin.mountList.begin(),
                               cfg.plugin.mountList.end(),
                               name
                           )
                               == cfg.plugin.mountList.end()) {
                        cfg.plugin.mountList.push_back(name);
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
