/// 功能埋点子系统测试 (阶段 1: 点 / 实现 / 调用三层结构)
///
/// 覆盖点:
/// - 顺序与默认优先级带 (插件 0 / FFI 主程序 1000 / core 层), 同优先级按登记顺序;
///   `priority` 越界被裁剪到上下限 (用清单读回生效值断言);
/// - 不设注册数量上限 (一个点多个实现、一个实现登记多个点);
/// - 异常隔离 (实现抛异常 / 返回不合法 JSON 都只等于"没意见");
/// - 显式置空 (`ask` 记标记、`call` 不记、实现移除后自动还原);
/// - 值缓存 (ByIdentity 命中 / 换身份不命中 / refresh 跳过 / 字节上限 / None 不产生条目 /
///   `call` 前后条目与产出方不变 / 同一身份并发只跑一次实现 / 按来源失效);
/// - 调用保护 (载荷带 caller 与 viaCall / 调用方自己的实现不问 / 重入 → busy);
/// - 两处超时 (implTimeoutMs 到点取消实现并继续链; 调用方 timeoutMs 到点返回 failed);
/// - 清单字段与开发者模式门控 (`stat` 段只在开发者模式下出现)。
#include "agentxx-test/core/test_feature_points.h"
#include "agentxx-test/fixtures/coro_util.h"

#include "agentxx/agent/config_static.h"
#include "agentxx/agent/context.h"
#include "agentxx/feature/points.h"
#include "agentxx/feature/points_interrupt.h"
#include "agentxx/feature/registry.h"
#include "agentxx/middlewares/summarization.h"
#include "asio/post.hpp"
#include "asio/this_coro.hpp"
#include "utilxx/async_offload.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <string>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_fp_passed = 0;
int g_fp_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_fp_passed
#define XX_TEST_FAILED g_fp_failed

namespace agentxx {
namespace test {

/// 测试用的请求 / 值类型 (与真实核心点同一套写法: 强类型 + JSON 编解码)
struct PingRequest {
    std::string key;
};

struct PingValue {
    int value = 0;
};

} // namespace test
} // namespace agentxx

namespace agentxx {
namespace feature {

template<>
struct Codec<agentxx::test::PingRequest> {
    static std::string toJson(const agentxx::test::PingRequest& req) {
        return fmt::format(R"({{"key":"{}"}})", req.key);
    }

    static std::optional<agentxx::test::PingRequest> fromJson(std::string_view text) {
        return utilxx_base::catchError<std::optional<agentxx::test::PingRequest>>(
            [&]() -> std::optional<agentxx::test::PingRequest> {
                const auto                 json = utilxx_base::Json::parse(text);
                agentxx::test::PingRequest req;
                req.key = json.value<std::string>("key", "");
                return req;
            },
            [](std::string) -> std::optional<agentxx::test::PingRequest> {
                return std::nullopt;
            }
        );
    }
};

template<>
struct Codec<agentxx::test::PingValue> {
    /// 值就是"点的结果形状"本身 (这里刻意用一个裸数字, 与真实点的对象形状区分开;
    /// 实现侧的回答形状是 `{"value": <值>}`, 见 ImplSpec::Fn 说明)
    static std::string toJson(const agentxx::test::PingValue& value) {
        return fmt::format("{}", value.value);
    }

    static std::optional<agentxx::test::PingValue> fromJson(std::string_view text) {
        return utilxx_base::catchError<std::optional<agentxx::test::PingValue>>(
            [&]() -> std::optional<agentxx::test::PingValue> {
                const auto json = utilxx_base::Json::parse(text);
                if (!json.is_number()) {
                    return std::nullopt;
                }
                agentxx::test::PingValue value;
                value.value = json.get<int>();
                return value;
            },
            [](std::string) -> std::optional<agentxx::test::PingValue> {
                return std::nullopt;
            }
        );
    }
};

} // namespace feature
} // namespace agentxx

namespace agentxx {
namespace test {

using agentxx::feature::AskResult;
using agentxx::feature::CallError;
using agentxx::feature::CallOptions;
using agentxx::feature::CallResult;
using agentxx::feature::ImplLayer;
using agentxx::feature::ImplSpec;
using agentxx::feature::PluginEmitAnswer;
using agentxx::feature::PointOptions;
using agentxx::feature::ProvidePoint;
using agentxx::feature::Registry;

namespace {

/// 等待若干毫秒 (被取消时立即返回; 用来模拟"实现要算一会儿")
asio::awaitable<void> sleepMs(int ms) {
    auto                      ex = co_await asio::this_coro::executor;
    asio::steady_timer        timer(ex, std::chrono::milliseconds{ms});
    boost::system::error_code ec;
    co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    co_return;
}

/// 造一个登记规格 (JSON 实现): 回答固定 JSON 文本
ImplSpec jsonImpl(
    std::string                             owner,
    int32_t                                 priority,
    std::function<std::string(std::string)> answerFn,
    ImplLayer                               layer = ImplLayer::Plugin
) {
    ImplSpec spec;
    spec.layer    = layer;
    spec.owner    = std::move(owner);
    spec.priority = priority;
    spec.fn       = [answerFn = std::move(answerFn)](std::string callJson
              ) -> asio::awaitable<std::optional<std::string>> {
        co_return answerFn(std::move(callJson));
    };
    return spec;
}

/// 造一个"返回错误形态"的实现 (用来验证异常隔离)
ImplSpec plainImpl(
    std::string  owner,
    int32_t      priority,
    ImplSpec::Fn fn,
    ImplLayer    layer = ImplLayer::Plugin
) {
    ImplSpec spec;
    spec.layer    = layer;
    spec.owner    = std::move(owner);
    spec.priority = priority;
    spec.fn       = std::move(fn);
    return spec;
}

PointOptions
    pingOptions(std::string title, agentxx::feature::CacheMode cache, bool callable = false) {
    PointOptions opts;
    opts.title    = std::move(title);
    opts.cache    = cache;
    opts.callable = callable;
    return opts;
}

ProvidePoint<PingRequest, PingValue>&
    makePingPoint(Registry& registry, std::string id, PointOptions opts) {
    return registry
        .provide<PingRequest, PingValue>(id, std::move(opts), [](const PingRequest& req) {
            return req.key;
        });
}

// ==================== 顺序与默认优先级带 ====================

asio::awaitable<void> test_order_and_priority_band() {
    Registry registry;
    auto&    point = makePingPoint(
        registry,
        "test.order",
        pingOptions("顺序测试", agentxx::feature::CacheMode::None)
    );
    // 核心备用实现 (层 core)
    point.addCoreImpl(
        "core:test:fallback",
        0,
        [](const PingRequest&,
           const agentxx::feature::ImplContext&) -> asio::awaitable<std::optional<PingValue>> {
            co_return PingValue{1};
        }
    );

    // 插件层: priority 0 (登记顺序决定同优先级先后)
    registry.addImpl("test.order", jsonImpl("plugin:a", 0, [](std::string) {
                         return std::string{R"({"value":2})"};
                     }));
    registry.addImpl("test.order", jsonImpl("plugin:b", 0, [](std::string) {
                         return std::string{R"({"value":3})"};
                     }));

    auto r1 = co_await point.ask(PingRequest{"k1"});
    XX_TEST_EXPECT_TRUE(r1.ok());
    XX_TEST_EXPECT_EQ((r1.ok() ? r1.value->value : -1), 2);
    XX_TEST_EXPECT_EQ(r1.by, std::string{"plugin:a"});

    // FFI 主程序实现默认优先级 1000: 排在插件之后、core 之前
    registry.addImpl(
        "test.order",
        jsonImpl(
            "host:h1",
            agentxx::feature::kHostDefaultPriority,
            [](std::string) {
                return std::string{R"({"value":4})"};
            }
        )
    );
    auto r2 = co_await point.ask(PingRequest{"k2"});
    XX_TEST_EXPECT_EQ(r2.by, std::string{"plugin:a"}); // 插件仍在前

    // 插件 a 移除 -> 插件 b 生效
    XX_TEST_EXPECT_EQ(registry.removeImpl("test.order", "plugin:a"), size_t{1});
    auto r3 = co_await point.ask(PingRequest{"k3"});
    XX_TEST_EXPECT_EQ(r3.by, std::string{"plugin:b"});

    // 显式优先级覆盖默认带: 插件 b 改 priority 1001 (排在主程序 1000 之后)
    registry.addImpl("test.order", jsonImpl("plugin:b", 1001, [](std::string) {
                         return std::string{R"({"value":30})"};
                     }));
    auto r4 = co_await point.ask(PingRequest{"k4"});
    XX_TEST_EXPECT_EQ(r4.by, std::string{"host:h1"});
    XX_TEST_EXPECT_EQ((r4.ok() ? r4.value->value : -1), 4);

    // 越界裁剪: priority 5000 -> 裁剪到上限 1000 (清单里读回生效值)
    registry.addImpl("test.order", jsonImpl("plugin:c", 999999, [](std::string) {
                         return std::string{R"({"value":5})"};
                     }));
    const auto  list   = registry.listPointsJson();
    const auto& points = list["points"];
    bool        found  = false;
    for (size_t i = 0; i < points.size(); ++i) {
        if (points[i].value<std::string>("id", "") != std::string{"test.order"}) {
            continue;
        }
        for (size_t k = 0; k < points[i]["impls"].size(); ++k) {
            const auto& impl = points[i]["impls"][k];
            if (impl.value<std::string>("owner", "") == "plugin:c") {
                XX_TEST_EXPECT_EQ(impl.value<int>("priority", 0), 100000);
                found = true;
            }
        }
    }
    XX_TEST_EXPECT_TRUE(found);

    // 全部实现移除 -> 回到 core 的默认值
    registry.removeImplsByOwner("plugin:b");
    registry.removeImplsByOwner("plugin:c");
    registry.removeImplsByOwner("host:h1");
    auto r5 = co_await point.ask(PingRequest{"k5"});
    XX_TEST_EXPECT_EQ((r5.ok() ? r5.value->value : -1), 1);
    XX_TEST_EXPECT_EQ(r5.by, std::string{"core:test:fallback"});
    co_return;
}

/// 一个点可以登记多个实现, 一个实现可以登记到多个点 (不设数量上限)
asio::awaitable<void> test_no_registration_limit() {
    Registry registry;
    auto&    point = makePingPoint(
        registry,
        "test.many",
        pingOptions("数量测试", agentxx::feature::CacheMode::None)
    );
    for (int i = 0; i < 64; ++i) {
        registry.addImpl("test.many", jsonImpl(fmt::format("plugin:p{}", i), i, [](std::string) {
                             return std::string{R"({"value":7})"};
                         }));
    }
    XX_TEST_EXPECT_EQ(point.implCount(), size_t{64});

    // 一个 owner 为多个点提供实现
    auto& second = makePingPoint(
        registry,
        "test.many2",
        pingOptions("数量测试2", agentxx::feature::CacheMode::None)
    );
    XX_TEST_EXPECT_EQ(
        registry.addImpl(
            "test.many2",
            jsonImpl(
                "plugin:p0",
                0,
                [](std::string) {
                    return std::string{R"({"value":9})"};
                }
            )
        ),
        0
    );
    XX_TEST_EXPECT_EQ(second.implCount(), size_t{1});
    XX_TEST_EXPECT_EQ(registry.removeImplsByOwner("plugin:p0"), size_t{2});

    // 点不存在时登记被拒绝
    XX_TEST_EXPECT_EQ(
        registry.addImpl(
            "test.not.exists",
            jsonImpl(
                "plugin:x",
                0,
                [](std::string) {
                    return std::string{};
                }
            )
        ),
        -1
    );
    co_return;
}

// ==================== 异常隔离与没意见 ====================

asio::awaitable<void> test_exception_isolation() {
    Registry registry;
    auto&    point = makePingPoint(
        registry,
        "test.ex",
        pingOptions("异常隔离", agentxx::feature::CacheMode::None)
    );

    // 抛异常的实现
    registry.addImpl(
        "test.ex",
        plainImpl(
            "plugin:thrower",
            0,
            [](std::string) -> asio::awaitable<std::optional<std::string>> {
                throw std::runtime_error("boom");
            }
        )
    );
    // 返回不合法 JSON 的实现
    registry.addImpl("test.ex", jsonImpl("plugin:badjson", 10, [](std::string) {
                         return std::string{"not a json"};
                     }));
    // 返回"空对象"= 没意见
    registry.addImpl("test.ex", jsonImpl("plugin:silent", 20, [](std::string) {
                         return std::string{"{}"};
                     }));
    // 正常实现
    registry.addImpl("test.ex", jsonImpl("plugin:good", 30, [](std::string) {
                         return std::string{R"({"value":42})"};
                     }));

    auto r = co_await point.ask(PingRequest{"k"});
    XX_TEST_EXPECT_TRUE(r.ok());
    XX_TEST_EXPECT_EQ((r.ok() ? r.value->value : -1), 42);
    XX_TEST_EXPECT_EQ(r.by, std::string{"plugin:good"});

    // 链条全无 -> no_impl
    Registry registry2;
    auto&    empty = makePingPoint(
        registry2,
        "test.empty",
        pingOptions("空链", agentxx::feature::CacheMode::None)
    );
    auto r2 = co_await empty.ask(PingRequest{"k"});
    XX_TEST_EXPECT_EQ(static_cast<int>(r2.error), static_cast<int>(CallError::NoImpl));
    XX_TEST_EXPECT_TRUE(!r2.message.empty());
    co_return;
}

// ==================== 显式置空 ====================

asio::awaitable<void> test_disable_marker() {
    Registry registry;
    auto&    point = makePingPoint(
        registry,
        "test.disable",
        pingOptions("置空", agentxx::feature::CacheMode::None, true)
    );
    point.addCoreImpl(
        "core:test:fallback",
        0,
        [](const PingRequest&,
           const agentxx::feature::ImplContext&) -> asio::awaitable<std::optional<PingValue>> {
            co_return PingValue{1};
        }
    );
    registry.addImpl("test.disable", jsonImpl("plugin:off", 0, [](std::string) {
                         return std::string{R"({"disable":true,"reason":"维护中"})"};
                     }));

    // ask: 记置空标记, 且不再问后面的实现 (拿不到 core 回退值)
    auto r = co_await point.ask(PingRequest{"k"});
    XX_TEST_EXPECT_EQ(static_cast<int>(r.error), static_cast<int>(CallError::Disabled));
    XX_TEST_EXPECT_EQ(point.disabledBy(), std::string{"plugin:off"});
    XX_TEST_EXPECT_EQ(r.message, std::string{"维护中"});
    XX_TEST_EXPECT_FALSE(r.value.has_value());

    // call: 只影响本次, 不记标记 (先清掉标记再验证)
    point.clearDisabled();
    auto rc = co_await point.call(PingRequest{"k"}, CallOptions{.caller = "plugin:other"});
    XX_TEST_EXPECT_EQ(static_cast<int>(rc.error), static_cast<int>(CallError::Disabled));
    XX_TEST_EXPECT_EQ(point.disabledBy(), std::string{""});

    // 实现移除后标记自动还原
    auto rd = co_await point.ask(PingRequest{"k"});
    XX_TEST_EXPECT_EQ(static_cast<int>(rd.error), static_cast<int>(CallError::Disabled));
    XX_TEST_EXPECT_EQ(point.disabledBy(), std::string{"plugin:off"});
    registry.removeImpl("test.disable", "plugin:off");
    XX_TEST_EXPECT_EQ(point.disabledBy(), std::string{""});
    auto r2 = co_await point.ask(PingRequest{"k"});
    XX_TEST_EXPECT_EQ((r2.ok() ? r2.value->value : -1), 1);
    co_return;
}

// ==================== 值缓存 ====================

asio::awaitable<void> test_value_cache() {
    Registry     registry;
    PointOptions opts;
    opts.title    = "值缓存";
    opts.cache    = agentxx::feature::CacheMode::ByIdentity;
    opts.maxItems = 2;
    opts.maxBytes = 4096;
    opts.callable = true;
    auto& point   = makePingPoint(registry, "test.cache", std::move(opts));

    auto calls = std::make_shared<std::atomic<int>>(0);
    registry.addImpl(
        "test.cache",
        plainImpl(
            "plugin:c",
            0,
            [calls](std::string) -> asio::awaitable<std::optional<std::string>> {
                calls->fetch_add(1);
                co_return std::string{R"({"value":10})"};
            }
        )
    );

    auto r1 = co_await point.ask(PingRequest{"A"});
    XX_TEST_EXPECT_FALSE(r1.fromCache);
    XX_TEST_EXPECT_EQ(calls->load(), 1);
    auto r2 = co_await point.ask(PingRequest{"A"});
    XX_TEST_EXPECT_TRUE(r2.fromCache);
    XX_TEST_EXPECT_EQ(calls->load(), 1);
    XX_TEST_EXPECT_EQ((r2.ok() ? r2.value->value : -1), 10);
    XX_TEST_EXPECT_EQ(r2.by, std::string{"plugin:c"});

    // 换身份不命中
    auto r3 = co_await point.ask(PingRequest{"B"});
    XX_TEST_EXPECT_FALSE(r3.fromCache);
    XX_TEST_EXPECT_EQ(calls->load(), 2);
    XX_TEST_EXPECT_EQ(point.cacheSize(), size_t{2});

    // 条数上限: 第 3 个身份写入后仍只有 2 条 (按最近最少使用淘汰)
    (void)co_await point.ask(PingRequest{"C"});
    XX_TEST_EXPECT_EQ(point.cacheSize(), size_t{2});

    // refresh 跳过缓存重算
    auto r4 = co_await point.ask(PingRequest{"A"}, agentxx::feature::AskOptions{.refresh = true});
    XX_TEST_EXPECT_FALSE(r4.fromCache);
    XX_TEST_EXPECT_EQ(calls->load(), 4);

    // call 前后值缓存条数与产出方不变 (核心用例)
    const size_t before = point.cacheSize();
    auto         rc     = co_await point.call(PingRequest{"D"}, CallOptions{.caller = "plugin:x"});
    XX_TEST_EXPECT_TRUE(rc.ok());
    XX_TEST_EXPECT_EQ(point.cacheSize(), before);

    // 单条超字节上限不入缓存 (用通用 JSON 点: 值本身就是要写入缓存的那段文本)
    Registry     small;
    PointOptions smallOpts;
    smallOpts.title    = "小上限";
    smallOpts.cache    = agentxx::feature::CacheMode::ByIdentity;
    smallOpts.maxBytes = 32;
    auto& smallPoint   = small.provideJson("test.cache.small", std::move(smallOpts), "host:test");
    small.addImpl("test.cache.small", jsonImpl("plugin:s", 0, [](std::string) {
                      return std::string{R"({"value":")"} + std::string(200, 'x') + R"("})";
                  }));
    auto rs = co_await smallPoint.ask("{}");
    XX_TEST_EXPECT_TRUE(rs.ok());
    XX_TEST_EXPECT_EQ(smallPoint.cacheSize(), size_t{0});

    // None 策略不产生任何条目
    Registry none;
    auto&    nonePoint = makePingPoint(
        none,
        "test.cache.none",
        pingOptions("不缓存", agentxx::feature::CacheMode::None)
    );
    none.addImpl("test.cache.none", jsonImpl("plugin:n", 0, [](std::string) {
                     return std::string{R"({"value":1})"};
                 }));
    (void)co_await nonePoint.ask(PingRequest{"A"});
    (void)co_await nonePoint.ask(PingRequest{"A"});
    XX_TEST_EXPECT_EQ(nonePoint.cacheSize(), size_t{0});

    // 按来源失效: 产出方移除后它的条目被删除
    auto r5 = co_await point.ask(PingRequest{"E"});
    XX_TEST_EXPECT_TRUE(r5.ok());
    XX_TEST_EXPECT_GE(point.cacheSize(), size_t{1});
    registry.removeImpl("test.cache", "plugin:c");
    XX_TEST_EXPECT_EQ(point.cacheSize(), size_t{0});
    co_return;
}

/// 同一身份并发只跑一次实现 (in-flight 去重)
asio::awaitable<void> test_inflight_dedup() {
    Registry     registry;
    PointOptions opts;
    opts.title  = "去重";
    opts.cache  = agentxx::feature::CacheMode::ByIdentity;
    auto& point = makePingPoint(registry, "test.inflight", std::move(opts));

    auto calls = std::make_shared<std::atomic<int>>(0);
    registry.addImpl(
        "test.inflight",
        plainImpl(
            "plugin:slow",
            0,
            [calls](std::string) -> asio::awaitable<std::optional<std::string>> {
                calls->fetch_add(1);
                co_await sleepMs(60);
                co_return std::string{R"({"value":77})"};
            }
        )
    );

    auto ex    = co_await asio::this_coro::executor;
    auto group = co_await asio::experimental::make_parallel_group(
                     asio::co_spawn(
                         ex,
                         [&point]() -> asio::awaitable<AskResult<PingValue>> {
                             co_return co_await point.ask(PingRequest{"same"});
                         },
                         asio::deferred
                     ),
                     asio::co_spawn(
                         ex,
                         [&point]() -> asio::awaitable<AskResult<PingValue>> {
                             co_return co_await point.ask(PingRequest{"same"});
                         },
                         asio::deferred
                     )
    )
                     .async_wait(asio::experimental::wait_for_all(), asio::deferred);

    const auto& ex1 = std::get<1>(group);
    const auto& r1  = std::get<2>(group);
    const auto& ex2 = std::get<3>(group);
    const auto& r2  = std::get<4>(group);
    XX_TEST_EXPECT_FALSE(ex1 != nullptr);
    XX_TEST_EXPECT_FALSE(ex2 != nullptr);
    XX_TEST_EXPECT_TRUE(r1.ok());
    XX_TEST_EXPECT_TRUE(r2.ok());
    XX_TEST_EXPECT_EQ((r1.ok() ? r1.value->value : -1), 77);
    XX_TEST_EXPECT_EQ((r2.ok() ? r2.value->value : -1), 77);
    // 两次并发只跑了一次实现
    XX_TEST_EXPECT_EQ(calls->load(), 1);
    co_return;
}

// ==================== 调用保护 ====================

asio::awaitable<void> test_call_protections() {
    Registry registry;
    auto&    point = makePingPoint(
        registry,
        "test.call",
        pingOptions("调用保护", agentxx::feature::CacheMode::None, true)
    );

    auto seenJson = std::make_shared<std::string>();
    registry.addImpl(
        "test.call",
        plainImpl(
            "plugin:inner",
            0,
            [seenJson](std::string callJson) -> asio::awaitable<std::optional<std::string>> {
                *seenJson = callJson;
                co_return std::string{R"({"value":5})"};
            }
        )
    );
    // 一个优先级更高的主程序实现 (排在 plugin:inner 之后, 因为默认带 1000)
    registry.addImpl(
        "test.call",
        jsonImpl(
            "host:outer",
            agentxx::feature::kHostDefaultPriority,
            [](std::string) {
                return std::string{R"({"value":6})"};
            }
        )
    );

    auto rc = co_await point.call(PingRequest{"K"}, CallOptions{.caller = "plugin:outer"});
    XX_TEST_EXPECT_TRUE(rc.ok());
    XX_TEST_EXPECT_EQ((rc.ok() ? rc.value->value : -1), 5);
    // 载荷带 caller 与 viaCall
    const auto callJson = utilxx_base::Json::parse(*seenJson);
    XX_TEST_EXPECT_EQ(callJson.value<std::string>("caller", ""), std::string{"plugin:outer"});
    XX_TEST_EXPECT_TRUE(callJson.value<bool>("viaCall", false));
    XX_TEST_EXPECT_EQ(callJson.value<std::string>("point", ""), std::string{"test.call"});
    XX_TEST_EXPECT_EQ(callJson["args"].value<std::string>("key", ""), std::string{"K"});

    // 调用方自己的实现不问回自己: 只有 plugin:outer 一个插件实现时跳过插件层 -> 拿主程序值
    Registry registry2;
    auto&    point2 = makePingPoint(
        registry2,
        "test.call.self",
        pingOptions("自问", agentxx::feature::CacheMode::None, true)
    );
    auto selfCalls = std::make_shared<std::atomic<int>>(0);
    registry2.addImpl(
        "test.call.self",
        plainImpl(
            "plugin:outer",
            0,
            [selfCalls](std::string) -> asio::awaitable<std::optional<std::string>> {
                selfCalls->fetch_add(1);
                co_return std::string{R"({"value":1})"};
            }
        )
    );
    registry2.addImpl(
        "test.call.self",
        jsonImpl(
            "host:h",
            agentxx::feature::kHostDefaultPriority,
            [](std::string) {
                return std::string{R"({"value":8})"};
            }
        )
    );
    auto rc2 = co_await point2.call(PingRequest{"K"}, CallOptions{.caller = "plugin:outer"});
    XX_TEST_EXPECT_EQ((rc2.ok() ? rc2.value->value : -1), 8);
    XX_TEST_EXPECT_EQ(selfCalls->load(), 0);

    // 重入保护: 同一 (点, 调用方) 上一次没结束又来一次 -> busy
    Registry registry3;
    auto&    point3 = makePingPoint(
        registry3,
        "test.call.busy",
        pingOptions("重入", agentxx::feature::CacheMode::None, true)
    );
    auto innerError = std::make_shared<int>(0);
    registry3.addImpl(
        "test.call.busy",
        plainImpl(
            "plugin:inner",
            0,
            [&point3, innerError](std::string) -> asio::awaitable<std::optional<std::string>> {
                auto inner
                    = co_await point3.call(PingRequest{"K"}, CallOptions{.caller = "plugin:outer"});
                *innerError = static_cast<int>(inner.error);
                co_return std::string{R"({"value":11})"};
            }
        )
    );
    registry3.addImpl(
        "test.call.busy",
        jsonImpl(
            "plugin:outer",
            agentxx::feature::kHostDefaultPriority,
            [](std::string) {
                return std::string{R"({"value":12})"};
            }
        )
    );
    auto rc3 = co_await point3.call(PingRequest{"K"}, CallOptions{.caller = "plugin:outer"});
    XX_TEST_EXPECT_TRUE(rc3.ok());
    XX_TEST_EXPECT_EQ((rc3.ok() ? rc3.value->value : -1), 11);
    XX_TEST_EXPECT_EQ(*innerError, static_cast<int>(CallError::Busy));
    co_return;
}

// ==================== 超时 ====================

asio::awaitable<void> test_timeouts() {
    // ① implTimeoutMs: 实现挂住 -> 取消它并按"没意见"继续链, 最终拿到 core 值
    Registry     registry;
    PointOptions opts;
    opts.title         = "等实现超时";
    opts.cache         = agentxx::feature::CacheMode::None;
    opts.implTimeoutMs = 60;
    auto& point        = makePingPoint(registry, "test.timeout.impl", std::move(opts));
    registry.addImpl(
        "test.timeout.impl",
        plainImpl(
            "plugin:hang",
            0,
            [](std::string) -> asio::awaitable<std::optional<std::string>> {
                co_await sleepMs(5000);
                co_return std::string{R"({"value":99})"};
            }
        )
    );
    point.addCoreImpl(
        "core:test:fallback",
        0,
        [](const PingRequest&,
           const agentxx::feature::ImplContext&) -> asio::awaitable<std::optional<PingValue>> {
            co_return PingValue{1};
        }
    );
    const auto t0 = std::chrono::steady_clock::now();
    auto       r  = co_await point.ask(PingRequest{"k"});
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0
    )
                        .count();
    XX_TEST_EXPECT_TRUE(r.ok());
    XX_TEST_EXPECT_EQ((r.ok() ? r.value->value : -1), 1);
    XX_TEST_EXPECT_EQ(r.by, std::string{"core:test:fallback"});
    XX_TEST_EXPECT_TRUE(ms < 1000); // 没有等到 5 秒

    // ② 调用方 timeoutMs: 到点返回 failed, message 写清限时值
    Registry     registry2;
    PointOptions opts2;
    opts2.title    = "调用方超时";
    opts2.cache    = agentxx::feature::CacheMode::None;
    opts2.callable = true;
    auto& point2   = makePingPoint(registry2, "test.timeout.caller", std::move(opts2));
    registry2.addImpl(
        "test.timeout.caller",
        plainImpl(
            "plugin:hang",
            0,
            [](std::string) -> asio::awaitable<std::optional<std::string>> {
                co_await sleepMs(5000);
                co_return std::string{R"({"value":1})"};
            }
        )
    );
    auto rc = co_await point2.call(
        PingRequest{"k"},
        CallOptions{.caller = "plugin:x", .timeout = std::chrono::milliseconds{50}}
    );
    XX_TEST_EXPECT_EQ(static_cast<int>(rc.error), static_cast<int>(CallError::Failed));
    XX_TEST_EXPECT_TRUE(rc.message.find("timeout after 50ms") != std::string::npos);

    // ③ 都不给 (默认 0 = 不限): 慢实现最终仍能给出值
    Registry registry3;
    auto&    point3 = makePingPoint(
        registry3,
        "test.timeout.none",
        pingOptions("不限时", agentxx::feature::CacheMode::None)
    );
    registry3.addImpl(
        "test.timeout.none",
        plainImpl(
            "plugin:slow",
            0,
            [](std::string) -> asio::awaitable<std::optional<std::string>> {
                co_await sleepMs(60);
                co_return std::string{R"({"value":31})"};
            }
        )
    );
    auto r3 = co_await point3.ask(PingRequest{"k"});
    XX_TEST_EXPECT_TRUE(r3.ok());
    XX_TEST_EXPECT_EQ((r3.ok() ? r3.value->value : -1), 31);

    // ④ 实现自报 default_timeout_ms 与点声明取较小非 0 值
    Registry     registry4;
    PointOptions opts4;
    opts4.title         = "自报超时";
    opts4.cache         = agentxx::feature::CacheMode::None;
    opts4.implTimeoutMs = 0;
    auto& point4        = makePingPoint(registry4, "test.timeout.self", std::move(opts4));
    auto  spec          = plainImpl(
        "plugin:slow",
        0,
        [](std::string) -> asio::awaitable<std::optional<std::string>> {
            co_await sleepMs(5000);
            co_return std::string{R"({"value":1})"};
        }
    );
    spec.defaultTimeoutMs = 40;
    registry4.addImpl("test.timeout.self", std::move(spec));
    point4.addCoreImpl(
        "core:test:fallback",
        0,
        [](const PingRequest&,
           const agentxx::feature::ImplContext&) -> asio::awaitable<std::optional<PingValue>> {
            co_return PingValue{2};
        }
    );
    auto r4 = co_await point4.ask(PingRequest{"k"});
    XX_TEST_EXPECT_EQ((r4.ok() ? r4.value->value : -1), 2);
    co_return;
}

// ==================== 声明校验 / 清单 / 开发者模式 ====================

asio::awaitable<void> test_list_and_dev_mode() {
    // 保存进入时的开关, 退出时恢复: 中途失败也不会把全局 devMode 留给后续用例
    struct DevModeGuard {
        bool saved = agentxx::agent::AgentConfigStatic::devMode;
        ~DevModeGuard() {
            agentxx::agent::AgentConfigStatic::devMode = saved;
        }
    } devModeGuard;

    Registry     registry;
    PointOptions opts;
    opts.title    = "清单测试";
    opts.depict   = "一句话说明";
    opts.callDoc  = "参数: key; 返回: {value}";
    opts.callable = false;
    auto& point   = makePingPoint(registry, "test.list", std::move(opts));
    registry.addImpl("test.list", jsonImpl("plugin:p", 0, [](std::string) {
                         return std::string{R"({"value":1})"};
                     }));
    point.addCoreImpl(
        "core:test:fallback",
        0,
        [](const PingRequest&,
           const agentxx::feature::ImplContext&) -> asio::awaitable<std::optional<PingValue>> {
            co_return PingValue{1};
        }
    );

    // 不可调 -> not_callable
    auto rc = co_await point.call(PingRequest{"k"}, CallOptions{.caller = "plugin:x"});
    XX_TEST_EXPECT_EQ(static_cast<int>(rc.error), static_cast<int>(CallError::NotCallable));

    // 清单字段齐全
    const auto        list = registry.listPointsJson();
    const std::string text = list.dump();
    XX_TEST_EXPECT_EQ(list.value<int>("count", 0), 1);
    XX_TEST_EXPECT_TRUE(text.find("test.list") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("\"type\":\"provide\"") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("参数: key; 返回: {value}") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("core:test:fallback") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("\"layer\":\"plugin\"") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("\"layer\":\"core\"") != std::string::npos);
    XX_TEST_EXPECT_FALSE(text.find("\"layer\":\"builtin\"") != std::string::npos);

    // 开发者模式关闭: 清单没有 stat 段
    agentxx::agent::AgentConfigStatic::devMode = false;
    XX_TEST_EXPECT_FALSE(registry.listPointsJson().dump().find("\"stat\"") != std::string::npos);

    // 开发者模式开启: 记 asks / calls / errors 与最近产出方
    agentxx::agent::AgentConfigStatic::devMode = true;
    (void)co_await point.ask(PingRequest{"k1"});
    (void)co_await point.ask(PingRequest{"k2"});
    (void)co_await point.call(PingRequest{"k3"}, CallOptions{.caller = "plugin:x"});

    const auto stats = registry.listPointsJson().dump();
    XX_TEST_EXPECT_TRUE(stats.find("\"stat\"") != std::string::npos);
    XX_TEST_EXPECT_TRUE(stats.find("\"asks\":2") != std::string::npos);
    XX_TEST_EXPECT_TRUE(stats.find("\"calls\":1") != std::string::npos);
    XX_TEST_EXPECT_TRUE(stats.find("lastCaller\":\"plugin:x") != std::string::npos);
    co_return;
}

/// 真实核心点: agentxx.agent.context.count_tokens (阶段 2 迁移前先验证点本身可用)
asio::awaitable<void> test_context_count_tokens_point() {
    Registry                              registry;
    agentxx::feature::ContextPointOptions options;
    auto points = agentxx::feature::registerContextPoints(registry, options);
    XX_TEST_EXPECT_TRUE(points.countTokens != nullptr);
    XX_TEST_EXPECT_TRUE(points.summarize != nullptr);

    agentxx::feature::CountTokensRequest req;
    req.text  = "hello world";
    req.model = "m1";
    auto r    = co_await points.countTokens->ask(req);
    XX_TEST_EXPECT_TRUE(r.ok());
    // "hello world" (11 个 ascii 字符) / 4 = 2
    XX_TEST_EXPECT_EQ((r.ok() ? r.value->tokens : -1), int64_t{2});

    // 值缓存生效 (同一身份第二次命中)
    auto r2 = co_await points.countTokens->ask(req);
    XX_TEST_EXPECT_TRUE(r2.ok());
    XX_TEST_EXPECT_TRUE(r2.fromCache);

    // 插件实现替换核心实现: 核心 ask 拿到插件给的值, by 是 plugin:<名>
    registry.addImpl("agentxx.agent.context.count_tokens", jsonImpl("plugin:tok", 0, [](std::string) {
                         return std::string{R"({"value":{"tokens":123456}})"};
                     }));
    auto r3 = co_await points.countTokens->ask(req, agentxx::feature::AskOptions{.refresh = true});
    XX_TEST_EXPECT_EQ((r3.ok() ? r3.value->tokens : -1), int64_t{123456});
    XX_TEST_EXPECT_EQ(r3.by, std::string{"plugin:tok"});

    // 移除后回到核心实现
    registry.removeImpl("agentxx.agent.context.count_tokens", "plugin:tok");
    auto r4 = co_await points.countTokens->ask(req, agentxx::feature::AskOptions{.refresh = true});
    XX_TEST_EXPECT_EQ((r4.ok() ? r4.value->tokens : -1), int64_t{2});

    // summarize 本轮不可调
    agentxx::feature::SummarizeRequest sreq;
    sreq.sessionId = "s1";
    auto rc        = co_await points.summarize->call(sreq, CallOptions{.caller = "plugin:x"});
    XX_TEST_EXPECT_EQ(static_cast<int>(rc.error), static_cast<int>(CallError::NotCallable));
    co_return;
}

/// 参数形状: 交给实现前必须是合法 JSON, 否则按 `bad_args` 结果回 (不进实现链)
asio::awaitable<void> test_bad_args_shape() {
    Registry     registry;
    PointOptions opts;
    opts.title    = "参数形状";
    opts.depict   = "验证非法 JSON 参数按 bad_args 回";
    opts.callable = true;
    opts.cache    = agentxx::feature::CacheMode::None;
    auto& point   = registry.provideJson("test.bad_args", opts, "core");

    int implCalls = 0;
    registry.addImpl("test.bad_args", jsonImpl("plugin:p", 0, [&implCalls](std::string) {
                         ++implCalls;
                         return std::string{R"({"value":{"ok":1}})"};
                     }));

    // 非法 JSON: 按 bad_args 回 (受理成功, 实现一次都没跑)
    {
        auto r = co_await point.call("not-a-json", CallOptions{.caller = "plugin:x"});
        XX_TEST_EXPECT_EQ(static_cast<int>(r.error), static_cast<int>(CallError::BadArgs));
        XX_TEST_EXPECT_TRUE(r.message.find("不是合法 JSON") != std::string::npos);
        XX_TEST_EXPECT_EQ(implCalls, 0);
    }
    // 主程序取值同样受这一层校验 (参数由应用给错也要明确说清)
    {
        auto r = co_await point.ask("{oops}");
        XX_TEST_EXPECT_EQ(static_cast<int>(r.error), static_cast<int>(CallError::BadArgs));
        XX_TEST_EXPECT_EQ(implCalls, 0);
    }
    // 合法 JSON 就放行 (形状不限: 对象之外的数组 / 标量也可, 由点的 argsDoc 说明)
    {
        auto r = co_await point.call(R"({"k":1})", CallOptions{.caller = "plugin:x"});
        XX_TEST_EXPECT_TRUE(r.ok());
        XX_TEST_EXPECT_EQ(implCalls, 1);
        auto scalar = co_await point.call("42", CallOptions{.caller = "plugin:x"});
        XX_TEST_EXPECT_TRUE(scalar.ok());
        XX_TEST_EXPECT_EQ(implCalls, 2);
    }
    // 空串 = 不带参数 (不当成坏参数; 由调用方决定要不要传)
    {
        auto r = co_await point.call("", CallOptions{.caller = "plugin:x"});
        XX_TEST_EXPECT_TRUE(r.ok());
        XX_TEST_EXPECT_EQ(implCalls, 3);
    }
    co_return;
}

/// 插件点: 旧的声明表已经不在了 (插件自己的功能埋点直接是 `plugin.<自己>.*` 能力),
/// 注册表只管主程序点 —— 这里只验证“为已有主程序点登记实现 / 按归属撤销”这一半。
asio::awaitable<void> test_plugin_points() {
    Registry registry;

    // 主程序点: 声明后恒为可调; 没有实现时 no_impl
    agentxx::feature::PointOptions opts;
    opts.title    = "节拍检测";
    opts.depict   = "算出这段音频的 BPM 与节拍时刻";
    opts.callable = true;
    auto& point   = registry.provideJson("plugin.org_shared.beat", std::move(opts), "plugin:my_plugin");
    auto  rc      = co_await point.call(R"({"path":"a.wav"})", CallOptions{.caller = "plugin:other"});
    XX_TEST_EXPECT_EQ(static_cast<int>(rc.error), static_cast<int>(CallError::NoImpl));

    // 另一个调用方为它登记实现
    registry.addImpl("plugin.org_shared.beat", jsonImpl("plugin:other", 0, [](std::string callJson) {
                         return callJson.find("a.wav") != std::string::npos
                                    ? std::string{R"({"value":{"bpm":128}})"}
                                    : std::string{R"({})"};
                     }));
    auto r = co_await point.call(R"({"path":"a.wav"})", CallOptions{.caller = "plugin:consumer"});
    XX_TEST_EXPECT_TRUE(r.ok());
    XX_TEST_EXPECT_EQ(r.ok() ? r.value->value<int>("bpm", 0) : -1, 128);
    // 参数给不出目标 (返回空对象 = 没意见) -> no_impl
    auto rEmpty
        = co_await point.call(R"({"path":"b.wav"})", CallOptions{.caller = "plugin:consumer"});
    XX_TEST_EXPECT_EQ(static_cast<int>(rEmpty.error), static_cast<int>(CallError::NoImpl));

    // 撤销点: 声明方走了, 点与实现一起消失
    XX_TEST_EXPECT_EQ(registry.removePointsOwnedBy("plugin:my_plugin"), size_t{1});
    XX_TEST_EXPECT_TRUE(registry.find("plugin.org_shared.beat") == nullptr);
    co_return;
}

/// 同步快路径与功能埋点取值必须是同一份实现 (一份规则, 两个入口)
/// - 压缩中间件上的 `countTokens` / `countTokensForUtf8Str` 供 TPS 与内部裁剪同步调用;
///   功能埋点 `agentxx.agent.context.count_tokens` 供预算计算与插件调用
/// - 这条测试守住"估算规则只写一次": 两边结果必须相等
asio::awaitable<void> test_sync_path_matches_point() {
    auto ctx         = std::make_shared<agentxx::agent::AgentContext>();
    ctx->agentConfig = std::make_shared<agentxx::agent::AgentConfig>();
    ctx->features    = std::make_shared<Registry>();

    auto handle = std::make_shared<agentxx::middleware::SummarizationMiddlewareHandle>(ctx);
    XX_TEST_EXPECT_TRUE(handle->points().countTokens != nullptr);
    XX_TEST_EXPECT_TRUE(handle->points().summarize != nullptr);

    std::vector<neograph::ChatMessage> messages;
    messages.push_back(neograph::ChatMessage{.role = "user", .content = "hello world"});
    messages.push_back(neograph::ChatMessage{.role = "assistant", .content = "你好，世界"});

    const size_t syncCount = handle->countTokens({}, messages, false);
    const size_t pointa    = co_await handle->countTokensViaPoint("s1", messages, false);
    XX_TEST_EXPECT_EQ(syncCount, pointa);
    // 纯文本估算同样一致
    XX_TEST_EXPECT_EQ(
        handle->countTokensForUtf8Str("hello world"),
        static_cast<size_t>(handle->estimator()->estimateText("hello world"))
    );

    // 声明顺序: 注册表里两个核心点已存在, 且 token 估算可被外部调用
    auto* point = ctx->features->find(std::string{agentxx::feature::points::kContextCountTokens});
    XX_TEST_EXPECT_TRUE(point != nullptr);
    if (point != nullptr) {
        XX_TEST_EXPECT_TRUE(point->callable());
        XX_TEST_EXPECT_EQ(point->origin(), std::string{"core"});
    }
    auto* summarizePoint
        = ctx->features->find(std::string{agentxx::feature::points::kContextSummarize});
    XX_TEST_EXPECT_TRUE(summarizePoint != nullptr);
    if (summarizePoint != nullptr) {
        XX_TEST_EXPECT_FALSE(summarizePoint->callable());
    }
    co_return;
}

// ==================== 取消通知 / 重置唤醒 / 身份串字段 ====================

/// 实现登记的取消函数: 单条实现超时与调用方超时都要通知到, 而且只通知一次
asio::awaitable<void> test_cancel_fn_notified() {
    // ① 点声明的 implTimeoutMs 到点: 取消函数立即收到通知
    {
        Registry     registry;
        PointOptions opts;
        opts.title         = "取消通知";
        opts.cache         = agentxx::feature::CacheMode::None;
        opts.implTimeoutMs = 40;
        auto& point
            = makePingPoint(registry, "test.cancel.impl_timeout", std::move(opts));

        auto cancelCalls = std::make_shared<std::atomic<int>>(0);
        auto spec        = plainImpl(
            "plugin:cancel",
            0,
            [](std::string) -> asio::awaitable<std::optional<std::string>> {
                co_await sleepMs(5000);
                co_return std::string{R"({"value":1})"};
            }
        );
        spec.cancel = [cancelCalls]() {
            cancelCalls->fetch_add(1);
        };
        registry.addImpl("test.cancel.impl_timeout", std::move(spec));
        point.addCoreImpl(
            "core:test:fallback",
            0,
            [](const PingRequest&,
               const agentxx::feature::ImplContext&) -> asio::awaitable<std::optional<PingValue>> {
                co_return PingValue{1};
            }
        );

        auto r = co_await point.ask(PingRequest{"k"});
        XX_TEST_EXPECT_TRUE(r.ok());
        XX_TEST_EXPECT_EQ(cancelCalls->load(), 1);
        // 被取消的实现在后台收尾时不会重复通知
        co_await sleepMs(20);
        XX_TEST_EXPECT_EQ(cancelCalls->load(), 1);
    }

    // ② 调用方 timeoutMs 到点: 当前正在跑的实现也收到取消通知
    {
        Registry     registry;
        PointOptions opts;
        opts.title    = "调用方超时取消实现";
        opts.cache    = agentxx::feature::CacheMode::None;
        opts.callable = true;
        auto& point
            = makePingPoint(registry, "test.cancel.caller_timeout", std::move(opts));

        auto cancelCalls = std::make_shared<std::atomic<int>>(0);
        auto spec        = plainImpl(
            "plugin:cancel",
            0,
            [](std::string) -> asio::awaitable<std::optional<std::string>> {
                co_await sleepMs(5000);
                co_return std::string{R"({"value":1})"};
            }
        );
        spec.cancel = [cancelCalls]() {
            cancelCalls->fetch_add(1);
        };
        registry.addImpl("test.cancel.caller_timeout", std::move(spec));

        auto rc = co_await point.call(
            PingRequest{"k"},
            CallOptions{.caller = "plugin:x", .timeout = std::chrono::milliseconds{40}}
        );
        XX_TEST_EXPECT_EQ(static_cast<int>(rc.error), static_cast<int>(CallError::Failed));
        XX_TEST_EXPECT_EQ(cancelCalls->load(), 1);
        co_await sleepMs(20);
        XX_TEST_EXPECT_EQ(cancelCalls->load(), 1);
    }
    co_return;
}

/// 重置点状态时: 还没完成的 in-flight 等待方要拿到失败结果, 不能一直挂着
asio::awaitable<void> test_inflight_reset_wakes_waiters() {
    struct ResettablePoint : ProvidePoint<PingRequest, PingValue> {
        using ProvidePoint<PingRequest, PingValue>::ProvidePoint;

        void resetForTest() {
            resetState();
        }
    };

    PointOptions opts;
    opts.title     = "in-flight 重置";
    opts.cache     = agentxx::feature::CacheMode::None;
    auto point = std::make_shared<ResettablePoint>("test.inflight.reset", opts, [](const PingRequest& req) {
        return req.key;
    });

    auto ex      = co_await asio::this_coro::executor;
    auto release = std::make_shared<asio::steady_timer>(ex);
    release->expires_at((std::chrono::steady_clock::time_point::max)());

    ImplSpec spec;
    spec.owner = "plugin:hold";
    auto implEntered = std::make_shared<std::atomic<bool>>(false);
    spec.fn    = [release, implEntered](std::string) -> asio::awaitable<std::optional<std::string>> {
        implEntered->store(true);
        boost::system::error_code ec;
        co_await release->async_wait(asio::redirect_error(asio::use_awaitable, ec));
        co_return std::string{R"({"value":9})"};
    };
    point->addImpl(std::move(spec));

    auto initiatorDone  = std::make_shared<std::atomic<bool>>(false);
    auto initiatorValue = std::make_shared<std::atomic<int>>(-1);
    auto waiterDone     = std::make_shared<std::atomic<bool>>(false);
    auto waiterError    = std::make_shared<std::atomic<int>>(-1);
    auto waiterMessage  = std::make_shared<std::string>();

    // point 与完成标志都按值捕获 (协程可能比用例函数活得久); keepAliveRun 把闭包
    // 复制进协程帧, 接住异常并打一条失败
    asio::co_spawn(
        ex,
        keepAliveRun([point, initiatorDone, initiatorValue]() -> asio::awaitable<void> {
            auto r          = co_await point->ask(PingRequest{"same"});
            *initiatorValue = (r.ok() && r.value.has_value()) ? r.value->value : -1;
            initiatorDone->store(true);
        }),
        asio::detached
    );
    // 先等发起方真的进入实现 (有界轮询, 不靠固定 sleep 猜)
    for (int i = 0; i < 2000 && !implEntered->load(); ++i) {
        co_await sleepMs(1);
    }
    XX_TEST_EXPECT_TRUE(implEntered->load());

    // 发起方已挂在实现里时再派等待方; 它和本协程在同一执行器上,
    // 让出几次执行权就足以让它跑到挂在 in-flight 项上 (其首个挂起点)
    asio::co_spawn(
        ex,
        keepAliveRun([point, waiterDone, waiterError, waiterMessage]() -> asio::awaitable<void> {
            auto r         = co_await point->ask(PingRequest{"same"});
            *waiterError   = static_cast<int>(r.error);
            *waiterMessage = r.message;
            waiterDone->store(true);
        }),
        asio::detached
    );
    for (int i = 0; i < 4; ++i) {
        co_await asio::post(ex, asio::use_awaitable);
    }
    XX_TEST_EXPECT_FALSE(initiatorDone->load());
    XX_TEST_EXPECT_FALSE(waiterDone->load());

    point->resetForTest();

    const auto waiterDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!waiterDone->load() && std::chrono::steady_clock::now() < waiterDeadline) {
        co_await sleepMs(2);
    }
    XX_TEST_EXPECT_TRUE(waiterDone->load());
    XX_TEST_EXPECT_EQ(waiterError->load(), static_cast<int>(CallError::Failed));
    XX_TEST_EXPECT_TRUE(waiterMessage->find("状态被重置") != std::string::npos);

    // 发起方还在实现里: 放行后仍能正常拿到值
    XX_TEST_EXPECT_FALSE(initiatorDone->load());
    release->cancel();
    const auto initiatorDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!initiatorDone->load() && std::chrono::steady_clock::now() < initiatorDeadline) {
        co_await sleepMs(2);
    }
    XX_TEST_EXPECT_TRUE(initiatorDone->load());
    XX_TEST_EXPECT_EQ(initiatorValue->load(), 9);
    co_return;
}

/// countTokens 的身份串要覆盖会影响估算结果的所有字段
asio::awaitable<void> test_count_tokens_identity_fields() {
    agentxx::feature::TokenEstimator    estimator;
    agentxx::feature::CountTokensRequest base;
    base.model = "m1";

    neograph::ChatMessage msg;
    msg.role    = "assistant";
    msg.content = "same text";
    neograph::ToolCall call;
    call.id        = "call_1";
    call.name      = "tool_a";
    call.arguments = "{}";
    msg.tool_calls.push_back(call);
    base.messages.push_back(msg);

    const auto baseIdentity = estimator.identityOf(base);
    XX_TEST_EXPECT_EQ(estimator.identityOf(base), baseIdentity);

    // 只换 tool.id
    {
        auto changed                         = base;
        changed.messages[0].tool_calls[0].id = "call_2";
        XX_TEST_EXPECT_TRUE(estimator.identityOf(changed) != baseIdentity);
    }
    // 只加图片 / 音频 / 视频附件
    {
        auto changed = base;
        changed.messages[0].image_urls.push_back("data:image/png;base64,AAAA");
        XX_TEST_EXPECT_TRUE(estimator.identityOf(changed) != baseIdentity);
    }
    {
        auto changed = base;
        changed.messages[0].audio_urls.push_back("data:audio/wav;base64,AAAA");
        XX_TEST_EXPECT_TRUE(estimator.identityOf(changed) != baseIdentity);
    }
    {
        auto changed = base;
        changed.messages[0].video_urls.push_back("data:video/mp4;base64,AAAA");
        XX_TEST_EXPECT_TRUE(estimator.identityOf(changed) != baseIdentity);
    }
    // 开启 thinking 计数后, reasoning_content 不同身份也不同
    {
        auto one                          = base;
        one.countThinking                 = true;
        one.messages[0].reasoning_content = "thinking one";
        auto two                          = one;
        two.messages[0].reasoning_content = "thinking two";
        XX_TEST_EXPECT_TRUE(estimator.identityOf(one) != estimator.identityOf(two));
    }
    co_return;
}

/// 插件层回答置空: 置空标记不能是空的 (记下是哪个插件实例置空的)
asio::awaitable<void> test_plugin_layer_disable_owner() {
    Registry     registry;
    PointOptions opts;
    opts.title = "插件层置空";
    registry.setPluginEmitter(
        [](std::string_view, std::string_view) -> asio::awaitable<PluginEmitAnswer> {
            PluginEmitAnswer answer;
            answer.value = std::string{R"({"disable":true})"};
            answer.by    = "plugin:test";
            co_return answer;
        }
    );
    registry.setPluginImplProbe([](std::string_view) {
        return true;
    });
    auto& point
        = registry.provideJson("agentxx.agent.test.plugin_disable", std::move(opts), "host:test");
    auto r = co_await point.ask("{}");
    XX_TEST_EXPECT_EQ(static_cast<int>(r.error), static_cast<int>(CallError::Disabled));
    XX_TEST_EXPECT_EQ(r.by, std::string{"plugin:test"});
    XX_TEST_EXPECT_EQ(point.disabledBy(), std::string{"plugin:test"});

    // 按真实归属清除: 别人的归属清不到它, 自己的归属同时清掉置空标记
    XX_TEST_EXPECT_EQ(registry.invalidateCachesOf("plugin:other"), size_t{0});
    XX_TEST_EXPECT_EQ(point.disabledBy(), std::string{"plugin:test"});
    registry.invalidateCachesOf("plugin:test");
    XX_TEST_EXPECT_TRUE(point.disabledBy().empty());
    co_return;
}

/// 插件层给出的值带上真实产出方, 按产出方清缓存后旧值不再命中
asio::awaitable<void> test_plugin_layer_value_owner() {
    Registry registry;
    auto&    point = makePingPoint(
        registry,
        "test.plugin_owner",
        pingOptions("插件层归属", agentxx::feature::CacheMode::ByIdentity)
    );
    auto calls = std::make_shared<int>(0);
    registry.setPluginEmitter(
        [calls](std::string_view, std::string_view) -> asio::awaitable<PluginEmitAnswer> {
            ++(*calls);
            PluginEmitAnswer answer;
            answer.value = std::string{R"({"value":9})"};
            answer.by    = "plugin:one";
            co_return answer;
        }
    );
    registry.setPluginImplProbe([](std::string_view) {
        return true;
    });

    auto r1 = co_await point.ask(PingRequest{"same"});
    XX_TEST_EXPECT_TRUE(r1.ok());
    XX_TEST_EXPECT_EQ((r1.ok() ? r1.value->value : -1), 9);
    XX_TEST_EXPECT_EQ(r1.by, std::string{"plugin:one"});
    XX_TEST_EXPECT_FALSE(r1.fromCache);
    XX_TEST_EXPECT_EQ(*calls, 1);

    auto r2 = co_await point.ask(PingRequest{"same"});
    XX_TEST_EXPECT_TRUE(r2.fromCache);
    XX_TEST_EXPECT_EQ(r2.by, std::string{"plugin:one"});
    XX_TEST_EXPECT_EQ(*calls, 1);

    // 按真实产出方清缓存: 别的归属清不到, 自己的归属清掉后重新计算
    XX_TEST_EXPECT_EQ(registry.invalidateCachesOf("plugin:other"), size_t{0});
    XX_TEST_EXPECT_EQ(point.cacheSize(), size_t{1});
    XX_TEST_EXPECT_EQ(registry.invalidateCachesOf("plugin:one"), size_t{1});
    XX_TEST_EXPECT_EQ(point.cacheSize(), size_t{0});
    auto r3 = co_await point.ask(PingRequest{"same"});
    XX_TEST_EXPECT_FALSE(r3.fromCache);
    XX_TEST_EXPECT_EQ(*calls, 2);
    co_return;
}

// ==================== 中断询问处理链 (`agentxx.agent.interrupt`) ====================

/// 新点声明、编解码与没有实现时的结果
asio::awaitable<void> test_interrupt_point_declared() {
    Registry registry;
    auto*    point = registerInterruptPoint(registry);
    XX_TEST_EXPECT_TRUE(point != nullptr);
    if (point == nullptr) {
        co_return;
    }
    XX_TEST_EXPECT_EQ(point->id(), std::string{agentxx::feature::points::kInterrupt});
    XX_TEST_EXPECT_TRUE(registry.find(agentxx::feature::points::kInterrupt) == point);
    // 选项: 不对外调用、对插件开放、不缓存、点级不限时
    XX_TEST_EXPECT_FALSE(point->callable());
    XX_TEST_EXPECT_TRUE(point->options().pluginFace);
    XX_TEST_EXPECT_TRUE(point->options().cache == agentxx::feature::CacheMode::None);
    XX_TEST_EXPECT_EQ(point->options().implTimeoutMs, int32_t{0});

    // 请求编解码: 只写非空字段, 公共字段总在
    agentxx::feature::InterruptRequest permissionReq;
    permissionReq.sessionId     = "sess-p";
    permissionReq.agentName     = "root";
    permissionReq.toolName      = "agentxx_filesystem_write";
    permissionReq.category      = "filesystem_write";
    permissionReq.target        = "/tmp/a.txt";
    permissionReq.argumentsJson = R"({"path":"/tmp/a.txt"})";
    const auto permissionJson
        = utilxx_base::Json::parse(agentxx::feature::Codec<agentxx::feature::InterruptRequest>::toJson(
            permissionReq
        ));
    XX_TEST_EXPECT_EQ(permissionJson.value<std::string>("sessionId", ""), std::string{"sess-p"});
    XX_TEST_EXPECT_EQ(permissionJson.value<std::string>("agentName", ""), std::string{"root"});
    XX_TEST_EXPECT_EQ(
        permissionJson.value<std::string>("toolName", ""),
        std::string{"agentxx_filesystem_write"}
    );
    XX_TEST_EXPECT_FALSE(permissionJson.contains("interruptNode"));
    const auto permissionBack
        = agentxx::feature::Codec<agentxx::feature::InterruptRequest>::fromJson(
            permissionJson.dump()
        );
    XX_TEST_EXPECT_TRUE(permissionBack.has_value());
    if (permissionBack.has_value()) {
        XX_TEST_EXPECT_EQ(permissionBack->sessionId, std::string{"sess-p"});
        XX_TEST_EXPECT_EQ(permissionBack->target, std::string{"/tmp/a.txt"});
        XX_TEST_EXPECT_TRUE(permissionBack->interruptNode.empty());
    }

    agentxx::feature::InterruptRequest interruptReq;
    interruptReq.sessionId         = "sess-i";
    interruptReq.agentName         = "root";
    interruptReq.interruptNode     = "toolcall";
    interruptReq.interruptValue    = "repeat";
    interruptReq.handleName        = "repeat_toolcall";
    interruptReq.interruptArgsJson = R"({"tool_name":"agentxx_share_store"})";
    interruptReq.resultId          = "call_1";
    const auto interruptJson
        = utilxx_base::Json::parse(agentxx::feature::Codec<agentxx::feature::InterruptRequest>::toJson(
            interruptReq
        ));
    XX_TEST_EXPECT_EQ(
        interruptJson.value<std::string>("handleName", ""),
        std::string{"repeat_toolcall"}
    );
    XX_TEST_EXPECT_FALSE(interruptJson.contains("toolName"));
    const auto interruptBack
        = agentxx::feature::Codec<agentxx::feature::InterruptRequest>::fromJson(
            interruptJson.dump()
        );
    XX_TEST_EXPECT_TRUE(interruptBack.has_value());
    if (interruptBack.has_value()) {
        XX_TEST_EXPECT_EQ(interruptBack->resultId, std::string{"call_1"});
        XX_TEST_EXPECT_TRUE(interruptBack->toolName.empty());
    }

    // 回答编解码: `decision` 必须是字符串
    const auto valueJson = agentxx::feature::Codec<agentxx::feature::InterruptValue>::toJson(
        agentxx::feature::InterruptValue{"allow", "ok"}
    );
    const auto valueBack
        = agentxx::feature::Codec<agentxx::feature::InterruptValue>::fromJson(valueJson);
    XX_TEST_EXPECT_TRUE(valueBack.has_value());
    if (valueBack.has_value()) {
        XX_TEST_EXPECT_EQ(valueBack->decision, std::string{"allow"});
        XX_TEST_EXPECT_EQ(valueBack->reason, std::string{"ok"});
    }
    XX_TEST_EXPECT_FALSE(
        agentxx::feature::Codec<agentxx::feature::InterruptValue>::fromJson(R"({"reason":"x"})")
            .has_value()
    );
    XX_TEST_EXPECT_FALSE(
        agentxx::feature::Codec<agentxx::feature::InterruptValue>::fromJson(
            R"({"decision":123})"
        )
            .has_value()
    );

    // 没有实现: NoImpl, 不产出值
    auto r = co_await point->ask(permissionReq);
    XX_TEST_EXPECT_EQ(static_cast<int>(r.error), static_cast<int>(CallError::NoImpl));
    XX_TEST_EXPECT_FALSE(r.value.has_value());
    co_return;
}

/// 本地点实现排在核心实现之前; 本地点实现没意见或超时都继续问核心实现
asio::awaitable<void> test_interrupt_point_order_and_timeout() {
    Registry registry;
    auto*    point = registerInterruptPoint(registry);
    XX_TEST_EXPECT_TRUE(point != nullptr);
    if (point == nullptr) {
        co_return;
    }
    point->addCoreImpl(
        "core:test:interrupt",
        0,
        [](const agentxx::feature::InterruptRequest&,
           const agentxx::feature::ImplContext&)
            -> asio::awaitable<std::optional<agentxx::feature::InterruptValue>> {
            co_return agentxx::feature::InterruptValue{"allow", "core"};
        }
    );

    // 本地点实现给出 deny: 盖过核心实现
    registry.addImpl(
        agentxx::feature::points::kInterrupt,
        jsonImpl("plugin:local-deny", 0, [](std::string) {
            return std::string{R"({"value":{"decision":"deny","reason":"local"}})"};
        })
    );
    agentxx::feature::InterruptRequest req;
    req.sessionId = "sess-order";
    req.agentName = "root";
    req.toolName  = "probe";
    auto deny     = co_await point->ask(req);
    XX_TEST_EXPECT_TRUE(deny.ok());
    XX_TEST_EXPECT_EQ(deny.by, std::string{"plugin:local-deny"});
    if (deny.value.has_value()) {
        XX_TEST_EXPECT_EQ(deny.value->decision, std::string{"deny"});
        XX_TEST_EXPECT_EQ(deny.value->reason, std::string{"local"});
    }

    // 本地点实现没意见: 继续问核心实现
    registry.removeImpl(agentxx::feature::points::kInterrupt, "plugin:local-deny");
    registry.addImpl(
        agentxx::feature::points::kInterrupt,
        plainImpl(
            "plugin:local-silent",
            0,
            [](std::string) -> asio::awaitable<std::optional<std::string>> {
                co_return std::nullopt;
            }
        )
    );
    auto coreAnswer = co_await point->ask(req);
    XX_TEST_EXPECT_TRUE(coreAnswer.ok());
    XX_TEST_EXPECT_EQ(coreAnswer.by, std::string{"core:test:interrupt"});
    if (coreAnswer.value.has_value()) {
        XX_TEST_EXPECT_EQ(coreAnswer.value->decision, std::string{"allow"});
        XX_TEST_EXPECT_EQ(coreAnswer.value->reason, std::string{"core"});
    }

    // 本地点实现超时: 按没意见继续, 由核心实现给值
    registry.removeImpl(agentxx::feature::points::kInterrupt, "plugin:local-silent");
    auto slowSpec = plainImpl(
        "plugin:local-slow",
        0,
        [](std::string) -> asio::awaitable<std::optional<std::string>> {
            co_await sleepMs(5000);
            co_return std::string{R"({"value":{"decision":"deny"}})"};
        }
    );
    slowSpec.defaultTimeoutMs = 30;
    registry.addImpl(agentxx::feature::points::kInterrupt, std::move(slowSpec));
    auto timeoutAnswer = co_await point->ask(req);
    XX_TEST_EXPECT_TRUE(timeoutAnswer.ok());
    XX_TEST_EXPECT_EQ(timeoutAnswer.by, std::string{"core:test:interrupt"});
    if (timeoutAnswer.value.has_value()) {
        XX_TEST_EXPECT_EQ(timeoutAnswer.value->decision, std::string{"allow"});
    }

    // 本地点实现回答无法解码的值: 取值结果标为失败 (由调用方按没意见处理)
    registry.removeImpl(agentxx::feature::points::kInterrupt, "plugin:local-slow");
    registry.addImpl(
        agentxx::feature::points::kInterrupt,
        jsonImpl("plugin:local-bad", 0, [](std::string) {
            return std::string{R"({"value":{"decision":123}})"};
        })
    );
    auto badAnswer = co_await point->ask(req);
    XX_TEST_EXPECT_EQ(static_cast<int>(badAnswer.error), static_cast<int>(CallError::Failed));
    XX_TEST_EXPECT_FALSE(badAnswer.value.has_value());
    XX_TEST_EXPECT_EQ(badAnswer.by, std::string{"plugin:local-bad"});
    co_return;
}

} // namespace

asio::awaitable<TestResult> run_feature_points_tests() {
    g_fp_passed = 0;
    g_fp_failed = 0;

    try {
        co_await test_order_and_priority_band();
        co_await test_no_registration_limit();
        co_await test_exception_isolation();
        co_await test_disable_marker();
        co_await test_value_cache();
        co_await test_inflight_dedup();
        co_await test_call_protections();
        co_await test_timeouts();
        co_await test_list_and_dev_mode();
        co_await test_context_count_tokens_point();
        co_await test_plugin_points();
        co_await test_bad_args_shape();
        co_await test_sync_path_matches_point();
        co_await test_cancel_fn_notified();
        co_await test_inflight_reset_wakes_waiters();
        co_await test_count_tokens_identity_fields();
        co_await test_plugin_layer_disable_owner();
        co_await test_plugin_layer_value_owner();
        co_await test_interrupt_point_declared();
        co_await test_interrupt_point_order_and_timeout();
    } catch (const std::exception& e) {
        TEST_FAIL << "feature_points suite exception: " << e.what() << std::endl;
        g_fp_failed++;
    }
    co_return TestResult{g_fp_passed, g_fp_failed};
}

} // namespace test
} // namespace agentxx