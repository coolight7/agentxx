#include "agentxx-client/io/tui/content_cache.h"

namespace agentxx {
namespace client {

UiContentRender& UiContentCache::get(
    std::string_view                             contentKey,
    const UiContentKey&                          inputs,
    const std::function<void(UiContentRender&)>& build,
    bool*                                        rebuilt
) {
    // std::map 的节点地址稳定: 其它内容的插入/删除不会让已返回的引用失效
    auto it = entries_.find(contentKey);
    if (it == entries_.end()) {
        it = entries_.emplace(std::string{contentKey}, Entry{}).first;
    }
    Entry& entry = it->second;
    if (entry.valid && entry.inputs == inputs) {
        if (rebuilt != nullptr) {
            *rebuilt = false;
        }
        return entry.render;
    }
    if (rebuilt != nullptr) {
        *rebuilt = true;
    }
    entry.valid  = true;
    entry.inputs = inputs;
    // 先释放上一份元素 (它们不再被本内容使用) 与 markdown 渲染器, 再重建
    entry.render = UiContentRender{};
    ++entry.builds;
    if (build) {
        build(entry.render);
    }
    return entry.render;
}

const UiContentRender* UiContentCache::find(std::string_view contentKey) const {
    auto it = entries_.find(contentKey);
    return (it == entries_.end()) ? nullptr : &it->second.render;
}

void UiContentCache::erase(std::string_view contentKey) {
    entries_.erase(std::string{contentKey});
}

uint64_t UiContentCache::buildCount(std::string_view contentKey) const {
    auto it = entries_.find(contentKey);
    return (it == entries_.end()) ? 0 : it->second.builds;
}

} // namespace client
} // namespace agentxx
