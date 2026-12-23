#pragma once

/// 平台适配层接口 (`IPlatform`)
///
/// 调度层与平台层之间只有两个数据结构: [InboundEvent] (平台 → 调度层) 与
/// [OutboundMessage] (调度层 → 平台)。加新平台只需实现本接口, 调度层一行不改
/// (见 `resource/history/chatbot/plan.md` §4.1 / §13)。
///
/// 线程约定: 平台实现与调度层共用**同一条插件 io 线程** (见 `ChatbotEngine`),
/// 因此回调可以直接改调度状态; 唯一需要 post 的是主程序 io 线程上的通道事件回调。
#include "../chatbot_config.h"
#include "../chatbot_types.h"

#include "asio/any_io_executor.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace asio = ::boost::asio;

namespace agentxx {
namespace chatbot {

struct ChatbotNet;

/// 平台回调入口 (由调度层实现, 平台实现持有引用)
struct PlatformEventSink {
    /// 收到一条已规范化的消息
    std::function<void(InboundEvent)> onInbound;
    /// 连接状态变化 (原因用于日志与 `chatbot_status`)
    std::function<void(PlatformState, std::string)> onStateChanged;
};

/// 一个平台账号的连接
class IPlatform {
public:

    virtual ~IPlatform() = default;

    /// 平台类型 (`qq` / `fake` / 将来的 `wechat`)
    virtual std::string type() const = 0;

    /// 给人看的平台名 (拼进给模型的会话元信息与命令变量, 如 `QQ`)
    /// - 默认用类型名; 具体平台可覆写成自己的显示名
    virtual std::string displayName() const {
        return type();
    }

    virtual PlatformCaps caps() const = 0;

    /// 建连 (异步; 结果经 `sink` 体现)。返回 false 表示参数不可用 (缺凭证等)
    ///
    /// - 只能在插件 io 线程调用; 实现内部用 `ex` 上的定时器/协程推进
    virtual bool start(const AccountConfig& cfg, PlatformEventSink& sink) = 0;

    /// 断开并释放自管资源 (幂等)
    virtual void stop() = 0;

    /// 串行提交一条出站 (同会话顺序由调度层保证)
    ///
    /// - `done` 可能同步调用, 也可能稍后在该 io 线程上调用
    virtual void send(OutboundMessage msg, SendResultFn done) = 0;

    /// 下载一个入站附件并写回 `localPath` (失败时保留 `url`, 由模型自己拉)
    ///
    /// - 默认空实现 = 一律直给 URL (平台能力表里没有下载实现时)
    virtual void downloadAttachment(const std::string& accountId, MediaRef& ref) {
        (void)accountId;
        (void)ref;
    }

    /// 撤回一条自己发出的消息 (平台不支持时返回"不支持", 不抛异常)
    ///
    /// - `messageId`: 平台消息 id (`SendResult::platformMessageId`)
    /// - 多数平台有撤回时限 (QQ 为发送后 2 分钟内), 超时由平台拒绝
    /// - 默认实现返回不支持, 由具体平台覆写
    virtual RecallResult recallMessage(
        const std::string& accountId,
        ChatType           type,
        const std::string& chatId,
        const std::string& messageId
    ) {
        (void)accountId;
        (void)type;
        (void)chatId;
        (void)messageId;
        return RecallResult{
            .ok      = false,
            .reason  = "当前平台不支持撤回消息",
            .skipped = true,
        };
    }

    /// 连接状态与计数 JSON (`chatbot_status` 的数据源之一)
    virtual std::string statusJson() const = 0;

    /// 测试用: 已发出的出站记录 (JSON 数组文本; 不支持时返回 `[]`)
    ///
    /// - `clear`: 取完后清空
    /// - 真平台不实现 (没有可回看的记录); 假平台用它给测试与本地演示看结果
    virtual std::string debugOutbox(size_t limit, bool clear) {
        (void)limit;
        (void)clear;
        return "[]";
    }

    /// 主动发一条健康检查 (仅假平台/调试用, 默认空实现)
    virtual void poke() {}
};

/// 平台工厂: 按 `accounts[].type` 造一个连接
///
/// - `ex`: 插件 io 执行器 (定时器与协程挂它上面)
/// - `net`: 插件网络入口 (`<应用名>.net` 表; 平台不自己建连接)
/// - 不认识的类型返回 nullptr
std::unique_ptr<IPlatform> createPlatform(
    std::string_view     type,
    asio::any_io_executor ex,
    std::string_view     dataDir,
    const ChatbotNet*    net
);

} // namespace chatbot
} // namespace agentxx
