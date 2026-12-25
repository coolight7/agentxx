#include "agentxx/agent/share_store_offload.h"

#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/store/value_store.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <exception>

namespace agentxx {
namespace util {

ShareStoreOffload offloadShareStoreIfOversized(
    const std::shared_ptr<agentxx::agent::AgentContext>& agentContext,
    std::string_view                                     sessionId,
    agentxx::store::StoreNamespace                       ns,
    std::string_view                                     text,
    size_t                                               limitLength
) {
    auto out = ShareStoreOffload{.text = std::string{text}};
    if (0 == limitLength || !agentContext || !agentContext->store || sessionId.empty()) {
        return out;
    }
    // 字节数不足阈值时不可能达到阈值字符数 (utf8 每字符至少 1 字节), 提前返回
    if (text.size() < limitLength) {
        return out;
    }

    // 按 utf8 字符数取截断片段:
    // - targetIndex = 第 limitLength 个字符之后的下标 (0 = 文本不足阈值字符数)
    // - lineCount = 片段内的换行数
    // - lastLineIndex = 片段内最后一个换行符的下标
    auto [targetIndex, lineCount, lastLineIndex]
        = utilxx_base::findIndexAndLastLineIndexByUtf8Length(text, limitLength);
    if (0 == targetIndex) {
        return out;
    }

    // 达到阈值: 原文存入当前会话的共享存储, 上下文里只保留片段
    // - 存储不可用 (没有会话库 / 写失败) 时 put 返回 0, 按未卸载处理: 分页只是省
    //   token 的优化, 不能让一条过长输入把整个轮次打断 (调用方拿到原文继续用)
    try {
        out.ref.id = agentContext->store->put(sessionId, ns, text);
        out.ref.ns = ns;
        if (0 == out.ref.id) {
            return ShareStoreOffload{.text = std::string{text}};
        }
        out.offloaded = true;

        const auto totalLineCount = utilxx_base::countLines(text);
        if (lastLineIndex > 0 && lastLineIndex >= targetIndex / 3) {
            // 按行截断后仍剩得下内容: 给出隐藏行号区间 (行号从 0 开始, 到总行数减 1),
            // 便于模型按行分页取回; lineCount 是显示出来的行数, 隐藏行数是其余的行
            const auto shownLineCount  = lineCount;
            const auto hiddenLineCount = totalLineCount - shownLineCount;
            if (hiddenLineCount > 0) {
                out.text = fmt::format(
                    R"_({}Use the `agentxx_share_store` tool to fetch the content by ID `{}`. Total {} lines, show {} lines [0, {}], hide {} lines [{}, {}].]
{}
...)_",
                    kOffloadHintPrefix,
                    out.ref.text(),
                    totalLineCount,
                    shownLineCount,
                    shownLineCount - 1,
                    hiddenLineCount,
                    shownLineCount,
                    totalLineCount - 1,
                    text.substr(0, lastLineIndex)
                );
            } else {
                // 片段里已经包含全部行: 没有隐藏行, 只报显示的行数
                out.text = fmt::format(
                    R"_({}Use the `agentxx_share_store` tool to fetch the content by ID `{}`. Total {} lines, show {} lines [0, {}], hide 0 lines.]
{}
...)_",
                    kOffloadHintPrefix,
                    out.ref.text(),
                    totalLineCount,
                    shownLineCount,
                    shownLineCount - 1,
                    text.substr(0, lastLineIndex)
                );
            }
        } else {
            // 内容集中在少数行 (例如只有一行但特别长): 按行截断几乎不剩内容,
            // 按字符截断并让模型用地址取全文
            out.text = fmt::format(
                R"_({}Use the `agentxx_share_store` tool to fetch the full content by ID {}. Total {} lines.]
{}...)_",
                kOffloadHintPrefix,
                out.ref.text(),
                totalLineCount,
                text.substr(0, targetIndex)
            );
        }
    } catch (const std::exception& e) {
        XX_LOGW("Share store offload failed ({} bytes): {}", text.size(), e.what());
        return ShareStoreOffload{.text = std::string{text}};
    }
    return out;
}

bool offloadToolResultIfOversized(
    const std::shared_ptr<agentxx::agent::AgentContext>& agentContext,
    const std::map<std::string, std::string>&            toolExtra,
    std::string_view                                     sessionId,
    agentxx::store::StoreNamespace                       ns,
    ToolResult&                                          result
) {
    if (!agentContext || sessionId.empty() || result.text.empty()) {
        return false;
    }
    // 用 find 读取 (operator[] 会在共享的 extra 表上插入缺失键); 缺失 = 未启用压缩
    const auto autoSummaryIt = toolExtra.find("autoSummaryOutput");
    if (autoSummaryIt == toolExtra.end() || autoSummaryIt->second != "true") {
        return false;
    }
    const size_t limitLength = agentContext->agentConfig
                                   ? agentContext->agentConfig->toolcallSummaryLimitOutputLength
                                   : 0;
    if (0 == limitLength || result.text.size() < limitLength) {
        return false;
    }
    auto offload
        = offloadShareStoreIfOversized(agentContext, sessionId, ns, result.text, limitLength);
    if (!offload.offloaded) {
        return false;
    }
    result.text = std::move(offload.text);
    return true;
}

} // namespace util
} // namespace agentxx
