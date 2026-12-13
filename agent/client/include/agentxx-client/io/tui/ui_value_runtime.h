#pragma once

/// 每帧值在终端的求值
///
/// 文档里的值位置写成 `{"kind": …}` 节点时，解析结果只保留节点原文
/// （`pluginxx::ui::Item::valueNodes`），字段仍是声明的字面量。绘制前把这一帧的值
/// 算出来写回字段，再走既有渲染，因此渲染代码不需要知道节点。
///
/// 规则：
/// - 节点原文只解析一次（按 `属性名@节点原文` 缓存），之后每帧只求值；
/// - 时间基准按节点第一次出现算：`tween` / `lfo` 从 0 开始，界面重画不影响进度，
///   节点消失一段时间后再出现会从头开始；`smooth` 的上一次输出保存在缓存里；
/// - `source` 节点在终端取不到值（客户端没有广播缓存，广播变化由 agent 端重新求值
///   后整份文档推下来），因此按节点自己的 `fallback` 求值，值不随时间变化；
/// - 求得的值只影响这一次绘制，不改解析结果本身。
///
/// 只在界面线程调用（渲染与绘制都在界面线程）。
#include "pluginxx/ui/item.h"
#include "pluginxx/ui/value_node.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace agentxx {
namespace client {

/// 一份每帧值的求值状态
///
/// 终端里所有界面共用一份：节点原文相同的两处写法取到相同的值，`smooth` 也就共用
/// 同一份上一次输出。文档结构变化后不再出现的节点在一段时间后丢掉。
class UiValueRuntime {
public:

    /// 求这一帧的值并写回 `items`（含子块、列表项的自定义内容）
    ///
    /// - `nowMs`：单调递增的毫秒数，见 [uiFrameNowMs]；
    /// - 返回是否至少有一个每帧节点被求值（调用方据此决定要不要继续按帧重画）。
    bool applyFrame(std::vector<pluginxx::ui::Item>& items, int64_t nowMs);

    /// 丢掉全部缓存（退出或需要让全部动画从头开始时调用）
    void reset();

private:

    /// 一个节点原文的求值状态
    struct Entry {
        pluginxx::ui::ValueProgram program;  ///< 解析一次，之后每帧求值
        int64_t                     firstMs = 0; ///< 第一次出现的时刻（tween / lfo 的零点）
        int64_t                     lastMs  = 0; ///< 上一帧的时刻（smooth 的间隔）
        int64_t                     seenMs  = 0; ///< 最后一次用到的时刻（清理用）
    };

    /// 取（必要时创建）一个节点的状态
    Entry* entryOf(const std::string& key, const std::string& nodeJson, int64_t nowMs);

    /// 丢掉长时间没出现的节点
    void prune(int64_t nowMs);

    std::unordered_map<std::string, Entry> entries_;
    int64_t                                lastPruneMs_ = 0;
};

/// 终端共用的求值状态
UiValueRuntime& uiValueRuntime();

/// 当前时刻（毫秒，从程序启动算起，只用于求每帧值）
int64_t uiFrameNowMs();

} // namespace client
} // namespace agentxx
