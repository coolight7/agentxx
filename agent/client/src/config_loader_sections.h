#pragma once

#include "agentxx-client/config_loader.h"
#include "yaml-cpp/yaml.h"
#include <map>
#include <string>

namespace agentxx {
namespace client {

/// parseYamlConfigNode 的各配置段解析 (按 yaml 段分文件);
/// 只给 config_loader.cpp 生成 YamlAppConfig 用
namespace cfg_sections {

/// yaml 变量表 (.env 文件或 --env 文件解析出的键值)
using EnvVarMap = std::map<std::string, std::string>;

/// 解析 model 段: model.list 条目与 model.use 用途模型名
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseModelSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析 mcp 段: mcp.list 服务器条目
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseMcpSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析 skill / memory 两个路径列表段
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parsePathListSections(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析顶层选项: data_dir / work_dir / language / subagent / worktree
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseBasicOptions(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析 server 段: 监听地址与 /agent 服务凭据
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseServerSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析 event 段: 事件中心默认值 (watch 超时 / 无驱动端自驱 / 投递模式)
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseEventSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析 session 段: 展示历史常驻条数上限
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseSessionSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析 async_work 段: 后台任务开关 / 并发额度 / 中断策略 / 会话入库
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseAsyncWorkSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析顶层 dev_mode 开关
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parseDevModeOption(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析 permission 段: 询问处理模式与白名单/黑名单
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parsePermissionSection(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

/// 解析 plugin 段: plugin.list 条目、thread_pool_workers 与 plugin.mount
/// - 结果写入 cfg 的对应字段; root 是未合并的单层 yaml 根节点
void parsePluginSections(
    YamlAppConfig&    cfg,
    const YAML::Node& root,
    const EnvVarMap&  dotEnvVars,
    const EnvVarMap&  overrideEnvVars
);

} // namespace cfg_sections
} // namespace client
} // namespace agentxx
