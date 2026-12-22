#pragma once

#include <cstddef>
#include <utility>
#include <vector>

namespace agentxx::client {

/// 消息列表头部裁掉若干条后, "这条记录指向的消息已被删掉" 的下标取值
inline constexpr size_t kTrimmedAway = static_cast<size_t>(-1);

/// 消息头部裁掉 count 条后, 原消息下标 index 的新值
/// 落在被删范围 ([0, count)) 里时返回 kTrimmedAway
inline size_t indexAfterHeadTrim(size_t index, size_t count) noexcept {
    return index < count ? kTrimmedAway : index - count;
}

/// 按消息头部裁剪平移一张命中表: 下标减去 count, 指向被删消息的记录丢弃
/// - 命中表在下一帧渲染重建之前仍参与点击判定, 必须跟着消息下标一起前移
/// - 命中表的下标平移只走本函数, 各组件不再各自写前移与删除的循环
/// - indexOf(record) 取记录里的消息下标; setIndex(record, index) 写回新下标
template<class Record, class IndexOf, class SetIndex>
void trimHeadHits(std::vector<Record>& records, size_t count, IndexOf indexOf, SetIndex setIndex) {
    if (count == 0 || records.empty()) {
        return;
    }
    size_t kept = 0;
    for (size_t i = 0; i < records.size(); ++i) {
        const size_t shifted = indexAfterHeadTrim(static_cast<size_t>(indexOf(records[i])), count);
        if (shifted == kTrimmedAway) {
            continue;
        }
        if (kept != i) {
            records[kept] = std::move(records[i]);
        }
        setIndex(records[kept], shifted);
        ++kept;
    }
    records.resize(kept);
}

} // namespace agentxx::client
