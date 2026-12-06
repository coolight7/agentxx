/// 侧边栏「本地推理」栏：快照协议与渲染。
///
/// 数据只有一条来源：agent 侧把模型池与队列的当前状态整理成 `PanelSnapshot`，
/// 按主题 `plugin.agentxx_ggml_tav.panel` 发布；主程序把它原样转发给客户端，
/// client 侧订阅同名频道后重画面板。这里是两端共用的协议与画法：
/// - [panelSnapshotJson] / [parsePanelSnapshot]：快照 JSON（带结构版本 `v`）；
/// - [panelItemsOf]：把快照摆成组件项（每个模型一个折叠分组，默认折叠）。
///
/// 本文件不引用引擎与模型池头，client 侧只编它就能画面板。
#pragma once

#include "pluginxx/ui/item.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx_ggml_tav {

/// 快照结构版本。客户端遇到更高版本时当作"没有数据"，面板停在上一份。
constexpr int32_t kPanelSnapshotVersion = 1;

/// 侧边栏 `panel` 插槽上的内容 id 与标题
constexpr std::string_view kPanelId    = "agentxx_ggml_tav.models";
constexpr std::string_view kPanelTitle = "本地推理";

/// agent 侧发布快照的频道；client 侧订阅同名频道拿数据
constexpr std::string_view kPanelTopic = "plugin.agentxx_ggml_tav.panel";

/// 客户端请求重发快照的频道（client 端自己的族，服务端原样转到 agent 总线）
constexpr std::string_view kPanelRefreshTopic
    = "agentxx.client.plugin.agentxx_ggml_tav.refresh";

/// 模型行的点击动作（短名回本插件；参数 `{"id":"<模型名>"}`）
///
/// 模型行没有用 `Collapse`：折叠组件的前导 `+` / `-` 由客户端写死，而这里在模型
/// 正在推理时要把那个位置换成加载动画。所以行由一个带动作的 `Text` 画，展开状态
/// 由本插件自己记住。
constexpr std::string_view kPanelToggleAction = "ggml_tav.toggle";

/// 推理进行中时 agent 侧重推快照的间隔（也决定动画帧速率）
constexpr int32_t kPanelAnimationMs = 120;

/// 展开后的一行参数（标签与值都由 agent 侧整理好）
struct PanelDetail {
    std::string label;
    std::string value;
};

/// 一个模型在面板上的内容
struct PanelModelView {
    std::string              name;
    std::string              engine;   ///< llama-cpp / stable-diffusion-cpp / audio-cpp
    std::string              kind;     ///< text / image / asr / tts
    std::string              state;    ///< resident / loading / unloaded / error
    bool                     running = false; ///< 正在推理（行首显示加载动画）
    std::string              path;     ///< 配置里的模型路径（原样）
    std::string              error;    ///< 上次加载失败原因
    double                   estimatedMb = 0.0;
    std::vector<PanelDetail> details;  ///< 展开后的参数行
};

/// 面板的一份快照
struct PanelSnapshot {
    uint32_t tick = 0;

    // ---- 内存预算 ----
    double      budgetMb        = 0.0;
    double      residentMb      = 0.0;
    double      hostAvailableMb = 0.0;
    double      processRssMb    = 0.0;
    std::string policy;

    // ---- 任务队列 ----
    bool        queueRunning   = false;
    int32_t     queuePending   = 0;
    int32_t     queueMaxPending = 0;
    std::string queueCurrent; ///< 正在执行的任务名（空 = 空闲）
    int64_t     completed      = 0;
    int64_t     failed         = 0;
    std::string lastError;

    /// 配置解析时被忽略的条目与参数（只显示条数，详细说明在状态工具里）
    std::vector<std::string> configErrors;

    std::vector<PanelModelView> models;
};

/// 面板的交互状态（client 侧维护）
struct PanelViewState {
    /// 已展开的模型名（点一行切换）
    std::vector<std::string> expanded;
};

/// 结构体 → 快照 JSON 文本
std::string panelSnapshotJson(const PanelSnapshot& snapshot);

/// 快照 JSON 文本 → 结构体；版本更高或不是合法 JSON 时返回 false
bool parsePanelSnapshot(std::string_view json, PanelSnapshot& out);

/// 快照 → 面板组件项
///
/// - `hasData` 为 false（还没收到过快照）时只给一行等待提示；
/// - 每个模型一行：`+ 名字 · 状态 · 占用`（已展开时是 `-`）；模型正在推理时行首换成
///   加载动画（帧号取自快照的 `tick`），点行内任意位置折叠 / 展开；
/// - 展开后是参数键值对。
std::vector<pluginxx::ui::Item> panelItemsOf(
    const PanelSnapshot& snapshot,
    bool                 hasData,
    const PanelViewState& view = {}
);

/// 模型状态文案（未知状态原样返回）
std::string_view panelStateText(std::string_view state);

} // namespace agentxx_ggml_tav
