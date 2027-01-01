#include "agentxx-test/core/test_input_delivery.h"
#include "agentxx-test/fixtures/llm_simulator.h" // 本地 LLM 模拟器 startDaSimServer/g_da_sim_*
#include "agentxx-test/fixtures/endpoint_fixture.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/session_inbox.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/store/value_store.h"
#include "agentxx/util/exception.h"
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fmt/format.h>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_id_passed = 0;
int g_id_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_id_passed
#define XX_TEST_FAILED g_id_failed

namespace agentxx {
namespace test {

using namespace utilxx_base;
namespace fs = std::filesystem;

namespace {

/// 客户端收到的消息记录 (由测试协程从传输层读入)
struct ClientRecorder {
    struct Ack {
        uint64_t    requestId = 0;
        std::string status;
        std::string reason;
        std::string detail;
        std::string itemId;
        std::string delivery;
    };

    std::mutex                                          mu;
    std::vector<Ack>                                    acks;
    std::vector<agentxx::agent::WireError>              errors;
    std::vector<agentxx::agent::WireMessageQueueUpdate> queues;
    std::vector<agentxx::agent::WireDelta>              deltas;
    std::vector<agentxx::agent::WireTurnResult>         turns;
    std::atomic<int>                                    turnResults{0};

    void handle(agentxx::agent::WireMessage msg) {
        std::visit(
            [this](auto&& m) {
                using T = std::decay_t<decltype(m)>;
                if constexpr (std::is_same_v<T, agentxx::agent::WireReply>) {
                    // 输入受理应答 (v6: 统一是 reply, data = {status, delivery, itemId, reason, detail})
                    if (m.data.is_object() && m.data.contains("status")) {
                        const auto d = agentxx::agent::io::replyDataUserInputFromJson(m.data);
                        std::lock_guard<std::mutex> lock(mu);
                        acks.push_back(
                            Ack{m.requestId, d.status, d.reason, d.detail, d.itemId, d.delivery}
                        );
                    }
                } else if constexpr (std::is_same_v<T, agentxx::agent::WireError>) {
                    std::lock_guard<std::mutex> lock(mu);
                    errors.push_back(m);
                } else if constexpr (std::is_same_v<T, agentxx::agent::WireMessageQueueUpdate>) {
                    std::lock_guard<std::mutex> lock(mu);
                    queues.push_back(m);
                } else if constexpr (std::is_same_v<T, agentxx::agent::WireDelta>) {
                    std::lock_guard<std::mutex> lock(mu);
                    deltas.push_back(m);
                } else if constexpr (std::is_same_v<T, agentxx::agent::WireTurnResult>) {
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        turns.push_back(m);
                    }
                    turnResults.fetch_add(1);
                }
            },
            std::move(msg)
        );
    }

    std::optional<Ack> ack(size_t index) {
        std::lock_guard<std::mutex> lock(mu);
        return index < acks.size() ? std::optional<Ack>{acks[index]} : std::nullopt;
    }

    size_t ackCount() {
        std::lock_guard<std::mutex> lock(mu);
        return acks.size();
    }

    size_t errorCount() {
        std::lock_guard<std::mutex> lock(mu);
        return errors.size();
    }

    std::string lastQueueState() {
        std::lock_guard<std::mutex> lock(mu);
        return queues.empty() ? std::string{} : queues.back().state;
    }

    bool lastQueueRecovered() {
        std::lock_guard<std::mutex> lock(mu);
        if (queues.empty()) {
            return false;
        }
        for (const auto& item : queues.back().items) {
            if (item.recovered) {
                return true;
            }
        }
        return false;
    }

    /// 最近一次轮次结果的错误文本 (诊断用; 无结果时返回 "<no turn>")
    std::string lastTurnError() {
        std::lock_guard<std::mutex> lock(mu);
        return turns.empty() ? std::string{"<no turn>"} : turns.back().errorMessage;
    }

    /// 是否收到过包含指定文本的展示消息增量 (InsertMessage/TurnStart)
    bool sawViewMessageWithText(std::string_view text) {
        std::lock_guard<std::mutex> lock(mu);
        for (const auto& d : deltas) {
            if (d.message && d.message->text.find(text) != std::string::npos) {
                return true;
            }
            if (d.text.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

/// 等待条件成立 (轮转 io 线程: 每 15ms 轮询一次, 不用阻塞 sleep)
/// - 轮询期间推进夹具 agent 的 io_context: 端点与会话运行时都在它上面跑
asio::awaitable<bool> waitFor(std::function<bool()> cond, int timeoutMs = 8000, int pollMs = 15) {
    auto ex       = co_await asio::this_coro::executor;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    while (std::chrono::steady_clock::now() < deadline) {
        agentxx::test::pumpEndpointIos();
        if (cond()) {
            co_return true;
        }
        asio::steady_timer t(ex);
        t.expires_after(std::chrono::milliseconds{pollMs});
        utilxx_base::AsioErrorCode ec;
        co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_return cond();
}

/// 非阻塞等待 (仅推进时间, 用于"某事件不应发生"的用例)
/// - 等待期间推进夹具 agent 的 io_context: 端点与会话运行时都在它上面跑
asio::awaitable<void> spin(std::chrono::milliseconds total) {
    const auto deadline = std::chrono::steady_clock::now() + total;
    while (std::chrono::steady_clock::now() < deadline) {
        agentxx::test::pumpEndpointIos();
        auto ex = co_await asio::this_coro::executor;
        asio::steady_timer t(ex);
        t.expires_after(std::chrono::milliseconds{1});
        utilxx_base::AsioErrorCode ec;
        co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
}

/// 测试夹具: 本地 LLM 模拟器 + BaseAgent + 会话端点 + 客户端传输
struct Fixture {
    DaSimServer                                           sim;
    std::shared_ptr<agentxx::agent::AgentConfig>          cfg;
    std::shared_ptr<agentxx::agent::BaseAgent>            agent;
    std::shared_ptr<agentxx::test::EndpointFixture>       endpoint;
    std::shared_ptr<ClientRecorder>                       recorder;
    std::shared_ptr<agentxx::agent::AgentIOTransportBase> clientT;
    std::string                                           sessionId;
    uint64_t                                              reqSeq = 0;
    bool                                                  helloDone = false;

    ~Fixture() {
        if (clientT) {
            clientT->close();
        }
        if (endpoint) {
            endpoint->close();
        }
        sim.stop();
    }

    /// 发 hello + 关注会话 (只做一次 hello; 后续每次调用只重发 focus)
    void handshake() {
        if (!helloDone) {
            helloDone = true;
            agentxx::agent::WireHello hello;
            hello.protocolVersion = agentxx::agent::WireProtocol::kVersion;
            clientT->send(agentxx::agent::WireMessage{std::move(hello)});
        }
        agentxx::agent::WireSessionFocus focus;
        focus.agentId     = "root";
        focus.sessionId   = sessionId;
        focus.requestId       = ++reqSeq;
        focus.historyTail = 0;
        clientT->send(agentxx::agent::WireMessage{std::move(focus)});
    }

    /// 该会话的运行时 (关注该会话之后才有)
    std::shared_ptr<agentxx::agent::SessionRuntime> runtime() {
        return endpoint->endpoint()->findSessionRuntime("root", sessionId);
    }

    /// 运行时未建出时的安全访问: 返回 Idle / false / 0, 由用例自己的断言记失败
    agentxx::agent::SessionQueueState queueState() {
        auto rt = runtime();
        return rt ? rt->queueState() : agentxx::agent::SessionQueueState::Idle;
    }
    bool queuePaused() {
        auto rt = runtime();
        return rt && rt->isQueuePausedForTest();
    }
    size_t queueSize() {
        auto rt = runtime();
        return rt ? rt->queueSizeForTest() : 0;
    }

    /// 发 cancel (取消当前轮次)
    void cancel() {
        agentxx::agent::WireCancel c;
        c.agentId   = "root";
        c.sessionId = sessionId;
        c.requestId     = ++reqSeq;
        clientT->send(agentxx::agent::WireMessage{std::move(c)});
    }

    /// 发送用户输入 (投递模式/请求序号可选)
    void send(std::string text, std::string delivery = {}, uint64_t requestId = 0) {
        agentxx::agent::WireUserInput input;
        input.agentId   = "root";
        input.sessionId = sessionId;
        input.text      = std::move(text);
        input.delivery  = std::move(delivery);
        input.requestId     = (requestId != 0) ? requestId : ++reqSeq;
        clientT->send(agentxx::agent::WireMessage{std::move(input)});
    }
};

/// 创建夹具 (可选持久化数据目录)
asio::awaitable<std::shared_ptr<Fixture>> makeFixture(
    std::string sessionId,
    std::string dataDir  = {},
    std::string response = "ok response"
) {
    auto fx                       = std::make_shared<Fixture>();
    fx->sim                       = startDaSimServer();
    g_da_sim_response_content     = std::move(response);
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_fail_count           = 0;
    g_da_sim_delay_ms             = 0;
    g_da_sim_tool_calls_remaining = -1;

    const auto baseUrl       = "http://127.0.0.1:" + std::to_string(fx->sim.port);
    fx->cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    fx->cfg->model.baseUrl   = baseUrl;
    fx->cfg->model.apiKey    = "EMPTY";
    fx->cfg->model.modelName = "default-model";
    fx->cfg->llmMaxRetry     = 1;
    if (!dataDir.empty()) {
        fx->cfg->dataDir = dataDir;
        // 会话持久化默认关闭 (库使用方按需开启): 收件箱用例要求写入磁盘
        fx->cfg->enableSessionStore = true;
    }

    fx->agent = std::make_shared<agentxx::agent::BaseAgent>(fx->cfg);
    co_await fx->agent->init();

    auto ex = co_await asio::this_coro::executor;

    fx->sessionId = sessionId;
    fx->endpoint  = agentxx::test::EndpointFixture::create(fx->agent);
    fx->recorder  = std::make_shared<ClientRecorder>();
    fx->clientT   = fx->endpoint->client();

    // 传输对象与记录器均按值捕获 (分离协程可能比测试函数活得久)
    asio::co_spawn(
        ex,
        keepAliveRun([clientT = fx->clientT, recorder = fx->recorder]() -> asio::awaitable<void> {
            while (clientT->alive()) {
                auto msg = co_await clientT->recv();
                if (!msg) {
                    break;
                }
                recorder->handle(std::move(*msg));
            }
        }),
        asio::detached
    );
    // 握手 + 关注会话 (之后服务端开始推该会话的消息)
    fx->handshake();
    // 关注会话后端点才建出该会话的运行时: 等它就绪再交给用例
    if (!co_await waitFor([&] {
            return fx->runtime() != nullptr;
        })) {
        XX_TEST_FAILED++;
        TEST_FAIL << "session runtime was not created within 8s" << std::endl;
    }
    co_return fx;
}

/// 创建唯一临时目录
std::string makeTempRoot() {
    auto dir = fs::temp_directory_path()
               / fmt::format(
                   "agentxx_id_test_{}",
                   std::chrono::steady_clock::now().time_since_epoch().count()
               );
    fs::create_directories(dir);
    return dir.string();
}

void removeTempRoot(const std::string& root) {
    for (int attempt = 0; attempt < 40; ++attempt) {
        std::error_code ec;
        fs::remove_all(utilxx_base::utf8ToPath(root), ec);
        if (!ec) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
}

/// 会话当前 LLM 上下文里是否包含指定文本
bool contextHasText(
    const std::shared_ptr<agentxx::agent::BaseAgent>& agent,
    std::string_view                                  sessionId,
    std::string_view                                  text
) {
    auto session = agent->agentContext->sessions->get(sessionId);
    if (!session) {
        return false;
    }
    for (const auto& m : session->messages()) {
        // 只看非 system 消息: 内置系统提示词里就描述了这些标记的含义
        // (`[Store: ...]` 等), 一并搜会恒为真
        if (m.role == "system") {
            continue;
        }
        if (m.content.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// 会话上下文里最后一条 user 消息的内容 (无 user 消息时为空串)
std::string lastUserMessage(
    const std::shared_ptr<agentxx::agent::BaseAgent>& agent,
    std::string_view                                  sessionId
) {
    auto session = agent->agentContext->sessions->get(sessionId);
    if (!session) {
        return {};
    }
    const auto& messages = session->messages();
    for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
        if (it->role == "user") {
            return it->content;
        }
    }
    return {};
}

/// 从提示文本里收集"取回地址" (`... by ID `<ref>`. ...`)
/// - 提示里的地址带反引号 (便于按代码显示), 解析时跳过
/// - 返回句柄文本 (`call:3` / `tool:7`), 由调用方按 SessionStore/ValueStore 取回
std::vector<std::string> shareStoreIdsInText(std::string_view text) {
    std::vector<std::string> refs;
    size_t                   pos = 0;
    while ((pos = text.find("by ID ", pos)) != std::string_view::npos) {
        auto begin = pos + 6;
        if (begin < text.size() && text[begin] == '`') {
            ++begin;
        }
        auto end = begin;
        while (end < text.size()
               && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == ':'
                   || text[end] == '/' || text[end] == '_')) {
            ++end;
        }
        if (end > begin) {
            refs.emplace_back(text.substr(begin, end - begin));
        }
        pos = begin;
    }
    return refs;
}

/// 按句柄文本从共享存储取出原文 (纯数字按旧格式的 session / tool 解析)
std::optional<std::string> shareStoreValueOfRef(
    const std::shared_ptr<agentxx::agent::BaseAgent>& agent,
    std::string_view                                  sessionId,
    std::string_view                                  refText
) {
    if (!agent || !agent->agentContext || !agent->agentContext->store) {
        return std::nullopt;
    }
    const auto ref = agentxx::store::StoreRef::parse(refText);
    if (!ref.has_value() || ref->id == 0) {
        return std::nullopt;
    }
    return agentxx::util::catchError<std::optional<std::string>>(
        [&]() -> std::optional<std::string> {
            return agent->agentContext->store->get(sessionId, ref->ns, ref->id);
        },
        [](std::string) -> std::optional<std::string> {
            return std::nullopt;
        }
    );
}

/// 展示历史 (viewMessages) 里是否存在包含指定文本的消息
bool viewMessagesHasText(
    const std::shared_ptr<agentxx::agent::BaseAgent>& agent,
    std::string_view                                  sessionId,
    std::string_view                                  text
) {
    auto session = agent->agentContext->sessions->get(sessionId);
    if (!session) {
        return false;
    }
    for (const auto& vm : session->viewWindow()) {
        if (vm.text.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 1. 投递结果显式化: started / queued / rejected
// ---------------------------------------------------------------------------

asio::awaitable<void> test_input_ack_statuses() {
    auto fx = co_await makeFixture("ack-test-session", {}, "ack test response");

    // ① 空内容 → rejected + empty_content
    fx->send("", std::string{agentxx::agent::InputDelivery::NextTurn}, 1);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 1;
    }));
    if (auto ack = fx->recorder->ack(0)) {
        XX_TEST_EXPECT_EQ(ack->requestId, uint64_t{1});
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Rejected});
        XX_TEST_EXPECT_EQ(
            ack->reason,
            std::string{agentxx::agent::InputRejectReason::EmptyContent}
        );
    }

    // ② 带另一个会话地址的输入被路由到那个会话 (v6 按地址寻址, 没有"会话不匹配")
    {
        agentxx::agent::WireUserInput input;
        input.agentId   = "root";
        input.sessionId = "other-session";
        input.text      = "hello other";
        input.requestId     = 2;
        fx->clientT->send(agentxx::agent::WireMessage{std::move(input)});
    }
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 2;
    }));
    if (auto ack = fx->recorder->ack(1)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Started});
    }
    // 输入落在 other-session 上, 当前关注的会话上下文里没有它
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return contextHasText(fx->agent, "other-session", "hello other");
    }));
    XX_TEST_EXPECT_FALSE(contextHasText(fx->agent, fx->sessionId, "hello other"));

    // ③ 未知投递模式 → rejected + bad_delivery
    fx->send("hello", "teleport", 3);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 3;
    }));
    if (auto ack = fx->recorder->ack(2)) {
        XX_TEST_EXPECT_EQ(ack->reason, std::string{agentxx::agent::InputRejectReason::BadDelivery});
    }

    // ④ 空闲时正常输入 → started
    fx->send("turn one", std::string{agentxx::agent::InputDelivery::NextTurn}, 4);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 4;
    }));
    if (auto ack = fx->recorder->ack(3)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Started});
        XX_TEST_EXPECT_EQ(ack->delivery, std::string{agentxx::agent::InputDelivery::NextTurn});
        XX_TEST_EXPECT_TRUE(!ack->itemId.empty());
    }

    // ⑤ 轮次进行中再发一条 → queued (等待当前轮次结束)
    co_await spin(std::chrono::milliseconds{30});
    fx->send("turn two", std::string{agentxx::agent::InputDelivery::NextTurn}, 5);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 5;
    }));
    if (auto ack = fx->recorder->ack(4)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Queued});
    }

    // ⑥ 不带请求序号 (requestId == 0): 照样受理并应答, 应答里的 requestId 是 0
    //    (v6 每个请求都回一条 reply; 不带序号的客户端按 requestId 0 自行忽略)
    const size_t before = fx->recorder->ackCount();
    {
        agentxx::agent::WireUserInput input;
        input.agentId   = "root";
        input.sessionId = fx->sessionId;
        input.text      = "legacy input";
        input.delivery  = std::string{agentxx::agent::InputDelivery::NextTurn};
        input.requestId     = 0;
        fx->clientT->send(agentxx::agent::WireMessage{std::move(input)});
    }
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= before + 1;
    }));
    if (auto ack = fx->recorder->ack(before)) {
        XX_TEST_EXPECT_EQ(ack->requestId, uint64_t{0});
    }
}

// ---------------------------------------------------------------------------
// 2. 队列状态机: idle → running → paused → 消化积压 → idle
// ---------------------------------------------------------------------------

asio::awaitable<void> test_queue_state_machine() {
    auto fx = co_await makeFixture("state-test-session", {}, "state response");

    XX_TEST_EXPECT_EQ(
        std::string{agentxx::agent::sessionQueueStateText(fx->queueState())},
        std::string{"idle"}
    );

    // 长轮次 (延迟 400ms) 期间排队一条, 再取消 → 队列暂停
    g_da_sim_delay_ms = 400;
    fx->send("slow turn", std::string{agentxx::agent::InputDelivery::NextTurn}, 1);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 1;
    }));
    if (auto ack = fx->recorder->ack(0)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Started});
    }

    fx->send("queued turn", std::string{agentxx::agent::InputDelivery::NextTurn}, 2);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 2;
    }));
    if (auto ack = fx->recorder->ack(1)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Queued});
    }

    fx->cancel();
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->queueState() == agentxx::agent::SessionQueueState::Paused;
    }));
    XX_TEST_EXPECT_TRUE(fx->queuePaused());
    XX_TEST_EXPECT_TRUE(fx->queueSize() >= 1);
    // 队列状态经 WireMessageQueueUpdate 同步给客户端 (投递后需等接收方处理)
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->lastQueueState() == "paused";
    }));

    // 用户发新输入 → 解除暂停并消化积压队列 (本条排在积压之后)
    g_da_sim_delay_ms     = 0;
    const int turnsBefore = fx->recorder->turnResults.load();
    fx->send("resume turn", std::string{agentxx::agent::InputDelivery::NextTurn}, 3);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 3;
    }));
    if (auto ack = fx->recorder->ack(2)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Queued});
    }

    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->turnResults.load() >= turnsBefore + 2
               && fx->queueSize() == 0;
    }));
    // 消化完积压队列后回到 idle (失败时把实际状态与最近轮次错误一起打印, 便于定位)
    const auto stateText
        = std::string{agentxx::agent::sessionQueueStateText(fx->queueState())};
    if (stateText != "idle") {
        TEST_FAIL << "queue can't return to idle: " << stateText
                  << " | last_turn_error=" << fx->recorder->lastTurnError() << std::endl;
    }
    XX_TEST_EXPECT_EQ(stateText, std::string{"idle"});
}

// ---------------------------------------------------------------------------
// 3. next-step 注入: 在下一个 modelcall 边界进入权威上下文
// ---------------------------------------------------------------------------

asio::awaitable<void> test_next_step_injection() {
    auto fx = co_await makeFixture("nextstep-test-session", {}, "next step response");

    // 先触发一次工具调用, 使同一轮次里有第二个 modelcall 边界
    g_da_sim_tool_calls           = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"id", "call_1"},
                          {"name", "no_such_tool_next_step"},
                          {"arguments", "{}"},
                          }
    });
    g_da_sim_tool_calls_remaining = 1;
    g_da_sim_delay_ms             = 250;

    fx->send("first turn", std::string{agentxx::agent::InputDelivery::NextTurn}, 1);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 1;
    }));

    // 轮次进行中发送 next-step: 应在下一个 modelcall 边界注入
    fx->send("steered note", std::string{agentxx::agent::InputDelivery::NextStep}, 2);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 2;
    }));
    if (auto ack = fx->recorder->ack(1)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Steered});
        XX_TEST_EXPECT_EQ(ack->delivery, std::string{agentxx::agent::InputDelivery::NextStep});
    }

    // 注入内容进入权威上下文 (后续请求可见) 与展示历史 (UI 可见)
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return contextHasText(fx->agent, fx->sessionId, "steered note")
               && fx->recorder->sawViewMessageWithText("steered note");
    }));
}

// ---------------------------------------------------------------------------
// 4. inject: 只进入下一次请求, 不改写权威上下文
// ---------------------------------------------------------------------------

asio::awaitable<void> test_inject_only_in_request() {
    auto fx = co_await makeFixture("inject-test-session", {}, "inject response");

    // 空闲时 inject: 不唤醒会话 (不产生轮次), 保持待注入
    fx->send("injected note", std::string{agentxx::agent::InputDelivery::Inject}, 1);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 1;
    }));
    if (auto ack = fx->recorder->ack(0)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Queued});
        XX_TEST_EXPECT_EQ(ack->delivery, std::string{agentxx::agent::InputDelivery::Inject});
    }
    co_await spin(std::chrono::milliseconds{120});
    XX_TEST_EXPECT_EQ(fx->recorder->turnResults.load(), 0);

    // 下一条普通输入触发轮次: 注入内容随本次请求发出, 但不进入权威上下文
    fx->send("real turn", std::string{agentxx::agent::InputDelivery::NextTurn}, 2);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->turnResults.load() >= 1;
    }));

    bool inRequest = false;
    if (g_da_sim_request_count.load() >= 1) {
        inRequest = g_da_sim_last_request.dump().find("injected note") != std::string::npos;
    }
    XX_TEST_EXPECT_TRUE(inRequest);
    XX_TEST_EXPECT_TRUE(!contextHasText(fx->agent, fx->sessionId, "injected note"));
    XX_TEST_EXPECT_TRUE(!fx->recorder->sawViewMessageWithText("injected note"));
}

// ---------------------------------------------------------------------------
// 4.1 事件输入的 inject 投递: 正文首行已经是 `[Event] <名字>`, 不再前置来源标记
// (来源前缀原本是给“只在本请求可见、历史里找不到来历”的注入内容标出来源用的)
// ---------------------------------------------------------------------------

asio::awaitable<void> test_event_inject_has_no_source_prefix() {
    auto fx = co_await makeFixture("event-inject-prefix-session", {}, "event inject response");

    // 直接登记一条事件来源的 inject 待注入输入 (只测来源前缀, 不经过事件中心)
    auto session = fx->agent->agentContext->sessions->get(fx->sessionId);
    XX_TEST_EXPECT_TRUE(session != nullptr);
    if (!session) {
        co_return;
    }
    agentxx::agent::MessageQueueItem input;
    input.text        = "[Event] chat.message\n[Info]\nmode: first\nstatus: value\n[Content]\nhi";
    input.source      = std::string{agentxx::agent::kInputSourceEventPrefix} + "chat.message";
    input.delivery    = std::string{agentxx::agent::InputDelivery::Inject};
    input.createdAtMs = 1;
    session->enqueuePendingInput(std::move(input));

    // 下一条普通输入触发轮次: 注入内容随本次请求发出
    fx->send("real turn", std::string{agentxx::agent::InputDelivery::NextTurn}, 1);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->turnResults.load() >= 1;
    }));

    const auto dumped = g_da_sim_last_request.dump();
    XX_TEST_EXPECT_TRUE(dumped.find("[Event] chat.message") != std::string::npos);
    // 不再多一层 `[event:<名字>]`: 正文首行已经说明是哪个事件
    XX_TEST_EXPECT_TRUE(dumped.find("[event:chat.message]") == std::string::npos);
    // 权威上下文仍然没有它 (inject 语义不变)
    XX_TEST_EXPECT_TRUE(!contextHasText(fx->agent, fx->sessionId, "[Event] chat.message"));
}

// ---------------------------------------------------------------------------
// 5. collect: 静默窗口内合并同一客户端的连续输入
// ---------------------------------------------------------------------------

asio::awaitable<void> test_collect_merging() {
    auto fx = co_await makeFixture("collect-test-session", {}, "collect response");

    fx->send("part one", std::string{agentxx::agent::InputDelivery::Collect}, 1);
    fx->send("part two", std::string{agentxx::agent::InputDelivery::Collect}, 2);
    fx->send("part three", std::string{agentxx::agent::InputDelivery::Collect}, 3);

    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->turnResults.load() >= 1;
    }));
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 3;
    }));

    // 三条输入合并为一轮
    co_await spin(std::chrono::milliseconds{300});
    XX_TEST_EXPECT_EQ(fx->recorder->turnResults.load(), 1);
    if (auto ack = fx->recorder->ack(2)) {
        XX_TEST_EXPECT_EQ(ack->delivery, std::string{agentxx::agent::InputDelivery::Collect});
        XX_TEST_EXPECT_TRUE(
            ack->status == agentxx::agent::InputStatus::Started
            || ack->status == agentxx::agent::InputStatus::Queued
        );
    }
    const auto dumped = g_da_sim_last_request.dump();
    XX_TEST_EXPECT_TRUE(dumped.find("part one") != std::string::npos);
    XX_TEST_EXPECT_TRUE(dumped.find("part two") != std::string::npos);
    XX_TEST_EXPECT_TRUE(dumped.find("part three") != std::string::npos);
}

/// 5b. collect 合并写受理记录: 模型与附件与队列项一致 (重启恢复不丢)
asio::awaitable<void> test_collect_persist_full_fields() {
    struct FakeHost final : agentxx::agent::SessionInboxHost {
        bool turnActive = false;
        int  queueNotified = 0;
        int  replies       = 0;
        agentxx::agent::SessionQueue queue;
        std::optional<agentxx::agent::MessageQueueItem> persisted;

        bool isTurnActive() const override {
            return turnActive;
        }
        agentxx::agent::SessionQueue& inboxQueue() override {
            return queue;
        }
        void wakeDriver() override {}
        void notifyQueueChanged() override {
            ++queueNotified;
        }
        void persistInputAdmitted(
            const agentxx::agent::MessageQueueItem& item,
            uint64_t /*requestId*/
        ) override {
            persisted = item;
        }
        void persistInputDropped(std::string_view /*id*/) override {}
        void replyUserInput(
            const std::shared_ptr<agentxx::agent::AgentIOTransportBase>& /*sender*/,
            uint64_t /*requestId*/,
            std::string_view /*delivery*/,
            std::string_view /*status*/,
            std::string_view /*reason*/,
            std::string /*detail*/,
            std::string_view /*itemId*/
        ) override {
            ++replies;
        }
    };

    FakeHost host;
    agentxx::agent::SessionInbox inbox(
        "persist-session",
        std::chrono::milliseconds{10},
        host
    );
    agentxx::agent::SessionInbox::CollectEntry first;
    first.text    = "part one";
    first.model   = "model-one";
    first.requestId   = 1;
    agentxx::agent::SessionInbox::CollectEntry second;
    second.text   = "part two";
    second.model  = "model-two";
    second.requestId  = 2;
    agentxx::agent::MediaAttachment att;
    att.type        = agentxx::agent::MediaType::Image;
    att.displayName = "a.png";
    att.mimeType    = "image/png";
    att.pathOrUrl   = "/tmp/a.png";
    second.attachments.push_back(att);

    inbox.addCollectEntry(std::move(first));
    inbox.addCollectEntry(std::move(second));
    inbox.flushCollectWindow();

    XX_TEST_EXPECT_EQ(host.replies, 2);
    XX_TEST_EXPECT_TRUE(host.persisted.has_value());
    if (host.persisted) {
        XX_TEST_EXPECT_EQ(host.persisted->text, std::string{"part one\npart two"});
        XX_TEST_EXPECT_EQ(host.persisted->model, std::string{"model-two"});
        XX_TEST_EXPECT_EQ(
            host.persisted->delivery,
            std::string{agentxx::agent::InputDelivery::NextTurn}
        );
        XX_TEST_EXPECT_EQ(host.persisted->attachments.size(), size_t{1});
        if (!host.persisted->attachments.empty()) {
            XX_TEST_EXPECT_EQ(
                host.persisted->attachments[0].pathOrUrl,
                std::string{"/tmp/a.png"}
            );
        }
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 6. 收件箱存储层: 写入/查询/状态流转
// ---------------------------------------------------------------------------

asio::awaitable<void> test_inbox_store_api() {
    const auto root = makeTempRoot();
    {
        agentxx::agent::SessionStore store{root};
        const std::string            sessionId = "store-api-session";

        agentxx::agent::SessionStore::SessionInputRecord rec;
        rec.id          = "i-1";
        rec.payload     = R"({"text":"hello","delivery":"inject"})";
        rec.delivery    = std::string{agentxx::agent::InputDelivery::Inject};
        rec.status      = std::string{agentxx::agent::SessionStore::SessionInputStatus::Admitted};
        rec.admittedSeq = 7;
        rec.createdMs   = 1000;
        store.addSessionInput(sessionId, rec);

        XX_TEST_EXPECT_EQ(store.listSessionInputs(sessionId).size(), size_t{1});
        auto admitted = store.listSessionInputs(
            sessionId,
            agentxx::agent::SessionStore::SessionInputStatus::Admitted
        );
        XX_TEST_EXPECT_EQ(admitted.size(), size_t{1});
        if (!admitted.empty()) {
            XX_TEST_EXPECT_EQ(admitted[0].id, std::string{"i-1"});
            XX_TEST_EXPECT_EQ(admitted[0].admittedSeq, int64_t{7});
            XX_TEST_EXPECT_TRUE(admitted[0].payload.find("hello") != std::string::npos);
        }

        // 标记投递: 不再是"待确认"
        store.markSessionInputPromoted(sessionId, "i-1", 42);
        XX_TEST_EXPECT_EQ(
            store
                .listSessionInputs(
                    sessionId,
                    agentxx::agent::SessionStore::SessionInputStatus::Admitted
                )
                .size(),
            size_t{0}
        );
        auto promoted = store.listSessionInputs(
            sessionId,
            agentxx::agent::SessionStore::SessionInputStatus::Promoted
        );
        XX_TEST_EXPECT_EQ(promoted.size(), size_t{1});
        if (!promoted.empty()) {
            XX_TEST_EXPECT_EQ(promoted[0].promotedSeq, int64_t{42});
        }

        // 丢弃 (删除/清空队列)
        store.setSessionInputStatus(
            sessionId,
            "i-1",
            agentxx::agent::SessionStore::SessionInputStatus::Dropped
        );
        XX_TEST_EXPECT_EQ(
            store
                .listSessionInputs(
                    sessionId,
                    agentxx::agent::SessionStore::SessionInputStatus::Dropped
                )
                .size(),
            size_t{1}
        );
        // 重复写入同 id 覆盖 (幂等)
        store.addSessionInput(sessionId, rec);
        XX_TEST_EXPECT_EQ(store.listSessionInputs(sessionId).size(), size_t{1});

        // 只读查询不建立会话库: 从未写入过的会话查收件箱返回空, 且不创建目录/文件
        // (端点启动时的收件箱恢复走同一入口: 只连接、还没发过消息的会话不应在
        // 磁盘留下空会话)
        const std::string neverWritten = "store-api-never-written";
        XX_TEST_EXPECT_EQ(store.listSessionInputs(neverWritten).size(), size_t{0});
        XX_TEST_EXPECT_EQ(
            store
                .listSessionInputs(
                    neverWritten,
                    agentxx::agent::SessionStore::SessionInputStatus::Admitted
                )
                .size(),
            size_t{0}
        );
        XX_TEST_EXPECT_FALSE(store.sessionDataDirExists(neverWritten));
    }
    removeTempRoot(root);
    co_return;
}

// ---------------------------------------------------------------------------
// 7. 持久化收件箱: 重启后未投递输入按"待确认"恢复
// ---------------------------------------------------------------------------

asio::awaitable<void> test_durable_inbox_recovery() {
    const auto        root      = makeTempRoot();
    const std::string sessionId = "inbox-test-session";

    {
        auto fx = co_await makeFixture(sessionId, root, "inbox response");
        // inject 在空闲时不产生轮次: 条目停留在"已受理未投递"状态
        fx->send("pending note", std::string{agentxx::agent::InputDelivery::Inject}, 1);
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->recorder->ackCount() >= 1;
        }));
        co_await spin(std::chrono::milliseconds{100});

        // 经 agent 自身的会话库核对 (避免第二个 SessionStore 实例重复取写租约)
        auto store = fx->agent->agentContext->sessions->sessionStore;
        XX_TEST_EXPECT_TRUE(store != nullptr);
        if (auto ack = fx->recorder->ack(0)) {
            XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Queued});
        }
        if (store) {
            auto rows = store->listSessionInputs(
                sessionId,
                agentxx::agent::SessionStore::SessionInputStatus::Admitted
            );
            XX_TEST_EXPECT_EQ(rows.size(), size_t{1});
            if (!rows.empty()) {
                XX_TEST_EXPECT_TRUE(rows[0].payload.find("pending note") != std::string::npos);
                XX_TEST_EXPECT_EQ(
                    rows[0].delivery,
                    std::string{agentxx::agent::InputDelivery::Inject}
                );
            }
        }
    }
    // 夹具析构: 端点停止 + 模拟器停止 (等价"进程重启", 会话库保留)

    {
        auto fx = co_await makeFixture(sessionId, root, "inbox response");
        // 新端点从收件箱恢复: 置暂停不自动执行
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->runtime() != nullptr
                   && fx->queueState() == agentxx::agent::SessionQueueState::Paused;
        }));
        XX_TEST_EXPECT_TRUE(fx->queueSize() >= 1);
        // 队列推送是异步到达的: 等客户端收到带 recovered 标记的那一条 queue_update
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->recorder->lastQueueRecovered();
        }));
        XX_TEST_EXPECT_EQ(fx->recorder->turnResults.load(), 0);

        // 用户确认 (发送新输入) 后驱动器消化队列
        fx->send("confirm and go", std::string{agentxx::agent::InputDelivery::NextTurn}, 1);
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->recorder->turnResults.load() >= 1;
        }));
    }

    removeTempRoot(root);
}

// ---------------------------------------------------------------------------
// 7. 收件箱终态: 删除/清空的排队条目不作为"待确认"恢复
// ---------------------------------------------------------------------------

asio::awaitable<void> test_inbox_dropped_item_not_restored() {
    const auto        root      = makeTempRoot();
    const std::string sessionId = "inbox-drop-session";

    {
        auto fx           = co_await makeFixture(sessionId, root, "drop response");
        g_da_sim_delay_ms = 300;
        fx->send("running", std::string{agentxx::agent::InputDelivery::NextTurn}, 1);
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->recorder->ackCount() >= 1;
        }));
        fx->send("queued a", std::string{agentxx::agent::InputDelivery::NextTurn}, 2);
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->recorder->ackCount() >= 2;
        }));
        if (auto ack = fx->recorder->ack(1); ack && !ack->itemId.empty()) {
            fx->clientT->send(agentxx::agent::WireMessage{
                agentxx::agent::WireRemoveQueueItem{
                    .agentId   = "root",
                    .sessionId = fx->sessionId,
                    .itemId    = ack->itemId,
                    .requestId     = ++fx->reqSeq,
                }
            });
        }
        co_await spin(std::chrono::milliseconds{80});
        // 清空队列 (剩余条目一并作废)
        fx->clientT->send(agentxx::agent::WireMessage{
            agentxx::agent::WireClearMessageQueue{
                .agentId   = "root",
                .sessionId = fx->sessionId,
                .requestId     = ++fx->reqSeq,
            }
        });
        co_await spin(std::chrono::milliseconds{150});

        auto store = fx->agent->agentContext->sessions->sessionStore;
        XX_TEST_EXPECT_TRUE(store != nullptr);
        if (store) {
            auto rows = store->listSessionInputs(
                sessionId,
                agentxx::agent::SessionStore::SessionInputStatus::Admitted
            );
            XX_TEST_EXPECT_EQ(rows.size(), size_t{0});
        }
    }

    {
        auto fx = co_await makeFixture(sessionId, root, "drop response");
        co_await spin(std::chrono::milliseconds{300});
        XX_TEST_EXPECT_EQ(fx->queueSize(), size_t{0});
        XX_TEST_EXPECT_TRUE(
            fx->queueState() == agentxx::agent::SessionQueueState::Idle
        );
    }

    removeTempRoot(root);
}

/// 连接阶段校验与错误码
///
/// - 未握手的连接不能发业务消息: 端点回 `WireError(NotHandshaken)` 与请求级失败应答
///   (而不是按正常流程处理或静默丢弃)
/// - 收到 hello 后端点把该连接推进到 ready, 之后业务消息照常受理
/// - 引用不存在的队列条目回 `WireReply` (reason=item_not_found)
asio::awaitable<void> test_connection_stage_guard() {
    auto fx = co_await makeFixture("stage_session", {}, "stage response");

    // 第二条连接: 自己控制发什么 (不自动握手)
    auto peer = fx->endpoint->addConnection();

    // 1) 未握手时发业务消息: 连接级错误 + 请求级失败应答, 且不进入业务处理
    {
        agentxx::agent::WireUserInput early;
        early.agentId   = "root";
        early.sessionId = "stage-session-2";
        early.text      = "too early";
        early.requestId     = 5;
        peer->send(agentxx::agent::WireMessage{std::move(early)});
    }
    auto err = co_await peer->waitFor<agentxx::agent::WireError>(
        [](const agentxx::agent::WireError&) {
            return true;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(err);
    if (err) {
        XX_TEST_EXPECT_EQ(err->code, std::string{agentxx::agent::WireErrorCode::NotHandshaken});
    }
    auto rejected = co_await peer->waitFor<agentxx::agent::WireReply>(
        [](const agentxx::agent::WireReply& r) {
            return r.requestId == 5;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(rejected);
    if (rejected) {
        XX_TEST_EXPECT_FALSE(rejected->ok);
        XX_TEST_EXPECT_EQ(
            rejected->reason,
            std::string{agentxx::agent::WireReplyReason::InvalidState}
        );
    }
    // 没有为这条被拒的输入建出会话运行时
    XX_TEST_EXPECT_TRUE(
        fx->endpoint->endpoint()->findSessionRuntime("root", "stage-session-2") == nullptr
    );

    // 2) hello 后连接被推进到 ready (握手应答先到)
    peer->hello();
    auto ack = co_await peer->waitFor<agentxx::agent::WireHelloAck>(
        [](const agentxx::agent::WireHelloAck&) {
            return true;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(ack);
    if (ack) {
        XX_TEST_EXPECT_TRUE(ack->ok);
    }

    // 3) 握手后同一连接的业务消息被受理 (应答带同一个 requestId)
    {
        agentxx::agent::WireUserInput late;
        late.agentId   = "root";
        late.sessionId = "stage_session";
        late.text      = "accepted now";
        late.requestId     = 7;
        peer->send(agentxx::agent::WireMessage{std::move(late)});
    }
    auto accepted = co_await peer->waitFor<agentxx::agent::WireReply>(
        [](const agentxx::agent::WireReply& r) {
            return r.requestId == 7;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(accepted);
    if (accepted) {
        XX_TEST_EXPECT_TRUE(accepted->ok);
        auto data = agentxx::agent::io::replyDataUserInputFromJson(accepted->data);
        XX_TEST_EXPECT_EQ(data.status, std::string{agentxx::agent::InputStatus::Started});
    }

    // 4) 删除不存在的队列条目: 应答明确失败 (不再静默成功)
    {
        agentxx::agent::WireRemoveQueueItem rm;
        rm.agentId   = "root";
        rm.sessionId = "stage_session";
        rm.itemId    = "no-such-item";
        rm.requestId     = 8;
        peer->send(agentxx::agent::WireMessage{std::move(rm)});
    }
    auto rmReply = co_await peer->waitFor<agentxx::agent::WireReply>(
        [](const agentxx::agent::WireReply& r) {
            return r.requestId == 8;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(rmReply);
    if (rmReply) {
        XX_TEST_EXPECT_FALSE(rmReply->ok);
        XX_TEST_EXPECT_EQ(
            rmReply->reason,
            std::string{agentxx::agent::WireReplyReason::ItemNotFound}
        );
    }

    // 5) 阶段文本往返 (未知文本返回 nullopt, 由调用方处理)
    for (auto s :
         {agentxx::agent::WireConnectionStage::Unhandshaken,
          agentxx::agent::WireConnectionStage::Ready,
          agentxx::agent::WireConnectionStage::Reconnecting,
          agentxx::agent::WireConnectionStage::Draining}) {
        auto parsed
            = agentxx::agent::wireConnectionStageFromText(agentxx::agent::wireConnectionStageText(s)
            );
        XX_TEST_EXPECT_HAS_VALUE(parsed);
        if (parsed) {
            XX_TEST_EXPECT_TRUE(*parsed == s);
        }
    }
    XX_TEST_EXPECT_FALSE(agentxx::agent::wireConnectionStageFromText("nonsense").has_value());
}

// ---------------------------------------------------------------------------
// 8. 会话文件延迟创建: 只连接不写入磁盘, 首条输入才建立会话库
// ---------------------------------------------------------------------------

asio::awaitable<void> test_session_file_created_on_first_input() {
    const auto        root      = makeTempRoot();
    const std::string sessionId = "lazy-create-session";

    {
        auto fx    = co_await makeFixture(sessionId, root, "lazy response");
        auto store = fx->agent->agentContext->sessions->sessionStore;
        XX_TEST_EXPECT_TRUE(store != nullptr);

        // 等到端点驱动循环把会话预热进内存 (说明 run() 已经执行到收件箱恢复),
        // 此时磁盘上仍不该出现会话目录/库, 否则会话列表会多出一条无内容条目
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->agent->agentContext->sessions->get(sessionId) != nullptr;
        }));
        co_await spin(std::chrono::milliseconds{100});
        if (store) {
            XX_TEST_EXPECT_FALSE(store->sessionDataDirExists(sessionId));
        }

        // 首条用户输入受理即写入数据库 (收件箱 + 展示历史) → 会话目录/库建立
        fx->send("first message", std::string{agentxx::agent::InputDelivery::NextTurn}, 1);
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return store && store->sessionDataDirExists(sessionId);
        }));
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->recorder->turnResults.load() >= 1;
        }));
    }

    removeTempRoot(root);
    co_return;
}

// ---------------------------------------------------------------------------
// 9. 队列输入单条过长: 经 share store 分页 (展示历史保留原文)
// ---------------------------------------------------------------------------

asio::awaitable<void> test_oversized_input_offload() {
    auto fx = co_await makeFixture("offload-test-session", {}, "offload response");
    // 阈值调小便于构造超长输入 (默认 8K 字符)
    fx->cfg->userInputSummaryLimitLength = 512;

    // ① 短输入: 原样进入上下文, 不产生分页提示
    fx->send("short input", std::string{agentxx::agent::InputDelivery::NextTurn}, 1);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->turnResults.load() >= 1;
    }));
    XX_TEST_EXPECT_TRUE(contextHasText(fx->agent, fx->sessionId, "short input"));
    XX_TEST_EXPECT_TRUE(!contextHasText(fx->agent, fx->sessionId, "Store:"));

    // ② 超长输入 (多行): 上下文只留开头片段与取回提示, 原文进 share store
    std::string longInput;
    for (int i = 1; i <= 120; ++i) {
        longInput += fmt::format("payload line {:03d}\n", i);
    }
    const auto tailMarker = std::string{"payload line 120"};
    fx->send(longInput, std::string{agentxx::agent::InputDelivery::NextTurn}, 2);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->turnResults.load() >= 2;
    }));

    XX_TEST_EXPECT_TRUE(contextHasText(fx->agent, fx->sessionId, "Store:"));
    XX_TEST_EXPECT_TRUE(contextHasText(fx->agent, fx->sessionId, "payload line 001"));
    XX_TEST_EXPECT_TRUE(!contextHasText(fx->agent, fx->sessionId, tailMarker));
    // 发给模型的请求里同样只有分页后的内容
    XX_TEST_EXPECT_TRUE(g_da_sim_last_request.dump().find(tailMarker) == std::string::npos);

    // 展示历史保留完整原文 (用户看到的是自己发的内容)
    XX_TEST_EXPECT_TRUE(viewMessagesHasText(fx->agent, fx->sessionId, tailMarker));

    // 提示里的 id 能取回完整原文
    const auto userText = lastUserMessage(fx->agent, fx->sessionId);
    XX_TEST_EXPECT_TRUE(userText.find("[Store:") == 0);
    const auto storeIds = shareStoreIdsInText(userText);
    XX_TEST_EXPECT_EQ(storeIds.size(), size_t{1});
    if (!storeIds.empty()) {
        auto stored = shareStoreValueOfRef(fx->agent, fx->sessionId, storeIds.front());
        XX_TEST_EXPECT_TRUE(stored.has_value());
        XX_TEST_EXPECT_EQ(stored.value_or(std::string{}), longInput);
    }

    // ③ 阈值 0 = 关闭压缩: 超出原阈值的输入原样进入上下文
    fx->cfg->userInputSummaryLimitLength = 0;
    std::string plainInput;
    for (int i = 1; i <= 120; ++i) {
        plainInput += fmt::format("plain line {:03d}\n", i);
    }
    fx->send(plainInput, std::string{agentxx::agent::InputDelivery::NextTurn}, 3);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->turnResults.load() >= 3;
    }));
    XX_TEST_EXPECT_TRUE(contextHasText(fx->agent, fx->sessionId, "plain line 120"));
}

// ---------------------------------------------------------------------------
// 10. next-step / inject 注入单条过长: 同一套分页规则 (展示历史保留原文)
// ---------------------------------------------------------------------------

asio::awaitable<void> test_oversized_injected_input_offload() {
    auto fx = co_await makeFixture("inject-offload-session", {}, "inject offload response");
    fx->cfg->userInputSummaryLimitLength = 512;

    // 先触发一次工具调用, 使同一轮次里有第二个 modelcall 边界
    // (next-step/inject 需要轮次进行中才会作为待注入输入登记)
    g_da_sim_tool_calls           = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"id", "call_1"},
                          {"name", "no_such_tool_inject_offload"},
                          {"arguments", "{}"},
                          }
    });
    g_da_sim_tool_calls_remaining = 1;
    g_da_sim_delay_ms             = 250;

    fx->send("first turn", std::string{agentxx::agent::InputDelivery::NextTurn}, 1);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 1;
    }));
    // 等第一个请求真的发到模拟器后再发注入: 受理应答比 modelcall 早, 若不等,
    // 两条注入可能落在第一次 modelcall 的边界之前, 跟着第一个请求一起走 ——
    // 那样第二个请求里就没有 inject 了 (用例断言的是注入跟着下一次请求走)。
    // 模拟器对每个响应有 250ms 延迟, 收到第一个请求后立即发, 时间充裕。
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return g_da_sim_request_count.load() >= 1;
    }));

    // 超长 next-step (写权威上下文) + 超长 inject (只进本次请求)
    std::string longStep;
    for (int i = 1; i <= 120; ++i) {
        longStep += fmt::format("steer line {:03d}\n", i);
    }
    std::string longInject;
    for (int i = 1; i <= 120; ++i) {
        longInject += fmt::format("inject line {:03d}\n", i);
    }
    const auto stepTail   = std::string{"steer line 120"};
    const auto injectTail = std::string{"inject line 120"};

    fx->send(longStep, std::string{agentxx::agent::InputDelivery::NextStep}, 2);
    fx->send(longInject, std::string{agentxx::agent::InputDelivery::Inject}, 3);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->ackCount() >= 3;
    }));
    if (auto ack = fx->recorder->ack(1)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Steered});
    }
    if (auto ack = fx->recorder->ack(2)) {
        XX_TEST_EXPECT_EQ(ack->status, std::string{agentxx::agent::InputStatus::Steered});
    }
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->turnResults.load() >= 1;
    }));

    // next-step: 上下文里是分页提示 + 开头片段, 末尾内容只在 share store 与展示历史里
    XX_TEST_EXPECT_TRUE(contextHasText(fx->agent, fx->sessionId, "steer line 001"));
    XX_TEST_EXPECT_TRUE(!contextHasText(fx->agent, fx->sessionId, stepTail));
    XX_TEST_EXPECT_TRUE(viewMessagesHasText(fx->agent, fx->sessionId, stepTail));

    // inject: 请求里是分页后的内容, 权威上下文里没有它 (inject 语义不变)
    // 先等它真的落到某次请求上: 全量跑时机器忙, 这条注入可能晚于上面那个 turnResults
    // 条件到达 (看到的会是上一轮的请求)
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return g_da_sim_last_request.dump().find("inject line 001") != std::string::npos;
    }));
    const auto dumped = g_da_sim_last_request.dump();
    XX_TEST_EXPECT_TRUE(dumped.find("Store:") != std::string::npos);
    XX_TEST_EXPECT_TRUE(dumped.find("inject line 001") != std::string::npos);
    XX_TEST_EXPECT_TRUE(dumped.find(injectTail) == std::string::npos);
    XX_TEST_EXPECT_TRUE(!contextHasText(fx->agent, fx->sessionId, "inject line"));

    // 两条输入的原文都能按提示里的 id 从 share store 取回
    bool stepStored   = false;
    bool injectStored = false;
    for (const auto& refText : shareStoreIdsInText(dumped)) {
        auto value = shareStoreValueOfRef(fx->agent, fx->sessionId, refText);
        if (!value.has_value()) {
            continue;
        }
        stepStored   = stepStored || (*value == longStep);
        injectStored = injectStored || (*value == longInject);
    }
    XX_TEST_EXPECT_TRUE(stepStored);
    XX_TEST_EXPECT_TRUE(injectStored);
}

} // namespace

asio::awaitable<TestResult> run_input_delivery_tests() {
    g_id_passed = 0;
    g_id_failed = 0;

    EndpointIoScope endpointIoScope;
    co_await test_input_ack_statuses();
    co_await test_queue_state_machine();
    co_await test_next_step_injection();
    co_await test_inject_only_in_request();
    co_await test_event_inject_has_no_source_prefix();
    co_await test_collect_merging();
    co_await test_collect_persist_full_fields();
    co_await test_inbox_store_api();
    co_await test_durable_inbox_recovery();
    co_await test_inbox_dropped_item_not_restored();
    co_await test_connection_stage_guard();
    co_await test_session_file_created_on_first_input();
    co_await test_oversized_input_offload();
    co_await test_oversized_injected_input_offload();

    // 还原全局模拟器开关 (避免影响后续模块)
    g_da_sim_delay_ms             = 0;
    g_da_sim_tool_calls_remaining = -1;
    co_return TestResult{g_id_passed, g_id_failed};
}

} // namespace test
} // namespace agentxx
