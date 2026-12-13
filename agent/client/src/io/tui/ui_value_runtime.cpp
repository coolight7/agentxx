#include "agentxx-client/io/tui/ui_value_runtime.h"

#include "utilxx_base/log.h"

#include <chrono>
#include <string_view>
#include <utility>

namespace agentxx {
namespace client {

namespace {

using pluginxx::ui::AttrNode;
using pluginxx::ui::Item;
using pluginxx::ui::SizeValue;
using pluginxx::ui::Value;

/// 节点多久没出现就丢掉状态（毫秒）: 弹窗反复开关时缓存不会越积越多
constexpr int64_t kEntryIdleMs = 10'000;

/// 清理间隔（毫秒）
constexpr int64_t kPruneIntervalMs = 1'000;

/// 同时保留的节点上限: 超过时整批丢掉重来（一份界面远小于这个数）
constexpr std::size_t kMaxEntries = 512;

/// 节点的值换算成尺寸（`percent` / `auto` 由节点的 `unit` 决定，其余按像素）
SizeValue sizeOf(const Value& value) {
    if (value.unit == "percent") {
        return SizeValue::percent(value.numberValue());
    }
    if (value.unit == "auto") {
        return SizeValue::autoValue();
    }
    return SizeValue::of(value.numberValue());
}

/// 把一个值写回块上对应的字段
///
/// 属性名见 `pluginxx::ui` 解析时的每帧值属性表（`value/text/color/visible/width/
/// height/size/gap/opacity/blur`）；这里不认识的属性直接忽略，渲染层本来也不用。
void writeAttr(Item& item, std::string_view attr, const Value& value) {
    if (attr == "text") {
        item.text = pluginxx::ui::TextValue::of(value.asText());
        return;
    }
    if (attr == "color") {
        item.color = value.asText();
        return;
    }
    if (attr == "visible") {
        item.visible = value.flag();
        return;
    }
    if (attr == "value") {
        item.value = value.numberValue();
        return;
    }
    if (attr == "opacity") {
        item.opacity = value.numberValue();
        return;
    }
    if (attr == "blur") {
        item.blur = value.numberValue();
        return;
    }
    if (attr == "width") {
        item.width = sizeOf(value);
        return;
    }
    if (attr == "height") {
        item.height = sizeOf(value);
        return;
    }
    if (attr == "size") {
        item.size = sizeOf(value);
        return;
    }
    if (attr == "gap") {
        item.gap    = sizeOf(value);
        item.hasGap = true;
    }
}

/// 收集一棵块树里的全部块（含子块、列表头尾、工具条、列表项的自定义内容）
void collectItems(std::vector<Item>& items, std::vector<Item*>& out) {
    for (Item& item : items) {
        out.push_back(&item);
        collectItems(item.children, out);
        collectItems(item.headerBlocks, out);
        collectItems(item.footerBlocks, out);
        collectItems(item.toolbar, out);
        for (auto& listItem : item.items) {
            collectItems(listItem.custom, out);
        }
    }
}

} // namespace

UiValueRuntime::Entry* UiValueRuntime::entryOf(
    const std::string& key,
    const std::string& nodeJson,
    int64_t            nowMs
) {
    const auto found = entries_.find(key);
    if (found != entries_.end()) {
        found->second.seenMs = nowMs;
        return &found->second;
    }
    if (entries_.size() >= kMaxEntries) {
        // 界面极少用到这么多节点: 整批丢掉比按时间淘汰更好懂，动画从头开始也不影响
        XX_LOGD("[tui] ui value: 节点数超过 {}，清空重来", kMaxEntries);
        entries_.clear();
    }
    Entry entry;
    entry.firstMs = nowMs;
    entry.lastMs  = nowMs;
    entry.seenMs  = nowMs;
    std::string error;
    utilxx_base::Json node;
    try {
        node = utilxx_base::Json::parse(nodeJson);
    } catch (const std::exception&) {
        error = "节点不是合法 JSON";
    }
    if (error.empty()) {
        entry.program.parse(node, &error);
    }
    if (!error.empty()) {
        // 解析失败时按"这个位置没有值"处理: 文本位置清空、其它位置保持字段原值
        XX_LOGW("[tui] ui value: 节点无效 ({}), 属性 {} 按没有值处理", error, key);
    }
    auto [it, _] = entries_.emplace(key, std::move(entry));
    return &it->second;
}

void UiValueRuntime::prune(int64_t nowMs) {
    if (nowMs - lastPruneMs_ < kPruneIntervalMs) {
        return;
    }
    lastPruneMs_ = nowMs;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (nowMs - it->second.seenMs > kEntryIdleMs) {
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
}

bool UiValueRuntime::applyFrame(std::vector<pluginxx::ui::Item>& items, int64_t nowMs) {
    std::vector<Item*> blocks;
    collectItems(items, blocks);
    bool animated = false;
    for (Item* item : blocks) {
        if (item->valueNodes.empty()) {
            continue;
        }
        for (const AttrNode& node : item->valueNodes) {
            // 同一份节点原文可能用在很多块上: 缓存按原文共用，`smooth` 也就共用一份状态
            const std::string key = node.attr + "@" + node.nodeJson;
            Entry*            entry = entryOf(key, node.nodeJson, nowMs);
            if (entry == nullptr || !entry->program.valid()) {
                // 节点无效: 文本位置清成空串，其它位置保持字段原值。不清掉原文的话
                // `TextValue::rawJson` 会把节点原文当文本画出来（见 entryOf 里的告警）
                if (node.attr == "text") {
                    item->text = pluginxx::ui::TextValue{};
                }
                continue;
            }
            pluginxx::ui::ValueEvalContext ctx;
            ctx.timeSec = static_cast<double>(nowMs - entry->firstMs) / 1000.0;
            ctx.dtSec   = static_cast<double>(nowMs - entry->lastMs) / 1000.0;
            // 时间回退（理论上不会发生）时按首帧处理，避免 dt 为负把 smooth 算反
            if (ctx.dtSec < 0.0) {
                ctx.dtSec = 0.0;
            }
            entry->lastMs = nowMs;
            const Value value = entry->program.evaluate(ctx);
            writeAttr(*item, node.attr, value);
            animated = true;
        }
    }
    prune(nowMs);
    return animated;
}

void UiValueRuntime::reset() {
    entries_.clear();
    lastPruneMs_ = 0;
}

UiValueRuntime& uiValueRuntime() {
    static UiValueRuntime runtime;
    return runtime;
}

int64_t uiFrameNowMs() {
    static const auto start = std::chrono::steady_clock::now();
    const auto        now   = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
}

} // namespace client
} // namespace agentxx
