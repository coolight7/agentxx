#pragma once

#include "agentxx-client/config_loader.h"
#include "utilxx_base/json.h"

namespace agentxx {
namespace client {

/// parseYamlConfigNode 的各配置段解析 (按 yaml 段分文件);
/// 只给 config_loader.cpp 生成 YamlAppConfig 用
namespace cfg_sections {

/// 已展开 ${VAR} 的配置文档 (合并后的 yaml 根节点转成的 JSON)
/// - parseYamlConfigNode 只转换一次, 各段解析共用同一份文档;
///   段解析里不要再对 yaml 节点重新展开 (同一个缺失变量会重复告警很多次)
using ConfigDoc = utilxx_base::Json;

/// 解析 model 段: model.list 条目与 model.use 用途模型名
void parseModelSection(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析 mcp 段: mcp.list 服务器条目
void parseMcpSection(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析 skill / memory 两个路径列表段
void parsePathListSections(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析顶层选项: data_dir / work_dir / language / subagent / worktree
void parseBasicOptions(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析 server 段: 监听地址与 /agent 服务凭据
void parseServerSection(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析 event 段: 事件中心默认值 (watch 超时 / 无驱动端自驱 / 投递模式)
void parseEventSection(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析 verify 段: 受检模块运行时检查的等级与处理方式
void parseVerifySection(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析 session 段: 展示历史常驻条数上限
void parseSessionSection(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析 async_work 段: 后台任务开关 / 并发额度 / 中断策略 / 会话入库
void parseAsyncWorkSection(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析顶层 dev_mode 开关
void parseDevModeOption(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析 permission 段: 询问处理模式与白名单/黑名单
void parsePermissionSection(YamlAppConfig& cfg, const ConfigDoc& doc);

/// 解析 plugin 段: plugin.list 条目、thread_pool_workers 与 plugin.mount
void parsePluginSections(YamlAppConfig& cfg, const ConfigDoc& doc);

} // namespace cfg_sections
} // namespace client
} // namespace agentxx
