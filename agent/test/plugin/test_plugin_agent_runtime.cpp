/// test_plugin_agent_runtime —— 会话运行时接口表 (`agentxx.agent.runtime`) 全流程
///
/// 这一层验证的是"插件能挂自己的根, 在根上开关会话通道"这件事本身:
/// - **根**: 一份独立 `AgentConfig` (自定义提示词 / 工具白名单 / 插件挂载策略),
///   与内置会话互不影响;
/// - **通道**: 一个 `sessionId` 的驱动壳 (输入 / 事件 / 查询);
/// - **触发器 / 定时器**: 把事件或时间转成通道输入;
/// - **归属**: 插件禁用后根与通道整批回收。
///
/// 装置: 真实容器 (`AgentHost`) + 真实 IO 线程 + 真实 `LocalHostRuntime`。
/// 全部运行时动作都跑在**容器那条 io 线程**上 (与生产一致: 表入口经
/// `ioCallSyncKeep` 落到管理器绑定的 io 线程, 插件在自己的 `start` 里就在那条线程)。
/// "插件实例"是手工构造的伪实例 (与 `plugin_runtime` 模块同一手法): 运行时表只
/// 要求交给它一个有效的主程序视图, 不需要动态库。
///
/// 覆盖 (编号对应 docs/zh-cn/design/plugins.md §19.8):
/// 1 表头与版本门槛 / 2 无容器时不可用 / 3 根配置非法 / 4 挂根 → 开通道 → READY /
/// 5 自定义提示词与工具白名单生效 / 6 同 sessionId 冲突 / 7 输入与轮次事件 /
/// 8 清单与状态查询 / 9 两根两通道互不串话 / 10 根数预算 / 11 触发器三策略 /
/// 12 定时器 / 13 关通道与连带注销 / 14 禁用回收 / 15 卸载根
#include "agentxx-test/plugin/test_plugin_agent_runtime.h"
#include "agentxx-test/fixtures/plugin_thread_fixture.h"
#include "agentxx-test/fixtures/table_op.h"

#include "agentxx-test/fixtures/llm_simulator.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/middlewares/permission_group.h"
#include "agentxx/plugin/api/plugin_interface_meta.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/api/plugin_spec.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/tool_registry.h"
#include "agentxx/tools/tool.h"
#include "agentxx/util/tool_result.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/executor_work_guard.hpp"
#include "asio/io_context.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "asio/use_future.hpp"
#include "fmt/format.h"
#include "pluginxx/host/abi_util.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {
int g_rt_passed = 0;
int g_rt_failed = 0;
} // namespace

#define XX_TEST_PASSED g_rt_passed
#define XX_TEST_FAILED g_rt_failed

namespace agentxx::plugin {
/// 主程序 vtable 加载入口 (定义在 plugin_manager_vtable.cpp; `__vtable` 是它认识的
/// 特殊 IID)。伪实例据此拿到真实主程序视图, 从而直接驱动 C ABI 入口。
const void* PLUGINXX_CALL xx_query_interface(const PluginxxHost*, const PluginxxStringView* iid);
} // namespace agentxx::plugin

namespace agentxx {
namespace test {

namespace {

using namespace std::chrono_literals;
using agentxx::plugin::PluginString;
using agentxx::plugin::PluginStringView;

/// 取"临时字符串视图"的地址
///
/// 表入口的字符串参数是 `const PluginxxStringView*`; 直接写 `&PluginStringView::from(x)`
/// 是取临时量的地址 (不合法)。本包装把视图存进一个临时对象, `&arg` 给出它的地址,
/// 对象活到所在语句结束 —— 与入口"视图只在调用期间有效"的约定一致。
struct SvArg {
    PluginxxStringView view;

    SvArg(const char* s) noexcept : view(PluginStringView::fromCstr(s)) {}
    SvArg(std::string_view s) noexcept : view(PluginStringView::from(s)) {}

    const PluginxxStringView* operator&() const noexcept {
        return &view;
    }
};

/// 一次 runtime 表调用的结论
///
/// 表成员是**异步操作约定**: 受理即返回, 结论经完成回调交回。两个失败阶段要分开看:
/// - `!accepted`: 主程序没受理 (参数形状错 / 实例不可用), `error` 是受理阶段给的原因;
/// - `accepted && !ok`: 受理了但执行期失败, `error` 是业务原因 (形如 `<成员名>: invalid_argument`).
struct RuntimeReply {
    bool        accepted = false;
    bool        ok       = false;
    std::string text;  ///< 结果正文 (句柄 id 文本 / JSON; 失败时为空)
    std::string error; ///< 失败原因

    /// 结果正文当十进制 id 读 (通道 / 触发器 / 定时器 / 后台任务 id)
    int64_t id() const noexcept {
        int64_t value = 0;
        for (const char c : text) {
            if (c < '0' || c > '9') {
                continue;
            }
            value = value * 10 + (c - '0');
        }
        return value;
    }
};

/// 调一次 runtime 表成员并等到完成
///
/// 表成员是异步操作约定: 这里用测试专用的 [agentxx::test::tableOpWait]
/// (提交 + 完成回调 + 条件变量) 换取同步形状。
///
/// - `Member` 是表成员指针 (如 `&AgentxxPluginRuntimeInterface::mount_root`);
/// - 其余参数原样转发, 完成回调由本函数补在末尾。
template<auto Member, typename... Args>
RuntimeReply callRuntime(
    const PluginxxHost*               host,
    const AgentxxPluginRuntimeInterface*  rt,
    Args&&... args
) {
    const auto caps  = agentxx::plugin::AgentInterfaces::query(host);
    auto       tuple = std::make_tuple(std::forward<Args>(args)...);
    const auto res   = agentxx::test::tableOpWait(
        host,
        caps.cancel,
        caps.scheduler,
        [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) -> PluginxxOperatorHandle* {
            return std::apply(
                [&](auto&&... unpacked) {
                    return (rt->*Member)(host, unpacked..., cb, ud, err);
                },
                tuple
            );
        }
    );

    RuntimeReply reply;
    reply.accepted = res.accepted();
    reply.ok       = res.ok();
    if (reply.ok) {
        reply.text.assign(res.text());
    } else if (reply.accepted) {
        reply.error.assign(res.text());
    } else {
        reply.error = res.startError;
    }
    return reply;
}

/// 是否按某个原因失败 (`reason` 取 `agentxx::plugin::resultName` 的名字,
/// 如 `invalid_argument` / `not_found` / `conflict` / `limit_exceeded`)
bool failedWith(const RuntimeReply& reply, std::string_view reason) {
    return !reply.ok && reply.error.find(reason) != std::string::npos;
}

// ===========================================================================
// 事件收集
// ===========================================================================

/// 一条收集到的通道事件
struct CollectedEvent {
    int32_t     kind        = 0;
    int64_t     interruptId = 0;
    std::string text;
    std::string payload;
};

/// 通道事件收集器 (回调在容器 IO 线程; 用例协程读时加锁)
struct EventSink {
    mutable std::mutex          mutex;
    std::vector<CollectedEvent> events;

    void push(int32_t kind, int64_t interruptId, std::string_view text, std::string_view payload) {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(CollectedEvent{
            kind,
            interruptId,
            std::string{text},
            std::string{payload},
        });
    }

    size_t count(int32_t kind) const {
        std::lock_guard<std::mutex> lock(mutex);
        size_t                      hits = 0;
        for (const auto& item : events) {
            if (item.kind == kind) {
                ++hits;
            }
        }
        return hits;
    }

    /// 某一类事件的正文拼接 (增量类事件用)
    std::string textOf(int32_t kind) const {
        std::lock_guard<std::mutex> lock(mutex);
        std::string                 out;
        for (const auto& item : events) {
            if (item.kind == kind) {
                out += item.text;
            }
        }
        return out;
    }

    /// 某一类事件最后一条的载荷
    std::string payloadOf(int32_t kind) const {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = events.rbegin(); it != events.rend(); ++it) {
            if (it->kind == kind) {
                return it->payload;
            }
        }
        return {};
    }

    /// 某一类事件的载荷 JSON (缺失或解析失败返回空对象)
    utilxx_base::Json jsonOf(int32_t kind) const {
        const auto text = payloadOf(kind);
        if (text.empty()) {
            return utilxx_base::Json::object();
        }
        try {
            return utilxx_base::Json::parse(text);
        } catch (const std::exception&) {
            return utilxx_base::Json::object();
        }
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex);
        events.clear();
    }
};

/// 通道事件回调 (C ABI): 转发到 EventSink
void PLUGINXX_CALL onChannelEvent(void* user_data, const AgentxxPluginChannelEvent* event) {
    auto* sink = static_cast<EventSink*>(user_data);
    if (!sink || !event) {
        return;
    }
    sink->push(
        event->kind,
        event->interrupt_id,
        pluginxx::svToSv(event->text),
        pluginxx::svToSv(event->payload_json)
    );
}

// ===========================================================================
// 装置
// ===========================================================================

/// 测试用管理器: 把受保护的 `hostVtable` 暴露出来 (与 plugin_host_mount 同一手法)
struct TestHost : public agentxx::plugin::PluginManager {
    using agentxx::plugin::PluginManager::PluginManager;
    using agentxx::plugin::PluginManager::hostVtable;
};

/// 取插件侧的一张接口表
const void* queryTable(const PluginxxHost* host, const char* iid) {
    if (!host || !host->vtable || !host->vtable->query_interface) {
        return nullptr;
    }
    auto view = PluginStringView::fromCstr(iid);
    return host->vtable->query_interface(host, &view);
}

/// 伪插件实例: 只是为主程序视图提供一个实例对象 (与 `plugin_runtime` 的夹具同一做法)
std::shared_ptr<agentxx::plugin::PluginInstance> makeInstance(
    const std::shared_ptr<TestHost>& mgr,
    asio::any_io_executor            ex,
    std::string                      name
) {
    auto inst       = std::make_shared<agentxx::plugin::PluginInstance>(std::move(name));
    inst->self      = inst;
    inst->ownerSelf = inst;
    inst->manager   = mgr;

    // 主程序控制块: 交给插件的 host 视图必须有进程级稳定地址
    auto vtableIid    = PluginStringView::fromCstr("__vtable");
    inst->hostControl = pluginxx::PluginHostControl::create(
        inst,
        static_cast<const PluginxxHostVtable*>(
            agentxx::plugin::xx_query_interface(nullptr, &vtableIid)
        )
    );
    // 与 PluginManagerBase::makeLifetime 的加载语义一致: 实例登记所属运行时,
    // Operation 驱动器据此取 io executor 与线程标识
    const std::weak_ptr<pluginxx::PluginRuntime> runtime = mgr->runtime();
    inst->runtime                                       = mgr->runtime();
    inst->lifetime                                      = std::make_shared<pluginxx::InstanceLifetime>(
        ex,
        inst->name,
        1,
        [runtime](std::function<void()> fn) {
            if (auto state = runtime.lock()) {
                return pluginxx::enqueueRuntimeAction(state, std::move(fn), true);
            }
            return false;
        }
    );
    inst->lifetime->setState(pluginxx::PluginInstanceState::Ready);
    inst->enabled = true;
    // 登记进实例表: 禁用/卸载路径按名字找它
    mgr->plugins_[inst->name] = inst;
    return inst;
}

/// 后台工具任务的目标工具: 固定返回一段文本
class RuntimeProbeTool final : public agentxx::tools::XXToolBase {
public:

    explicit RuntimeProbeTool(std::weak_ptr<agentxx::agent::AgentContext> in_ctx) :
        XXToolBase("probe_tool", std::move(in_ctx), false, false, 0, false, false) {}

    neograph::ChatTool get_definition() const override {
        return {
            get_name(),
            "Probe tool for the background task tests.",
            neograph::json::parse(R"({"type":"object","properties":{}})")
        };
    }

    asio::awaitable<agentxx::util::ToolResult>
        execute_async(const utilxx_base::Json& arguments) override {
        (void)arguments;
        co_return agentxx::util::ToolResult::ok("probe ok");
    }
};

/// 造一份会话配置: 模型走本进程的模拟服务, 不写入磁盘
std::shared_ptr<agentxx::agent::AgentConfig>
    makeConfig(std::string_view baseUrl, std::string_view prompt) {
    auto cfg = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = std::string{baseUrl};
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "sim-model";
    cfg->availableModels["test-sim"] = cfg->model;
    cfg->currentModelName            = "test-sim";
    cfg->prompt.systemPrompt         = std::string{prompt};
    cfg->permissionMode              = agentxx::agent::PermissionMode::Pass;
    cfg->pluginMountPolicy           = agentxx::agent::PluginMountPolicy::None;
    cfg->enableSessionStore          = false;
    cfg->enableSubagent              = false;
    return cfg;
}

/// 根配置 JSON (`config_json` 的常见写法: 提示词 + 模型 + 工具白名单)
std::string rootConfigJson(std::string_view systemPrompt) {
    utilxx_base::Json j      = utilxx_base::Json::object();
    j["prompt"]              = utilxx_base::Json{{"systemPrompt", std::string{systemPrompt}}};
    j["model"]               = "test-sim";
    j["toolWhitelist"]       = std::vector<std::string>{"agentxx_share_store"};
    j["enableSessionStore"]  = false;
    return j.dump();
}

/// 等待条件成立 (容器 io 线程上轮转等待; 不用阻塞 sleep)
asio::awaitable<bool> waitUntil(
    asio::any_io_executor     ex,
    std::chrono::milliseconds timeout,
    std::function<bool()>     cond
) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) {
            co_return true;
        }
        asio::steady_timer timer(ex);
        timer.expires_after(std::chrono::milliseconds{10});
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_return cond();
}

/// 取一个字符串结果 (失败返回空串)
std::string takeString(const PluginxxHost* host, PluginxxString& out) {
    if (out.data == nullptr) {
        return {};
    }
    std::string text{out.data, static_cast<size_t>(out.size)};
    PluginString::free(host, &out);
    return text;
}

/// 从运行时清单里取某个根
utilxx_base::Json findRootJson(const utilxx_base::Json& runtime, std::string_view rootId) {
    if (!runtime.contains("roots") || !runtime["roots"].is_array()) {
        return utilxx_base::Json::object();
    }
    for (const auto& item : runtime["roots"]) {
        if (item.value("rootId", std::string{}) == rootId) {
            return item;
        }
    }
    return utilxx_base::Json::object();
}

/// 一次会话表调用的完成状态 (完成回调写入; 用例协程在 IO 线程上轮询等它落定)
struct SessionCallState {
    std::mutex  mutex;
    bool        done   = false;
    int32_t     status = PLUGINXX_OPERATOR_FAILED;
    std::string payload;
};

/// 会话表成员的完成回调 (可能从插件执行线程投递过来)
void PLUGINXX_CALL onSessionCallDone(void* ud, int32_t status, const PluginxxStringView* payload) {
    auto* state = static_cast<SessionCallState*>(ud);
    if (state == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    state->status = status;
    if (payload != nullptr && payload->data != nullptr && payload->size > 0) {
        state->payload.assign(payload->data, static_cast<size_t>(payload->size));
    }
    state->done = true;
}

/// 一次会话表调用的结论
struct SessionCallResult {
    bool        accepted = false;
    bool        ok       = false;
    std::string text;  ///< 成功时的 payload
    std::string error; ///< 失败原因 (受理失败写 error_out; 执行期失败是 payload)
};

/// 提交一次会话表调用, 在容器 IO 线程上等它完成
/// - 等待期间让出执行器 (定时器等下一轮): 协程型成员与模拟 LLM 都要靠它推进
/// - 同步型成员在 IO 线程上内联完成, 完成回调当场触发 (一样等得到)
template<typename Start>
asio::awaitable<SessionCallResult> callSessionOp(
    asio::any_io_executor     ex,
    const PluginxxHost*       host,
    Start&&                   start,
    std::chrono::milliseconds timeout = std::chrono::seconds{90}
) {
    auto           state = std::make_shared<SessionCallState>();
    PluginxxString err{};
    auto           handle = start(&onSessionCallDone, state.get(), &err);
    SessionCallResult result;
    if (handle == nullptr) {
        result.accepted = false;
        result.error    = takeString(host, err);
        co_return result;
    }
    result.accepted = true;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->done) {
                result.ok = state->status == PLUGINXX_OPERATOR_OK;
                if (result.ok) {
                    result.text = state->payload;
                } else {
                    result.error = state->payload;
                }
                break;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            result.error = "test: session table call did not complete in time";
            break;
        }
        asio::steady_timer timer(ex);
        timer.expires_after(std::chrono::milliseconds{5});
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_return result;
}

// ===========================================================================
// 用例主体 (全部在容器 io 线程上跑)
// ===========================================================================

asio::awaitable<void> runBody(
    const std::shared_ptr<asio::io_context>& io,
    std::string_view                         baseUrl
) {
    const auto ex = io->get_executor();

    // ---- 主程序级上下文: 会话配置的来源 (语言/模型/工作目录) ----
    // 只作为"配置来源"使用, 不需要真起一个 agent: 管理器与容器读它的配置与总线
    auto primaryCtx             = std::make_shared<agentxx::agent::AgentContext>();
    primaryCtx->agentConfig     = makeConfig(baseUrl, "You are a helpful assistant.");
    primaryCtx->bus             = std::make_shared<agentxx::events::EventBus>(ex);

    // ---- 通道事件槽 ----
    // 回调经插件执行线程投递, 可能晚于用例代码: 事件槽要先于 threads 声明,
    // 这样 threads 析构 (停插件线程) 之后事件槽才销毁, 迟到的回调不会写进已释放对象
    EventSink sinkA;
    EventSink again;
    EventSink victim;
    EventSink sinkC;

    // ---- 管理器 (在容器 io 线程上创建: setIoExecutor 记录的线程即这一条) ----
    // 生产同款线程模型: 插件代码跑在插件执行线程上 (声明在 mgr/host 之前 → 逆序析构时最后停)
    agentxx::test::PluginThreadFixture threads;
    XX_TEST_EXPECT_TRUE(threads.start("agentxx-test-agent-runtime"));
    auto mgr = std::make_shared<TestHost>(primaryCtx);
    mgr->setIoExecutor(ex);
    threads.attach(*mgr);
    primaryCtx->pluginManager      = mgr;
    primaryCtx->pluginManagerOwned = false;

    // ---- 容器: 每根一个 agent 实例, 共用这条 io 线程 ----
    // 根的插件管理器由工厂注入容器这一份 (否则 BaseAgent::init 会自建一份)
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx    = io;
    hostCfg.maxRoots = 2; ///< 本模块只给插件根留两个位置 (预算用例要够用)
    // 主上下文交给容器: 容器在 create 里就把它挂上, 插件 start 建根时需要
    hostCfg.primaryAgent = primaryCtx;
    hostCfg.agentFactory = [mgr](
                              std::shared_ptr<agentxx::agent::AgentConfig> cfg,
                              std::shared_ptr<asio::io_context>            ioCtx,
                              std::shared_ptr<agentxx::events::EventBus>   bus
                          ) -> std::shared_ptr<agentxx::agent::BaseAgent> {
        auto agent = std::make_shared<agentxx::agent::CodeAgent>(
            std::move(cfg),
            std::move(ioCtx),
            std::move(bus)
        );
        auto ctx   = agent->getContext();
        if (ctx) {
            ctx->pluginManager      = mgr;
            ctx->pluginManagerOwned = false;
        }
        return agent;
    };
    auto host = agentxx::agent::AgentHost::create(hostCfg);
    // 容器必须在这一步就把自己挂到主上下文上: 插件在 `start` 里就会建根,
    // 而 start 早于 attachRoot —— 这里不加任何手写注入, 用它验证容器自己做了这件事
    XX_TEST_EXPECT_TRUE(primaryCtx->host.lock() == host);

    auto                       inst = makeInstance(mgr, ex, "runtime_probe");
    const PluginxxHost*        hostView = inst->hostView();
    const AgentxxPluginRuntimeInterface* runtime
        = static_cast<const AgentxxPluginRuntimeInterface*>(
            queryTable(hostView, AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME)
        );

    // ===================== 1. 表头与版本门槛 =====================
    {
        XX_TEST_EXPECT_TRUE(hostView != nullptr);
        XX_TEST_EXPECT_TRUE(runtime != nullptr);
        if (runtime == nullptr) {
            co_return;
        }
        XX_TEST_EXPECT_EQ(runtime->version, AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_VERSION);
        XX_TEST_EXPECT_EQ(runtime->struct_size, uint32_t{sizeof(AgentxxPluginRuntimeInterface)});
        XX_TEST_EXPECT_TRUE(pluginxx::validateInterface<AgentxxPluginRuntimeInterface>(runtime) != nullptr);
        // 门槛: 版本不足或基线字节数不足都判空
        AgentxxPluginRuntimeInterface probe = *runtime;
        probe.version                   = AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_MIN_VERSION - 1;
        XX_TEST_EXPECT_TRUE(pluginxx::validateInterface<AgentxxPluginRuntimeInterface>(&probe) == nullptr);
        probe            = *runtime;
        probe.struct_size = AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_BASELINE_SIZE - 1;
        XX_TEST_EXPECT_TRUE(pluginxx::validateInterface<AgentxxPluginRuntimeInterface>(&probe) == nullptr);
        // 全部入口都在
        XX_TEST_EXPECT_TRUE(runtime->mount_root != nullptr);
        XX_TEST_EXPECT_TRUE(runtime->open_channel != nullptr);
        XX_TEST_EXPECT_TRUE(runtime->send_input != nullptr);
        XX_TEST_EXPECT_TRUE(runtime->register_trigger != nullptr);
        XX_TEST_EXPECT_TRUE(runtime->register_timer != nullptr);
    }

    // ===================== 1b. 后台任务入口 (v2 尾部追加) =====================
    // 结论: 4 个成员可用; 后台任务只跑工具 (spec 必须给 `tool_name`);
    // 任务能真跑完, 任务表/清单/取消都只能碰本实例提交的那几条 (别的插件看不到也取消不了)
    {
        XX_TEST_EXPECT_TRUE(runtime->submit_async_work != nullptr);
        XX_TEST_EXPECT_TRUE(runtime->cancel_async_work != nullptr);
        XX_TEST_EXPECT_TRUE(runtime->get_async_work != nullptr);
        XX_TEST_EXPECT_TRUE(runtime->list_async_work != nullptr);

        // 工具任务在创建者上下文的工具表里找工具: 准备一张注册表与一个测试工具
        if (!primaryCtx->sessions) {
            primaryCtx->sessions = std::make_shared<agentxx::agent::SessionsManager>();
        }
        if (!primaryCtx->toolRegistry) {
            primaryCtx->toolRegistry = std::make_shared<agentxx::plugin::ToolRegistry>();
        }
        XX_TEST_EXPECT_TRUE(primaryCtx->toolRegistry->registerTool(
            "probe_tool",
            std::make_shared<RuntimeProbeTool>(primaryCtx)
        ));

        std::string toolName{"probe_tool"};
        std::string name{"probe-task"};
        AgentxxPluginAsyncWorkSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginAsyncWorkSpec);
        spec.name        = PluginStringView::from(name);
        spec.tool_name   = PluginStringView::from(toolName);

        // 1) 不给 tool_name: 在受理阶段被拒
        {
            AgentxxPluginAsyncWorkSpec noTool{};
            noTool.struct_size = sizeof(AgentxxPluginAsyncWorkSpec);
            noTool.name        = PluginStringView::from(name);
            const auto reply   = callRuntime<&AgentxxPluginRuntimeInterface::submit_async_work>(
                hostView,
                runtime,
                &noTool
            );
            XX_TEST_EXPECT_FALSE(reply.accepted);
            XX_TEST_EXPECT_TRUE(reply.text.empty());
        }

        // 1b) tool_args_json 必须是 JSON 对象
        {
            std::string badArgs{"[1,2]"};
            AgentxxPluginAsyncWorkSpec toolSpec{};
            toolSpec.struct_size    = sizeof(AgentxxPluginAsyncWorkSpec);
            toolSpec.tool_name      = PluginStringView::from(toolName);
            toolSpec.tool_args_json = PluginStringView::from(badArgs);
            const auto reply        = callRuntime<&AgentxxPluginRuntimeInterface::submit_async_work>(
                hostView,
                runtime,
                &toolSpec
            );
            XX_TEST_EXPECT_FALSE(reply.accepted);
        }

        // 2) 正常提交: 拿到 asyncId, 回调收到排队/起跑/终态
        struct CallbackCounter {
            std::atomic<int> queued{0};
            std::atomic<int> started{0};
            std::atomic<int> finished{0};
        } counter;
        spec.on_event = +[](void* user_data, int32_t phase, const PluginxxStringView*) {
            auto* c = static_cast<CallbackCounter*>(user_data);
            if (c == nullptr) {
                return;
            }
            switch (phase) {
                case AGENTXX_PLUGIN_ASYNC_WORK_EVENT_QUEUED:
                    ++c->queued;
                    break;
                case AGENTXX_PLUGIN_ASYNC_WORK_EVENT_STARTED:
                    ++c->started;
                    break;
                case AGENTXX_PLUGIN_ASYNC_WORK_EVENT_FINISHED:
                    ++c->finished;
                    break;
                default:
                    break;
            }
        };
        spec.user_data = &counter;

        const auto submitReply = callRuntime<&AgentxxPluginRuntimeInterface::submit_async_work>(
            hostView,
            runtime,
            &spec
        );
        XX_TEST_EXPECT_TRUE(submitReply.ok);
        const auto asyncId = submitReply.text;
        XX_TEST_EXPECT_FALSE(asyncId.empty());
        spec.user_data = nullptr;
        spec.on_event  = nullptr;

        // 3) 等跑完 (测试工具立即返回), 任务表可查且归属本实例
        const bool done = co_await waitUntil(
            ex,
            std::chrono::seconds{60},
            [&] {
                const auto entry = mgr->runtimeGetAsyncWork(inst.get(), asyncId);
                return entry.find("\"done\"") != std::string::npos
                       || entry.find("\"failed\"") != std::string::npos;
            }
        );
        XX_TEST_EXPECT_TRUE(done);

        {
            auto       id    = PluginStringView::from(asyncId);
            const auto reply = callRuntime<&AgentxxPluginRuntimeInterface::get_async_work>(
                hostView,
                runtime,
                &id
            );
            XX_TEST_EXPECT_TRUE(reply.ok);
            const auto text = reply.text;
            XX_TEST_EXPECT_TRUE(text.find(asyncId) != std::string::npos);
            XX_TEST_EXPECT_TRUE(text.find("plugin:runtime_probe") != std::string::npos);
            XX_TEST_EXPECT_TRUE(text.find("\"done\"") != std::string::npos);
            // 结果正文已落任务表
            XX_TEST_EXPECT_TRUE(text.find("probe ok") != std::string::npos);
        }

        // 4) 清单里能查到 (按会话过滤为空时也给本实例全部)
        {
            const PluginxxStringView empty{};
            const auto reply = callRuntime<&AgentxxPluginRuntimeInterface::list_async_work>(
                hostView,
                runtime,
                &empty
            );
            XX_TEST_EXPECT_TRUE(reply.ok);
            const auto text = reply.text;
            XX_TEST_EXPECT_TRUE(text.find(asyncId) != std::string::npos);
        }

        // 5) 回调至少收到排队与终态 (起跑可能合并到同一轮, 不作硬断言)
        XX_TEST_EXPECT_TRUE(counter.queued.load() >= 1);
        XX_TEST_EXPECT_TRUE(counter.finished.load() == 1);

        // 6) 别的实例看不到也取消不了这条任务
        {
            auto other     = makeInstance(mgr, ex, "other_probe");
            auto otherView = other->hostView();
            auto id        = PluginStringView::from(asyncId);
            const auto cancelReply
                = callRuntime<&AgentxxPluginRuntimeInterface::cancel_async_work>(
                    otherView,
                    runtime,
                    &id
                );
            XX_TEST_EXPECT_TRUE(failedWith(cancelReply, "invalid_argument"));
            const auto getReply = callRuntime<&AgentxxPluginRuntimeInterface::get_async_work>(
                otherView,
                runtime,
                &id
            );
            XX_TEST_EXPECT_TRUE(failedWith(getReply, "not_found"));
        }

        // 7) 自己的任务已结束: 取消报状态错 (不是"找不到")
        {
            auto       id    = PluginStringView::from(asyncId);
            const auto reply = callRuntime<&AgentxxPluginRuntimeInterface::cancel_async_work>(
                hostView,
                runtime,
                &id
            );
            XX_TEST_EXPECT_TRUE(failedWith(reply, "invalid_state"));
        }

        // 7b) 工名不存在也能受理 (查找在运行期), 收尾按 failed 记
        {
            std::string missingTool{"probe_no_such_tool"};
            AgentxxPluginAsyncWorkSpec toolSpec{};
            toolSpec.struct_size = sizeof(AgentxxPluginAsyncWorkSpec);
            toolSpec.tool_name   = PluginStringView::from(missingTool);
            const auto reply     = callRuntime<&AgentxxPluginRuntimeInterface::submit_async_work>(
                hostView,
                runtime,
                &toolSpec
            );
            XX_TEST_EXPECT_TRUE(reply.ok);
            const auto toolAsyncId = reply.text;
            XX_TEST_EXPECT_FALSE(toolAsyncId.empty());
            const bool toolSettled = co_await waitUntil(
                ex,
                std::chrono::seconds{20},
                [&] {
                    const auto entry = mgr->runtimeGetAsyncWork(inst.get(), toolAsyncId);
                    return entry.find("\"failed\"") != std::string::npos;
                }
            );
            XX_TEST_EXPECT_TRUE(toolSettled);
            const auto toolEntry = mgr->runtimeGetAsyncWork(inst.get(), toolAsyncId);
            XX_TEST_EXPECT_TRUE(toolEntry.find("not found") != std::string::npos);
        }

        // 7c) delay_ms / queue_timeout_ms: 进任务表, 延时中取消立即收尾
        {
            std::string missingTool{"probe_no_such_tool"};
            AgentxxPluginAsyncWorkSpec delaySpec{};
            delaySpec.struct_size      = sizeof(AgentxxPluginAsyncWorkSpec);
            delaySpec.tool_name        = PluginStringView::from(missingTool);
            delaySpec.delay_ms         = 60000;
            delaySpec.queue_timeout_ms = 5000;
            const auto reply           = callRuntime<&AgentxxPluginRuntimeInterface::submit_async_work>(
                hostView,
                runtime,
                &delaySpec
            );
            XX_TEST_EXPECT_TRUE(reply.ok);
            const auto delayedId = reply.text;
            XX_TEST_EXPECT_FALSE(delayedId.empty());
            if (!delayedId.empty()) {
                const auto entry = mgr->runtimeGetAsyncWork(inst.get(), delayedId);
                XX_TEST_EXPECT_TRUE(entry.find("\"delayMs\":60000") != std::string::npos);
                XX_TEST_EXPECT_TRUE(
                    entry.find("\"queueTimeoutMs\":5000") != std::string::npos
                );
                XX_TEST_EXPECT_TRUE(entry.find("\"queued\"") != std::string::npos);
                // 延时中取消: 立即终态, 不会等到延时结束
                auto       id       = PluginStringView::from(delayedId);
                const auto cancelRc = callRuntime<&AgentxxPluginRuntimeInterface::cancel_async_work>(
                    hostView,
                    runtime,
                    &id
                );
                XX_TEST_EXPECT_TRUE(cancelRc.ok);
                const bool canceled = co_await waitUntil(
                    ex,
                    std::chrono::seconds{10},
                    [&] {
                        const auto text = mgr->runtimeGetAsyncWork(inst.get(), delayedId);
                        return text.find("\"canceled\"") != std::string::npos;
                    }
                );
                XX_TEST_EXPECT_TRUE(canceled);
            }
        }

        // 8) 根配置的 asyncWork 段落到 AgentConfig (插件根自己提交任务时用)
        {
            AgentxxPluginMountRootSpec rootSpec{};
            rootSpec.struct_size   = sizeof(AgentxxPluginMountRootSpec);
            std::string rootName{"probe-root"};
            rootSpec.name          = PluginStringView::from(rootName);
            const std::string configJson = R"({"prompt":{"systemPrompt":"hi"},"asyncWork":{"enable":true,"maxConcurrent":5}})";
            rootSpec.config_json         = PluginStringView::from(configJson);
            std::string err;
            auto        cfg = mgr->deriveRootConfig(rootSpec, "ext:probe:1", *inst, err);
            XX_TEST_EXPECT_TRUE(cfg != nullptr);
            if (cfg) {
                XX_TEST_EXPECT_TRUE(cfg->enableAsyncWork);
                XX_TEST_EXPECT_EQ(cfg->asyncWorkMaxConcurrent, size_t{5});
            }
        }
    }

    // ===================== 2. 无容器时不可用 =====================
    {
        // 另一个管理器: 主程序上下文没有 host 引用 → 拿不到容器
        auto lonelyCtx         = std::make_shared<agentxx::agent::AgentContext>();
        lonelyCtx->agentConfig = makeConfig(baseUrl, "lonely");
        lonelyCtx->bus         = std::make_shared<agentxx::events::EventBus>(ex);
        auto lonelyMgr         = std::make_shared<TestHost>(lonelyCtx);
        lonelyMgr->setIoExecutor(ex);
        auto lonelyInst = makeInstance(lonelyMgr, ex, "lonely_probe");
        auto lonelyView = lonelyInst->hostView();
        const auto* lonelyRuntime = static_cast<const AgentxxPluginRuntimeInterface*>(
            queryTable(lonelyView, AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME)
        );
        XX_TEST_EXPECT_TRUE(lonelyRuntime != nullptr);
        if (lonelyRuntime != nullptr) {
            AgentxxPluginMountRootSpec spec{};
            spec.struct_size = sizeof(AgentxxPluginMountRootSpec);
            spec.name        = PluginStringView::fromCstr("lonely");
            const auto reply
                = callRuntime<&AgentxxPluginRuntimeInterface::mount_root>(lonelyView, lonelyRuntime, &spec);
            // 容器不在: 受理后由业务层报不支持 (原因里带 `unsupported`)
            XX_TEST_EXPECT_TRUE(failedWith(reply, "unsupported"));
        }
        lonelyMgr->plugins_.erase(lonelyInst->name);
    }

    // ===================== 3. 根配置非法 =====================
    std::string rootA;
    {
        AgentxxPluginMountRootSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginMountRootSpec);
        spec.name        = PluginStringView::fromCstr("probe");

        // (a) config_json 不是合法 JSON
        spec.config_json = PluginStringView::fromCstr("{ not json");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::mount_root>(hostView, runtime, &spec),
            "invalid_argument"
        ));

        // (b) 合法 JSON 但模型不在可用列表里
        spec.config_json = PluginStringView::fromCstr(R"({"model":"no-such-model"})");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::mount_root>(hostView, runtime, &spec),
            "invalid_argument"
        ));

        // (c) 挂载策略混进 config_json: 只有一个来源, 两处都给按参数错误处理
        spec.config_json = PluginStringView::fromCstr(R"({"pluginMount":"all"})");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::mount_root>(hostView, runtime, &spec),
            "invalid_argument"
        ));

        // (d) mount_plugins 的 mode 非法
        spec.config_json   = PluginStringView::fromCstr("{}");
        spec.mount_plugins = PluginStringView::fromCstr(R"({"mode":"every"})");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::mount_root>(hostView, runtime, &spec),
            "invalid_argument"
        ));

        // 全部被拒: 容器里没有留下任何根
        XX_TEST_EXPECT_EQ(host->rootCount(), size_t{0});
    }

    // ===================== 4. 挂根 → 开通道 → READY =====================
    const std::string promptA = "你是运行时测试助手, 只回答 OK。";
    const std::string cfgA    = rootConfigJson(promptA);
    {
        AgentxxPluginMountRootSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginMountRootSpec);
        spec.name        = PluginStringView::fromCstr("probe");
        spec.config_json = PluginStringView::from(std::string_view{cfgA});
        // 根不挂任何插件 (只有内置工具)
        spec.mount_plugins = PluginStringView::fromCstr(R"({"mode":"none"})");
        const auto reply   = callRuntime<&AgentxxPluginRuntimeInterface::mount_root>(
            hostView,
            runtime,
            &spec
        );
        XX_TEST_EXPECT_TRUE(reply.ok);
        rootA = reply.text;
        XX_TEST_EXPECT_TRUE(!rootA.empty());
        // 根 id 由运行时自己算: `ext:<插件名>:<n>` (容器登记用同一个值)
        XX_TEST_EXPECT_TRUE(rootA.starts_with("ext:runtime_probe:"));
    }
    if (rootA.empty()) {
        co_return;
    }

    int64_t channelA = 0;
    {
        AgentxxPluginChannelSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginChannelSpec);
        spec.root_id     = PluginStringView::from(std::string_view{rootA});
        spec.session_id  = PluginStringView::fromCstr("rt_sess_a");
        spec.title       = PluginStringView::fromCstr("测试通道 A");
        spec.on_event    = &onChannelEvent;
        spec.user_data   = &sinkA;
        const auto reply = callRuntime<&AgentxxPluginRuntimeInterface::open_channel>(
            hostView,
            runtime,
            &spec
        );
        XX_TEST_EXPECT_TRUE(reply.ok);
        channelA = reply.id();
        XX_TEST_EXPECT_TRUE(channelA > 0);
    }
    XX_TEST_EXPECT_TRUE(co_await waitUntil(
        ex,
        30s,
        [&]() {
            return host->findRoot(rootA) != nullptr
                   && sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_READY) > 0;
        }
    ));
    XX_TEST_EXPECT_EQ(host->rootCount(), size_t{1});

    // ===================== 5. 根的配置生效, 内置会话不受影响 =====================
    {
        auto root = host->findRoot(rootA);
        XX_TEST_EXPECT_TRUE(root != nullptr);
        if (root) {
            auto ctx = root->getContext();
            XX_TEST_EXPECT_TRUE(ctx != nullptr);
            if (ctx && ctx->agentConfig) {
                XX_TEST_EXPECT_EQ(ctx->agentConfig->prompt.systemPrompt, promptA);
                XX_TEST_EXPECT_EQ(ctx->agentConfig->toolWhitelist.size(), size_t{1});
                // 内置会话的配置一个字都没动
                XX_TEST_EXPECT_TRUE(primaryCtx->agentConfig->prompt.systemPrompt != promptA);
            }
            // 工具白名单真的生效: 只有 share_store, 没有文件工具
            if (ctx) {
                const auto hasTool = [&ctx](std::string_view name) {
                    return std::find(ctx->toolNames.begin(), ctx->toolNames.end(), name)
                           != ctx->toolNames.end();
                };
                XX_TEST_EXPECT_TRUE(hasTool("agentxx_share_store"));
                XX_TEST_EXPECT_FALSE(hasTool("agentxx_filesystem_read"));
            }
        }
        const auto ready = sinkA.jsonOf(AGENTXX_PLUGIN_CHANNEL_EVENT_READY);
        XX_TEST_EXPECT_EQ(ready.value("rootId", std::string{}), rootA);
        XX_TEST_EXPECT_EQ(ready.value("sessionId", std::string{}), std::string{"rt_sess_a"});
    }

    // ===================== 6. 同 sessionId 两个通道 → 冲突 =====================
    {
        AgentxxPluginChannelSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginChannelSpec);
        spec.root_id     = PluginStringView::from(std::string_view{rootA});
        spec.session_id  = PluginStringView::fromCstr("rt_sess_a");
        spec.on_event    = &onChannelEvent;
        spec.user_data   = &sinkA;
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::open_channel>(hostView, runtime, &spec),
            "conflict"
        ));
        // 换个 sessionId 就能开; 用完就关 (不占会话占用)
        spec.session_id  = PluginStringView::fromCstr("rt_sess_dup_free");
        const auto dup   = callRuntime<&AgentxxPluginRuntimeInterface::open_channel>(
            hostView,
            runtime,
            &spec
        );
        XX_TEST_EXPECT_TRUE(dup.ok);
        const int64_t dupId = dup.id();
        if (dupId > 0) {
            XX_TEST_EXPECT_TRUE(
                callRuntime<&AgentxxPluginRuntimeInterface::close_channel>(hostView, runtime, dupId).ok
            );
        }
        // 缺 on_event 回调: 参数错误
        AgentxxPluginChannelSpec bad{};
        bad.struct_size = sizeof(AgentxxPluginChannelSpec);
        bad.root_id     = PluginStringView::from(std::string_view{rootA});
        bad.session_id  = PluginStringView::fromCstr("rt_sess_no_cb");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::open_channel>(hostView, runtime, &bad),
            "invalid_argument"
        ));
        // 未知根: 不存在
        bad.on_event  = &onChannelEvent;
        bad.user_data = &sinkA;
        bad.root_id   = PluginStringView::fromCstr("ext:nobody:1");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::open_channel>(hostView, runtime, &bad),
            "not_found"
        ));
    }

    // ===================== 7. 输入 → 轮次事件 =====================
    {
        sinkA.clear();
        g_da_sim_response_content     = "runtime answer";
        g_da_sim_tool_calls           = utilxx_base::Json::array();
        g_da_sim_tool_calls_remaining = 0;
        g_da_sim_delay_ms             = 0;

        const std::string input = R"({"text":"你好"})";
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                hostView,
                runtime,
                channelA,
                &SvArg(std::string_view{input})
            )
                .ok
        );
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END) > 0; }
        ));
        XX_TEST_EXPECT_GE(sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START), size_t{1});
        XX_TEST_EXPECT_GE(sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_DELTA_TEXT), size_t{1});
        XX_TEST_EXPECT_TRUE(
            sinkA.textOf(AGENTXX_PLUGIN_CHANNEL_EVENT_DELTA_TEXT).find("runtime answer")
            != std::string::npos
        );
        // 本轮结果: 无错误 + 整轮正文
        const auto turnEnd = sinkA.jsonOf(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END);
        XX_TEST_EXPECT_FALSE(turnEnd.value("hasError", true));
        XX_TEST_EXPECT_TRUE(
            turnEnd.value("fullText", std::string{}).find("runtime answer") != std::string::npos
        );
        // 输入受理应答
        XX_TEST_EXPECT_GE(sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_INPUT_ACK), size_t{1});

        // 参数校验: 空文本 / 非法 JSON / 非法 delivery / 不存在的通道
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                hostView,
                runtime,
                channelA,
                &SvArg(R"({"text":""})")
            ),
            "invalid_argument"
        ));
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                hostView,
                runtime,
                channelA,
                &SvArg("{")
            ),
            "invalid_argument"
        ));
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                hostView,
                runtime,
                channelA,
                &SvArg(R"({"text":"x","delivery":"no-such"})")
            ),
            "invalid_argument"
        ));
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                hostView,
                runtime,
                999999,
                &SvArg(std::string_view{input})
            ),
            "not_found"
        ));
    }

    // ===================== 8. 清单 / 通道状态 / 上下文查询 =====================
    {
        const auto listReply
            = callRuntime<&AgentxxPluginRuntimeInterface::list_runtime>(hostView, runtime);
        XX_TEST_EXPECT_TRUE(listReply.ok);
        const auto text = listReply.text;
        XX_TEST_EXPECT_FALSE(text.empty());
        const auto state = utilxx_base::Json::parse(text);
        XX_TEST_EXPECT_TRUE(state.contains("roots"));
        XX_TEST_EXPECT_EQ(state["roots"].size(), size_t{1});
        const auto rootJson = findRootJson(state, rootA);
        XX_TEST_EXPECT_FALSE(rootJson.empty());
        XX_TEST_EXPECT_TRUE(rootJson.value("ready", false));
        XX_TEST_EXPECT_EQ(
            rootJson["configSummary"].value("pluginMount", std::string{}),
            std::string{"none"}
        );
        XX_TEST_EXPECT_EQ(rootJson["configSummary"].value("model", std::string{}), std::string{"test-sim"});
        XX_TEST_EXPECT_EQ(rootJson["channels"].size(), size_t{1});
        XX_TEST_EXPECT_TRUE(state["triggers"].is_array());
        XX_TEST_EXPECT_TRUE(state["timers"].is_array());

        // 通道状态
        const auto chReply = callRuntime<&AgentxxPluginRuntimeInterface::get_channel_state>(
            hostView,
            runtime,
            channelA
        );
        XX_TEST_EXPECT_TRUE(chReply.ok);
        const auto chText = chReply.text;
        XX_TEST_EXPECT_FALSE(chText.empty());
        const auto chState = utilxx_base::Json::parse(chText);
        XX_TEST_EXPECT_EQ(chState.value("channelId", int64_t{0}), channelA);
        XX_TEST_EXPECT_EQ(chState.value("rootId", std::string{}), rootA);
        XX_TEST_EXPECT_EQ(chState.value("sessionId", std::string{}), std::string{"rt_sess_a"});
        XX_TEST_EXPECT_TRUE(chState.value("ready", false));
        XX_TEST_EXPECT_FALSE(chState.value("busy", true));
        XX_TEST_EXPECT_TRUE(chState.contains("workDir"));
        // 不存在的通道: 查询失败
        XX_TEST_EXPECT_FALSE(
            callRuntime<&AgentxxPluginRuntimeInterface::get_channel_state>(hostView, runtime, 999999).ok
        );

        // 上下文: 刚跑过一轮, 至少 system + user + assistant
        const auto ctxReply
            = callRuntime<&AgentxxPluginRuntimeInterface::get_context_messages>(
                hostView,
                runtime,
                channelA
            );
        XX_TEST_EXPECT_TRUE(ctxReply.ok);
        const auto ctxText = ctxReply.text;
        XX_TEST_EXPECT_FALSE(ctxText.empty());
        const auto msgs = utilxx_base::Json::parse(ctxText);
        XX_TEST_EXPECT_TRUE(msgs.is_array());
        XX_TEST_EXPECT_GE(msgs.size(), size_t{3});
        if (msgs.is_array() && !msgs.empty()) {
            // 系统提示词就是本项目给的那一份
            XX_TEST_EXPECT_TRUE(
                msgs[0].value("content", std::string{}).find(promptA) != std::string::npos
            );
        }
    }

    // ===================== 9. 第二个根 + 第二个通道: 互不串话 =====================
    const std::string promptB = "你是第二个根, 只回答 SECOND。";
    std::string       rootB;
    EventSink         sinkB;
    int64_t           channelB = 0;
    {
        const std::string cfgB = rootConfigJson(promptB);
        AgentxxPluginMountRootSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginMountRootSpec);
        spec.name        = PluginStringView::fromCstr("probe2");
        spec.config_json = PluginStringView::from(std::string_view{cfgB});
        const auto mountB
            = callRuntime<&AgentxxPluginRuntimeInterface::mount_root>(hostView, runtime, &spec);
        XX_TEST_EXPECT_TRUE(mountB.ok);
        rootB = mountB.text;
        XX_TEST_EXPECT_TRUE(!rootB.empty());
        XX_TEST_EXPECT_TRUE(rootB != rootA);

        if (!rootB.empty()) {
            AgentxxPluginChannelSpec chSpec{};
            chSpec.struct_size = sizeof(AgentxxPluginChannelSpec);
            // 与 A 相同的 sessionId, 但不同根: 会话按 (存储根, sessionId) 定位,
            // 两个根的会话目录不同, 因此不冲突
            chSpec.root_id    = PluginStringView::from(std::string_view{rootB});
            chSpec.session_id = PluginStringView::fromCstr("rt_sess_a");
            chSpec.on_event   = &onChannelEvent;
            chSpec.user_data  = &sinkB;
            const auto channelReply = callRuntime<&AgentxxPluginRuntimeInterface::open_channel>(
                hostView,
                runtime,
                &chSpec
            );
            XX_TEST_EXPECT_TRUE(channelReply.ok);
            channelB = channelReply.id();
        }
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() {
                return sinkB.count(AGENTXX_PLUGIN_CHANNEL_EVENT_READY) > 0
                       && host->findRoot(rootB) != nullptr;
            }
        ));
        XX_TEST_EXPECT_EQ(host->rootCount(), size_t{2});

        // 各发一条: 事件各进各的收集器
        sinkA.clear();
        sinkB.clear();
        if (channelB > 0) {
            XX_TEST_EXPECT_TRUE(
                callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                    hostView,
                    runtime,
                    channelA,
                    &SvArg(R"({"text":"first"})")
                )
                    .ok
            );
            XX_TEST_EXPECT_TRUE(
                callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                    hostView,
                    runtime,
                    channelB,
                    &SvArg(R"({"text":"second"})")
                )
                    .ok
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil(
                ex,
                30s,
                [&]() {
                    return sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END) > 0
                           && sinkB.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END) > 0;
                }
            ));
            XX_TEST_EXPECT_EQ(sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END), size_t{1});
            XX_TEST_EXPECT_EQ(sinkB.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END), size_t{1});
            // 两个根的提示词各自独立
            auto agentA = host->findRoot(rootA);
            auto agentB = host->findRoot(rootB);
            if (agentA && agentB) {
                XX_TEST_EXPECT_EQ(agentA->getContext()->agentConfig->prompt.systemPrompt, promptA);
                XX_TEST_EXPECT_EQ(agentB->getContext()->agentConfig->prompt.systemPrompt, promptB);
            }
        }
    }

    // ===================== 10. 根数预算 =====================
    {
        // 容器上限 2, A 与 B 已占满
        AgentxxPluginMountRootSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginMountRootSpec);
        spec.name        = PluginStringView::fromCstr("third");
        spec.config_json = PluginStringView::from(std::string_view{cfgA});
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::mount_root>(hostView, runtime, &spec),
            "limit_exceeded"
        ));
        XX_TEST_EXPECT_EQ(host->rootCount(), size_t{2});

        // 另一个实例的根与本实例无关: 关掉通道 B 后把 B 卸掉, 再用同一个 id 装回来
        if (channelB > 0) {
            XX_TEST_EXPECT_TRUE(
                callRuntime<&AgentxxPluginRuntimeInterface::close_channel>(hostView, runtime, channelB)
                    .ok
            );
            channelB = 0;
        }
    }

    // ===================== 11. 触发器: 三种策略 =====================
    {
        // 没有完成回调也算受理 (结果无人接收), 与"未受理"用返回值区分
        XX_TEST_EXPECT_TRUE(runtime->list_runtime(hostView, nullptr, nullptr, nullptr) != nullptr);

        // (a) QUEUE: 每条事件立即投递
        const std::string topic = "plugin.runtime_probe.tick";
        AgentxxPluginTriggerSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginTriggerSpec);
        spec.policy      = AGENTXX_PLUGIN_TRIGGER_POLICY_QUEUE;
        spec.topic       = PluginStringView::from(std::string_view{topic});
        spec.channel_id  = channelA;
        int64_t    queueTrigger = 0;
        const auto queueReply
            = callRuntime<&AgentxxPluginRuntimeInterface::register_trigger>(hostView, runtime, &spec);
        XX_TEST_EXPECT_TRUE(queueReply.ok);
        queueTrigger = queueReply.id();
        XX_TEST_EXPECT_TRUE(queueTrigger > 0);

        // 参数校验: topic 必填 / policy 越界 / 通道不存在 / delivery 非法
        AgentxxPluginTriggerSpec bad = spec;
        bad.topic                    = PluginStringView::fromCstr("");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::register_trigger>(hostView, runtime, &bad),
            "invalid_argument"
        ));
        bad        = spec;
        bad.policy = 99;
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::register_trigger>(hostView, runtime, &bad),
            "invalid_argument"
        ));
        bad            = spec;
        bad.channel_id = 999999;
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::register_trigger>(hostView, runtime, &bad),
            "not_found"
        ));
        bad          = spec;
        bad.delivery = PluginStringView::fromCstr("no-such");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::register_trigger>(hostView, runtime, &bad),
            "invalid_argument"
        ));

        // 发一条事件: 载荷里的 text 直接成为输入
        sinkA.clear();
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::emit_event>(
                hostView,
                runtime,
                &SvArg(std::string_view{topic}),
                &SvArg(R"({"text":"来自触发器的消息"})")
            )
                .ok
        );
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END) > 0; }
        ));
        // 回显就是触发器投递的文本
        XX_TEST_EXPECT_TRUE(
            sinkA.textOf(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START).find("来自触发器的消息")
            != std::string::npos
        );

        // (b) COALESCE: 窗口内的多条合并成一条投递
        AgentxxPluginTriggerSpec merge = spec;
        merge.policy                   = AGENTXX_PLUGIN_TRIGGER_POLICY_COALESCE;
        merge.debounce_ms              = 120;
        merge.topic                    = PluginStringView::fromCstr("plugin.runtime_probe.batch");
        const auto mergeReply
            = callRuntime<&AgentxxPluginRuntimeInterface::register_trigger>(hostView, runtime, &merge);
        XX_TEST_EXPECT_TRUE(mergeReply.ok);
        const int64_t mergeTrigger = mergeReply.id();
        sinkA.clear();
        for (int i = 0; i < 3; ++i) {
            XX_TEST_EXPECT_TRUE(
                callRuntime<&AgentxxPluginRuntimeInterface::emit_event>(
                    hostView,
                    runtime,
                    &SvArg("plugin.runtime_probe.batch"),
                    &SvArg(std::string_view{fmt::format(R"({{"text":"batch-{}"}})", i)})
                )
                    .ok
            );
        }
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END) > 0; }
        ));
        // 三条合并成一条输入: 只跑了一轮, 回显里三条都在
        XX_TEST_EXPECT_EQ(sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START), size_t{1});
        const auto echo = sinkA.textOf(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START);
        XX_TEST_EXPECT_TRUE(echo.find("batch-0") != std::string::npos);
        XX_TEST_EXPECT_TRUE(echo.find("batch-1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(echo.find("batch-2") != std::string::npos);

        // (c) DROP_IF_BUSY: 通道正在跑一轮时丢弃
        AgentxxPluginTriggerSpec drop = spec;
        drop.policy                   = AGENTXX_PLUGIN_TRIGGER_POLICY_DROP_IF_BUSY;
        drop.topic                    = PluginStringView::fromCstr("plugin.runtime_probe.drop");
        const auto dropReply
            = callRuntime<&AgentxxPluginRuntimeInterface::register_trigger>(hostView, runtime, &drop);
        XX_TEST_EXPECT_TRUE(dropReply.ok);
        const int64_t dropTrigger = dropReply.id();
        // 让这一轮慢下来: 先起一轮, 等它变忙, 再发事件 (应被丢弃)
        g_da_sim_delay_ms = 300;
        sinkA.clear();
        const int requestBefore = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                hostView,
                runtime,
                channelA,
                &SvArg(R"({"text":"slow turn"})")
            )
                .ok
        );
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            10s,
            [&]() { return sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START) > 0; }
        ));
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::emit_event>(
                hostView,
                runtime,
                &SvArg("plugin.runtime_probe.drop"),
                &SvArg(R"({"text":"应当被丢弃"})")
            )
                .ok
        );
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END) > 0; }
        ));
        g_da_sim_delay_ms = 0;
        // 只多了一次模型调用 (被丢弃的那条没有起轮次)
        XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), requestBefore + 1);

        // 清单里能看到丢弃计数
        const auto dropList
            = callRuntime<&AgentxxPluginRuntimeInterface::list_runtime>(hostView, runtime);
        XX_TEST_EXPECT_TRUE(dropList.ok);
        const auto listed  = utilxx_base::Json::parse(dropList.text);
        int        dropped = 0;
        for (const auto& item : listed["triggers"]) {
            if (item.value("triggerId", int64_t{0}) == dropTrigger) {
                dropped = item.value("dropped", 0);
            }
        }
        XX_TEST_EXPECT_GE(dropped, 1);

        // 注销: 三个都撤掉; 再注销一次报不存在
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::unregister_trigger>(
                hostView,
                runtime,
                mergeTrigger
            )
                .ok
        );
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::unregister_trigger>(
                hostView,
                runtime,
                dropTrigger
            )
                .ok
        );
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::unregister_trigger>(
                hostView,
                runtime,
                queueTrigger
            )
                .ok
        );
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::unregister_trigger>(
                hostView,
                runtime,
                queueTrigger
            ),
            "not_found"
        ));
        // 注销之后事件不再投递
        sinkA.clear();
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::emit_event>(
                hostView,
                runtime,
                &SvArg(std::string_view{topic}),
                &SvArg(R"({"text":"已经没有触发器了"})")
            )
                .ok
        );
        co_await waitUntil(ex, 300ms, [&]() {
            return sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START) > 0;
        });
        XX_TEST_EXPECT_EQ(sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START), size_t{0});
    }

    // ===================== 12. 定时器 =====================
    {
        // (a) 一次性: 触发一次后自动注销
        AgentxxPluginTimerSpec once{};
        once.struct_size    = sizeof(AgentxxPluginTimerSpec);
        once.channel_id     = channelA;
        once.first_delay_ms = 20;
        once.interval_ms    = 0;
        once.input_json     = PluginStringView::fromCstr(R"({"text":"一次性提醒"})");
        const auto onceReply
            = callRuntime<&AgentxxPluginRuntimeInterface::register_timer>(hostView, runtime, &once);
        XX_TEST_EXPECT_TRUE(onceReply.ok);
        const int64_t onceId = onceReply.id();
        XX_TEST_EXPECT_TRUE(onceId > 0);
        sinkA.clear();
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END) > 0; }
        ));
        XX_TEST_EXPECT_TRUE(
            sinkA.textOf(AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START).find("一次性提醒")
            != std::string::npos
        );
        // 一次性定时器触发后不在了
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::unregister_timer>(hostView, runtime, onceId),
            "not_found"
        ));

        // (b) 周期: 触发多次, 注销后停止
        AgentxxPluginTimerSpec periodic = once;
        periodic.first_delay_ms         = 10;
        periodic.interval_ms            = 40;
        periodic.input_json             = PluginStringView::fromCstr(R"({"text":"周期提醒"})");
        const auto periodicReply
            = callRuntime<&AgentxxPluginRuntimeInterface::register_timer>(hostView, runtime, &periodic);
        XX_TEST_EXPECT_TRUE(periodicReply.ok);
        const int64_t periodicId = periodicReply.id();
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() {
                const auto current
                    = callRuntime<&AgentxxPluginRuntimeInterface::list_runtime>(hostView, runtime);
                if (!current.ok) {
                    return false;
                }
                const auto listed = utilxx_base::Json::parse(current.text);
                for (const auto& item : listed["timers"]) {
                    if (item.value("timerId", int64_t{0}) == periodicId) {
                        return item.value("fired", 0) >= 2;
                    }
                }
                return false;
            }
        ));
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::unregister_timer>(hostView, runtime, periodicId)
                .ok
        );
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::unregister_timer>(hostView, runtime, periodicId),
            "not_found"
        ));

        // 参数校验: input_json 必填 / 非法 JSON / 通道不存在 / 负数延迟
        AgentxxPluginTimerSpec bad = once;
        bad.input_json             = PluginStringView::fromCstr("");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::register_timer>(hostView, runtime, &bad),
            "invalid_argument"
        ));
        bad            = once;
        bad.input_json = PluginStringView::fromCstr("{");
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::register_timer>(hostView, runtime, &bad),
            "invalid_argument"
        ));
        bad            = once;
        bad.channel_id = 999999;
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::register_timer>(hostView, runtime, &bad),
            "not_found"
        ));
        bad                = once;
        bad.first_delay_ms = -5;
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::register_timer>(hostView, runtime, &bad),
            "invalid_argument"
        ));
    }

    // ===================== 13. 关通道: 连带注销 + 会话占用释放 =====================
    {
        // 先给通道挂一个触发器与一个定时器: 关通道时这两个必须一起消失
        AgentxxPluginTriggerSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginTriggerSpec);
        spec.policy      = AGENTXX_PLUGIN_TRIGGER_POLICY_QUEUE;
        spec.topic       = PluginStringView::fromCstr("plugin.runtime_probe.will-vanish");
        spec.channel_id  = channelA;
        int64_t    triggerId = 0;
        const auto triggerReply
            = callRuntime<&AgentxxPluginRuntimeInterface::register_trigger>(hostView, runtime, &spec);
        XX_TEST_EXPECT_TRUE(triggerReply.ok);
        triggerId = triggerReply.id();
        AgentxxPluginTimerSpec timerSpec{};
        timerSpec.struct_size    = sizeof(AgentxxPluginTimerSpec);
        timerSpec.channel_id     = channelA;
        timerSpec.first_delay_ms = 60000; ///< 远到不会触发
        timerSpec.input_json     = PluginStringView::fromCstr(R"({"text":"不会触发"})");
        int64_t    timerId = 0;
        const auto timerReply
            = callRuntime<&AgentxxPluginRuntimeInterface::register_timer>(hostView, runtime, &timerSpec);
        XX_TEST_EXPECT_TRUE(timerReply.ok);
        timerId = timerReply.id();

        sinkA.clear();
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::close_channel>(hostView, runtime, channelA).ok
        );
        // 关闭事件恰好一条, 且之后不再有事件; 事件经插件执行线程投递, 等它到达再数
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED) > 0; }
        ));
        XX_TEST_EXPECT_EQ(sinkA.count(AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED), size_t{1});
        const auto closedPayload = sinkA.jsonOf(AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED);
        XX_TEST_EXPECT_EQ(closedPayload.value("reason", std::string{}), std::string{"closed"});

        // 关闭之后通道不可用
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                hostView,
                runtime,
                channelA,
                &SvArg(R"({"text":"after close"})")
            ),
            "not_found"
        ));
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::close_channel>(hostView, runtime, channelA),
            "not_found"
        ));
        // 连带注销: 触发器与定时器都随通道消失
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::unregister_trigger>(
                hostView,
                runtime,
                triggerId
            ),
            "not_found"
        ));
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::unregister_timer>(hostView, runtime, timerId),
            "not_found"
        ));
        // 根还在, 但下面已经没有通道
        const auto closedList
            = callRuntime<&AgentxxPluginRuntimeInterface::list_runtime>(hostView, runtime);
        XX_TEST_EXPECT_TRUE(closedList.ok);
        const auto listed   = utilxx_base::Json::parse(closedList.text);
        const auto rootJson = findRootJson(listed, rootA);
        XX_TEST_EXPECT_EQ(rootJson["channels"].size(), size_t{0});

        // 会话占用已释放: 同 sessionId 可以重新开一个通道
        AgentxxPluginChannelSpec chSpec{};
        chSpec.struct_size = sizeof(AgentxxPluginChannelSpec);
        chSpec.root_id     = PluginStringView::from(std::string_view{rootA});
        chSpec.session_id  = PluginStringView::fromCstr("rt_sess_a");
        chSpec.on_event    = &onChannelEvent;
        chSpec.user_data   = &again;
        const auto reopenReply
            = callRuntime<&AgentxxPluginRuntimeInterface::open_channel>(hostView, runtime, &chSpec);
        XX_TEST_EXPECT_TRUE(reopenReply.ok);
        const int64_t reopened = reopenReply.id();
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return again.count(AGENTXX_PLUGIN_CHANNEL_EVENT_READY) > 0; }
        ));
        // 重开时可以换模型 / 取消 (本轮没在跑, 取消只是空操作)
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::select_model>(
                hostView,
                runtime,
                reopened,
                &SvArg("test-sim")
            )
                .ok
        );
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::select_model>(
                hostView,
                runtime,
                reopened,
                &SvArg("no-such")
            )
                .ok
        );
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::cancel>(hostView, runtime, reopened).ok
        );
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::select_model>(
                hostView,
                runtime,
                reopened,
                &SvArg("")
            ),
            "invalid_argument"
        ));
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::cancel>(hostView, runtime, 999999),
            "not_found"
        ));
        // 谁也不能应答一个不存在的中断
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::respond_interrupt>(
                hostView,
                runtime,
                reopened,
                int64_t{1},
                &SvArg("{}")
            ),
            "invalid_state"
        ));
    }

    // ===================== 14. 卸载根 =====================
    {
        // 先给根 A 开一个通道 (卸载时它必须跟着关)
        AgentxxPluginChannelSpec chSpec{};
        chSpec.struct_size = sizeof(AgentxxPluginChannelSpec);
        chSpec.root_id     = PluginStringView::from(std::string_view{rootA});
        chSpec.session_id  = PluginStringView::fromCstr("rt_sess_victim");
        chSpec.on_event    = &onChannelEvent;
        chSpec.user_data   = &victim;
        const auto victimReply
            = callRuntime<&AgentxxPluginRuntimeInterface::open_channel>(hostView, runtime, &chSpec);
        XX_TEST_EXPECT_TRUE(victimReply.ok);
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return victim.count(AGENTXX_PLUGIN_CHANNEL_EVENT_READY) > 0; }
        ));

        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::unmount_root>(
                hostView,
                runtime,
                &SvArg(std::string_view{rootA})
            )
                .ok
        );
        // 关闭事件经插件执行线程投递, 等它到达再断言
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return victim.count(AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED) >= 1; }
        ));
        XX_TEST_EXPECT_EQ(host->rootCount(), size_t{1});
        XX_TEST_EXPECT_TRUE(host->findRoot(rootA) == nullptr);
        // 已卸掉的根: 再卸一次报不存在
        XX_TEST_EXPECT_TRUE(failedWith(
            callRuntime<&AgentxxPluginRuntimeInterface::unmount_root>(
                hostView,
                runtime,
                &SvArg(std::string_view{rootA})
            ),
            "not_found"
        ));
        // 别的实例的根同样按不存在处理
        XX_TEST_EXPECT_TRUE(
            callRuntime<&AgentxxPluginRuntimeInterface::unmount_root>(
                hostView,
                runtime,
                &SvArg(std::string_view{rootB})
            )
                .ok
        );
        XX_TEST_EXPECT_EQ(host->rootCount(), size_t{0});
    }

    // ===================== 14b. 会话表追加成员 (v8) =====================
    // 会话表作用域是插件挂载: 建一个真根 (非内置, 用完可卸) 并为它建挂载
    {
        auto sessionInterface = static_cast<const AgentxxPluginSessionInterface*>(
            queryTable(hostView, AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION)
        );
        XX_TEST_EXPECT_TRUE(sessionInterface != nullptr);
        if (sessionInterface != nullptr) {
            XX_TEST_EXPECT_EQ(sessionInterface->version, AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_VERSION);
            XX_TEST_EXPECT_TRUE(sessionInterface->list_sessions != nullptr);
            XX_TEST_EXPECT_TRUE(sessionInterface->focus_session != nullptr);
            XX_TEST_EXPECT_TRUE(sessionInterface->unfocus_session != nullptr);
            XX_TEST_EXPECT_TRUE(sessionInterface->submit_input != nullptr);
            XX_TEST_EXPECT_TRUE(sessionInterface->cancel_session != nullptr);
            XX_TEST_EXPECT_TRUE(sessionInterface->query_session != nullptr);
            XX_TEST_EXPECT_TRUE(sessionInterface->run_agent_session != nullptr);

            auto pause = [&](int ms) -> asio::awaitable<void> {
                asio::steady_timer timer(ex);
                timer.expires_after(std::chrono::milliseconds{ms});
                utilxx_base::AsioErrorCode ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                co_return;
            };
            auto parseJson = [](const std::string& text) -> utilxx_base::Json {
                try {
                    return utilxx_base::Json::parse(text);
                } catch (...) {
                    return utilxx_base::Json{};
                }
            };

            // 带会话库的真根 (会话列表要有列表索引可读)
            const auto sessionRootDir
                = std::filesystem::temp_directory_path()
                  / fmt::format(
                      "agentxx_rt_sessions_{}",
                      std::chrono::steady_clock::now().time_since_epoch().count()
                  );
            std::error_code ecDir;
            std::filesystem::create_directories(sessionRootDir, ecDir);
            auto rootCfg                 = makeConfig(baseUrl, "session root prompt");
            rootCfg->enableSessionStore  = true;
            rootCfg->dataDir             = sessionRootDir.string();
            auto sessionRoot             = host->createAgent(rootCfg);
            XX_TEST_EXPECT_TRUE(sessionRoot != nullptr);
            co_await sessionRoot->init();
            agentxx::agent::MountSpec mountSpec;
            mountSpec.agentId            = "sess_root";
            mountSpec.owner              = "runtime_probe";
            const std::string rootId     = host->mountRoot(sessionRoot, mountSpec);
            XX_TEST_EXPECT_EQ(rootId, std::string{"sess_root"});
            auto sessionRootCtx          = sessionRoot->getContext();
            XX_TEST_EXPECT_TRUE(sessionRootCtx != nullptr);
            sessionRootCtx->pluginMount = co_await mgr->mountAgentAsync(sessionRootCtx);
            XX_TEST_EXPECT_TRUE(sessionRootCtx->pluginMount != nullptr);
            agentxx::plugin::ScopeRef sessionScope{
                sessionRootCtx->pluginMount->agentId(),
                sessionRootCtx->pluginMount->mountSeq()
            };
            auto sessionScopeRaw = sessionScope.raw();

            // ---- 会话表成员的调用封装 (作用域由参数给: 扫回收用例用另一个根) ----
            auto callRun = [&](const PluginxxScopeRef& scope,
                               std::string             params) -> asio::awaitable<SessionCallResult> {
                co_return co_await callSessionOp(
                    ex,
                    hostView,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        auto sv = PluginStringView::from(params.data(), params.size());
                        return sessionInterface->run_agent_session(
                            hostView,
                            &scope,
                            &sv,
                            cb,
                            ud,
                            err
                        );
                    }
                );
            };
            auto callList = [&](const PluginxxScopeRef& scope,
                                std::string             params) -> asio::awaitable<SessionCallResult> {
                co_return co_await callSessionOp(
                    ex,
                    hostView,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        auto sv = PluginStringView::from(params.data(), params.size());
                        return sessionInterface->list_sessions(hostView, &scope, &sv, cb, ud, err);
                    }
                );
            };
            auto callQuery = [&](const PluginxxScopeRef& scope,
                                 std::string             sid) -> asio::awaitable<SessionCallResult> {
                co_return co_await callSessionOp(
                    ex,
                    hostView,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        auto sv = PluginStringView::from(sid.data(), sid.size());
                        return sessionInterface->query_session(hostView, &scope, &sv, cb, ud, err);
                    }
                );
            };
            auto callSubmit = [&](const PluginxxScopeRef& scope,
                                  std::string             sid,
                                  std::string input) -> asio::awaitable<SessionCallResult> {
                co_return co_await callSessionOp(
                    ex,
                    hostView,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        auto sidSv = PluginStringView::from(sid.data(), sid.size());
                        auto inSv  = PluginStringView::from(input.data(), input.size());
                        return sessionInterface
                            ->submit_input(hostView, &scope, &sidSv, &inSv, cb, ud, err);
                    }
                );
            };
            auto callCancel = [&](const PluginxxScopeRef& scope,
                                  std::string             sid) -> asio::awaitable<SessionCallResult> {
                co_return co_await callSessionOp(
                    ex,
                    hostView,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        auto sv = PluginStringView::from(sid.data(), sid.size());
                        return sessionInterface->cancel_session(hostView, &scope, &sv, cb, ud, err);
                    }
                );
            };
            auto callFocus = [&](const PluginxxScopeRef& scope,
                                  std::string             sid,
                                  bool                    on) -> asio::awaitable<SessionCallResult> {
                co_return co_await callSessionOp(
                    ex,
                    hostView,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        auto sv = PluginStringView::from(sid.data(), sid.size());
                        if (on) {
                            return sessionInterface->focus_session(
                                hostView,
                                &scope,
                                &sv,
                                cb,
                                ud,
                                err
                            );
                        }
                        return sessionInterface->unfocus_session(
                            hostView,
                            &scope,
                            &sv,
                            cb,
                            ud,
                            err
                        );
                    }
                );
            };
            auto queryState = [&](const std::string& sid) -> asio::awaitable<utilxx_base::Json> {
                auto res = co_await callQuery(sessionScopeRaw, sid);
                if (!res.ok) {
                    co_return utilxx_base::Json{};
                }
                co_return parseJson(res.text);
            };
            auto waitState = [&](std::string                       sid,
                                 std::function<bool(const utilxx_base::Json&)> cond,
                                 int                               timeoutMs) -> asio::awaitable<bool> {
                const auto deadline
                    = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
                while (std::chrono::steady_clock::now() < deadline) {
                    auto info = co_await queryState(sid);
                    if (info.is_object() && cond(info)) {
                        co_return true;
                    }
                    co_await pause(10);
                }
                co_return false;
            };

            // 1) 插件建一个派生会话并跑完一轮 (写会话库)
            auto createRes = co_await callRun(
                sessionScopeRaw,
                R"({"message":"hello from plugin","enable_session_store":true})"
            );
            XX_TEST_EXPECT_TRUE(createRes.accepted);
            XX_TEST_EXPECT_TRUE(createRes.ok);
            std::string subSessionId;
            if (createRes.ok) {
                auto out       = parseJson(createRes.text);
                subSessionId   = out.value("agentSessionId", std::string{});
                const auto txt = out.value("content", std::string{});
                XX_TEST_EXPECT_TRUE(txt.find("runtime answer") != std::string::npos);
            }
            XX_TEST_EXPECT_FALSE(subSessionId.empty());
            if (!subSessionId.empty()) {
                auto rec = host->findAgentSession(subSessionId);
                XX_TEST_EXPECT_TRUE(rec != nullptr);
                if (rec) {
                    XX_TEST_EXPECT_EQ(rec->rootAgentId, rootId);
                    XX_TEST_EXPECT_EQ(
                        std::string{agentxx::agent::sessionKindText(rec->sessionKind)},
                        std::string{"subagent"}
                    );
                }
            }

            // 1b) access_policy 参数: 写会话覆盖; 非法值在创建时报错
            if (auto group = sessionRootCtx->permissionGroup; group != nullptr) {
                XX_TEST_EXPECT_FALSE(group->sessionAccessPolicy(subSessionId).has_value());
                auto denyRes = co_await callRun(
                    sessionScopeRaw,
                    R"({"message":"policy deny","access_policy":"deny"})"
                );
                XX_TEST_EXPECT_TRUE(denyRes.accepted);
                XX_TEST_EXPECT_TRUE(denyRes.ok);
                std::string denyId;
                if (denyRes.ok) {
                    denyId = parseJson(denyRes.text).value("agentSessionId", std::string{});
                }
                XX_TEST_EXPECT_FALSE(denyId.empty());
                if (!denyId.empty()) {
                    auto own = group->sessionAccessPolicy(denyId);
                    XX_TEST_EXPECT_TRUE(
                        own.has_value() && *own == agentxx::base::AccessPolicy::Deny
                    );
                    XX_TEST_EXPECT_TRUE(
                        group->effectiveAccessPolicy(denyId)
                        == agentxx::base::AccessPolicy::Deny
                    );
                }
                auto badRes = co_await callRun(
                    sessionScopeRaw,
                    R"({"message":"bad policy","access_policy":"whatever"})"
                );
                XX_TEST_EXPECT_TRUE(badRes.accepted);
                XX_TEST_EXPECT_FALSE(badRes.ok);
                XX_TEST_EXPECT_TRUE(
                    badRes.error.find("access_policy") != std::string::npos
                );
            }

            // 2) 参数校验: 未知字段 / 一次性预设 (accept_external_input=false)
            {
                auto unknownRes
                    = co_await callRun(sessionScopeRaw, R"({"message":"x","bogus":1})");
                XX_TEST_EXPECT_TRUE(unknownRes.accepted);
                XX_TEST_EXPECT_FALSE(unknownRes.ok);
                XX_TEST_EXPECT_TRUE(
                    unknownRes.error.find("unknown param") != std::string::npos
                );
                auto onceRes = co_await callRun(
                    sessionScopeRaw,
                    R"({"message":"x","accept_external_input":false})"
                );
                XX_TEST_EXPECT_TRUE(onceRes.accepted);
                XX_TEST_EXPECT_FALSE(onceRes.ok);
            }

            // 3) 查询状态: 刚跑完的会话是 idle / subagent / completed
            if (!subSessionId.empty()) {
                auto q = co_await callQuery(sessionScopeRaw, subSessionId);
                XX_TEST_EXPECT_TRUE(q.ok);
                if (q.ok) {
                    auto info = parseJson(q.text);
                    XX_TEST_EXPECT_EQ(info.value("state", std::string{}), std::string{"idle"});
                    XX_TEST_EXPECT_EQ(info.value("kind", std::string{}), std::string{"subagent"});
                    XX_TEST_EXPECT_FALSE(info.value("running", false));
                    XX_TEST_EXPECT_EQ(
                        info.value("lastOutcome", std::string{}),
                        std::string{"completed"}
                    );
                    XX_TEST_EXPECT_FALSE(info.value("agentType", std::string{}).empty());
                }
            }
            {
                auto missing = co_await callQuery(sessionScopeRaw, "sess_no_such_missing");
                XX_TEST_EXPECT_TRUE(missing.ok);
                if (missing.ok) {
                    auto info = parseJson(missing.text);
                    XX_TEST_EXPECT_EQ(
                        info.value("state", std::string{}),
                        std::string{"not_found"}
                    );
                }
            }

            // 4) submit_input: 投一条输入 -> 经过 running 再回到 idle
            if (!subSessionId.empty()) {
                g_da_sim_delay_ms = 200;
                auto submitRes = co_await callSubmit(
                    sessionScopeRaw,
                    subSessionId,
                    R"({"text":"second via submit"})"
                );
                XX_TEST_EXPECT_TRUE(submitRes.ok);
                if (submitRes.ok) {
                    auto ack    = parseJson(submitRes.text);
                    const auto st = ack.value("status", std::string{});
                    // 空闲会话上投递: 立即开轮 (started); 台词不阻塞时也接受排队的取值
                    XX_TEST_EXPECT_TRUE(st == "started" || st == "queued" || st == "steered");
                    XX_TEST_EXPECT_EQ(
                        ack.value("delivery", std::string{}),
                        std::string{"next-turn"}
                    );
                    XX_TEST_EXPECT_FALSE(ack.value("itemId", std::string{}).empty());
                }
                const bool sawRunning = co_await waitState(
                    subSessionId,
                    [](const utilxx_base::Json& info) {
                        return info.value("state", std::string{}) == "running";
                    },
                    30000
                );
                XX_TEST_EXPECT_TRUE(sawRunning);
                const bool backIdle = co_await waitState(
                    subSessionId,
                    [](const utilxx_base::Json& info) {
                        return info.value("state", std::string{}) == "idle"
                               && info.value("queueSize", int64_t{0}) == 0
                               && info.value("lastOutcome", std::string{}) == "completed";
                    },
                    30000
                );
                XX_TEST_EXPECT_TRUE(backIdle);
                g_da_sim_delay_ms = 0;
                // 输入 JSON 不合法: 按失败交回
                auto badInput = co_await callSubmit(sessionScopeRaw, subSessionId, "not-json");
                XX_TEST_EXPECT_TRUE(badInput.accepted);
                XX_TEST_EXPECT_FALSE(badInput.ok);
                // 不认识的投递方式: 按失败交回
                auto badDelivery = co_await callSubmit(
                    sessionScopeRaw,
                    subSessionId,
                    R"({"text":"x","delivery":"no-such"})"
                );
                XX_TEST_EXPECT_TRUE(badDelivery.accepted);
                XX_TEST_EXPECT_FALSE(badDelivery.ok);
                XX_TEST_EXPECT_TRUE(
                    badDelivery.error.find("delivery") != std::string::npos
                );
            }

            // 5) 已有会话上续跑: agent_session_id 指定既有会话
            if (!subSessionId.empty()) {
                auto resumeParams = utilxx_base::Json{
                    {"agent_session_id", subSessionId                      },
                    {"message",          "resume via run_agent_session"   },
                };
                auto resumeRes = co_await callRun(sessionScopeRaw, resumeParams.dump());
                XX_TEST_EXPECT_TRUE(resumeRes.accepted);
                XX_TEST_EXPECT_TRUE(resumeRes.ok);
                if (resumeRes.ok) {
                    auto out = parseJson(resumeRes.text);
                    XX_TEST_EXPECT_EQ(
                        out.value("agentSessionId", std::string{}),
                        subSessionId
                    );
                    XX_TEST_EXPECT_FALSE(out.value("content", std::string{}).empty());
                }
            }

            // 6) list_sessions: 默认只列根会话; kinds 带 subagent 才列出派生会话
            {
                auto defaultList = co_await callList(sessionScopeRaw, "{}");
                XX_TEST_EXPECT_TRUE(defaultList.ok);
                bool foundInDefault = false;
                if (defaultList.ok) {
                    auto arr = parseJson(defaultList.text);
                    XX_TEST_EXPECT_TRUE(arr.is_array());
                    for (const auto& item : arr) {
                        if (item.value("sessionId", std::string{}) == subSessionId) {
                            foundInDefault = true;
                        }
                    }
                }
                XX_TEST_EXPECT_FALSE(foundInDefault);

                auto subList = co_await callList(
                    sessionScopeRaw,
                    R"({"kinds":["subagent"]})"
                );
                XX_TEST_EXPECT_TRUE(subList.ok);
                bool foundSub = false;
                if (subList.ok) {
                    auto arr = parseJson(subList.text);
                    XX_TEST_EXPECT_TRUE(arr.is_array());
                    for (const auto& item : arr) {
                        if (item.value("sessionId", std::string{}) != subSessionId) {
                            continue;
                        }
                        foundSub = true;
                        XX_TEST_EXPECT_EQ(
                            item.value("kind", std::string{}),
                            std::string{"subagent"}
                        );
                    }
                }
                XX_TEST_EXPECT_TRUE(foundSub);

                auto pageList = co_await callList(
                    sessionScopeRaw,
                    R"({"kinds":["subagent"],"limit":1})"
                );
                XX_TEST_EXPECT_TRUE(pageList.ok);
                if (pageList.ok) {
                    auto arr = parseJson(pageList.text);
                    XX_TEST_EXPECT_TRUE(arr.is_array());
                    XX_TEST_EXPECT_EQ(arr.size(), size_t{1});
                }
                auto badList = co_await callList(
                    sessionScopeRaw,
                    R"({"kinds":"subagent"})"
                );
                XX_TEST_EXPECT_TRUE(badList.accepted);
                XX_TEST_EXPECT_FALSE(badList.ok);
            }

            // 7) 根会话: 没有登记记录, submit_input 按需在端点上建运行时
            {
                const std::string rootSessionId = "sess_plugin_root";
                auto              rootSubmit    = co_await callSubmit(
                    sessionScopeRaw,
                    rootSessionId,
                    R"({"text":"hello root session"})"
                );
                XX_TEST_EXPECT_TRUE(rootSubmit.accepted);
                XX_TEST_EXPECT_TRUE(rootSubmit.ok);
                // 等这一轮跑完并写进会话库的列表索引, 默认列表就能看到它
                bool listedRoot = false;
                const auto deadline
                    = std::chrono::steady_clock::now() + std::chrono::seconds{30};
                while (std::chrono::steady_clock::now() < deadline) {
                    auto rootQuery = co_await callQuery(sessionScopeRaw, rootSessionId);
                    if (rootQuery.ok) {
                        auto info = parseJson(rootQuery.text);
                        if (info.value("state", std::string{}) == "idle"
                            && info.value("kind", std::string{}) == "agent"
                            && info.value("lastOutcome", std::string{}) == "completed") {
                            break;
                        }
                    }
                    co_await pause(10);
                }
                auto rootQuery = co_await callQuery(sessionScopeRaw, rootSessionId);
                XX_TEST_EXPECT_TRUE(rootQuery.ok);
                if (rootQuery.ok) {
                    auto info = parseJson(rootQuery.text);
                    XX_TEST_EXPECT_EQ(
                        info.value("state", std::string{}),
                        std::string{"idle"}
                    );
                    XX_TEST_EXPECT_EQ(
                        info.value("kind", std::string{}),
                        std::string{"agent"}
                    );
                }
                for (int attempt = 0; attempt < 100 && !listedRoot; ++attempt) {
                    auto listRes = co_await callList(sessionScopeRaw, "{}");
                    if (listRes.ok) {
                        auto arr = parseJson(listRes.text);
                        if (arr.is_array()) {
                            for (const auto& item : arr) {
                                if (item.value("sessionId", std::string{}) == rootSessionId
                                    && item.value("kind", std::string{}) == "agent") {
                                    listedRoot = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (!listedRoot) {
                        co_await pause(100);
                    }
                }
                XX_TEST_EXPECT_TRUE(listedRoot);
                // 取消空闲会话: 没有在跑的轮次 -> 按失败交回
                auto cancelIdle = co_await callCancel(sessionScopeRaw, rootSessionId);
                XX_TEST_EXPECT_TRUE(cancelIdle.accepted);
                XX_TEST_EXPECT_FALSE(cancelIdle.ok);
            }

            // 8) cancel_session: 慢轮次跑起来后取消 -> 回到 idle, 结果是 canceled
            if (!subSessionId.empty()) {
                g_da_sim_delay_ms = 400;
                auto slowSubmit  = co_await callSubmit(
                    sessionScopeRaw,
                    subSessionId,
                    R"({"text":"slow turn to cancel"})"
                );
                XX_TEST_EXPECT_TRUE(slowSubmit.ok);
                const bool running = co_await waitState(
                    subSessionId,
                    [](const utilxx_base::Json& info) {
                        return info.value("state", std::string{}) == "running";
                    },
                    30000
                );
                XX_TEST_EXPECT_TRUE(running);
                auto cancelRes = co_await callCancel(sessionScopeRaw, subSessionId);
                XX_TEST_EXPECT_TRUE(cancelRes.accepted);
                XX_TEST_EXPECT_TRUE(cancelRes.ok);
                const bool canceled = co_await waitState(
                    subSessionId,
                    [](const utilxx_base::Json& info) {
                        return info.value("state", std::string{}) == "idle"
                               && info.value("lastOutcome", std::string{}) == "canceled";
                    },
                    30000
                );
                XX_TEST_EXPECT_TRUE(canceled);
                g_da_sim_delay_ms = 0;
            }

            // 9) 关注 / 取消关注: 关注期间回收跳过该会话 (独立容器: 短空闲超时)
            {
                agentxx::agent::AgentHost::Config sweepCfg;
                sweepCfg.ioCtx                   = io;
                sweepCfg.agentSessionIdleTimeout = std::chrono::milliseconds{60};
                sweepCfg.maxAgentSessions        = 0;
                sweepCfg.agentFactory            = hostCfg.agentFactory;
                auto sweepHost                   = agentxx::agent::AgentHost::create(sweepCfg);
                const auto sweepDir
                    = std::filesystem::temp_directory_path()
                      / fmt::format(
                          "agentxx_rt_sweep_{}",
                          std::chrono::steady_clock::now().time_since_epoch().count()
                      );
                std::error_code sweepEc;
                std::filesystem::create_directories(sweepDir, sweepEc);
                auto sweepRootCfg                 = makeConfig(baseUrl, "sweep root prompt");
                sweepRootCfg->enableSessionStore  = true;
                sweepRootCfg->dataDir             = sweepDir.string();
                auto sweepRoot                    = sweepHost->createAgent(sweepRootCfg);
                XX_TEST_EXPECT_TRUE(sweepRoot != nullptr);
                co_await sweepRoot->init();
                sweepHost->attachRoot(sweepRoot);
                auto sweepCtx          = sweepRoot->getContext();
                sweepCtx->pluginMount = co_await mgr->mountAgentAsync(sweepCtx);
                XX_TEST_EXPECT_TRUE(sweepCtx->pluginMount != nullptr);
                agentxx::plugin::ScopeRef sweepScope{
                    sweepCtx->pluginMount->agentId(),
                    sweepCtx->pluginMount->mountSeq()
                };
                auto sweepScopeRaw = sweepScope.raw();

                auto sweepRun = co_await callRun(
                    sweepScopeRaw,
                    R"({"message":"sweep me","enable_session_store":true})"
                );
                XX_TEST_EXPECT_TRUE(sweepRun.ok);
                std::string sweepSid;
                if (sweepRun.ok) {
                    auto out = parseJson(sweepRun.text);
                    sweepSid = out.value("agentSessionId", std::string{});
                }
                XX_TEST_EXPECT_FALSE(sweepSid.empty());
                if (!sweepSid.empty()) {
                    auto focusRes = co_await callFocus(sweepScopeRaw, sweepSid, true);
                    XX_TEST_EXPECT_TRUE(focusRes.accepted);
                    XX_TEST_EXPECT_TRUE(focusRes.ok);
                    bool focusedFlag = false;
                    const auto hostEndpoint = sweepHost->endpoint();
                    if (hostEndpoint) {
                        focusedFlag = hostEndpoint->hasSessionFocus("root", sweepSid);
                    }
                    XX_TEST_EXPECT_TRUE(focusedFlag);
                    // 等过空闲超时与几个回收周期: 有关注不回收
                    co_await pause(250);
                    XX_TEST_EXPECT_EQ(sweepHost->agentSessionCount(), size_t{1});
                    XX_TEST_EXPECT_EQ(sweepHost->sweepAgentSessions(), size_t{0});

                    // 取消关注后空闲超时到点即被回收
                    auto unfocusRes = co_await callFocus(sweepScopeRaw, sweepSid, false);
                    XX_TEST_EXPECT_TRUE(unfocusRes.accepted);
                    XX_TEST_EXPECT_TRUE(unfocusRes.ok);
                    const bool swept = co_await waitUntil(
                        ex,
                        std::chrono::seconds{10},
                        [&]() { return sweepHost->agentSessionCount() == 0; }
                    );
                    XX_TEST_EXPECT_TRUE(swept);
                    // 回收后只剩会话库: 查询按会话库答复 idle / subagent, 不加载会话
                    auto coldQuery = co_await callQuery(sweepScopeRaw, sweepSid);
                    XX_TEST_EXPECT_TRUE(coldQuery.ok);
                    if (coldQuery.ok) {
                        auto info = parseJson(coldQuery.text);
                        XX_TEST_EXPECT_EQ(
                            info.value("state", std::string{}),
                            std::string{"idle"}
                        );
                        XX_TEST_EXPECT_EQ(
                            info.value("kind", std::string{}),
                            std::string{"subagent"}
                        );
                        XX_TEST_EXPECT_FALSE(info.value("running", false));
                    }
                    // 派生会话不在运行: 不按根会话新建运行时, 按失败交回
                    auto coldSubmit = co_await callSubmit(
                        sweepScopeRaw,
                        sweepSid,
                        R"({"text":"back again"})"
                    );
                    XX_TEST_EXPECT_TRUE(coldSubmit.accepted);
                    XX_TEST_EXPECT_FALSE(coldSubmit.ok);
                    XX_TEST_EXPECT_TRUE(
                        coldSubmit.error.find("not running") != std::string::npos
                    );
                }
                co_await mgr->unmountAgentAsync(sweepCtx->pluginMount->agentId());
                sweepCtx->pluginMount.reset();
                for (int attempt = 0; attempt < 20; ++attempt) {
                    std::error_code ec;
                    std::filesystem::remove_all(sweepDir, ec);
                    if (!ec) {
                        break;
                    }
                    co_await pause(50);
                }
            }

            // 收尾: 拆挂载、卸根, 不留根给后面的用例
            co_await mgr->unmountAgentAsync(sessionRootCtx->pluginMount->agentId());
            sessionRootCtx->pluginMount.reset();
            host->unmountRoot(rootId);
            for (int attempt = 0; attempt < 20; ++attempt) {
                std::error_code ec;
                std::filesystem::remove_all(sessionRootDir, ec);
                if (!ec) {
                    break;
                }
                co_await pause(50);
            }
        }
    }

    // ===================== 15. 禁用回收 =====================
    {
        // 重新挂一个根 + 一个通道, 然后禁用插件: 两者都要消失
        AgentxxPluginMountRootSpec spec{};
        spec.struct_size = sizeof(AgentxxPluginMountRootSpec);
        spec.name        = PluginStringView::fromCstr("probe_disabled");
        spec.config_json = PluginStringView::from(std::string_view{cfgA});
        std::string rootC;
        const auto  mountReply
            = callRuntime<&AgentxxPluginRuntimeInterface::mount_root>(hostView, runtime, &spec);
        XX_TEST_EXPECT_TRUE(mountReply.ok);
        rootC = mountReply.text;
        XX_TEST_EXPECT_FALSE(rootC.empty());

        AgentxxPluginChannelSpec chSpec{};
        chSpec.struct_size = sizeof(AgentxxPluginChannelSpec);
        chSpec.root_id     = PluginStringView::from(std::string_view{rootC});
        chSpec.session_id  = PluginStringView::fromCstr("rt_sess_disabled");
        chSpec.on_event    = &onChannelEvent;
        chSpec.user_data   = &sinkC;
        const auto channelReply
            = callRuntime<&AgentxxPluginRuntimeInterface::open_channel>(hostView, runtime, &chSpec);
        XX_TEST_EXPECT_TRUE(channelReply.ok);
        const int64_t channelC = channelReply.id();
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() { return sinkC.count(AGENTXX_PLUGIN_CHANNEL_EVENT_READY) > 0; }
        ));

        // 禁用: 主程序侧注册整批移除 → 运行时对象按归属回收
        co_await mgr->disable(inst->name);
        XX_TEST_EXPECT_TRUE(co_await waitUntil(
            ex,
            30s,
            [&]() {
                return sinkC.count(AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED) > 0
                       && host->rootCount() == 0;
            }
        ));
        XX_TEST_EXPECT_TRUE(host->findRoot(rootC) == nullptr);
        // 禁用后本实例的一切入口都先被框架挡下 (admission lease 不再发放), 因此这里
        // 拿到的是"未受理"而不是"通道不存在"
        const auto afterDisable
            = callRuntime<&AgentxxPluginRuntimeInterface::send_input>(
                hostView,
                runtime,
                channelC,
                &SvArg(R"({"text":"x"})")
            );
        XX_TEST_EXPECT_FALSE(afterDisable.ok);
        const auto afterDisableList
            = callRuntime<&AgentxxPluginRuntimeInterface::list_runtime>(hostView, runtime);
        XX_TEST_EXPECT_FALSE(afterDisableList.ok);
        // 根与通道的确已经被回收 (从主程序侧看)
        XX_TEST_EXPECT_TRUE(host->findRoot(rootC) == nullptr);
    }

    // ---- 收尾: 放开实例记录, 让容器关根时不再等插件关闭 ----
    mgr->plugins_.erase(inst->name);
    co_return;
}

} // namespace

// ===========================================================================
// 入口
// ===========================================================================

asio::awaitable<TestResult> run_plugin_agent_runtime_tests() {
    g_rt_passed = 0;
    g_rt_failed = 0;

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "runtime answer";
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_tool_calls_remaining = 0;
    g_da_sim_delay_ms             = 0;

    // 容器自己的 io 线程: 根 init、会话驱动循环、通道收发、事件回调都在这一条上
    // (生产里这条线程由主程序提供; 用例自己给它一条, 否则 run() 永远不会开始跑)
    auto io   = std::make_shared<asio::io_context>();
    auto work = asio::make_work_guard(*io);
    auto fut  = asio::co_spawn(*io, runBody(io, baseUrl), asio::use_future);
    std::thread ioThread([io]() {
        io->run();
    });

    // 用例线程等容器线程跑完 (容器线程不会反过来等这条线程)
    try {
        fut.get();
    } catch (const std::exception& e) {
        TEST_FAIL << "plugin_agent_runtime body threw: " << e.what() << std::endl;
        g_rt_failed++;
    }

    work.reset();
    io->stop();
    if (ioThread.joinable()) {
        ioThread.join();
    }
    // 模拟服务可能在一条轮次刚结束时还有连接在收尾, 交由它的析构处理
    co_return TestResult{g_rt_passed, g_rt_failed};
}

} // namespace test
} // namespace agentxx
