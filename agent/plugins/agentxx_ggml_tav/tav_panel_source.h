/// 侧边栏快照的数据来源：把配置、模型池与队列整理成 [PanelSnapshot]。
///
/// 只在 agent 侧使用（client 侧只解析 JSON 并画面板），所以这里可以直接引用
/// 模型池 / 队列 / 配置的头。
#pragma once

#include "tav_panel.h"
#include "tav_config.h"

#include <string>
#include <vector>

namespace agentxx_ggml_tav {

class ModelPool;
class TaskQueue;

/// 组装一份面板快照
///
/// - `models` 是面板要显示的模型表（基础配置 + 各次挂载追加的模型），顺序即面板顺序；
/// - `memory` / `devices` 只用来显示全局空闲释放时间与线程数；
/// - `hardware` 是末尾“硬件”一行的后端、设备序号与可选项；
/// - 每个模型的展开内容（参数、占用、最近使用）在这里整理成标签/值，客户端只负责摆放；
/// - `configErrors` 是配置解析时被忽略的条目与参数，面板只显示条数。
PanelSnapshot buildPanelSnapshot(
    const std::vector<ModelSpec>&   models,
    const MemoryPolicy&             memory,
    const DevicePolicy&             devices,
    const PanelHardware&            hardware,
    const ModelPool&                pool,
    const TaskQueue&                queue,
    const std::vector<std::string>& configErrors
);

} // namespace agentxx_ggml_tav
