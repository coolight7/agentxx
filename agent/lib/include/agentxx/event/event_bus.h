#pragma once

#include "agentxx/util/exception.h"
#include "agentxx/verify/extension_module.h"
#include "agentxx/verify/runtime.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/async_offload.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/container_util.h"
#include "utilxx_base/log.h"
#include <any>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <typeinfo>
#include <utility>
#include <vector>

namespace agentxx {
namespace events {

/// 仅用作 EventStream<> 模板参数的类型擦除基类
/// - 所有具体事件流都是 EventStream<T> 或 RequestResponseStream<TReq,TResp>
/// - EventBus 只持有 shared_ptr<EventStreamInterface> 以做类型无关的注册表
/// - 存储 elementType_ (typeid) 供 EventBus::get/getRR 校验类型一致性, 防 UB
class EventStreamInterface {
public:

    std::string           name;
    const std::type_info& elementType_;

    EventStreamInterface(std::string_view in_name, const std::type_info& elementType);
    virtual ~EventStreamInterface() = default;
};

/// 单个订阅者: 收到 data 后执行 handle
/// - execHit: 剩余触发次数; >=1 为有限订阅, ==0 为常驻订阅
template<typename _DATA_TYPE>
struct EventSubscription {
    size_t                                                  id      = 0;
    int                                                     execHit = 0; // 0 = 常驻
    std::function<asio::awaitable<void>(const _DATA_TYPE&)> handle;
};

/// 单向强类型事件流: publish -> 顺序派发到每个订阅者
template<typename _DATA_TYPE>
class EventStream : public EventStreamInterface {
public:

    using DataType = _DATA_TYPE;
    using Handler  = std::function<asio::awaitable<void>(const _DATA_TYPE&)>;

private:

    size_t                                          insertId_ = 0;
    std::map<size_t, EventSubscription<_DATA_TYPE>> listeners_{};

public:

    EventStream(std::string_view in_name) :
        EventStreamInterface(in_name, typeid(_DATA_TYPE)) {}

    /// 订阅事件; execHit==0 表示常驻订阅, >0 表示触发 N 次后自动移除
    /// 返回订阅 id, 供 unsubscribe 使用
    size_t subscribe(Handler handle, int execHit = 0) {
        assert(handle);
        assert(execHit >= 0);
        auto id        = ++insertId_;
        listeners_[id] = EventSubscription<_DATA_TYPE>{
            .id      = id,
            .execHit = execHit,
            .handle  = std::move(handle)
        };
        return id;
    }

    bool unsubscribe(size_t id) {
        auto it = listeners_.find(id);
        if (it == listeners_.end()) {
            return false;
        }
        listeners_.erase(it);
        return true;
    }

    /// 当前是否有订阅者
    /// - 供高频发布方 (如 EventBridge 每 token 一次) 在 co_spawn/构造事件前跳过空流,
    ///   避免无处理者的协程创建与事件构造开销
    bool hasListeners() const noexcept {
        return !listeners_.empty();
    }

    /// 发布事件: 顺序派发到每个订阅者
    /// - 单 io_context 协作式调度, 顺序派发在每个 co_await 挂起点让出,
    ///   足够公平且语义清晰; 真并发由 RequestResponseStream 的 co_spawn 承担
    /// - 单个订阅者异常被捕获并记录, 不中断其他订阅者
    /// - execHit>0 的有限订阅: 递减后 <=0 在派发后移除; 常驻 (execHit==0) 不动
    asio::awaitable<void> publish(const _DATA_TYPE& data) {
        if (listeners_.empty()) {
            co_return;
        }
        // 暂存当前订阅者, 避免派发过程中 map 迭代器失效
        // - 有限订阅 (execHit>0) 的递减/移除放在派发**之后** (见下方),
        //   此处只快照, 不改动 listeners_
        auto snapshot = std::vector<EventSubscription<_DATA_TYPE>>{};
        snapshot.reserve(listeners_.size());
        for (auto& entry : listeners_) {
            snapshot.push_back(entry.second);
        }

        // 派发给一个订阅者 (监听者异常只记录, 不中断其他订阅者)
        auto dispatchOne = [&](const EventSubscription<_DATA_TYPE>& sub) -> asio::awaitable<void> {
            co_await agentxx::util::catchErrorAsync<bool>(
                [&]() -> asio::awaitable<bool> {
                    co_await sub.handle(data);
                    co_return true;
                },
                [&](std::string errinfo) -> asio::awaitable<bool> {
                    XX_LOGE("EventStream `{}` listener exception: {}", name, errinfo);
                    co_return false;
                }
            );
        };

        // 受检扩展模块（verify::ExtensionModule）的分发计划: 名单在派发开始时固定,
        // 一次只取一位 (取出的要先离开才能取下一位), 派发完关闭计划
        // - 编译开关关闭时不做计划检查, 直接按快照顺序派发
        if constexpr (verify::kRuntimeChecks) {
            verify::DispatchPlan plan;
            auto                 listenerIds = std::vector<uint32_t>{};
            listenerIds.reserve(snapshot.size());
            for (const auto& sub : snapshot) {
                listenerIds.push_back(static_cast<uint32_t>(sub.id));
            }
            if (verify::plan_dispatch(plan, std::move(listenerIds)) != verify::Code::Ok) {
                co_return;
            }

            std::optional<uint32_t> next;
            while (verify::next_listener(plan, next) == verify::Code::Ok && next.has_value()) {
                for (const auto& sub : snapshot) {
                    if (static_cast<uint32_t>(sub.id) != *next) {
                        continue;
                    }
                    co_await dispatchOne(sub);
                    break;
                }
                (void)verify::leave_listener(plan, *next);
            }
            (void)verify::close_plan(plan);
        } else {
            for (const auto& sub : snapshot) {
                co_await dispatchOne(sub);
            }
        }

        // 派发完成后才递减/移除有限订阅 (execHit>0):
        // - 若在派发前递减, 中途因外层取消提前退出时剩余订阅者的次数已被扣掉,
        //   表现为"少执行一次就消失"
        // - 派发期间订阅者可能自行 unsubscribe, 故按 id 重新查找后再处理
        for (auto& sub : snapshot) {
            if (sub.execHit <= 0) {
                continue;
            }
            auto found = listeners_.find(sub.id);
            if (found == listeners_.end()) {
                continue;
            }
            if (--found->second.execHit <= 0) {
                listeners_.erase(found);
            }
        }
    }
};

/// 请求-响应事件流: 用于 HIL (interrupt/permission) 与 subagent 委派
/// - request() 在调用协程内挂起, 直到 registerServer 端 respond 或超时
/// - correlationId 关联 request 与 response
/// - 每个待响应请求持有一个 channel<TResp> 作为结果槽
template<typename _REQ_TYPE, typename _RESP_TYPE>
class RequestResponseStream : public EventStreamInterface {
public:

    using RequestType  = _REQ_TYPE;
    using RespType = _RESP_TYPE;
    using ServerHandler
        = std::function<asio::awaitable<RespType>(const RequestType& req, size_t correlationId)>;

private:

    std::atomic_size_t              correlationSeq_{0};
    std::atomic_size_t              serverId_{0};
    std::atomic_size_t              rrIndex_{0};
    std::map<size_t, ServerHandler> servers_{}; // <serverId, handler>

public:

    RequestResponseStream(std::string_view in_name) :
        EventStreamInterface(in_name, typeid(std::pair<_REQ_TYPE, _RESP_TYPE>)) {}

    /// 注册服务端处理者; 返回 serverId
    /// - 同一 topic 可多 server 注册, request 轮询派发
    size_t registerServer(ServerHandler handler) {
        assert(handler);
        auto id      = ++serverId_;
        servers_[id] = std::move(handler);
        return id;
    }

    bool unregisterServer(size_t serverId) {
        auto it = servers_.find(serverId);
        if (it == servers_.end()) {
            return false;
        }
        servers_.erase(it);
        return true;
    }

    /// 当前注册的 server 数量 (主要用于测试: 验证重注册不累积 handler)
    size_t serverCount() const {
        return servers_.size();
    }

    /// 发起请求并等待响应
    /// - timeout 到期返回 unexpected, timeout <= 0 表示不限制 (无限等待, 默认)
    /// - 同一 io_context 单线程运行, servers_ 无需加锁
    /// - return (resp/error)
    asio::awaitable<std::expected<RespType, std::string>>
        request(RequestType req, std::chrono::milliseconds timeout = std::chrono::milliseconds{0}) {
        if (servers_.empty()) {
            co_return std::unexpected{
                fmt::format("RequestResponseStream `{}` request: no server registered", name)
            };
        }

        auto   correlationId = ++correlationSeq_;
        size_t idx           = rrIndex_.fetch_add(1, std::memory_order_relaxed) % servers_.size();
        auto   serverIt      = servers_.begin();
        std::advance(serverIt, idx);
        auto handler = serverIt->second;

        auto out = co_await agentxx::util::catchErrorToUnexpectedAsync<RespType>(
            [&]() -> asio::awaitable<std::expected<RespType, std::string>> {
                auto result = co_await utilxx::asyncWithTimeout<RespType>(
                    [&]() -> asio::awaitable<RespType> {
                        co_return co_await handler(req, correlationId);
                    },
                    timeout
                );
                co_return std::expected<RespType, std::string>{std::move(result)};
            }
        );
        if (false == out.has_value()) {
            XX_LOGE("RequestResponseStream `{}` request await failed: {}", name, out.error());
        }
        co_return out;
    }
};

/// 定时器事件流: 订阅时指定延迟, 延迟到点后触发一次
/// - 注意: 可能为临时对象 (EventBus::timer<T>() 返回值), 协程不捕获 this
template<typename _DATA_TYPE>
class TimerEventStream {
public:

    using Handler = std::function<asio::awaitable<void>(const _DATA_TYPE&)>;

private:

    asio::any_io_executor executor_;
    std::string           name_;
    std::atomic_size_t    timerSeq_{0};

public:

    explicit TimerEventStream(asio::any_io_executor ex, std::string name = "TimerEventStream") :
        executor_(ex),
        name_(std::move(name)) {}

    /// 注册一次性定时器: delay 后触发 handler(data); 返回定时器 id
    /// - 在 executor_ 上 co_spawn 独立协程, 不阻塞调用者
    /// - 注意: TimerEventStream 可能为临时对象, 协程不捕获 this,
    ///   仅捕获 executor 副本与日志用的 name
    /// - 额外支持 weak 捕获: 若 handler 捕获 weak_ptr<Session/Bus> 等生命周期敏感对象,
    ///   协程内会先 lock(), 失败则静默跳过, 避免 detached 协程悬空
    /// - 支持两类回调: void()/awaitable<void>(), 前者同步执行更高效
    size_t once(std::chrono::milliseconds delay, Handler handle, _DATA_TYPE data = _DATA_TYPE{}) {
        assert(handle);
        auto id         = ++timerSeq_;
        auto ex         = executor_;
        auto streamName = name_;
        // 包装 handler 为 weak-safe: 若 handle 内含 weak_ptr, 由调用方在 lambda 内 lock 校验
        // 此处提供统一的异常隔离, 确保 detached 协程不会因外部对象析构而崩溃
        asio::co_spawn(
            ex,
            [id, delay, handle = std::move(handle), data = std::move(data), streamName](
            ) -> asio::awaitable<void> {
                auto timer = asio::steady_timer(co_await asio::this_coro::executor, delay);
                // 定时器取消不抛异常, 仅返回 error_code, 此处忽略
                utilxx_base::AsioErrorCode ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                if (ec) {
                    co_return;
                }
                co_await agentxx::util::catchErrorAsync<bool>(
                    [&]() -> asio::awaitable<bool> {
                        co_await handle(data);
                        co_return true;
                    },
                    [&](std::string errmsg) -> asio::awaitable<bool> {
                        XX_LOGE(
                            "TimerEventStream `{}` id={} exception: {}",
                            streamName,
                            id,
                            errmsg
                        );
                        co_return false;
                    }
                );
            },
            asio::detached
        );
        return id;
    }

    /// weak-safe 便捷重载: handler 若捕获 weak_ptr, 在定时器触发时先尝试 lock, 失败则跳过
    template<typename T>
    size_t onceWeak(
        std::chrono::milliseconds                                                   delay,
        std::weak_ptr<T>                                                            weak,
        std::function<asio::awaitable<void>(std::shared_ptr<T>, const _DATA_TYPE&)> handler,
        _DATA_TYPE data = _DATA_TYPE{}
    ) {
        assert(handler);
        auto id         = ++timerSeq_;
        auto ex         = executor_;
        auto streamName = name_;
        asio::co_spawn(
            ex,
            [id, delay, weak, handler = std::move(handler), data = std::move(data), streamName](
            ) -> asio::awaitable<void> {
                auto timer = asio::steady_timer(co_await asio::this_coro::executor, delay);
                utilxx_base::AsioErrorCode ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                if (ec) {
                    co_return;
                }
                auto locked = weak.lock();
                if (!locked) {
                    co_return;
                }
                co_await agentxx::util::catchErrorAsync<bool>(
                    [&]() -> asio::awaitable<bool> {
                        co_await handler(std::move(locked), data);
                        co_return true;
                    },
                    [&](std::string errmsg) -> asio::awaitable<bool> {
                        XX_LOGE(
                            "TimerEventStream `{}` id={} exception: {}",
                            streamName,
                            id,
                            errmsg
                        );
                        co_return false;
                    }
                );
            },
            asio::detached
        );
        return id;
    }
};

/// EventBus: 按 topic 名注册/查找类型擦除的事件流
/// - 模块只依赖 EventBus + 事件类型头, 不互相可见
/// - 单 io_context 单线程运行, 内部表无需加锁
class EventBus {
public:

    explicit EventBus(asio::any_io_executor executor);

    asio::any_io_executor executor() const {
        return executor_;
    }

    /// 获取或创建一个单向事件流; 同 topic 同类型复用
    /// - 同 topic 被两处用不同类型注册/发布属调用方笔误: Debug 下断言暴露,
    ///   Release 下**不可** static_cast (类型双关 UB) —— 记录错误并返回进程级
    ///   占位空流 (无订阅者, publish 直接返回, 不会破坏内存)
    template<typename _DATA_TYPE>
    EventStream<_DATA_TYPE>& get(std::string_view topic) {
        auto it = streams_.find(topic);
        if (it == streams_.end()) {
            // 新建
            auto stream = std::make_shared<EventStream<_DATA_TYPE>>(topic);
            it          = utilxx_base::insertHeterogeneous(
                     streams_,
                     std::string{topic},
                     std::static_pointer_cast<EventStreamInterface>(stream)
            )
                     .first;
        } else if (it->second->elementType_ != typeid(_DATA_TYPE)) {
            assert(
                it->second->elementType_ == typeid(_DATA_TYPE)
                && "EventBus topic type mismatch: same topic used with different "
                   "EventStream<T> payload type"
            );
            XX_LOGE(
                "EventBus topic `{}` type mismatch (registered typeid={}, requested typeid={}); "
                "returning empty stream",
                topic,
                it->second->elementType_.name(),
                typeid(_DATA_TYPE).name()
            );
            return fallbackStream<_DATA_TYPE>();
        }
        return static_cast<EventStream<_DATA_TYPE>&>(*it->second);
    }

    /// 获取或创建一个请求-响应事件流
    /// - 类型不一致处理同 [get] (Release 下返回占位空流而非 UB 强转)
    template<typename _REQ_TYPE, typename _RESP_TYPE>
    RequestResponseStream<_REQ_TYPE, _RESP_TYPE>& getRR(std::string_view topic) {
        auto it = streams_.find(topic);
        if (it == streams_.end()) {
            auto stream = std::make_shared<RequestResponseStream<_REQ_TYPE, _RESP_TYPE>>(topic);
            it          = utilxx_base::insertHeterogeneous(
                     streams_,
                     std::string{topic},
                     std::static_pointer_cast<EventStreamInterface>(stream)
            )
                     .first;
        } else if (it->second->elementType_ != typeid(std::pair<_REQ_TYPE, _RESP_TYPE>)) {
            assert(
                it->second->elementType_ == typeid(std::pair<_REQ_TYPE, _RESP_TYPE>)
                && "EventBus topic type mismatch: same topic used with different "
                   "RequestResponseStream<Req,Resp> types"
            );
            XX_LOGE(
                "EventBus topic `{}` RR type mismatch (registered typeid={}, requested typeid={}); "
                "returning empty stream",
                topic,
                it->second->elementType_.name(),
                typeid(std::pair<_REQ_TYPE, _RESP_TYPE>).name()
            );
            return fallbackRRStream<_REQ_TYPE, _RESP_TYPE>();
        }
        return static_cast<RequestResponseStream<_REQ_TYPE, _RESP_TYPE>&>(*it->second);
    }

    /// 获取定时器事件流 (非类型擦除注册表成员, 每次返回临时对象即可)
    template<typename _DATA_TYPE>
    TimerEventStream<_DATA_TYPE> timer() {
        return TimerEventStream<_DATA_TYPE>{executor_};
    }

    bool remove(std::string_view topic);

    /// 单向发布
    template<typename _DATA_TYPE>
    asio::awaitable<void> publish(std::string_view topic, const _DATA_TYPE& data) {
        // 前缀订阅分派 (如插件事件转发)
        if (!prefixListeners_.empty()) {
            // 载荷仅在有前缀匹配时构造 std::any (其构造会拷贝 data, 如字符串
            // 可能触发堆分配); 无匹配 (绝大多数 topic) 时零开销
            std::optional<std::any> payload{};
            for (const auto& [_, sub] : prefixListeners_) {
                if (topic.size() >= sub.prefix.size()
                    && topic.compare(0, sub.prefix.size(), sub.prefix) == 0) {
                    if (false == payload.has_value()) {
                        payload.emplace(data);
                    }
                    sub.handler(topic, *payload);
                }
            }
        }
        // 完全 topic 匹配派发
        co_await get<_DATA_TYPE>(topic).publish(data);
    }

    /// 指定 topic 的单向事件流当前是否有订阅者
    /// - 模板类型参数用于校验类型一致 (同 get<>), 类型不匹配视为无订阅者
    /// - 供高频发布方在构造事件/co_spawn 前查询, 避免空流上的无效开销
    template<typename _DATA_TYPE>
    bool hasListeners(std::string_view topic) {
        auto it = streams_.find(topic);
        if (it == streams_.end()) {
            return false;
        }
        if (it->second->elementType_ != typeid(_DATA_TYPE)) {
            return false;
        }
        return static_cast<EventStream<_DATA_TYPE>&>(*it->second).hasListeners();
    }

    /// 请求-响应
    template<typename _REQ_TYPE, typename _RESP_TYPE>
    asio::awaitable<std::expected<_RESP_TYPE, std::string>> request(
        std::string_view          topic,
        _REQ_TYPE                 req,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{0}
    ) {
        co_return co_await getRR<_REQ_TYPE, _RESP_TYPE>(topic).request(std::move(req), timeout);
    }

    /// 订阅 topic 前缀 (如 "plugin."): 匹配的 publish 事件经回调转发
    /// - 载荷经 std::any 类型擦除传递, 回调须自行 any_cast 校验类型
    ///   (插件事件均为 std::string; 不匹配直接返回)
    /// - 回调在发布方线程 (io 线程) 同步调用, 须快速返回
    /// - 返回订阅 id (unlistenPrefix 用); 主程序生命周期内有效
    size_t listenPrefix(
        std::string_view                                                  prefix,
        std::function<void(std::string_view topic, const std::any& data)> handler
    ) {
        auto id              = ++nextPrefixListenerId_;
        prefixListeners_[id] = PrefixSub{std::string{prefix}, std::move(handler)};
        return id;
    }

    /// 取消前缀订阅
    bool unlistenPrefix(size_t id) {
        return prefixListeners_.erase(id) > 0;
    }

    /// 注册同线程同步服务函数 (如 token 计数)
    template<typename _FUNC_TYPE>
    void registerService(std::string_view topic, std::function<_FUNC_TYPE> func) {
        syncServices_[std::string{topic}] = std::any(std::move(func));
    }

    /// 注销同步服务函数
    bool unregisterService(std::string_view topic) {
        return syncServices_.erase(std::string{topic}) > 0;
    }

    /// 检查是否有注册的同步服务函数
    bool hasService(std::string_view topic) const {
        return syncServices_.find(topic) != syncServices_.end();
    }

    /// 调用同步服务函数, 若未注册或类型不匹配则返回 std::nullopt
    template<typename _FUNC_TYPE, typename... _ARGS>
    auto callService(std::string_view topic, _ARGS&&... args) const
        -> std::optional<typename std::invoke_result_t<std::function<_FUNC_TYPE>, _ARGS...>> {
        auto it = syncServices_.find(topic);
        if (it == syncServices_.end()) {
            return std::nullopt;
        }
        using FuncType = std::function<_FUNC_TYPE>;
        const auto* fn = std::any_cast<FuncType>(&it->second);
        if (!fn || !(*fn)) {
            return std::nullopt;
        }
        return (*fn)(std::forward<_ARGS>(args)...);
    }

private:

    /// 类型不匹配 topic 的进程级占位空流 (按类型各一份)
    /// - 函数局部 static: 线程安全初始化, 引用长期有效
    /// - 用于替代 Release 下不安全的 static_cast 类型双关: 该流无订阅者,
    ///   publish 立即返回; 订阅到它的回调收不到事件 (类型不一致本身就是笔误,
    ///   调用方已记 XX_LOGE)
    template<typename _DATA_TYPE>
    static EventStream<_DATA_TYPE>& fallbackStream() {
        static EventStream<_DATA_TYPE> stream{"<eventbus:topic-type-mismatch>"};
        return stream;
    }

    template<typename _REQ_TYPE, typename _RESP_TYPE>
    static RequestResponseStream<_REQ_TYPE, _RESP_TYPE>& fallbackRRStream() {
        static RequestResponseStream<_REQ_TYPE, _RESP_TYPE> stream{"<eventbus:topic-type-mismatch>"
        };
        return stream;
    }

    /// 前缀订阅项 (仅 io 线程读写)
    struct PrefixSub {
        std::string                                            prefix;
        std::function<void(std::string_view, const std::any&)> handler;
    };

    asio::any_io_executor                                                     executor_;
    std::map<std::string, std::shared_ptr<EventStreamInterface>, std::less<>> streams_{};
    std::map<size_t, PrefixSub>                                               prefixListeners_{};
    std::map<std::string, std::any, std::less<>>                              syncServices_{};
    size_t nextPrefixListenerId_ = 0;
};

} // namespace events

// 兼容别名
namespace event = events;

} // namespace agentxx
