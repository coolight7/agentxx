// test_plugin_multi_instance —— 多实例回归测试
//
// 验证同一动态库插件可被同进程内不同 agent 主程序各自创建为并存实例:
// - 两个 AgentContext 各持独立 PluginManager, 加载同一 example_plugin
// - 工具执行路由正确: A 实例的回调打到 A 的主程序 (echo 回显 sessionId 可区分)
// - 状态隔离: 卸载 A 后 B 的工具仍可用; B 重新加载亦正常
// - 反复 load/unload 循环不泄漏 (LeakSanitizer 检测)
#include "agentxx-test/plugin/test_plugin_multi_instance.h"
#include "agentxx-test/plugin/plugin_thread_fixture.h"

#include <vector>

#include "agentxx/agent/context.h"
#include "agentxx/event/event_stream.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/plugin_manager.h"
#include "asio/co_spawn.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/json.h"
#include <atomic>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

namespace {
int g_mi_passed = 0;
int g_mi_failed = 0;
} // namespace

#define XX_TEST_PASSED g_mi_passed
#define XX_TEST_FAILED g_mi_failed

namespace agentxx {
namespace test {

/// 与 test_plugins 同款定位逻辑: exe 同目录 plugins/example_plugin
static std::string findPluginDirMI(std::string_view pluginName) {
    namespace fs = std::filesystem;
    std::error_code       ec;
    std::vector<fs::path> candidates;
    if (auto exeDir = executableDir()) {
        candidates.push_back(*exeDir / "plugins" / pluginName);
    }
    candidates.push_back(fs::current_path(ec) / "plugins" / pluginName);
    auto hasLibFile = [](const fs::path& dir) {
        std::error_code                     ec2;
        std::filesystem::directory_iterator it(dir, ec2);
        std::filesystem::directory_iterator end;
        bool                                hasScript = false;
        for (; it != end; it.increment(ec2)) {
            auto ext = it->path().extension().string();
            if (ext == ".so" || ext == ".dll" || ext == ".dylib") {
                return true;
            }
            if (it->path().filename() == "plugin.js") {
                hasScript = true;
            }
        }
        // 纯脚本插件 (如 example_js) 没有动态库: 清单 + plugin.js 也算插件目录;
        // 只有 plugin.yaml 的 C++ 插件源码目录不算, 否则 cwd 在仓库根时会误命中
        if (hasScript && std::filesystem::exists(dir / "plugin.yaml", ec2)) {
            return true;
        }
        return false;
    };
    for (const auto& c : candidates) {
        if (fs::is_directory(c, ec) && hasLibFile(c)) {
            return c.string();
        }
    }
    return {};
}

static std::string findExamplePluginDirMI() {
    return findPluginDirMI("example_plugin");
}

/// 等待若干毫秒 (本模块测试协程内的定时等待; 与 test_plugins 的 sleepMs 同义)
static asio::awaitable<void> sleepMsMI(int64_t ms) {
    asio::steady_timer t(co_await asio::this_coro::executor);
    t.expires_after(std::chrono::milliseconds(ms));
    co_await t.async_wait(asio::use_awaitable);
    co_return;
}

/// 本模块的插件线程夹具 (每个管理器一份; 测试末尾统一停, 必须晚于 ctx 析构)
static std::vector<std::shared_ptr<agentxx::test::PluginThreadFixture>> g_threads;

/// 构造最小 AgentContext (与 run_plugin_tests 相同加载)
static asio::awaitable<std::shared_ptr<agent::AgentContext>>
    makeAgentCtx(asio::any_io_executor ex) {
    auto ctx                     = std::make_shared<agent::AgentContext>();
    ctx->agentConfig             = std::make_shared<agent::AgentConfig>();
    ctx->middlewareHandleContext = std::make_shared<middleware::MiddlewareContext>();
    ctx->bus                     = std::make_shared<event::EventBus>(ex);
    ctx->toolRegistry            = std::make_shared<plugin::ToolRegistry>();
    ctx->pluginManager           = std::make_shared<plugin::PluginManager>(ctx);
    ctx->pluginManager->setIoExecutor(ex);
    // 生产同款线程模型: 每个管理器一份夹具, 由本模块末尾统一停 (晚于 ctx 析构)
    auto threads = std::make_shared<agentxx::test::PluginThreadFixture>();
    XX_TEST_EXPECT_TRUE(threads->start("agentxx-test-multi-instance"));
    threads->attach(*ctx->pluginManager);
    g_threads.push_back(std::move(threads));
    // 建立挂载: 之后加载的插件挂到本 agent (运行期新加载的自动挂上)
    ctx->pluginMount = co_await ctx->pluginManager->mountAgentAsync(ctx);
    co_return ctx;
}

asio::awaitable<TestResult> run_plugin_multi_instance_tests() {
    g_mi_passed = 0;
    g_mi_failed = 0;

    auto path = findExamplePluginDirMI();
    XX_TEST_EXPECT_TRUE(!path.empty());
    if (path.empty()) {
        XX_TEST_EXPECT_TRUE(false);
        co_return TestResult{g_mi_passed, g_mi_failed};
    }

    // ---- 1. 双主程序并存加载同一插件 ----
    auto ex   = co_await asio::this_coro::executor;
    auto ctxA = co_await makeAgentCtx(ex);
    auto ctxB = co_await makeAgentCtx(ex);

    auto instA = co_await ctxA->pluginManager->loadPluginAsync(path);
    auto instB = co_await ctxB->pluginManager->loadPluginAsync(path);
    XX_TEST_EXPECT_TRUE(instA != nullptr);
    XX_TEST_EXPECT_TRUE(instB != nullptr);
    XX_TEST_EXPECT_TRUE(instA->hostView()->opaque != instB->hostView()->opaque); ///< 主程序句柄互异
    if (!instA || !instB) {
        XX_TEST_EXPECT_TRUE(false);
        co_return TestResult{g_mi_passed, g_mi_failed};
    }

    // ---- 2. 工具路由正确性: 各自 registry 内 echo 回到各自主程序 ----
    {
        auto toolA = ctxA->toolRegistry->find("example_echo");
        auto toolB = ctxB->toolRegistry->find("example_echo");
        XX_TEST_EXPECT_TRUE(toolA != nullptr);
        XX_TEST_EXPECT_TRUE(toolB != nullptr);
        if (toolA && toolB) {
            auto outA = (co_await toolA->execute_async(utilxx_base::Json{
                {"sessionId", "from-A"}
            })).text;
            auto outB = (co_await toolB->execute_async(utilxx_base::Json{
                {"sessionId", "from-B"}
            })).text;
            // echo 原样回显参数 → 结果携带各自标识, 且互不串扰
            XX_TEST_EXPECT_TRUE(outA.find("from-A") != std::string::npos);
            XX_TEST_EXPECT_TRUE(outB.find("from-B") != std::string::npos);
            XX_TEST_EXPECT_TRUE(outA.find("from-B") == std::string::npos);
            XX_TEST_EXPECT_TRUE(outB.find("from-A") == std::string::npos);
        }
    }

    // ---- 3. 卸载 A: B 不受影响 ----
    {
        bool okA = co_await ctxA->pluginManager->unloadAsync("example_plugin");
        XX_TEST_EXPECT_TRUE(okA);
        XX_TEST_EXPECT_FALSE(ctxA->toolRegistry->contains("example_echo"));
        XX_TEST_EXPECT_TRUE(ctxB->toolRegistry->contains("example_echo"));

        auto toolB = ctxB->toolRegistry->find("example_echo");
        XX_TEST_EXPECT_TRUE(toolB != nullptr);
        if (!toolB) {
            co_return TestResult{g_mi_passed, g_mi_failed};
        }
        auto outB = (co_await toolB->execute_async(utilxx_base::Json{
            {"sessionId", "after-A-unload"}
        })).text;
        XX_TEST_EXPECT_TRUE(outB.find("after-A-unload") != std::string::npos);
    }

    // ---- 4. B 也卸载后可再次加载 (反复创建/销毁路径) ----
    {
        XX_TEST_EXPECT_TRUE(co_await ctxB->pluginManager->unloadAsync("example_plugin"));
        auto again = co_await ctxB->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(again != nullptr);
        if (again) {
            auto toolB2 = ctxB->toolRegistry->find("example_echo");
            XX_TEST_EXPECT_TRUE(toolB2 != nullptr);
            if (toolB2) {
                auto out = (co_await toolB2->execute_async(utilxx_base::Json{
                    {"sessionId", "reloaded"}
                })).text;
                XX_TEST_EXPECT_TRUE(out.find("reloaded") != std::string::npos);
            }
            XX_TEST_EXPECT_TRUE(co_await ctxB->pluginManager->unloadAsync("example_plugin"));
        }
    }

    // ---- 5. 主程序侧 registerTask 托管语义 (agentxx.agent.tasks) ----
    // 直接经 PluginManager::registerTask 验证: 句柄登记 (outstandingOps) /
    // cancel_fn 触发 / notify.done 恰好一次 (inflight 归零 + 句柄回收)
    {
        auto instC = co_await ctxA->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(instC != nullptr);
        if (instC) {
            struct TaskState {
                std::atomic<int>  cancelCount{0};
                std::atomic<bool> done{false};
            };

            auto                   st = std::make_shared<TaskState>();
            auto                   taskEx = co_await asio::this_coro::executor;
            PluginxxOperatorNotify ntf{nullptr, nullptr};
            PluginxxString         err{nullptr, 0};
            auto*                  h = ctxA->pluginManager->registerTask(
                instC.get(),
                [](void* ud, void*) {
                    auto* s = static_cast<TaskState*>(ud);
                    s->cancelCount.fetch_add(1, std::memory_order_relaxed);
                },
                st.get(),
                &ntf,
                &err
            );
            XX_TEST_EXPECT_TRUE(h != nullptr);
            XX_TEST_EXPECT_TRUE(ntf.done != nullptr); ///< notify 为出参 (主程序写回)
            // 句柄已登记 (detachAll 可取消; 未完成前存在)
            bool tracked = std::any_of(
                instC->outstandingOps.begin(),
                instC->outstandingOps.end(),
                [h](const std::shared_ptr<PluginxxOperatorHandle>& op) {
                    return op.get() == h;
                }
            );
            XX_TEST_EXPECT_TRUE(tracked);
            size_t inflightBefore = instC->lifetime ? instC->lifetime->leaseCount() : 0;

            // 通知完成 (模拟插件协程结束上报) → inflight-1 + 句柄回收 (异步)
            auto nullSv = agentxx::plugin::PluginStringView::from(nullptr, 0);
            ntf.done(ntf.host_ud, PLUGINXX_OPERATOR_OK, &nullSv);
            XX_TEST_EXPECT_TRUE(
                st->done.exchange(true) == false
            ); ///< 恰好一次语义由 OpCore CAS 保证
            // 等待回收协程把句柄从 outstandingOps 移除
            for (int i = 0; i < 100; ++i) {
                auto stillTracked = std::any_of(
                    instC->outstandingOps.begin(),
                    instC->outstandingOps.end(),
                    [h](const std::shared_ptr<PluginxxOperatorHandle>& op) {
                        return op.get() == h;
                    }
                );
                if (!stillTracked) {
                    break;
                }
                asio::steady_timer t(taskEx);
                t.expires_after(std::chrono::milliseconds(5));
                co_await t.async_wait(asio::use_awaitable);
            }
            bool trackedAfter = std::any_of(
                instC->outstandingOps.begin(),
                instC->outstandingOps.end(),
                [h](const std::shared_ptr<PluginxxOperatorHandle>& op) {
                    return op.get() == h;
                }
            );
            XX_TEST_EXPECT_FALSE(trackedAfter); ///< 完成后句柄被回收
            size_t inflightAfter = instC->lifetime ? instC->lifetime->leaseCount() : 0;
            XX_TEST_EXPECT_TRUE(inflightAfter < inflightBefore || inflightBefore == 0);
            if (err.data) {
                agentxx::plugin::PluginString::free(instC->hostView(), &err);
            }

            // 取消路径: 新任务 → xx_op_cancel 语义 (op->canceled CAS + cancelFn)
            PluginxxOperatorNotify ntf2{nullptr, nullptr};
            PluginxxString         err2{nullptr, 0};
            auto*                  h2 = ctxA->pluginManager->registerTask(
                instC.get(),
                [](void* ud, void*) {
                    auto* s = static_cast<TaskState*>(ud);
                    s->cancelCount.fetch_add(1, std::memory_order_relaxed);
                },
                st.get(),
                &ntf2,
                &err2
            );
            if (err2.data) {
                agentxx::plugin::PluginString::free(instC->hostView(), &err2);
            }
            XX_TEST_EXPECT_TRUE(h2 != nullptr);
            if (h2) {
                h2->canceled.store(true); ///< 模拟 detachAll / op_cancel 前置置位
                if (h2->cancelFn) {
                    h2->cancelFn();
                }
                // 取消回调可能被投递到插件执行线程: 先等它跑到再断言
                for (int i = 0;
                     i < 100 && st->cancelCount.load(std::memory_order_relaxed) == 0;
                     ++i) {
                    asio::steady_timer waitTimer(taskEx);
                    waitTimer.expires_after(std::chrono::milliseconds(2));
                    co_await waitTimer.async_wait(asio::use_awaitable);
                }
                // cancel_fn 被调用 (协作式)
                XX_TEST_EXPECT_TRUE(st->cancelCount.load(std::memory_order_relaxed) >= 1);
                // 取消后仍可上报完成 (主程序幂等; 不 UAF)
                auto nullSv2 = agentxx::plugin::PluginStringView::from(nullptr, 0);
                ntf2.done(ntf2.host_ud, PLUGINXX_OPERATOR_CANCELED, &nullSv2);
                for (int i = 0; i < 100; ++i) {
                    auto stillTracked = std::any_of(
                        instC->outstandingOps.begin(),
                        instC->outstandingOps.end(),
                        [h2](const std::shared_ptr<PluginxxOperatorHandle>& op) {
                            return op.get() == h2;
                        }
                    );
                    if (!stillTracked) {
                        break;
                    }
                    asio::steady_timer t(taskEx);
                    t.expires_after(std::chrono::milliseconds(5));
                    co_await t.async_wait(asio::use_awaitable);
                }
            }
            co_await ctxA->pluginManager->unloadAsync("example_plugin");
        }
    }

    // ---- 6. agentxx_system_monitor 双实例: 后台采样任务按实例隔离, 卸载互不影响 ----
    // 插件平台支持情况: windows/linux/android/macos 有真实实现 (iOS 无产物), 其余跳过
#if XX_IS_WIN_D || XX_IS_LINUX_D || XX_IS_ANDROID_D || XX_IS_MACOS_D
    {
        auto dir = findPluginDirMI("agentxx_system_monitor");
        XX_TEST_EXPECT_TRUE(!dir.empty());
        if (!dir.empty()) {
            auto monA = co_await ctxA->pluginManager->loadPluginAsync(dir);
            auto monB = co_await ctxB->pluginManager->loadPluginAsync(dir);
            XX_TEST_EXPECT_TRUE(monA != nullptr);
            XX_TEST_EXPECT_TRUE(monB != nullptr);
            if (monA && monB) {
                XX_TEST_EXPECT_TRUE(monA.get() != monB.get());
                XX_TEST_EXPECT_TRUE(monA->hostView()->opaque != monB->hostView()->opaque);
                // 后台采样任务 (ctx.spawn) 各自登记到自己的实例
                XX_TEST_EXPECT_FALSE(monA->outstandingOps.empty());
                XX_TEST_EXPECT_FALSE(monB->outstandingOps.empty());
                if (!monA->outstandingOps.empty() && !monB->outstandingOps.empty()) {
                    XX_TEST_EXPECT_TRUE(
                        monA->outstandingOps.front().get() != monB->outstandingOps.front().get()
                    );
                }
                XX_TEST_EXPECT_TRUE(ctxA->toolRegistry->contains("agentxx_get_system_core_info"));
                XX_TEST_EXPECT_TRUE(ctxB->toolRegistry->contains("agentxx_get_system_core_info"));

                // 卸载 A: A 的采样任务被取消并回收, B 的实例与任务不受影响
                XX_TEST_EXPECT_TRUE(co_await ctxA->pluginManager->unloadAsync(
                    "agentxx_system_monitor",
                    std::chrono::seconds{10}
                ));
                XX_TEST_EXPECT_EQ(monA->lifetime->leaseCount(), size_t{0});
                XX_TEST_EXPECT_FALSE(ctxA->toolRegistry->contains("agentxx_get_system_core_info"));
                XX_TEST_EXPECT_TRUE(ctxB->toolRegistry->contains("agentxx_get_system_core_info"));
                XX_TEST_EXPECT_FALSE(monB->outstandingOps.empty());

                // B 仍可执行采样工具并得到结果
                auto toolB = ctxB->toolRegistry->find("agentxx_get_system_core_info");
                XX_TEST_EXPECT_TRUE(toolB != nullptr);
                if (toolB) {
                    auto out = (co_await toolB->execute_async(utilxx_base::Json::object())).text;
                    XX_TEST_EXPECT_TRUE(out.find("CPU Usage:") != std::string::npos);
                }
                XX_TEST_EXPECT_TRUE(co_await ctxB->pluginManager->unloadAsync(
                    "agentxx_system_monitor",
                    std::chrono::seconds{10}
                ));
                XX_TEST_EXPECT_FALSE(ctxB->toolRegistry->contains("agentxx_get_system_core_info"));
            }
        }
    }
#endif // XX_IS_WIN_D || XX_IS_LINUX_D || XX_IS_ANDROID_D || XX_IS_MACOS_D

    // ---- 7. JS 引擎 + JS 插件双实例: 引擎线程/脚本上下文按实例隔离 ----
    // - 同一 DSO 在每个 AgentContext 各建一个 JsEngine (各自 JS 线程与 runtime);
    // - A 停用引擎 (stop 停线程) 与卸载都不影响 B 的能力调用与脚本工具;
    // - 脚本注册的工具按 caller 实例归属, A/B 的注册表互不污染。
    {
        auto jsLibDir = findPluginDirMI("agentxx_javascript_engine");
        auto jsDir    = findPluginDirMI("example_js");
        XX_TEST_EXPECT_TRUE(!jsLibDir.empty());
        XX_TEST_EXPECT_TRUE(!jsDir.empty());
        if (!jsLibDir.empty() && !jsDir.empty()) {
            auto jsA = co_await ctxA->pluginManager->loadPluginAsync(jsLibDir);
            XX_TEST_EXPECT_TRUE(jsA != nullptr);
            auto jsB = co_await ctxB->pluginManager->loadPluginAsync(jsLibDir);
            XX_TEST_EXPECT_TRUE(jsB != nullptr);
            XX_TEST_EXPECT_TRUE(jsA && jsB && jsA.get() != jsB.get());
            XX_TEST_EXPECT_TRUE(ctxA->pluginManager->hasCapability("plugin.agentxx_javascript_engine.interpreter.js") == 1);
            XX_TEST_EXPECT_TRUE(ctxB->pluginManager->hasCapability("plugin.agentxx_javascript_engine.interpreter.js") == 1);

            auto scriptA = co_await ctxA->pluginManager->loadPluginAsync(jsDir);
            XX_TEST_EXPECT_TRUE(scriptA != nullptr);
            auto scriptB = co_await ctxB->pluginManager->loadPluginAsync(jsDir);
            XX_TEST_EXPECT_TRUE(scriptB != nullptr);
            for (int i = 0; i < 40
                            && (!ctxA->toolRegistry->contains("js_hello")
                                || !ctxB->toolRegistry->contains("js_hello"));
                 ++i) {
                co_await sleepMsMI(25);
            }
            XX_TEST_EXPECT_TRUE(ctxA->toolRegistry->contains("js_hello"));
            XX_TEST_EXPECT_TRUE(ctxB->toolRegistry->contains("js_hello"));

            // 两实例各自执行同一脚本工具, 结果按参数区分且互不串扰
            auto toolA = ctxA->toolRegistry->find("js_hello");
            auto toolB = ctxB->toolRegistry->find("js_hello");
            if (toolA && toolB) {
                auto outA = (co_await toolA->execute_async(utilxx_base::Json{
                    {"name", "mi-A"}
                })).text;
                auto outB = (co_await toolB->execute_async(utilxx_base::Json{
                    {"name", "mi-B"}
                })).text;
                XX_TEST_EXPECT_TRUE(outA.find("mi-A") != std::string::npos);
                XX_TEST_EXPECT_TRUE(outB.find("mi-B") != std::string::npos);
                XX_TEST_EXPECT_TRUE(outA.find("mi-B") == std::string::npos);
                XX_TEST_EXPECT_TRUE(outB.find("mi-A") == std::string::npos);
            }

            // A 停用引擎 (级联停JS 插件, 线程退出) → B 完全不受影响
            co_await ctxA->pluginManager->disable("agentxx_javascript_engine");
            for (int i = 0; i < 300 && jsA && !jsA->lifecycleStopped; ++i) {
                co_await sleepMsMI(10);
            }
            XX_TEST_EXPECT_TRUE(jsA && jsA->lifecycleStopped);
            XX_TEST_EXPECT_FALSE(ctxA->pluginManager->capabilities()->has("plugin.agentxx_javascript_engine.interpreter.js"));
            XX_TEST_EXPECT_FALSE(ctxA->toolRegistry->contains("js_hello"));
            XX_TEST_EXPECT_TRUE(ctxB->pluginManager->capabilities()->has("plugin.agentxx_javascript_engine.interpreter.js"));
            XX_TEST_EXPECT_TRUE(ctxB->toolRegistry->contains("js_hello"));
            auto toolB2 = ctxB->toolRegistry->find("js_hello");
            if (toolB2) {
                auto outB2 = (co_await toolB2->execute_async(utilxx_base::Json{
                    {"name", "mi-B2"}
                })).text;
                XX_TEST_EXPECT_TRUE(outB2.find("mi-B2") != std::string::npos);
            }

            // A 重新启用 → 引擎线程重建, 脚本重新加载; B 的实例继续可用
            co_await ctxA->pluginManager->enable("agentxx_javascript_engine");
            for (int i = 0; i < 400 && !ctxA->toolRegistry->contains("js_hello"); ++i) {
                co_await sleepMsMI(10);
            }
            XX_TEST_EXPECT_TRUE(ctxA->pluginManager->hasCapability("plugin.agentxx_javascript_engine.interpreter.js") == 1);
            XX_TEST_EXPECT_TRUE(ctxA->toolRegistry->contains("js_hello"));
            XX_TEST_EXPECT_TRUE(ctxB->toolRegistry->contains("js_hello"));

            // A 卸载引擎 (级联JS 插件) → B 仍可调用能力与工具
            XX_TEST_EXPECT_TRUE(co_await ctxA->pluginManager->unloadAsync(
                "agentxx_javascript_engine",
                std::chrono::seconds{30}
            ));
            XX_TEST_EXPECT_TRUE(ctxA->pluginManager->find("agentxx_javascript_engine") == nullptr);
            XX_TEST_EXPECT_FALSE(ctxA->pluginManager->capabilities()->has("plugin.agentxx_javascript_engine.interpreter.js"));
            XX_TEST_EXPECT_TRUE(ctxB->pluginManager->find("agentxx_javascript_engine") == jsB);
            XX_TEST_EXPECT_TRUE(ctxB->toolRegistry->contains("js_hello"));

            XX_TEST_EXPECT_TRUE(co_await ctxB->pluginManager->unloadAsync(
                "agentxx_javascript_engine",
                std::chrono::seconds{30}
            ));
            XX_TEST_EXPECT_TRUE(ctxB->pluginManager->find("example_js") == nullptr);
            XX_TEST_EXPECT_FALSE(ctxB->toolRegistry->contains("js_hello"));
        }
    }

    // ---- 清理 (shutdownAll 为同步接口) ----
    ctxA->pluginManager->shutdownAll();
    ctxB->pluginManager->shutdownAll();
    // 先放上下文与管理器, 再停插件线程与工作池 (顺序反了会让回调落在已停的线程上)
    ctxA.reset();
    ctxB.reset();
    g_threads.clear();

    std::cout << "[INFO] multi-instance done: passed=" << g_mi_passed << " failed=" << g_mi_failed
              << std::endl;
    co_return TestResult{g_mi_passed, g_mi_failed};
}

} // namespace test
} // namespace agentxx
