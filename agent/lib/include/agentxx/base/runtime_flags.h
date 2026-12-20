#pragma once

namespace agentxx {
namespace base {

/// 开发者模式开关 (进程级全局标记, 默认关闭; 启动期读取配置后冻结)
///
/// - 开启时才收集各种"记录数据": 功能埋点调用统计 (asks/calls/errors/lastBy...)、
///   通知派发记录、功能埋点成功调用的一行 info 日志
/// - **只控制记录数据的收集, 不改变任何行为** (实现链 / 值缓存策略 / 超时 /
///   日志级别都不受影响)
/// - 关闭时热路径只多一次只读布尔判断, 不分配统计结构、不保留历史
/// - 放在 base 层: 功能埋点 (feature) 与配置 (agent) 两侧都读它, 但 feature 不能
///   反向依赖 agent; 配置侧以 `AgentConfigStatic::devMode` 引用同一个变量
inline bool devMode = false;

} // namespace base
} // namespace agentxx
