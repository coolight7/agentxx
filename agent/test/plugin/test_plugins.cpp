#include "agentxx-test/plugin/test_plugins.h"
#include "agentxx-test/fixtures/plugin_fixture.h"

using agentxx::test::findPluginDir;
#include "agentxx-test/fixtures/plugin_thread_fixture.h"
#include "agentxx-test/fixtures/table_op.h"

#include "agentxx-test/fixtures/coro_util.h"

#include "agentxx/agent/context.h"
#include "agentxx/agent/io/session_io.h"
#include "agentxx/agent/resource_applier.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/middlewares/interrupt_handle_arg.h"
#include "agentxx/middlewares/memory_file.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/middlewares/skill.h"
#include "agentxx/nodes/agentcall.h"
#include "agentxx/nodes/graph_conditions.h"
#include "agentxx/nodes/modelcall.h"
#include "agentxx/nodes/toolcall.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/ui_desc/interrupt_ui.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "neograph/graph/compiler.h"
#include "neograph/graph/validator.h"
#include "utilxx/async_offload.h"
#include "utilxx/http_server.h"
#include "utilxx_base/log.h"
#include "utilxx_base/system.h"
#include <algorithm>
#include <boost/beast/http.hpp>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_plugin_passed = 0;
int g_plugin_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_plugin_passed
#define XX_TEST_FAILED g_plugin_failed

namespace agentxx {
namespace plugin {
const void* PLUGINXX_CALL xx_query_interface(const PluginxxHost*, const PluginxxStringView* iid);
}

namespace test {

static std::string findExamplePluginPath() {
    return findPluginDir("example_plugin");
}

/// 由管理器造一份指向本挂载的引用 (值类型, 自带 id 字符串)
agentxx::plugin::ScopeRef scopeRefOf(const agentxx::plugin::PluginManager& mgr) {
    return agentxx::plugin::ScopeRef{mgr.agentId(), mgr.mountSequence()};
}

static asio::awaitable<void> sleepMs(int ms) {
    auto timer
        = asio::steady_timer(co_await asio::this_coro::executor, std::chrono::milliseconds{ms});
    co_await timer.async_wait(asio::use_awaitable);
}

/// 等待条件成立, 最多 timeoutMs; 超时返回 false (调用方记断言失败)
template<class Pred>
static asio::awaitable<bool> waitUntil(Pred pred, int timeoutMs = 30000) {
    auto       ex       = co_await asio::this_coro::executor;
    const auto deadline
        = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            co_return false;
        }
        asio::steady_timer t(ex, std::chrono::milliseconds{5});
        co_await t.async_wait(asio::use_awaitable);
    }
    co_return true;
}

asio::awaitable<TestResult> run_plugin_tests() {
    g_plugin_passed = 0;
    g_plugin_failed = 0;

    // ---- 1. 构造最小 AgentContext (io 线程环境, 与库内无锁模型一致) ----
    auto ctx                     = std::make_shared<agentxx::agent::AgentContext>();
    ctx->agentConfig             = std::make_shared<agentxx::agent::AgentConfig>();
    ctx->middlewareHandleContext = std::make_shared<agentxx::middleware::MiddlewareContext>();
    ctx->bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
    ctx->toolRegistry  = std::make_shared<agentxx::plugin::ToolRegistry>();
    ctx->pluginManager = std::make_shared<agentxx::plugin::PluginManager>(ctx);
    // 加载 io executor (与 BaseAgent::init 一致): 跨线程 (JS 线程/线程池) 的
    // vtable 调用经真实 post 到 io 线程执行, 而非测试默认的"伪 io 线程"直连
    ctx->pluginManager->setIoExecutor(co_await asio::this_coro::executor);
    // 生产同款线程模型: 插件代码跑在插件执行线程上, 阻塞工具与 dlopen 走工作池
    agentxx::test::PluginThreadFixture threads;
    XX_TEST_EXPECT_TRUE(threads.start("agentxx-test-plugins"));
    threads.attach(*ctx->pluginManager);
    // 执行图注册表: 插件注册自定义节点类型需要 (与 BaseAgent::init 一致)
    ctx->graphRegistry = std::make_shared<neograph::graph::GraphRegistry>();
    // 建立挂载: 之后加载的插件挂到本 agent (运行期新加载的自动挂上)
    ctx->pluginMount = co_await ctx->pluginManager->mountAgentAsync(ctx);

    // ---- 2. 加载示例插件 (目录 + plugin.yaml 清单分派) ----
    auto path = findExamplePluginPath();
    XX_TEST_EXPECT_TRUE(path.find("example_plugin") != std::string::npos);
    auto inst = co_await ctx->pluginManager->loadPluginAsync(path);
    XX_TEST_EXPECT_TRUE(inst != nullptr);
    if (!inst) {
        XX_TEST_EXPECT_TRUE(false);
        co_return TestResult{g_plugin_passed, g_plugin_failed};
    }
    XX_TEST_EXPECT_EQ(inst->name, "example_plugin");
    XX_TEST_EXPECT_EQ(inst->version, "1.0.0");
    XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("example_echo"));
    XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("example_caller"));
    XX_TEST_EXPECT_TRUE(ctx->pluginManager->capabilities()->has("plugin.example_plugin.example.demo"
    ));
    XX_TEST_EXPECT_TRUE(
        ctx->pluginManager->hasCapability("plugin.example_plugin.example.demo") == 1
    );

    // ---- 2.5 接口表: agentxx.agent.config get_language / set_language ----
    // 两个成员都是异步操作约定 (受理即返回, 结果经完成回调): 测试里用阻塞形态,
    // 用例本来就在主程序 IO 线程上, 主程序内联完成, 不产生等待。
    try {
        auto interfaceConfig = agentxx::plugin::queryInterface<PluginxxConfigInterface>(
            inst->hostView(),
            PLUGINXX_INTERFACE_CONFIG
        );
        XX_TEST_EXPECT_TRUE(interfaceConfig != nullptr);
        if (interfaceConfig) {
            XX_TEST_EXPECT_EQ(interfaceConfig->version, PLUGINXX_INTERFACE_CONFIG_VERSION);
            const auto caps   = agentxx::plugin::AgentInterfaces::query(inst->hostView());
            auto       langOf = [&]() {
                return agentxx::test::tableOpWait(
                    inst->hostView(),
                    caps.cancel,
                    caps.scheduler,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        return interfaceConfig->get_language(inst->hostView(), cb, ud, err);
                    }
                );
            };
            auto setLang = [&](const PluginxxStringView* lang) {
                return agentxx::test::tableOpWait(
                           inst->hostView(),
                           caps.cancel,
                           caps.scheduler,
                           [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                               return interfaceConfig
                                   ->set_language(inst->hostView(), lang, cb, ud, err);
                           }
                ).ok();
            };

            // 默认语言为 "en"
            {
                const auto lang = langOf();
                XX_TEST_EXPECT_TRUE(lang.ok());
                XX_TEST_EXPECT_EQ(std::string(lang.text()), std::string("en"));
            }

            // 切换语言为 "zh-cn"
            PluginxxStringView zhSv{"zh-cn", 5};
            XX_TEST_EXPECT_TRUE(setLang(&zhSv));
            XX_TEST_EXPECT_EQ(std::string(langOf().text()), std::string("zh-cn"));

            // 不支持 auto, 传 auto 回退为 en
            PluginxxStringView autoSv{"auto", 4};
            XX_TEST_EXPECT_TRUE(setLang(&autoSv));
            XX_TEST_EXPECT_EQ(std::string(langOf().text()), std::string("en"));
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 2.5 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 2.5 threw an unknown exception" << std::endl;
    }

    // ---- 2.6 接口表: v3 追加的会话/提示词成员 (从通用表迁入的业务能力) ----
    try {
        const auto ref    = scopeRefOf(*ctx->pluginManager);
        auto       makeSv = [](std::string_view s) {
            return PluginxxStringView{s.data(), static_cast<uint64_t>(s.size())};
        };

        auto interfaceSession = agentxx::plugin::queryInterface<AgentxxPluginSessionInterface>(
            inst->hostView(),
            AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION
        );
        XX_TEST_EXPECT_TRUE(interfaceSession != nullptr);
        if (interfaceSession) {
            XX_TEST_EXPECT_EQ(interfaceSession->version, AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_VERSION);
            XX_TEST_EXPECT_TRUE(interfaceSession->get_session_work_dir != nullptr);
            XX_TEST_EXPECT_TRUE(interfaceSession->is_canceled != nullptr);

            // 会话工作目录: 空 session_id = 默认会话工作目录 (经 AgentContext 解析)
            auto scopeRaw   = ref.raw();
            auto emptyKeySv = makeSv("");
            // 表成员是异步约定: 这里在测试线程上等结果 (测试线程不是主程序 IO 线程)
            auto workDirRes = agentxx::test::tableOpWait(
                inst->hostView(),
                agentxx::plugin::queryInterface<PluginxxCancelInterface>(
                    inst->hostView(),
                    PLUGINXX_INTERFACE_CANCEL
                ),
                agentxx::plugin::queryInterface<PluginxxSchedulerInterface>(
                    inst->hostView(),
                    PLUGINXX_INTERFACE_SCHEDULER
                ),
                [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return interfaceSession->get_session_work_dir(
                        inst->hostView(),
                        &scopeRaw,
                        &emptyKeySv,
                        cb,
                        ud,
                        err
                    );
                }
            );
            XX_TEST_EXPECT_TRUE(workDirRes.ok());
            if (!workDirRes.ok()) {
                XX_LOGW(
                    "[plugins] workDir accepted={} status={} startError={}",
                    workDirRes.accepted(),
                    workDirRes.status,
                    workDirRes.startError
                );
            }
            if (workDirRes.ok()) {
                XX_TEST_EXPECT_EQ(std::string{workDirRes.text()}, ctx->getSessionWorkDir(""));
            }

            // 追加成员 (v7): 会话临时目录 = 系统临时目录下的会话目录
            XX_TEST_EXPECT_TRUE(interfaceSession->get_session_temp_dir != nullptr);
            if (interfaceSession->get_session_temp_dir != nullptr) {
                auto tempSidSv = makeSv("sess_plugin_interface");
                auto tempDirRes = agentxx::test::tableOpWait(
                    inst->hostView(),
                    agentxx::plugin::queryInterface<PluginxxCancelInterface>(
                        inst->hostView(),
                        PLUGINXX_INTERFACE_CANCEL
                    ),
                    agentxx::plugin::queryInterface<PluginxxSchedulerInterface>(
                        inst->hostView(),
                        PLUGINXX_INTERFACE_SCHEDULER
                    ),
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        return interfaceSession->get_session_temp_dir(
                            inst->hostView(),
                            &scopeRaw,
                            &tempSidSv,
                            cb,
                            ud,
                            err
                        );
                    }
                );
                XX_TEST_EXPECT_TRUE(tempDirRes.ok());
                if (tempDirRes.ok()) {
                    XX_TEST_EXPECT_EQ(
                        std::string{tempDirRes.text()},
                        agentxx::agent::AgentContext::sessionTempDir("sess_plugin_interface")
                    );
                }
            }

            // 取消查询: 新会话未取消 = 0; 空引用按失败处理也是 0
            auto tidSv = makeSv("no_such_session");
            XX_TEST_EXPECT_EQ(interfaceSession->is_canceled(inst->hostView(), &scopeRaw, &tidSv), 0);
            XX_TEST_EXPECT_EQ(interfaceSession->is_canceled(inst->hostView(), nullptr, &tidSv), 0);
        }

        auto interfacePrompt = agentxx::plugin::queryInterface<AgentxxPluginPromptInterface>(
            inst->hostView(),
            AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT
        );
        XX_TEST_EXPECT_TRUE(interfacePrompt != nullptr);
        if (interfacePrompt) {
            XX_TEST_EXPECT_EQ(interfacePrompt->version, AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_VERSION);
            XX_TEST_EXPECT_TRUE(interfacePrompt->get_tool_prompt != nullptr);
            // 未配置的工具 → 完成回调给失败 (表成员是异步约定, 这里阻塞等结果)
            auto unknownSv = makeSv("no_such_tool");
            auto promptOp  = agentxx::test::tableOpWait(
                inst->hostView(),
                nullptr,
                nullptr,
                [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return interfacePrompt->get_tool_prompt(inst->hostView(), &unknownSv, cb, ud, err);
                },
                std::chrono::milliseconds{5000}
            );
            XX_TEST_EXPECT_TRUE(promptOp.accepted());
            XX_TEST_EXPECT_FALSE(promptOp.ok());
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 2.6 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 2.6 threw an unknown exception" << std::endl;
    }

    // ---- 3. 工具执行 (同步 C 回调经线程池卸载) ----
    try {
        auto tool = ctx->toolRegistry->find("example_echo");
        XX_TEST_EXPECT_TRUE(tool != nullptr);
        if (tool) {
            auto out = (co_await tool->execute_async(utilxx_base::Json{
                            {"sessionId", "t1"   },
                            {"hello",     "world"},
            }))
                           .text;
            auto j = utilxx_base::Json::parse(out);
            XX_TEST_EXPECT_EQ(j["echo"]["hello"].get<std::string>(), "world");
            XX_TEST_EXPECT_EQ(j["sessionId"].get<std::string>(), "t1");
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 3. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 3. threw an unknown exception" << std::endl;
    }

    // ---- 4. 插件互调 (call_tool) ----
    try {
        auto tool = ctx->toolRegistry->find("example_caller");
        XX_TEST_EXPECT_TRUE(tool != nullptr);
        if (tool) {
            auto out = (co_await tool->execute_async(utilxx_base::Json{
                            {"sessionId", "t1"},
                            {"x",         42  },
            }))
                           .text;
            auto j = utilxx_base::Json::parse(out);
            XX_TEST_EXPECT_EQ(j["via_call_tool"]["echo"]["x"].get<int>(), 42);
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 4. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 4. threw an unknown exception" << std::endl;
    }

    // ---- 4.5 真实插件全流程 (agentxx_execute_command 插件) ----
    try {
        auto& prompt   = ctx->agentConfig->prompt;
        auto  execPath = findPluginDir("agentxx_execute_command");
#if XX_IS_WIN_D
        const char* cmdToolName = "agentxx_execute_windows_command";
#else
        const char* cmdToolName = "agentxx_execute_bash_command";
#endif
        // 加载前: 提示词表无该工具条目 (工具提示词完全由插件贡献)
        XX_TEST_EXPECT_FALSE(prompt.toolPrompt.contains(cmdToolName));

        auto execInst = co_await ctx->pluginManager->loadPluginAsync(execPath);
        XX_TEST_EXPECT_TRUE(execInst != nullptr);
        if (execInst) {
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains(cmdToolName));

            // 插件 start 注入的工具提示词 (depict + 参数描述, 含启动时探测到的
            // python/node 信息) 必须落到主程序提示词表与工具定义里
            XX_TEST_EXPECT_TRUE(prompt.toolPrompt.contains(cmdToolName));
            if (prompt.toolPrompt.contains(cmdToolName)) {
                auto it = prompt.toolPrompt.find(cmdToolName);
                XX_TEST_EXPECT_TRUE(it->second.args.contains("command"));
                if (it->second.args.contains("command")) {
                    XX_TEST_EXPECT_TRUE(
                        it->second.args.at("command").find("Interpreters detected at startup")
                        != std::string::npos
                    );
                }
            }

            auto tool = ctx->toolRegistry->find(cmdToolName);
            if (tool) {
                auto def = tool->get_definition();
                XX_TEST_EXPECT_FALSE(def.description.empty());
                // LLM 侧 schema 的 command 描述含环境段 (注册时固化, 与提示词同源)
                auto props = def.parameters["properties"];
                XX_TEST_EXPECT_TRUE(props.contains("command"));
                if (props.contains("command")) {
                    XX_TEST_EXPECT_TRUE(
                        props["command"]["description"].get<std::string>().find(
                            "Interpreters detected at startup"
                        )
                        != std::string::npos
                    );
                }

                auto out = (co_await tool->execute_async(utilxx_base::Json{
                                {"command", "echo polled_e2e_ok"},
                                {"timeout", 15                  },
                }))
                               .text;
                XX_TEST_EXPECT_TRUE(out.find("polled_e2e_ok") != std::string::npos);
                XX_TEST_EXPECT_TRUE(out.find("[ExitCode]") != std::string::npos);
            }
            co_await ctx->pluginManager->unloadAsync("agentxx_execute_command");
            XX_TEST_EXPECT_TRUE(false == ctx->toolRegistry->contains(cmdToolName));
            // 卸载后插件贡献撤销: 工具提示词条目回到加载前状态 (不存在)
            XX_TEST_EXPECT_FALSE(prompt.toolPrompt.contains(cmdToolName));
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 4.5 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 4.5 threw an unknown exception" << std::endl;
    }

    // ---- 4.6 example_js_execute_command 插件全流程 (仿 execute_command 的 JS 实现) ----
    try {
        auto jsEnginePath = findPluginDir("agentxx_javascript_engine");
        if (!ctx->pluginManager->hasCapability("plugin.agentxx_javascript_engine.interpreter.js")) {
            auto eInst = co_await ctx->pluginManager->loadPluginAsync(jsEnginePath);
            XX_TEST_EXPECT_TRUE(eInst != nullptr);
        }
        auto jsExecPath = findPluginDir("example_js_execute_command");
        auto jsExecInst = co_await ctx->pluginManager->loadPluginAsync(jsExecPath);
        XX_TEST_EXPECT_TRUE(jsExecInst != nullptr);
        if (jsExecInst) {
            for (int i = 0; i < 30 && !ctx->toolRegistry->contains("example_js_execute_command");
                 ++i) {
                co_await sleepMs(50);
            }
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("example_js_execute_command"));
            // 别名工具 agentxx_execute_javascript (只留一个别名)
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("agentxx_execute_javascript"));

            auto tool = ctx->toolRegistry->find("example_js_execute_command");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                // 1. 同步计算与返回值
                auto out1 = (co_await tool->execute_async(utilxx_base::Json{
                                 {"code", "return 2+3"},
                }))
                                .text;
                XX_TEST_EXPECT_TRUE(out1.find("5") != std::string::npos);
                XX_TEST_EXPECT_TRUE(out1.find("[ExitCode]\n0") != std::string::npos);

                // 2. 控制台输出与异常捕获
                auto out2 = (co_await tool->execute_async(utilxx_base::Json{
                                 {"code", "console.log('hi_js'); throw new Error('oops_js')"},
                }))
                                .text;
                XX_TEST_EXPECT_TRUE(out2.find("hi_js") != std::string::npos);
                XX_TEST_EXPECT_TRUE(out2.find("oops_js") != std::string::npos);
                XX_TEST_EXPECT_TRUE(out2.find("[StdErr]") != std::string::npos);
                XX_TEST_EXPECT_TRUE(out2.find("[ExitCode]\n1") != std::string::npos);

                // 3. 异步 Promise 等待与对象 JSON 返回
                auto out3
                    = (co_await tool->execute_async(utilxx_base::Json{
                           {"code",
                            "await new Promise(r=>setTimeout(r,10)); return { status: 'async_ok', val: 42 };"
                           },
                }))
                          .text;
                XX_TEST_EXPECT_TRUE(out3.find("async_ok") != std::string::npos);
                XX_TEST_EXPECT_TRUE(out3.find("42") != std::string::npos);

                // 4. 超时场景处理 (1秒超时)
                auto out4 = (co_await tool->execute_async(utilxx_base::Json{
                                 {"code",    "await new Promise(r=>setTimeout(r,2000)); return 99"},
                                 {"timeout", 1                                                    },
                }))
                                .text;
                XX_TEST_EXPECT_TRUE(out4.find("Command timed out") != std::string::npos);

                // 5. full_output=false 策略 (成功不输出，失败输出)
                auto out5 = (co_await tool->execute_async(utilxx_base::Json{
                                 {"code",        "console.log('secret_log'); return 'hide_log';"},
                                 {"full_output", false                                          },
                }))
                                .text;
                XX_TEST_EXPECT_TRUE(out5.find("secret_log") == std::string::npos);
                XX_TEST_EXPECT_TRUE(out5.find("[ExitCode]\n0") != std::string::npos);

                auto out5_err
                    = (co_await tool->execute_async(utilxx_base::Json{
                           {"code",        "console.log('err_log'); throw new Error('visible_on_fail');"},
                           {"full_output", false                                                        },
                }))
                          .text;
                XX_TEST_EXPECT_TRUE(out5_err.find("visible_on_fail") != std::string::npos);

                // 6. 大文本截断
                auto out6
                    = (co_await tool->execute_async(utilxx_base::Json{
                           {"code", "let s = 'x'.repeat(35000); console.log(s); return s.length;"},
                }))
                          .text;
                XX_TEST_EXPECT_TRUE(out6.find("[Store:") != std::string::npos);
            }

            // 7. 别名工具调用验证
            auto aliasTool = ctx->toolRegistry->find("agentxx_execute_javascript");
            XX_TEST_EXPECT_TRUE(aliasTool != nullptr);
            if (aliasTool) {
                auto outAlias = (co_await aliasTool->execute_async(utilxx_base::Json{
                                     {"code", "return 'alias_ok';"},
                }))
                                    .text;
                XX_TEST_EXPECT_TRUE(outAlias.find("alias_ok") != std::string::npos);
            }

            // 8. 卸载与清理
            co_await ctx->pluginManager->unloadAsync("example_js_execute_command");
            XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("example_js_execute_command"));
            XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("agentxx_execute_javascript"));
        }
        // 保持引擎加载，供后续 JS 用例复用
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 4.6 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 4.6 threw an unknown exception" << std::endl;
    }

    // ---- 4.7 example_js 纯脚本插件 (清单 kind: js, 没有动态库) ----
    //
    // 验收: 只有清单与 plugin.js 的目录能由运行器加载 / 卸载;
    // 运行器不在时报"缺运行器"而不是崩。
    try {
        auto jsDir  = findPluginDir("example_js");
        auto jsInst = co_await ctx->pluginManager->loadPluginAsync(jsDir);
        XX_TEST_EXPECT_TRUE(jsInst != nullptr);
        if (jsInst) {
            XX_TEST_EXPECT_EQ(jsInst->kind, std::string{"js"});
            // 脚本顶层登记的工具已生效
            for (int i = 0; i < 40 && !ctx->toolRegistry->contains("js_hello"); ++i) {
                co_await sleepMs(50);
            }
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_hello"));
            // 卸载: 脚本的注册跟着实例一起撤销
            co_await ctx->pluginManager->unloadAsync("example_js");
            XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("js_hello"));
        }
        // 运行器卸掉后加载同一个目录: 必须失败 (缺运行器), 不能崩
        co_await ctx->pluginManager->unloadAsync("agentxx_javascript_engine");
        auto noRunner = co_await ctx->pluginManager->loadPluginAsync(jsDir);
        XX_TEST_EXPECT_TRUE(noRunner == nullptr);
        // 装回运行器: 立刻又能加载 (与"撤销后回到原实现"同一路径)
        auto engineAgain
            = co_await ctx->pluginManager->loadPluginAsync(findPluginDir("agentxx_javascript_engine"
            ));
        XX_TEST_EXPECT_TRUE(engineAgain != nullptr);
        auto jsAgain = co_await ctx->pluginManager->loadPluginAsync(jsDir);
        XX_TEST_EXPECT_TRUE(jsAgain != nullptr);
        if (jsAgain) {
            co_await ctx->pluginManager->unloadAsync("example_js");
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 4.7 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 4.7 threw an unknown exception" << std::endl;
    }

    // ---- 5. 通知型功能埋点: 主程序级派发器入链 (建挂载就挂上并常驻) ----
    try {
        const auto& handles = ctx->middlewareHandleContext->handles;
        bool        found   = std::any_of(handles.begin(), handles.end(), [](const auto& h) {
            return h->name == "plugin_points";
        });
        XX_TEST_EXPECT_TRUE(found); ///< 中间件链上只有一个主程序级派发器
        // 点清单: 7 个通知型功能埋点 (插件靠订阅同名广播收到, 不登记处理器)
        const auto pointsJson = utilxx_base::Json::parse(ctx->pluginMount->hooksJson());
        XX_TEST_EXPECT_EQ(pointsJson.value<int>("count", 0), 7);
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 5. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 5. threw an unknown exception" << std::endl;
    }

    // ---- 6. 广播发布/订阅回环 (plugin.<插件名>.<事件>) ----
    try {
        // 频道由主程序侧声明 (应用频道没有属主; 插件自己的频道由插件 publish 时声明)
        ctx->pluginManager->ensureBroadcast("plugin.example_plugin.demo");
        bool        received = false;
        std::string subError;
        const auto  token = ctx->pluginManager->broadcasts()->subscribe(
            "plugin.example_plugin.demo",
            std::string{},
            [&](std::string_view data) {
                if (data.find("\"k\"") != std::string_view::npos) {
                    received = true;
                }
            },
            pluginxx::BroadcastSubscribeOptions{},
            &subError
        );
        XX_TEST_EXPECT_TRUE(token != 0);
        // 频道属主是 example_plugin: 以属主身份发 (应用不能写别人的属主频道)
        std::string pubError;
        XX_TEST_EXPECT_TRUE(
            ctx->pluginManager->broadcasts()->publish(
                "plugin.example_plugin.demo",
                R"({"k":"v"})",
                std::string_view{"example_plugin"},
                &pubError
            )
            || !pubError.empty()
        );
        XX_TEST_EXPECT_TRUE(received); ///< 广播同步派发 (不经协程总线)
        ctx->pluginManager->broadcasts()->unsubscribe("plugin.example_plugin.demo", token);
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 6. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 6. threw an unknown exception" << std::endl;
    }

    // ---- 7. 禁用 → 工具移除 / 广播订阅撤掉; 启用 → 恢复 ----
    try {
        co_await ctx->pluginManager->disable("example_plugin");
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("example_echo"));
        XX_TEST_EXPECT_FALSE(ctx->pluginManager->registry()->contains("example_caller"));
        XX_TEST_EXPECT_FALSE(inst->enabled);
        // 派发器是挂载级的: 实例禁用不影响它 (点照常发, 只是没有订阅方)
        {
            const auto& handles = ctx->middlewareHandleContext->handles;
            const bool  found   = std::any_of(handles.begin(), handles.end(), [](const auto& h) {
                return h->name == "plugin_points";
            });
            XX_TEST_EXPECT_TRUE(found);
        }

        co_await ctx->pluginManager->enable("example_plugin");
        // 启用是 start 事务 (投递到所属 IO 线程执行): 等待插件重新声明注册
        for (int i = 0; i < 200 && !ctx->toolRegistry->contains("example_echo"); ++i) {
            co_await sleepMs(5);
        }
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("example_echo"));
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->registry()->contains("example_caller"));
        XX_TEST_EXPECT_TRUE(inst->enabled);
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 7. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 7. threw an unknown exception" << std::endl;
    }

    // ---- 8. 卸载: 注册残留全部清理 + 插件移除 + 能力移除 ----
    try {
        auto ok = co_await ctx->pluginManager->unloadAsync("example_plugin");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("example_echo"));
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_plugin") == nullptr);
        XX_TEST_EXPECT_FALSE(ctx->pluginManager->capabilities()->has("example.demo"));
        // 派发器是挂载级的, 插件卸载不影响它 (点照常可发, 没有订阅方而已)
        ctx->pluginManager->flushPendingCleanup();
        const auto& handles = ctx->middlewareHandleContext->handles;
        bool        found   = std::any_of(handles.begin(), handles.end(), [](const auto& h) {
            return h->name == "plugin_points";
        });
        XX_TEST_EXPECT_TRUE(found);
        // 工具对象应已释放 (inflight 归零后 dlclose)
        XX_TEST_EXPECT_EQ(inst->allToolObjects().size(), size_t{0});
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 8. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 8. threw an unknown exception" << std::endl;
    }

    // ---- 9. 重复卸载拒绝 ----
    try {
        auto ok = co_await ctx->pluginManager->unloadAsync("example_plugin");
        XX_TEST_EXPECT_FALSE(ok);
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 9. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 9. threw an unknown exception" << std::endl;
    }

    // ---- 10. 名称冲突: 静态工具名集合 ----
    try {
        // 最小非抽象工具 (仅测试注册表冲突检测用)
        struct DummyTool : agentxx::tools::XXToolBase {
            using XXToolBase::XXToolBase;

            neograph::ChatTool get_definition() const override {
                return neograph::ChatTool{};
            }

            asio::awaitable<agentxx::util::ToolResult>
                execute_async(const utilxx_base::Json&) override {
                co_return agentxx::util::ToolResult::ok(std::string{});
            }
        };

        ctx->toolRegistry->setStaticToolNames({"builtin_tool_a"});
        // 插件工具注册冲突在目录分派 (loadPluginAsync) 路径覆盖, 此处验证注册表拒绝同名静态工具
        auto dummy = std::make_shared<DummyTool>("builtin_tool_a", ctx);
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->registerTool("builtin_tool_a", dummy));
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->registerTool("plugin_ok_tool", dummy));
        ctx->toolRegistry->unregisterTool("plugin_ok_tool");
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 10. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 10. threw an unknown exception" << std::endl;
    }

    // ---- 11. 插件列表 ----
    try {
        // 重新加载用于 list 验证
        auto inst2 = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(inst2 != nullptr);
        if (inst2) {
            auto list  = ctx->pluginManager->list();
            bool found = std::any_of(list.begin(), list.end(), [](const auto& item) {
                return item.name == "example_plugin" && item.enabled;
            });
            XX_TEST_EXPECT_TRUE(found);
            co_await ctx->pluginManager->unloadAsync("example_plugin");
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 11. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 11. threw an unknown exception" << std::endl;
    }

    // JS 引擎库与JS 插件目录 (第 12~26 段共用; 函数级声明)
    // findExamplePluginPath() 已含 plugins/ 前缀 (…/plugins/example_plugin),
    // parent_path() 即 plugins/ 目录, 直接拼接插件子目录名即可
    namespace fs       = std::filesystem;
    auto        jsPath = findExamplePluginPath();
    std::string jsLib  = (fs::path(jsPath).parent_path() / "agentxx_javascript_engine").string();
    std::string jsDir  = (fs::path(jsPath).parent_path() / "example_js").string();

    // ---- 12. JS JS 运行时插件加载 (二期) ----
    try {
        auto engineInst = ctx->pluginManager->find("agentxx_javascript_engine");
        if (!engineInst) {
            engineInst = co_await ctx->pluginManager->loadPluginAsync(jsLib);
        }
        XX_TEST_EXPECT_TRUE(engineInst != nullptr);
        if (!engineInst) {
            XX_TEST_EXPECT_TRUE(false);
            co_return TestResult{g_plugin_passed, g_plugin_failed};
        }
        XX_TEST_EXPECT_TRUE(
            ctx->pluginManager->hasCapability("plugin.agentxx_javascript_engine.interpreter.js")
            == 1
        );

        // ---- 13. JS 插件 (plugin.yaml 目录分派) ----
        // 需主程序 example_echo 供 js_call_host 互调
        try {
        auto hostInst = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(hostInst != nullptr);
        auto jsInst = co_await ctx->pluginManager->loadPluginAsync(jsDir);
        XX_TEST_EXPECT_TRUE(jsInst != nullptr);
        // 等异步转交的加载 (create 在 io 线程上时) 完成 js 工具登记
        for (int i = 0; i < 20 && jsInst && !ctx->toolRegistry->contains("js_hello"); ++i) {
            co_await sleepMs(50);
        }
        if (!jsInst) {
            XX_TEST_EXPECT_TRUE(false);
            co_return TestResult{g_plugin_passed, g_plugin_failed};
        }
        XX_TEST_EXPECT_EQ(jsInst->name, "example_js");
        // 统一模型: 所有插件都是 C++ 插件, 无 type 概念; 脚本能力由壳经
        // 能力调用委派给引擎 (主程序不参与)。内置合并编译模式下, 插件是否无
        // 动态库句柄 (dlHandle 为空) 取决于其是否在 AGENTXX_PLUGIN_BUILTIN_LIST:
        // - 全部内置 ("all"): 无句柄; 名单外插件仍为动态库 (混合模式)
        // - 全动态 (BUILTIN=OFF): 有句柄
        // 两种形态均为正确行为, 此处仅记录不强制断言
        TEST_INFO << "example_js dlHandle present = " << (jsInst->dlHandle != nullptr) << std::endl;
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == jsInst);
        // 依赖声明 (manifest depends: [agentxx_javascript_engine])
        XX_TEST_EXPECT_EQ(jsInst->depends.size(), size_t{1});
        XX_TEST_EXPECT_EQ(jsInst->depends[0], "agentxx_javascript_engine");
        // 脚本内注册的工具挂到本插件实例 (引擎经壳 host 注册)
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_hello"));
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_async_wait"));
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_call_js"));
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_call_host"));
        // 脚本在初始化阶段登记的执行图节点类型已进 per-agent GraphRegistry
        XX_TEST_EXPECT_TRUE(ctx->graphRegistry != nullptr);
        if (ctx->graphRegistry) {
            XX_TEST_EXPECT_TRUE(ctx->graphRegistry->contains_type("js_echo_node"));
        }

        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 13 threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 13 threw an unknown exception" << std::endl;
        }

        // ---- 14. JS 工具执行 (同步 + async Promise) ----
        try {
            auto tool = ctx->toolRegistry->find("js_hello");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                auto out = (co_await tool->execute_async(utilxx_base::Json{
                                {"sessionId", "t1"     },
                                {"name",      "agentxx"},
                }))
                               .text;
                auto j = utilxx_base::Json::parse(out);
                XX_TEST_EXPECT_EQ(j["greeting"].get<std::string>(), "Hello, agentxx!");
                XX_TEST_EXPECT_EQ(j["from"].get<std::string>(), "js plugin");
            }
            auto asyncTool = ctx->toolRegistry->find("js_async_wait");
            XX_TEST_EXPECT_TRUE(asyncTool != nullptr);
            if (asyncTool) {
                auto out = (co_await asyncTool->execute_async(utilxx_base::Json{
                                {"sessionId", "t2"}
                })).text;
                auto j   = utilxx_base::Json::parse(out);
                XX_TEST_EXPECT_EQ(j["waited"].get<bool>(), true);
                XX_TEST_EXPECT_EQ(j["session"].get<std::string>(), "t2");
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 14. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 14. threw an unknown exception" << std::endl;
        }

        // ---- 15. JS 内互调 (本引擎工具内联执行) ----
        try {
            auto tool = ctx->toolRegistry->find("js_call_js");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                auto out = (co_await tool->execute_async(utilxx_base::Json{
                                {"name", "inner-x"}
                })).text;
                auto j   = utilxx_base::Json::parse(out);
                XX_TEST_EXPECT_EQ(j["inner"]["greeting"].get<std::string>(), "Hello, inner-x!");
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 15. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 15. threw an unknown exception" << std::endl;
        }

        // ---- 15b. JS Promise 拒绝映射为工具失败 (拒绝不再当成成功文本) ----
        try {
            auto tool = ctx->toolRegistry->find("js_reject_demo");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                // Promise 被拒 → 工具终态为失败 (不再抛异常); 正文就是拒绝原因
                const auto result = co_await tool->execute_async(utilxx_base::Json{
                    {"reason", "boom-demo"}
                });
                XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(result.text.find("boom-demo") != std::string::npos);
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 15b. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 15b. threw an unknown exception" << std::endl;
        }

        // ---- 16. JS → 主程序插件互调 (C 桥) ----
        try {
            auto tool = ctx->toolRegistry->find("js_call_host");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                auto out = (co_await tool->execute_async(utilxx_base::Json{
                                {"hello", "host"}
                })).text;
                auto j   = utilxx_base::Json::parse(out);
                XX_TEST_EXPECT_EQ(j["host"]["echo"]["hello"].get<std::string>(), "host");
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16. threw an unknown exception" << std::endl;
        }

        // ---- 16a. callTool 始终返回 Promise (不再同步阻塞 JS 线程) ----
        try {
            auto tool = ctx->toolRegistry->find("js_calltool_kind");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                auto out = (co_await tool->execute_async(utilxx_base::Json::object())).text;
                auto j   = utilxx_base::Json::parse(out);
                XX_TEST_EXPECT_EQ(j["kind"].get<std::string>(), "object");
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16a. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16a. threw an unknown exception" << std::endl;
        }

        // ---- 16a2. 脚本返回 {text, attachments}: 正文在 text, 附件在第二段 ----
        try {
            auto tool = ctx->toolRegistry->find("js_media_demo");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                const auto result = co_await tool->execute_async(utilxx_base::Json{
                    {"path", "/tmp/from-js.png"}
                });
                XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Ok);
                XX_TEST_EXPECT_EQ(result.text, std::string{"attached /tmp/from-js.png"});
                XX_TEST_EXPECT_EQ(result.attachments.size(), size_t{1});
                if (!result.attachments.empty()) {
                    XX_TEST_EXPECT_EQ(result.attachments[0].mimeType, std::string{"image/png"});
                    XX_TEST_EXPECT_EQ(
                        result.attachments[0].pathOrUrl,
                        std::string{"/tmp/from-js.png"}
                    );
                }
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16a2. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16a2. threw an unknown exception" << std::endl;
        }

        // ---- 16b. JS SDK 查询面 (提示词 / 会话 / 上下文 / 执行图 / 挂载 / 网络 / 后台任务) ----
        // 这些桥方法与 C++ 插件 SDK 同名同义; 脚本只能看到返回值的形状
        // (空会话 / 未配置这类"没有数据"的情况都应是 null 或空串, 不能是 undefined)
        try {
            auto tool = ctx->toolRegistry->find("js_sdk_probe");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                const auto result = co_await tool->execute_async(utilxx_base::Json{
                    {"sessionId", "t-sdk"}
                });
                XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Ok);
                auto       j      = utilxx_base::Json::parse(result.text);
                const auto kindIs = [&j](const char* key, std::initializer_list<const char*> want) {
                    if (!j.contains(key) || !j[key].is_string()) {
                        return false;
                    }
                    const std::string got = j[key].get<std::string>();
                    for (const char* w : want) {
                        if (got == w) {
                            return true;
                        }
                    }
                    return false;
                };
                // 挂载作用域 (实例属于哪个 agent)
                XX_TEST_EXPECT_TRUE(kindIs("scope", {"string"}));
                XX_TEST_EXPECT_TRUE(kindIs("mount", {"string", "null"}));
                XX_TEST_EXPECT_TRUE(kindIs("language", {"string"}));
                XX_TEST_EXPECT_TRUE(kindIs("setLanguage", {"boolean"}));
                XX_TEST_EXPECT_TRUE(kindIs("workDir", {"string"}));
                XX_TEST_EXPECT_TRUE(kindIs("canceled", {"boolean"}));
                // 执行图 (未构建图时为 null)
                XX_TEST_EXPECT_TRUE(kindIs("graphName", {"string"}));
                XX_TEST_EXPECT_TRUE(kindIs("graph", {"null", "object"}));
                // 上下文查询: 空会话给空数组, 条数给数字
                XX_TEST_EXPECT_TRUE(j["messagesIsArray"].get<bool>());
                XX_TEST_EXPECT_TRUE(kindIs("messagesCount", {"number"}));
                // 会话消息 (接口表 v5): 不存在的会话读给空数组 / -1, 写给 null
                XX_TEST_EXPECT_TRUE(j["viewMessagesIsArray"].get<bool>());
                XX_TEST_EXPECT_TRUE(kindIs("viewMessagesCount", {"number"}));
                XX_TEST_EXPECT_TRUE(j["setViewMessages"].is_null());
                XX_TEST_EXPECT_TRUE(j["appendViewMessages"].is_null());
                XX_TEST_EXPECT_TRUE(j["updateViewMessages"].is_null());
                XX_TEST_EXPECT_TRUE(j["llmMessagesIsArray"].get<bool>());
                XX_TEST_EXPECT_TRUE(kindIs("llmMessagesCount", {"number"}));
                XX_TEST_EXPECT_TRUE(j["setLlmMessages"].is_null());
                XX_TEST_EXPECT_TRUE(j["appendLlmMessages"].is_null());
                XX_TEST_EXPECT_TRUE(j["updateLlmMessages"].is_null());
                // 提示词与工具提示词
                XX_TEST_EXPECT_TRUE(kindIs("prompt", {"null", "object", "string"}));
                XX_TEST_EXPECT_TRUE(kindIs("toolPrompt", {"null"}));
                XX_TEST_EXPECT_TRUE(kindIs("shareStore", {"null"}));
                // 网络: 要结果的入口给 Promise (结果晚些到); `netCancel` 是同步成员, `ok` 是
                // boolean
                XX_TEST_EXPECT_TRUE(j["netInfoIsPromise"].get<bool>());
                XX_TEST_EXPECT_TRUE(j["netCallIsPromise"].get<bool>());
                XX_TEST_EXPECT_TRUE(kindIs("netCancelOkType", {"boolean"}));
                // 后台任务: 空参数被拒 (空 id); 查询/取消都是纯读取
                XX_TEST_EXPECT_TRUE(kindIs("submitAsyncWork", {"string"}));
                XX_TEST_EXPECT_TRUE(j["listAsyncWorkIsArray"].get<bool>());
                XX_TEST_EXPECT_TRUE(kindIs("getAsyncWork", {"null"}));
                XX_TEST_EXPECT_TRUE(j["cancelAsyncWork"].is_boolean());
                XX_TEST_EXPECT_FALSE(j["cancelAsyncWork"].get<bool>());
                // 会话运行时: 无效句柄走拒绝分支 (不抛异常, 返回空串/0/false)
                // - listRuntime() 是清单对象 (`{roots,triggers,timers}`)
                XX_TEST_EXPECT_TRUE(kindIs("listRuntimeKind", {"object"}));
                XX_TEST_EXPECT_TRUE(kindIs("openChannelInvalid", {"number"}));
                XX_TEST_EXPECT_TRUE(kindIs("getChannelStateInvalid", {"null", "object"}));
                XX_TEST_EXPECT_TRUE(j["getChannelMessagesIsArray"].get<bool>());
                XX_TEST_EXPECT_TRUE(kindIs("closeChannelInvalid", {"boolean"}));
                XX_TEST_EXPECT_TRUE(kindIs("cancelChannelInvalid", {"boolean"}));
                XX_TEST_EXPECT_TRUE(kindIs("selectModelInvalid", {"boolean"}));
                XX_TEST_EXPECT_TRUE(kindIs("respondInterruptInvalid", {"boolean"}));
                XX_TEST_EXPECT_TRUE(kindIs("unmountRootInvalid", {"boolean"}));
                XX_TEST_EXPECT_TRUE(kindIs("registerTriggerInvalid", {"number"}));
                XX_TEST_EXPECT_TRUE(kindIs("unregisterTriggerInvalid", {"boolean"}));
                XX_TEST_EXPECT_TRUE(kindIs("registerTimerInvalid", {"number"}));
                XX_TEST_EXPECT_TRUE(kindIs("unregisterTimerInvalid", {"boolean"}));
                XX_TEST_EXPECT_TRUE(kindIs("emitEvent", {"boolean"}));
                // 广播写入方: 声明 → 发布 → 读 → 结束
                XX_TEST_EXPECT_TRUE(j["declareBroadcast"].is_boolean());
                XX_TEST_EXPECT_TRUE(j["declareBroadcast"].get<bool>());
                XX_TEST_EXPECT_TRUE(kindIs("readBroadcast", {"object", "null"}));
                XX_TEST_EXPECT_TRUE(kindIs("endBroadcast", {"boolean"}));
                XX_TEST_EXPECT_TRUE(kindIs("readAfterEnd", {"null"}));
                // share_store 写入 / 资源 / 模型配置
                XX_TEST_EXPECT_TRUE(kindIs("addShareStore", {"number"}));
                XX_TEST_EXPECT_TRUE(kindIs("ownResources", {"null", "object"}));
                XX_TEST_EXPECT_TRUE(kindIs("modelConfig", {"null", "object"}));
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16b. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16b. threw an unknown exception" << std::endl;
        }

        // ---- 16b2. JS SDK 一致性自查 (自身信息 / 配置路径 / 路径权限 / 能力行 / 流结束) ----
        try {
            auto tool = ctx->toolRegistry->find("js_parity_probe");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                const auto result = co_await tool->execute_async(utilxx_base::Json::object());
                XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Ok);
                auto j = utilxx_base::Json::parse(result.text);
                // getOwnInfo (`plugins.get_own_info`): 对象, 且带本插件名
                XX_TEST_EXPECT_TRUE(j["ownInfo"].is_object());
                XX_TEST_EXPECT_EQ(j["ownId"].get<std::string>(), std::string{"example_js"});
                // getPluginConfigPath (`config.get_plugin_config_path`): 未配置给空串
                XX_TEST_EXPECT_EQ(j["configPathKind"].get<std::string>(), std::string{"string"});
                // checkPaths / filterPaths (`permission.check_paths`): 三态数组 + 允许子集
                // - 没有权限中间件时主程序不支持查询, 桥给 null (调用方按"不过滤"处理)
                XX_TEST_EXPECT_TRUE(j["checkPathsIsArray"].is_boolean());
                XX_TEST_EXPECT_TRUE(j["filterPathsIsArray"].is_boolean());
                const auto checkDecision = j["checkPathDecision"];
                if (j["checkPathsIsArray"].get<bool>()) {
                    XX_TEST_EXPECT_TRUE(j["filterPathsCount"].get<int64_t>() >= 0);
                    XX_TEST_EXPECT_TRUE(checkDecision.is_string());
                    if (checkDecision.is_string()) {
                        const std::string d = checkDecision.get<std::string>();
                        XX_TEST_EXPECT_TRUE(d == "allow" || d == "deny" || d == "ask");
                    }
                } else {
                    XX_TEST_EXPECT_TRUE(checkDecision.is_null());
                    XX_TEST_EXPECT_EQ(j["filterPathsCount"].get<int64_t>(), int64_t{-1});
                }
                const auto writeDecision = j["writeDecision"];
                if (writeDecision.is_string()) {
                    // 工作目录外的写入至少"没获批准" (ask) 或明确拒绝
                    const std::string d = writeDecision.get<std::string>();
                    XX_TEST_EXPECT_TRUE(d == "deny" || d == "ask");
                } else {
                    XX_TEST_EXPECT_TRUE(writeDecision.is_null());
                }
                // askPaths (`permission.ask_paths`): 与 checkPaths 同组; 没有权限中间件时
                // 主程序不支持询问, 桥给 null (调用方按跳过检查处理)
                XX_TEST_EXPECT_TRUE(j["askPathsKind"].is_string());
                const std::string askKind = j["askPathsKind"].get<std::string>();
                XX_TEST_EXPECT_TRUE(askKind == "null" || askKind == "array");
                const auto askDecision = j["askPathDecision"];
                if (askKind == "array") {
                    XX_TEST_EXPECT_TRUE(askDecision.is_string());
                    if (askDecision.is_string()) {
                        const std::string d = askDecision.get<std::string>();
                        XX_TEST_EXPECT_TRUE(d == "allow" || d == "deny");
                    }
                } else {
                    XX_TEST_EXPECT_TRUE(askDecision.is_null());
                }
                // 能力行: 登记 → 调用 (值回来) → 自省 → 注销 → 再调用失败
                XX_TEST_EXPECT_TRUE(j["provided"].is_boolean());
                XX_TEST_EXPECT_TRUE(j["provided"].get<bool>());
                const auto& call = j["invoke"];
                XX_TEST_EXPECT_TRUE(call.is_object());
                XX_TEST_EXPECT_TRUE(call["ok"].get<bool>());
                XX_TEST_EXPECT_EQ(call["value"]["echo"].get<std::string>(), std::string{"pong"});
                XX_TEST_EXPECT_EQ(call["value"]["from"].get<std::string>(), std::string{"js"});
                XX_TEST_EXPECT_TRUE(j["capInfoIsObject"].get<bool>());
                XX_TEST_EXPECT_TRUE(j["capProviders"].get<int64_t>() >= 1);
                XX_TEST_EXPECT_EQ(
                    j["listCapabilitiesKind"].get<std::string>(),
                    std::string{"object"}
                );
                XX_TEST_EXPECT_TRUE(j["unprovided"].get<bool>());
                const auto& after = j["invokeAfterUnprovide"];
                XX_TEST_EXPECT_TRUE(after.is_object());
                XX_TEST_EXPECT_FALSE(after["ok"].get<bool>());
                // providePoint: 功能埋点实现行 (many + first + 只开 impl 阶段)
                XX_TEST_EXPECT_TRUE(j["pointProvided"].is_boolean());
                if (j["pointProvided"].get<bool>()) {
                    XX_TEST_EXPECT_TRUE(j["pointProviders"].get<int64_t>() >= 1);
                }
                // 订阅的流结束回调: 一个订阅每次发布恰好收一次 + 一次结束原因
                XX_TEST_EXPECT_EQ(j["seenAfterPublish"].get<int64_t>(), int64_t{1});
                XX_TEST_EXPECT_EQ(j["plainSeenAfterPublish"].get<int64_t>(), int64_t{1});
                XX_TEST_EXPECT_EQ(j["streamSeen"].get<int64_t>(), int64_t{1});
                XX_TEST_EXPECT_TRUE(j["streamEndReason"].is_object());

                // 执行图节点类型 (`agentxx.agent.graph`): 登记 / 同名覆盖 / 注销
                XX_TEST_EXPECT_FALSE(j.contains("registerNodeTypeError"));
                XX_TEST_EXPECT_TRUE(j["registerNodeType"].is_boolean());
                XX_TEST_EXPECT_TRUE(j["registerNodeType"].get<bool>());
                XX_TEST_EXPECT_TRUE(j["registerNodeTypeAgain"].get<bool>());
                XX_TEST_EXPECT_TRUE(j["unregisterNodeType"].get<bool>());
                XX_TEST_EXPECT_TRUE(j["unregisterNodeTypeAgain"].get<bool>());

                // JSON 辅助 (`agentxx.json`): 转义结果是带引号的 JSON 字符串字面量
                // (与 C++ kit 的 jsonEscape 一致), 取字段给顶层字符串
                XX_TEST_EXPECT_EQ(
                    j["jsonEscape"].get<std::string>(),
                    std::string{"\"a\\\"b\\\\c\""}
                );
                XX_TEST_EXPECT_EQ(j["jsonGetString"].get<std::string>(), std::string{"v"});
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16b2. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16b2. threw an unknown exception" << std::endl;
        }

        // ---- 16b3. JS 路径权限询问 (askPaths → permission.ask_paths) ----
        // 与 C++ kit 的 askPathPermissions 同语义: 未获批准的路径合并成一次询问,
        // 应答覆盖整批; 已命中规则的路径直接给结论, 不弹卡片
        try {
            auto askTool = ctx->toolRegistry->find("js_ask_paths_probe");
            XX_TEST_EXPECT_TRUE(askTool != nullptr);
            if (askTool) {
                struct JsAskIo : public agentxx::agent::SessionIO {
                    bool        allow          = true;
                    int         interruptCalls = 0;
                    std::string lastArgJson;
                    std::string lastValue;
                    bool publish(agentxx::agent::WireMessage) override {
                        return true;
                    }
                    asio::awaitable<utilxx_base::Json> requestInterrupt(
                        std::string_view /*sessionId*/,
                        std::string_view interruptNode,
                        std::string_view interruptValue,
                        std::string_view interruptArgJson
                    ) override {
                        ++interruptCalls;
                        lastValue   = std::string{interruptValue};
                        lastArgJson = std::string{interruptArgJson};
                        if (interruptNode == "permission") {
                            co_return agentxx::middleware::makeInterruptResult(
                                utilxx_base::Json{
                                    {"decision", allow ? "true" : "false"},
                                    {"remember", false                    },
                                    {"allowAll", false                    },
                                }
                            );
                        }
                        co_return agentxx::middleware::makeInterruptResult(
                            utilxx_base::Json{{"allow", "true"}}
                        );
                    }
                };

                using Mw        = agentxx::middleware::PermissionMiddlewareHandle;
                auto permission = std::make_shared<Mw>(ctx);
                ctx->middlewareHandleContext->handles.push_back(permission);
                permission->group().noRuleOperator
                    = agentxx::middleware::PermissionOperator::INTERRUPT;
                auto sessionBus = std::make_shared<agentxx::events::EventBus>(
                    co_await asio::this_coro::executor
                );
                auto io = std::make_shared<JsAskIo>();
                io->registerSessionBus(sessionBus);
                auto askSession = ctx->getSession("js_ask_paths_e2e");
                askSession->bus = sessionBus;

                auto callJs = [&](const std::vector<std::string>& paths)
                    -> asio::awaitable<utilxx_base::Json> {
                    utilxx_base::Json arr = utilxx_base::Json::array();
                    for (const auto& p : paths) {
                        arr.push_back(p);
                    }
                    auto res = co_await askTool->execute_async(utilxx_base::Json{
                        {"paths",         std::move(arr)   },
                        {"scope",         "write"          },
                        {"sessionId",     "js_ask_paths_e2e"},
                        {"toolName",      "js_ask_paths_probe"},
                        {"argumentsJson", R"({"probe":"js"})"},
                    });
                    XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                    co_return utilxx_base::Json::parse(res.text);
                };

                // 1. 允许: 两条未获批准路径合并成一次询问, 应答覆盖整批
                auto j1 = co_await callJs({"/data/js_ask/a.txt", "/data/js_ask/b.txt"});
                XX_TEST_EXPECT_EQ(io->interruptCalls, 1);
                XX_TEST_EXPECT_FALSE(j1["isNull"].get<bool>());
                XX_TEST_EXPECT_EQ(j1["decisions"].size(), size_t{2});
                if (j1["decisions"].size() == 2) {
                    XX_TEST_EXPECT_EQ(
                        j1["decisions"][0].get<std::string>(),
                        std::string{"allow"}
                    );
                    XX_TEST_EXPECT_EQ(
                        j1["decisions"][1].get<std::string>(),
                        std::string{"allow"}
                    );
                }
                // 询问参数: 分类按作用域生成, 工具名进卡片头行, 参数 JSON 随询问下发
                {
                    XX_TEST_EXPECT_EQ(io->lastValue, std::string{R"({"probe":"js"})"});
                    auto argOpt = agentxx::middleware::InterruptHandleArg::fromJson(
                        utilxx_base::Json::parse(io->lastArgJson)
                    );
                    XX_TEST_EXPECT_TRUE(argOpt.has_value());
                    if (argOpt.has_value()) {
                        XX_TEST_EXPECT_EQ(
                            argOpt->arg.value("category", std::string{}),
                            std::string{"filesystem_write"}
                        );
                        auto targets = utilxx_base::jsonGetStringArray(
                            argOpt->arg,
                            "targets"
                        );
                        XX_TEST_EXPECT_EQ(targets.size(), size_t{2});
                        bool toolInHeader = false;
                        for (const auto& seg : argOpt->ui.header.segments) {
                            if (seg.text == "js_ask_paths_probe") {
                                toolInHeader = true;
                            }
                        }
                        XX_TEST_EXPECT_TRUE(toolInHeader);
                    }
                }
                // 2. 拒绝: 整批记 deny, 仍然只问一次
                io->allow = false;
                auto j2   = co_await callJs({"/data/js_ask/c.txt", "/data/js_ask/d.txt"});
                XX_TEST_EXPECT_EQ(io->interruptCalls, 2);
                XX_TEST_EXPECT_FALSE(j2["isNull"].get<bool>());
                XX_TEST_EXPECT_EQ(j2["decisions"].size(), size_t{2});
                if (j2["decisions"].size() == 2) {
                    XX_TEST_EXPECT_EQ(
                        j2["decisions"][0].get<std::string>(),
                        std::string{"deny"}
                    );
                    XX_TEST_EXPECT_EQ(
                        j2["decisions"][1].get<std::string>(),
                        std::string{"deny"}
                    );
                }
                // 3. 已命中规则的路径直接给结论, 不弹卡片
                permission->setFilesystemPermission(
                    "/data/js_ask/ok.txt",
                    agentxx::middleware::PermissionOperator::ALLOW,
                    Mw::FilesystemPermissionWRITE
                );
                permission->setFilesystemPermission(
                    "/data/js_ask/no.txt",
                    agentxx::middleware::PermissionOperator::DENY,
                    Mw::FilesystemPermissionWRITE
                );
                auto j3 = co_await callJs({"/data/js_ask/ok.txt", "/data/js_ask/no.txt"});
                XX_TEST_EXPECT_EQ(io->interruptCalls, 2);
                XX_TEST_EXPECT_EQ(j3["decisions"].size(), size_t{2});
                if (j3["decisions"].size() == 2) {
                    XX_TEST_EXPECT_EQ(
                        j3["decisions"][0].get<std::string>(),
                        std::string{"allow"}
                    );
                    XX_TEST_EXPECT_EQ(
                        j3["decisions"][1].get<std::string>(),
                        std::string{"deny"}
                    );
                }
                // 4. 主程序未加载权限中间件: 询问不可用, 桥给 null (调用方跳过检查)
                ctx->middlewareHandleContext->handles.pop_back();
                auto j4 = co_await callJs({"/data/js_ask/e.txt"});
                XX_TEST_EXPECT_TRUE(j4["isNull"].get<bool>());
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16b3. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16b3. threw an unknown exception" << std::endl;
        }

        // ---- 16c. JS 网络 (agentxx.net): 连不上按业务失败返回, Promise 不 reject ----
        try {
            auto tool = ctx->toolRegistry->find("js_net_fetch");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                const auto result = co_await tool->execute_async(utilxx_base::Json{
                    {"url", "http://127.0.0.1:1/"}
                });
                // 工具本身必须成功: 网络失败体现在返回值的 ok 上
                XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Ok);
                auto j = utilxx_base::Json::parse(result.text);
                XX_TEST_EXPECT_TRUE(j["resultIsObject"].get<bool>());
                XX_TEST_EXPECT_FALSE(j["ok"].get<bool>());
                XX_TEST_EXPECT_TRUE(j["error"].is_string());
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16c. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16c. threw an unknown exception" << std::endl;
        }

        // ---- 16d. 脚本自定义执行图节点: 建最小图并真实执行 ----
        // 节点类型由脚本在初始化阶段登记 (`js_echo_node`); 这里让图引擎按类型名
        // 实例化并跑一次, 校验节点拿到 config/名字, 输出落到通道上
        try {
            XX_TEST_EXPECT_TRUE(ctx->graphRegistry != nullptr);
            if (ctx->graphRegistry != nullptr
                && ctx->graphRegistry->contains_type("js_echo_node")) {
                neograph::json graphJson = {
                    {"name", "js.node.test"},
                    {
                     "channels", {{"js.out", {{"reducer", "overwrite"}}}},
                     },
                    {
                     "nodes", {{"js_echo", {{"type", "js_echo_node"}, {"echo", "hello-js"}}}},
                     },
                    {
                     "edges", neograph::json::array({
                            {{"from", "__start__"}, {"to", "js_echo"}},
                            {{"from", "js_echo"}, {"to", "__end__"}},
                        }),
                     },
                };
                auto topology
                    = neograph::graph::GraphCompiler::parse(graphJson, *ctx->graphRegistry);
                auto validated = neograph::graph::GraphValidator::require_valid(
                    std::move(topology),
                    *ctx->graphRegistry
                );
                neograph::graph::EngineConfig    engineConfig;
                neograph::graph::EngineResources resources;
                resources.registry = ctx->graphRegistry;
                auto engine        = neograph::graph::GraphEngine::link(
                    std::move(validated),
                    std::move(engineConfig),
                    std::move(resources)
                );
                XX_TEST_EXPECT_TRUE(engine != nullptr);
                if (engine) {
                    neograph::graph::RunConfig runCfg;
                    runCfg.thread_id = "js-node-run";
                    auto result      = co_await engine->run_async(runCfg);
                    XX_TEST_EXPECT_FALSE(result.interrupted);
                    const auto& channels = result.output["channels"];
                    XX_TEST_EXPECT_TRUE(channels.contains("js.out"));
                    if (channels.contains("js.out")) {
                        const auto& value = channels["js.out"]["value"];
                        XX_TEST_EXPECT_EQ(value["node"].get<std::string>(), std::string{"js_echo"});
                        XX_TEST_EXPECT_EQ(
                            value["echo"].get<std::string>(),
                            std::string{"hello-js"}
                        );
                    }
                }
            }
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16d. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16d. threw an unknown exception" << std::endl;
        }

        // ---- 16e. 工具标志 / 默认超时 / 协作式取消 (与 C++ kit 同语义) ----
        try {
            // 标志: autoSummary / parallelSafe / repeatCallCheck 直接体现在工具对象上
            auto flagTool = ctx->toolRegistry->find("js_flag_probe");
            XX_TEST_EXPECT_TRUE(flagTool != nullptr);
            if (flagTool) {
                XX_TEST_EXPECT_TRUE(flagTool->autoSummaryOutput);
                XX_TEST_EXPECT_TRUE(flagTool->supportsParallel);
                XX_TEST_EXPECT_TRUE(flagTool->repeatCallCheck);
                // 两个启动方式位都未置位 = both
                XX_TEST_EXPECT_TRUE(flagTool->launchMode == agentxx::tools::LaunchMode::Both);
                XX_TEST_EXPECT_EQ(
                    flagTool->extra.at("launchMode"),
                    std::string{"both"}
                );
            }
            // 启动方式位: synchronousOnly / asynchronousOnly 转成 XXToolBase 的启动方式
            auto syncOnlyTool = ctx->toolRegistry->find("js_sync_only_probe");
            XX_TEST_EXPECT_TRUE(syncOnlyTool != nullptr);
            if (syncOnlyTool) {
                XX_TEST_EXPECT_TRUE(
                    syncOnlyTool->launchMode == agentxx::tools::LaunchMode::SynchronousOnly
                );
            }
            auto asyncOnlyTool = ctx->toolRegistry->find("js_async_only_probe");
            XX_TEST_EXPECT_TRUE(asyncOnlyTool != nullptr);
            if (asyncOnlyTool) {
                XX_TEST_EXPECT_TRUE(
                    asyncOnlyTool->launchMode == agentxx::tools::LaunchMode::AsynchronousOnly
                );
            }
            // 默认超时 (timeoutMs: 120): 工具跑 1s, 主程序按超时失败收尾
            auto cancelTool = ctx->toolRegistry->find("js_cancel_probe");
            XX_TEST_EXPECT_TRUE(cancelTool != nullptr);
            if (cancelTool) {
                const auto result = co_await cancelTool->execute_async(utilxx_base::Json::object());
                XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(result.text.find("timed out") != std::string::npos);
            }
            // 取消标记被脚本看到: js_cancel_probe 在下一轮循环里读到 ctx.isCanceled()
            bool cancelObserved = false;
            auto reportTool     = ctx->toolRegistry->find("js_cancel_report");
            XX_TEST_EXPECT_TRUE(reportTool != nullptr);
            if (reportTool) {
                for (int i = 0; i < 150 && !cancelObserved; ++i) {
                    co_await sleepMs(20);
                    const auto report
                        = co_await reportTool->execute_async(utilxx_base::Json::object());
                    auto rj        = utilxx_base::Json::parse(report.text);
                    cancelObserved = rj.value<int64_t>("canceledAt", -1) >= 0;
                }
            }
            XX_TEST_EXPECT_TRUE(cancelObserved);
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16e. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 16e. threw an unknown exception" << std::endl;
        }

        // ---- JS 脚本顶层异常的事务化回滚 ----
        // 脚本先注册工具/事件/定时器再抛异常: load 必须失败, 且主程序注册表里
        // 不留下任何该脚本的注册
        try {
            namespace fs = std::filesystem;
            std::error_code ec;
            const auto      uniqueId = std::chrono::steady_clock::now().time_since_epoch().count();
            auto            scriptPath
                = fs::temp_directory_path(ec) / fmt::format("agentxx_js_rollback_{}.js", uniqueId);
            {
                std::ofstream f(scriptPath, std::ios::binary);
                f << R"JS(
await agentxx.registerTool({
  name: "rollback_probe_tool",
  description: "registered before the top-level failure",
  execute: () => "should never run",
});
await agentxx.subscribe("plugin.rollback_probe.topic", () => {});
setTimeout(() => agentxx.log(2, "rollback probe timer"), 60000);
throw new Error("top-level rollback probe");
)JS";
            }
            std::string args = fmt::format(
                R"({{"name":"rollback_probe","path":{}}})",
                utilxx_base::Json(std::string(scriptPath.string())).dump()
            );

            struct LoadState {
                int         status = -1;
                bool        done   = false;
                std::string payload;
            } st;

            PluginxxString loadErr{nullptr, 0};
            auto*          jsFound = ctx->pluginManager->find("example_js").get();
            XX_TEST_EXPECT_TRUE(jsFound != nullptr);
            auto* op = ctx->pluginManager->invokeCapabilityAsync(
                jsFound,
                nullptr, ///< 主程序外部发起 (不归属于某个 agent)
                /// 能力的全名: 引擎以短名 `interpreter.js` 声明, 主程序补成 plugin.<插件 id>.<名字>
                "plugin.agentxx_javascript_engine.interpreter.js",
                args, ///< 参数里带 op: load
                0,    ///< phase = 0: 走完整链
                -1,   ///< timeoutMs < 0: 用声明里的值
                [](void* ud, int32_t status, const PluginxxStringView* payload) {
                    auto* s   = static_cast<LoadState*>(ud);
                    s->status = status;
                    s->done   = true;
                    if (payload && payload->data) {
                        s->payload.assign(payload->data, static_cast<size_t>(payload->size));
                    }
                },
                &st,
                &loadErr
            );
            XX_TEST_EXPECT_TRUE(op != nullptr);
            if (loadErr.data) {
                agentxx::plugin::PluginString::free(jsFound->hostView(), &loadErr);
            }
            for (int i = 0; i < 500 && !st.done; ++i) {
                co_await sleepMs(2);
            }
            XX_TEST_EXPECT_TRUE(st.done);
            XX_TEST_EXPECT_TRUE(st.status != PLUGINXX_OPERATOR_OK);
            // 注册事务回滚: 失败脚本注册的工具必须已从主程序注册表撤销
            XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("rollback_probe_tool"));
            // 引擎与既有脚本不受影响
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_hello"));
            auto hello = ctx->toolRegistry->find("js_hello");
            if (hello) {
                auto out = (co_await hello->execute_async(utilxx_base::Json{
                                {"name", "after-rollback"}
                })).text;
                XX_TEST_EXPECT_TRUE(out.find("after-rollback") != std::string::npos);
            }
            fs::remove(scriptPath, ec);
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section JS threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section JS threw an unknown exception" << std::endl;
        }

        // ---- 17. 卸载 JS 插件: 工具移除 + 引擎侧清理 ----
        try {
            auto ok = co_await ctx->pluginManager->unloadAsync("example_js");
            XX_TEST_EXPECT_TRUE(ok);
            XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("js_hello"));
            XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == nullptr);
            // 主程序 example_echo 不受影响
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("example_echo"));
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 17. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 17. threw an unknown exception" << std::endl;
        }

        // ---- 18. 卸载主程序示例插件 ----
        try {
            co_await ctx->pluginManager->unloadAsync("example_plugin");
            XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("example_echo"));
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 18. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 18. threw an unknown exception" << std::endl;
        }

        // ---- 19. 卸载 JS JS 运行时插件: 能力消失 (JS 插件已在 17 卸载) ----
        try {
            auto ok = co_await ctx->pluginManager->unloadAsync("agentxx_javascript_engine");
            XX_TEST_EXPECT_TRUE(ok);
            XX_TEST_EXPECT_FALSE(ctx->pluginManager->capabilities()->has(
                "plugin.agentxx_javascript_engine.interpreter.js"
            ));
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 19. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 19. threw an unknown exception" << std::endl;
        }

        // ---- 20. 依赖图级联卸载: 引擎卸载连带 depends 它的JS 插件 ----
        try {
            // 重新加载引擎 + JS 插件
            auto engine2 = co_await ctx->pluginManager->loadPluginAsync(jsLib);
            XX_TEST_EXPECT_TRUE(engine2 != nullptr);
            auto js2 = co_await ctx->pluginManager->loadPluginAsync(jsDir);
            XX_TEST_EXPECT_TRUE(js2 != nullptr);
            if (!js2) {
                XX_TEST_EXPECT_TRUE(false);
                co_return TestResult{g_plugin_passed, g_plugin_failed};
            }
            for (int i = 0; i < 20 && !ctx->toolRegistry->contains("js_hello"); ++i) {
                co_await sleepMs(50);
            }
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_hello"));
            // 卸载引擎 → 级联卸载 example_js (依赖图: example_js depends 引擎)
            auto ok = co_await ctx->pluginManager->unloadAsync("agentxx_javascript_engine");
            XX_TEST_EXPECT_TRUE(ok);
            XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == nullptr);
            XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("js_hello"));
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 20. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 20. threw an unknown exception" << std::endl;
        }

        // ---- 21. 依赖检查: 必选依赖缺失 → 加载失败 ----
        try {
            // 引擎未加载, example_js depends agentxx_javascript_engine → 加载失败
            auto js3 = co_await ctx->pluginManager->loadPluginAsync(jsDir);
            XX_TEST_EXPECT_TRUE(js3 == nullptr);
            XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == nullptr);
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 21. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 21. threw an unknown exception" << std::endl;
        }

        // ---- 22. 插件互查 API (vtable list_plugins/get_plugin) ----
        try {
            // 重新加载引擎 (供JS 插件验证互查)
            auto engine3 = co_await ctx->pluginManager->loadPluginAsync(jsLib);
            XX_TEST_EXPECT_TRUE(engine3 != nullptr);
            auto js4 = co_await ctx->pluginManager->loadPluginAsync(jsDir);
            XX_TEST_EXPECT_TRUE(js4 != nullptr);
            for (int i = 0; i < 20 && js4 && !ctx->toolRegistry->contains("js_hello"); ++i) {
                co_await sleepMs(50);
            }
            if (js4) {
                // 脚本内互查已由 plugin.js 顶层执行 (日志); 此处验证主程序侧 JSON
                auto engineJson = ctx->pluginManager->getPluginJson("agentxx_javascript_engine");
                XX_TEST_EXPECT_FALSE(engineJson.empty());
                if (!engineJson.empty()) {
                    auto j = utilxx_base::Json::parse(engineJson);
                    XX_TEST_EXPECT_EQ(j["name"].get<std::string>(), "agentxx_javascript_engine");
                    bool hasInterp = false;
                    for (const auto& c : j["capabilities"]) {
                        if (c.get<std::string>()
                            == "plugin.agentxx_javascript_engine.interpreter.js") {
                            hasInterp = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(hasInterp);
                }
                auto jsJson = ctx->pluginManager->getPluginJson("example_js");
                XX_TEST_EXPECT_FALSE(jsJson.empty());
                if (!jsJson.empty()) {
                    auto j = utilxx_base::Json::parse(jsJson);
                    XX_TEST_EXPECT_EQ(
                        j["depends"][0].get<std::string>(),
                        "agentxx_javascript_engine"
                    );
                    bool hasHello = false;
                    for (const auto& t : j["tools"]) {
                        if (t.get<std::string>() == "js_hello") {
                            hasHello = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(hasHello);
                }
                auto allJson = ctx->pluginManager->listPluginsJson();
                XX_TEST_EXPECT_FALSE(allJson.empty());
                if (!allJson.empty()) {
                    auto arr     = utilxx_base::Json::parse(allJson);
                    bool foundJs = false;
                    for (const auto& item : arr) {
                        if (item["name"].get<std::string>() == "example_js"
                            && item["depends"][0].get<std::string>()
                                   == "agentxx_javascript_engine") {
                            foundJs = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(foundJs);
                }
                // 未安装插件 → 空
                XX_TEST_EXPECT_TRUE(ctx->pluginManager->getPluginJson("not_installed").empty());
            }
            co_await ctx->pluginManager->unloadAsync("example_js");
            co_await ctx->pluginManager->unloadAsync("agentxx_javascript_engine");
        } catch (const std::exception& e) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 22. threw: " << e.what() << std::endl;
        } catch (...) {
            ++g_plugin_failed;
            TEST_FAIL << "[plugins] section 22. threw an unknown exception" << std::endl;
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 12. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 12. threw an unknown exception" << std::endl;
    }

    // ---- 23. H1 回归: 工具超时后立即卸载不得执行已卸载代码段 ----
    // - 统一异步操作模型: 超时 (asyncWithTimeout) 取消等待协程后, 主程序转入
    //   后台收割协程继续驱动直至插件真正上报终态 —— inflight 保活随之转移,
    //   unloadAsync 必须等到收割完成才 dlclose (卸载耗时 ≈ 操作剩余时间)
    try {
        auto inst23 = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(inst23 != nullptr);
        if (inst23) {
            // 注册带超时的慢工具: 超时 100ms, 阻塞操作 600ms 后才完成
            // (阻塞委托型 offload线程池: execute 经 scheduler.offload 在主程序阻塞池线程执行)
            struct SlowCtx : public agentxx::plugin::PluginBase {};

            static SlowCtx slowCtx;
            slowCtx.attachHost(inst23->hostView());
            const auto slowRef = scopeRefOf(*ctx->pluginManager);
            co_await agentxx::plugin::toolAsync(
                slowCtx,
                slowRef,
                "slow_timeout_tool",
                "slow tool for unload race test",
                "{}",
                agentxx::plugin::onWorkerAsync([](SlowCtx&, std::string_view) -> std::string {
                    std::this_thread::sleep_for(std::chrono::milliseconds(600));
                    return "{}";
                }),
                100
            );

            auto tool = ctx->toolRegistry->find("slow_timeout_tool");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                // 该协程可能比本作用域活得更久: 共享状态用 shared_ptr 持有
                auto execDone = std::make_shared<std::atomic<bool>>(false);
                auto ex       = co_await asio::this_coro::executor;
                asio::co_spawn(
                    ex,
                    keepAliveRun([execDone, tool]() -> asio::awaitable<void> {
                        auto out = (co_await tool->execute_async(utilxx_base::Json{})).text;
                        (void)out; // 超时返回 "[Plugin tool timeout]"
                        execDone->store(true);
                        co_return;
                    }),
                    asio::detached
                );
                // 等待回调已开始 (inflight>0 说明线程池已进入 C 回调):
                // - Windows 线程池调度延迟不定, 直接 sleep 后卸载可能遇到
                //   inflight==0 (回调未开始), 卸载立即完成, 时序断言失真
                // - 注意不能以 execDone 作为轮询出口: 它由超时返回 (100ms)
                //   置位, 早于回调真正开始; 仅 inflight>0 能确认回调在跑
                for (int i = 0;
                     i < 200 && (inst23->lifetime ? inst23->lifetime->leaseCount() : 0) == 0;
                     ++i) {
                    co_await sleepMs(10);
                }
                // 等待超时返回 (100ms) + 回调仍在线程池执行 (600ms 未完成)
                co_await sleepMs(250);
                // 立即卸载: 必须等 inflight 归零 (回调完成) 才 dlclose
                auto t0        = std::chrono::steady_clock::now();
                auto ok        = co_await ctx->pluginManager->unloadAsync("example_plugin");
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - t0
                )
                                     .count();
                XX_TEST_EXPECT_TRUE(ok);
                // 卸载应等待回调完成 (600-250 ≈ 350ms; 放宽到 >= 250ms),
                // 且回调必须完整执行完 (execDone)
                // - execDone 由 detached 协程在 execute_async 返回后置位, 其
                //   恢复依赖 io 线程调度 (Windows 上可能与卸载完成时刻竞态),
                //   断言前限时等待其恢复, 消除调度时序抖动
                for (int i = 0; i < 100 && !execDone->load(); ++i) {
                    co_await sleepMs(10);
                }
                XX_TEST_EXPECT_TRUE(elapsedMs >= 250);
                XX_TEST_EXPECT_TRUE(execDone->load());
            }
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 23. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 23. threw an unknown exception" << std::endl;
    }

    // ---- 24. 回归: 轮次中禁用 → 功能埋点派发器常驻, 不随插件走 ----
    // 派发器挂在挂载上, 挂上后不再摘下: 禁用/启用只撤掉或重新建立插件自己的
    // 广播订阅, 派发器没有"待移除"状态, 所以轮次执行中禁用也不需要延后到轮末。
    try {
        auto inst24 = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(inst24 != nullptr);
        if (inst24) {
            // 链上是否有一份派发器 (wantDisabled 指定期望的停用状态)
            const auto hasDispatch = [&](bool wantDisabled) {
                const auto& handles = ctx->middlewareHandleContext->handles;
                return std::any_of(handles.begin(), handles.end(), [&](const auto& h) {
                    return h->name == "plugin_points" && h->disabled == wantDisabled;
                });
            };
            XX_TEST_EXPECT_TRUE(hasDispatch(false));
            ctx->pluginManager->onTurnBegin(); // 轮次执行中
            co_await ctx->pluginManager->disable("example_plugin");
            XX_TEST_EXPECT_FALSE(inst24->enabled);
            // 派发器仍在链上, 且没有被停用
            XX_TEST_EXPECT_TRUE(hasDispatch(false));
            ctx->pluginManager->flushPendingCleanup(); // 轮末清理
            ctx->pluginManager->onTurnEnd();
            XX_TEST_EXPECT_TRUE(hasDispatch(false));
            // 启用: start 事务重新订阅, 派发器依旧只有一份
            co_await ctx->pluginManager->enable("example_plugin");
            XX_TEST_EXPECT_TRUE(inst24->enabled);
            const auto& handles = ctx->middlewareHandleContext->handles;
            XX_TEST_EXPECT_EQ(
                std::count_if(
                    handles.begin(),
                    handles.end(),
                    [](const auto& h) {
                        return h->name == "plugin_points";
                    }
                ),
                std::ptrdiff_t{1}
            );
            XX_TEST_EXPECT_TRUE(hasDispatch(false));
            // 点清单与插件是否启用无关: 永远是 7 个通知型功能埋点
            const auto pointsJson = utilxx_base::Json::parse(ctx->pluginMount->hooksJson());
            XX_TEST_EXPECT_EQ(pointsJson.value<int>("count", 0), 7);
            co_await ctx->pluginManager->unloadAsync("example_plugin");
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 24. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 24. threw an unknown exception" << std::endl;
    }

    // ---- 25. 回归: 用户手动禁用的插件不被 enable 级联恢复 ----
    try {
        auto engine25 = co_await ctx->pluginManager->loadPluginAsync(jsLib);
        XX_TEST_EXPECT_TRUE(engine25 != nullptr);
        auto js25 = co_await ctx->pluginManager->loadPluginAsync(jsDir);
        XX_TEST_EXPECT_TRUE(js25 != nullptr);
        for (int i = 0; i < 20 && js25 && !ctx->toolRegistry->contains("js_hello"); ++i) {
            co_await sleepMs(50);
        }
        if (engine25 && js25) {
            co_await ctx->pluginManager->disable("example_js"); // 用户手动禁用
            XX_TEST_EXPECT_FALSE(ctx->pluginManager->find("example_js")->enabled);
            // 启用引擎 → 不应级联恢复被用户手动禁用的JS 插件
            co_await ctx->pluginManager->enable("agentxx_javascript_engine");
            XX_TEST_EXPECT_FALSE(ctx->pluginManager->find("example_js")->enabled);
            // 用户显式启用 → 恢复
            co_await ctx->pluginManager->enable("example_js");
            XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js")->enabled);
            co_await ctx->pluginManager->unloadAsync("example_js");
            co_await ctx->pluginManager->unloadAsync("agentxx_javascript_engine");
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 25. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 25. threw an unknown exception" << std::endl;
    }

    // ---- 25b. JS 引擎/JS 插件 disable→enable 往返: 引擎线程与脚本按事务重建 ----
    // 引擎线程、JSRuntime 与脚本上下文都属于 start 事务 —— disable 停
    // 线程 (stop), enable 重建线程并重放脚本 (start)。断言能力/工具的可观察状态
    // 往返一致, 且 stop/destroy 顺序不会把实例提前销毁。
    try {
        auto engine25b = co_await ctx->pluginManager->loadPluginAsync(jsLib);
        XX_TEST_EXPECT_TRUE(engine25b != nullptr);
        auto js25b = co_await ctx->pluginManager->loadPluginAsync(jsDir);
        XX_TEST_EXPECT_TRUE(js25b != nullptr);
        for (int i = 0; i < 40 && !ctx->toolRegistry->contains("js_hello"); ++i) {
            co_await sleepMs(25);
        }
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_hello"));
        XX_TEST_EXPECT_TRUE(
            ctx->pluginManager->hasCapability("plugin.agentxx_javascript_engine.interpreter.js")
            == 1
        );

        // 禁用引擎 → 级联禁用JS 插件 → 两者 stop (引擎退出 JS 线程并释放 runtime)
        co_await ctx->pluginManager->disable("agentxx_javascript_engine");
        XX_TEST_EXPECT_FALSE(ctx->pluginManager->find("example_js")->enabled);
        for (int i = 0; i < 300 && !engine25b->lifecycleStopped; ++i) {
            co_await sleepMs(10);
        }
        XX_TEST_EXPECT_TRUE(engine25b->lifecycleStopped);
        // 脚本插件没有生命周期入口 (它没有动态库): 停用由运行器的卸载接手,
        // 可观察结果是脚本注册消失、kindLoaded 复位
        XX_TEST_EXPECT_FALSE(js25b->kindLoaded);
        XX_TEST_EXPECT_TRUE(
            engine25b->lifetime->state() == pluginxx::PluginInstanceState::Disabled
        );
        // 停用期间: 能力与脚本工具都不可见, 但实例/上下文保留 (未 destroy)
        XX_TEST_EXPECT_FALSE(ctx->pluginManager->capabilities()->has(
            "plugin.agentxx_javascript_engine.interpreter.js"
        ));
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("js_hello"));
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_javascript_engine") == engine25b);
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == js25b);

        // 重新启用引擎 → 级联恢复JS 插件: 引擎重建线程, 脚本重新 load
        co_await ctx->pluginManager->enable("agentxx_javascript_engine");
        for (int i = 0; i < 400 && !ctx->toolRegistry->contains("js_hello"); ++i) {
            co_await sleepMs(10);
        }
        XX_TEST_EXPECT_TRUE(
            ctx->pluginManager->hasCapability("plugin.agentxx_javascript_engine.interpreter.js")
            == 1
        );
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_hello"));
        auto hello25b = ctx->toolRegistry->find("js_hello");
        XX_TEST_EXPECT_TRUE(hello25b != nullptr);
        if (hello25b) {
            auto out = (co_await hello25b->execute_async(utilxx_base::Json{
                            {"name", "reenabled"}
            })).text;
            XX_TEST_EXPECT_TRUE(out.find("reenabled") != std::string::npos);
        }

        // disable/enable 紧邻 (stop 事务仍在飞行中): start 事务必须先补齐 stop
        // 再重建, 能力名不得冲突、脚本工具不得重复或丢失。
        co_await ctx->pluginManager->disable("agentxx_javascript_engine");
        co_await ctx->pluginManager->enable("agentxx_javascript_engine");
        for (int i = 0; i < 600 && !ctx->toolRegistry->contains("js_hello"); ++i) {
            co_await sleepMs(10);
        }
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_hello"));
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js")->enabled);
        XX_TEST_EXPECT_TRUE(
            ctx->pluginManager->hasCapability("plugin.agentxx_javascript_engine.interpreter.js")
            == 1
        );
        auto hello25b2 = ctx->toolRegistry->find("js_hello");
        XX_TEST_EXPECT_TRUE(hello25b2 != nullptr);
        if (hello25b2) {
            auto out = (co_await hello25b2->execute_async(utilxx_base::Json{
                            {"name", "storm"}
            })).text;
            XX_TEST_EXPECT_TRUE(out.find("storm") != std::string::npos);
        }

        // 清理: 卸载引擎级联卸载JS 插件
        XX_TEST_EXPECT_TRUE(co_await ctx->pluginManager->unloadAsync(
            "agentxx_javascript_engine",
            std::chrono::seconds{30}
        ));
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_javascript_engine") == nullptr);
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == nullptr);
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("js_hello"));
        XX_TEST_EXPECT_FALSE(ctx->pluginManager->capabilities()->has(
            "plugin.agentxx_javascript_engine.interpreter.js"
        ));
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 25b. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 25b. threw an unknown exception" << std::endl;
    }

    // ---- 26. H2 回归: shutdownAsync (含 JS 引擎) 先子后父, stop/destroy 后 dlclose ----
    // - JS 运行时插件 stop 停 JS 线程; JS 插件先卸载 (通知引擎释放 JSContext) →
    //   引擎停线程时 JS 线程空闲 → 无挂死/无执行已卸载代码段
    // - 同步 shutdownAll 不能等待 stop 事务: 导出 start/stop 的插件必须保留
    //   实例/上下文 (CloseFailed), 由 shutdownAsync 收尾 (plugin.md 第 7.3 节)
    try {
        auto engine26 = co_await ctx->pluginManager->loadPluginAsync(jsLib);
        XX_TEST_EXPECT_TRUE(engine26 != nullptr);
        auto js26 = co_await ctx->pluginManager->loadPluginAsync(jsDir);
        XX_TEST_EXPECT_TRUE(js26 != nullptr);
        for (int i = 0; i < 10 && js26 && !ctx->toolRegistry->contains("js_hello"); ++i) {
            co_await sleepMs(50);
        }
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_hello"));

        // 同步关闭路径: 有生命周期入口的插件必须保留实例/上下文 (CloseFailed),
        // 由 shutdownAsync 收尾; 脚本插件没有上下文与 DSO, 同步路径能直接收完
        ctx->pluginManager->shutdownAll();
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == nullptr);
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_javascript_engine") != nullptr);
        XX_TEST_EXPECT_TRUE(
            engine26->lifetime->state() == pluginxx::PluginInstanceState::CloseFailed
        );
        // 对外注册已移除 (工具/能力不可见), 但插件上下文与 DSO 仍保留
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("js_hello"));
        XX_TEST_EXPECT_FALSE(ctx->pluginManager->capabilities()->has(
            "plugin.agentxx_javascript_engine.interpreter.js"
        ));

        // 异步关闭: 先子后父完成 stop/destroy, 实例表清空
        const bool closed26 = co_await ctx->pluginManager->shutdownAsync(std::chrono::seconds(30));
        XX_TEST_EXPECT_TRUE(closed26);
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == nullptr);
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_javascript_engine") == nullptr);
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 26. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 26. threw an unknown exception" << std::endl;
    }

    // ---- 27. loadConfiguredPlugins 拓扑排序: 配置顺序无关 (JS 插件在前也能加载) ----
    // - 库路径项按文件名推导插件名 (libagentxx_javascript_engine.so → agentxx_javascript_engine),
    //   参与依赖排序: example_js (depends agentxx_javascript_engine) 排在引擎之后
    try {
        std::vector<agentxx::agent::PluginConfig> cfgs;
        // 故意把JS 插件目录写在引擎库之前 (配置顺序与依赖顺序相反)
        agentxx::agent::PluginConfig jsCfg;
        jsCfg.path    = jsDir;
        jsCfg.enabled = true;
        cfgs.push_back(jsCfg);
        agentxx::agent::PluginConfig engCfg;
        engCfg.path    = jsLib;
        engCfg.enabled = true;
        cfgs.push_back(engCfg);
        co_await ctx->pluginManager->loadConfiguredPlugins(cfgs);
        for (int i = 0; i < 20 && !ctx->toolRegistry->contains("js_hello"); ++i) {
            co_await sleepMs(50);
        }
        // 两者都应加载成功 (拓扑排序保证引擎先加载)
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_javascript_engine") != nullptr);
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") != nullptr);
        XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("js_hello"));
        // 清理
        co_await ctx->pluginManager->unloadAsync("agentxx_javascript_engine");
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == nullptr); // 级联卸载
        // 禁用项不加载
        agentxx::agent::PluginConfig disCfg;
        disCfg.path    = jsDir;
        disCfg.enabled = false;
        co_await ctx->pluginManager->loadConfiguredPlugins({disCfg});
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_js") == nullptr);
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 27. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 27. threw an unknown exception" << std::endl;
    }

    // ---- 28. 提示词读写 (get_prompt/set_prompt): 插件写入默认条目 + 卸载回滚 ----
    // - 插件加载时经 set_prompt 写入主程序 toolPrompt (仅当无该条目);
    //   卸载时自动回滚 (恢复加载前状态, 条目删除)
    // - 用户 yaml 覆盖 (加载前已存在条目) 优先, 插件不覆盖
    try {
        auto& prompt = ctx->agentConfig->prompt;
        // 初始: 无 example_echo 条目
        XX_TEST_EXPECT_FALSE(prompt.toolPrompt.contains("example_echo"));

        // 加载插件 → 写入默认条目
        auto inst28 = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(inst28 != nullptr);
        if (inst28) {
            XX_TEST_EXPECT_TRUE(prompt.toolPrompt.contains("example_echo"));
            if (prompt.toolPrompt.contains("example_echo")) {
                XX_TEST_EXPECT_EQ(
                    prompt.toolPrompt.at("example_echo").depict,
                    "Echo the input arguments back as JSON (example plugin tool)."
                );
            }
            // get_tool_prompt 可读取该条目
            auto tpJson = ctx->pluginManager->getToolPromptJson("example_echo");
            XX_TEST_EXPECT_FALSE(tpJson.empty());
            if (!tpJson.empty()) {
                auto j = utilxx_base::Json::parse(tpJson);
                XX_TEST_EXPECT_TRUE(j["depict"].is_string());
            }
            // get_prompt 完整提示词含该条目
            auto fullJson = ctx->pluginMount->getPromptJson();
            XX_TEST_EXPECT_FALSE(fullJson.empty());
            if (!fullJson.empty()) {
                auto j = utilxx_base::Json::parse(fullJson);
                XX_TEST_EXPECT_TRUE(
                    j.contains("toolPrompt") && j["toolPrompt"].is_object()
                    && j["toolPrompt"].contains("example_echo")
                );
            }

            // system 提示词写入 + 回滚 (set_prompt 直接调用路径)
            auto originalSystem = prompt.systemPrompt;
            XX_TEST_EXPECT_EQ(
                ctx->pluginMount
                    ->setPromptJson(inst28.get(), R"({"systemPrompt":"modified by plugin"})"),
                0
            );
            XX_TEST_EXPECT_EQ(prompt.systemPrompt, "modified by plugin");

            // 卸载 → toolPrompt 条目删除 + system 提示词恢复
            auto ok = co_await ctx->pluginManager->unloadAsync("example_plugin");
            XX_TEST_EXPECT_TRUE(ok);
            XX_TEST_EXPECT_FALSE(prompt.toolPrompt.contains("example_echo"));
            XX_TEST_EXPECT_EQ(prompt.systemPrompt, originalSystem);
        }

        // 用户覆盖优先: 加载前已存在条目 (模拟 yaml 覆盖), 插件不覆盖
        prompt.toolPrompt["example_echo"].depict = "user override";
        auto inst28b = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(inst28b != nullptr);
        if (inst28b) {
            XX_TEST_EXPECT_TRUE(prompt.toolPrompt.contains("example_echo"));
            XX_TEST_EXPECT_EQ(prompt.toolPrompt.at("example_echo").depict, "user override");
            co_await ctx->pluginManager->unloadAsync("example_plugin");
            // 回滚后保留用户覆盖值 (插件未写入, 无回滚动作)
            XX_TEST_EXPECT_TRUE(prompt.toolPrompt.contains("example_echo"));
            XX_TEST_EXPECT_EQ(prompt.toolPrompt.at("example_echo").depict, "user override");
            prompt.toolPrompt.erase("example_echo"); // 清理
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 28. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 28. threw an unknown exception" << std::endl;
    }

    // ---- 29. sides 过滤 + args 随配置直接传递 ----
    // - 配置只写 client (`sides: [client]`) 的条目不在 agent 侧加载
    // - args 经 loadConfiguredPlugins 直接传入实例 (原实现事后按路径推导名
    //   回查, manifest name 与目录名不一致时静默丢失)
    try {
        std::vector<agentxx::agent::PluginConfig> cfgs;
        agentxx::agent::PluginConfig              pc;
        pc.path    = path;
        pc.enabled = true;
        pc.args    = utilxx_base::Json{
               {"custom_key", "custom_value"}
        };

        // 配置只写 client: agent 侧跳过 (配置声明的端不含 agent)
        pc.sides = agentxx::agent::PluginSides{.agent = false, .client = true};
        cfgs.push_back(pc);
        co_await ctx->pluginManager->loadConfiguredPlugins(cfgs);
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("example_plugin") == nullptr);

        // 未声明 (默认: 两端都允许): 正常加载, args 随配置传入实例
        pc.sides = agentxx::agent::PluginSides{};
        cfgs.clear();
        cfgs.push_back(pc);
        co_await ctx->pluginManager->loadConfiguredPlugins(cfgs);
        auto inst29 = ctx->pluginManager->find("example_plugin");
        XX_TEST_EXPECT_TRUE(inst29 != nullptr);
        if (inst29) {
            XX_TEST_EXPECT_EQ(inst29->args.value("custom_key", std::string{}), "custom_value");
            auto json = ctx->pluginManager->getPluginArgsJson(inst29.get());
            XX_TEST_EXPECT_FALSE(json.empty());
            if (!json.empty()) {
                auto j = utilxx_base::Json::parse(json);
                XX_TEST_EXPECT_EQ(j["custom_key"].get<std::string>(), "custom_value");
            }
            co_await ctx->pluginManager->unloadAsync("example_plugin");
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 29. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 29. threw an unknown exception" << std::endl;
    }

    // ---- 30. 回归: 禁用插件 vtable publish 被拒 ----
    try {
        auto inst30 = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(inst30 != nullptr);
        if (inst30) {
            // 启用状态: publish 正常 (`pluginxx.broadcasts` 通用表)
            const auto bc30 = agentxx::plugin::AgentInterfaces::query(inst30->hostView()).broadcasts;
            XX_TEST_EXPECT_TRUE(bc30 != nullptr && bc30->publish_broadcast != nullptr);
            // 表成员是异步约定: 测试在主程序 IO 线程上, 用提交即返回的形态 (不需要等结果)
            agentxx::plugin::declarePluginBroadcastNoWait(
                inst30->hostView(),
                bc30,
                "plugin.example_plugin.demo"
            );
            XX_TEST_EXPECT_TRUE(agentxx::plugin::publishPluginBroadcastNoWait(
                inst30->hostView(),
                bc30,
                "plugin.example_plugin.demo",
                R"({"k":"v"})"
            ));
            co_await ctx->pluginManager->disable("example_plugin");
            // 禁用状态: 接口表 publish 拒绝 (返回 false)
            XX_TEST_EXPECT_FALSE(agentxx::plugin::publishPluginBroadcastNoWait(
                inst30->hostView(),
                bc30,
                "plugin.example_plugin.demo",
                R"({"k":"v"})"
            ));
            co_await ctx->pluginManager->unloadAsync("example_plugin");
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 30. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 30. threw an unknown exception" << std::endl;
    }

    // ---- 31. 统一异步操作模型: HostOp 句柄 / poll 推进 / 会话取消传递 ----
    try {
        auto inst31 = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(inst31 != nullptr);

        // 31.1 call_tool 回调语义 (主程序在 io 线程派发 cb; 恰好一次)
        {
            PluginxxString e        = {nullptr, 0};
            int               cbStatus = -1;
            std::string       cbPayload;
            std::atomic<bool> cbDone{false};
            using StateTuple      = std::tuple<int*, std::string*, std::atomic<bool>*>;
            StateTuple state{&cbStatus, &cbPayload, &cbDone};

            auto* op = ctx->pluginMount->callToolAsync(
                inst31.get(),
                "example_echo",
                R"({"k":"v"})",
                "t31",
                [](void* ud, int32_t st, const PluginxxStringView* res, const PluginxxStringView*) {
                    auto* s          = static_cast<StateTuple*>(ud);
                    *std::get<0>(*s) = st;
                    if (res && res->data && res->size > 0) {
                        std::get<1>(*s)->assign(res->data, res->size);
                    }
                    std::get<2>(*s)->store(true);
                },
                &state,
                &e
            );
            XX_TEST_EXPECT_TRUE(op != nullptr);
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&cbDone] { return cbDone.load(); }));
            XX_TEST_EXPECT_EQ(cbStatus, PLUGINXX_OPERATOR_OK);
            XX_TEST_EXPECT_TRUE(cbPayload.find("k") != std::string::npos);
            if (e.data) {
                agentxx::plugin::PluginString::free(inst31->hostView(), &e);
            }

            // 不存在的工具: 加载失败返回 NULL 并带错误
            PluginxxString e2  = {nullptr, 0};
            auto*          op2 = ctx->pluginMount->callToolAsync(
                inst31.get(),
                "not_registered_tool",
                "{}",
                "t31",
                [](void*, int32_t, const PluginxxStringView*, const PluginxxStringView*) {},
                nullptr,
                &e2
            );
            XX_TEST_EXPECT_TRUE(op2 == nullptr);
            XX_TEST_EXPECT_TRUE(e2.data != nullptr);
            if (e2.data) {
                agentxx::plugin::PluginString::free(inst31->hostView(), &e2);
            }
        }

        // 31.2 异步工具操作: 经 notify.done 上报完成
        {
            static AgentxxPluginToolSpec asyncSpec;
            asyncSpec.name = agentxx::plugin::PluginStringView::fromCstr("async_notify_tool");
            asyncSpec.description
                = agentxx::plugin::PluginStringView::fromCstr("async tool for notify test");
            asyncSpec.parameters_json = agentxx::plugin::PluginStringView::fromCstr("{}");
            asyncSpec.execute_start   = +[](void*,
                                          const PluginxxStringView*,
                                          const PluginxxStringView*,
                                          const PluginxxStringView*,
                                          const AgentxxPluginToolNotify* notify,
                                          PluginxxString*) -> void* {
                auto resultSv = agentxx::plugin::PluginStringView::fromCstr("{}");
                auto emptySv  = agentxx::plugin::PluginStringView::from(nullptr, 0);
                notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &resultSv, &emptySv);
                return nullptr;
            };
            XX_TEST_EXPECT_EQ(ctx->pluginMount->registerTool(inst31.get(), &asyncSpec), 0);
            auto asyncTool = ctx->toolRegistry->find("async_notify_tool");
            XX_TEST_EXPECT_TRUE(asyncTool != nullptr);
            if (asyncTool) {
                auto out = (co_await asyncTool->execute_async(utilxx_base::Json{
                                {"sessionId", "t31"}
                })).text;
                XX_TEST_EXPECT_EQ(out, "{}");
            }
            ctx->pluginMount->unregisterTool(inst31.get(), "async_notify_tool");
        }

        // 31.3 会话取消传递: CancelToken 取消 → execute_cancel 被调用 →
        //      插件上报 Canceled → 工具协程收到 CanceledException
        {
            struct CancelOp {
                AgentxxPluginToolNotify notify;
            };

            static bool s_cancelCalled              = false;
            s_cancelCalled                          = false;
            static CancelOp*             s_activeOp = nullptr;
            static AgentxxPluginToolSpec cSpec;
            cSpec.name        = agentxx::plugin::PluginStringView::fromCstr("async_cancel_tool");
            cSpec.description = agentxx::plugin::PluginStringView::fromCstr(
                "cancellable async tool for cancel test"
            );
            cSpec.parameters_json = agentxx::plugin::PluginStringView::fromCstr("{}");
            cSpec.execute_start   = +[](void*,
                                      const PluginxxStringView*,
                                      const PluginxxStringView*,
                                      const PluginxxStringView*,
                                      const AgentxxPluginToolNotify* notify,
                                      PluginxxString*) -> void* {
                s_activeOp = new CancelOp{notify ? *notify : AgentxxPluginToolNotify{}};
                return s_activeOp;
            };
            cSpec.execute_cancel = +[](void*, void* op) {
                s_cancelCalled = true;
                auto* o        = static_cast<CancelOp*>(op);
                if (o && o->notify.done) {
                    auto nullSv  = agentxx::plugin::PluginStringView::from(nullptr, 0);
                    auto emptySv = agentxx::plugin::PluginStringView::from(nullptr, 0);
                    o->notify
                        .done(o->notify.host_ud, PLUGINXX_OPERATOR_CANCELED, &nullSv, &emptySv);
                }
                delete o;
                s_activeOp = nullptr;
            };
            XX_TEST_EXPECT_EQ(ctx->pluginMount->registerTool(inst31.get(), &cSpec), 0);

            // 会话加载取消令牌 (与 ToolCallNode 注入路径一致)
            auto sess = ctx->sessions->getOrCreate("t_plugin_cancel");
            XX_TEST_EXPECT_TRUE(sess != nullptr);
            sess->setCancelToken(std::make_shared<neograph::graph::CancelToken>());

            auto cancelTool = ctx->toolRegistry->find("async_cancel_tool");
            XX_TEST_EXPECT_TRUE(cancelTool != nullptr);

            // 30ms 后取消令牌 (io 线程定时器)
            auto ex = co_await asio::this_coro::executor;
            asio::co_spawn(
                ex,
                keepAliveRun([sess]() -> asio::awaitable<void> {
                    asio::steady_timer t(co_await asio::this_coro::executor);
                    t.expires_after(std::chrono::milliseconds(30));
                    co_await t.async_wait(asio::use_awaitable);
                    if (sess->getCancelToken()) {
                        sess->getCancelToken()->cancel();
                    }
                }),
                asio::detached
            );

            bool CanceledThrown = false;
            try {
                // 取消: 插件侧上报 CANCELED → 工具终态为 Canceled (不抛异常)
                const auto out = co_await cancelTool->execute_async(utilxx_base::Json{
                    {"sessionId", "t_plugin_cancel"}
                });
                CanceledThrown = out.status == agentxx::util::ToolStatus::Canceled;
            } catch (const neograph::graph::CancelledException&) {
                CanceledThrown = true;
            } catch (const std::exception& e) {
                TEST_FAIL << "unexpected exception: " << e.what() << std::endl;
            }
            XX_TEST_EXPECT_TRUE(CanceledThrown);
            XX_TEST_EXPECT_TRUE(s_cancelCalled); ///< 底层 cancel 回调被调用
            ctx->pluginMount->unregisterTool(inst31.get(), "async_cancel_tool");
            ctx->sessions->remove("t_plugin_cancel");
        }

        // 31.4 异常守卫: start() 违约抛 C++ 异常 → 主程序转失败终态 (不终止进程)
        {
            static AgentxxPluginToolSpec throwSpec;
            throwSpec.name = agentxx::plugin::PluginStringView::fromCstr("throwing_start_tool");
            throwSpec.description = agentxx::plugin::PluginStringView::fromCstr(
                "tool whose start() throws (contract violation)"
            );
            throwSpec.parameters_json = agentxx::plugin::PluginStringView::fromCstr("{}");
            throwSpec.execute_start   = +[](void*,
                                          const PluginxxStringView*,
                                          const PluginxxStringView*,
                                          const PluginxxStringView*,
                                          const AgentxxPluginToolNotify*,
                                          PluginxxString*) -> void* {
                throw std::runtime_error("boom from plugin start");
            };
            XX_TEST_EXPECT_EQ(ctx->pluginMount->registerTool(inst31.get(), &throwSpec), 0);
            auto throwTool = ctx->toolRegistry->find("throwing_start_tool");
            XX_TEST_EXPECT_TRUE(throwTool != nullptr);
            if (throwTool) {
                bool failedAsExpected = false;
                try {
                    auto out = (co_await throwTool->execute_async(utilxx_base::Json{
                                    {"sessionId", "t31"}
                    })).text;
                    (void)out;
                } catch (const std::exception& e) {
                    failedAsExpected
                        = std::string(e.what()).find("boom from plugin start") != std::string::npos
                          || std::string(e.what()).find("threw") != std::string::npos;
                }
                XX_TEST_EXPECT_TRUE(failedAsExpected);
            }
            ctx->pluginMount->unregisterTool(inst31.get(), "throwing_start_tool");
        }

        // 31.5 违约检测: start() 返回 NULL 且未 done 且无 error → 主程序按协议违约合成失败
        {
            static AgentxxPluginToolSpec nullSpec;
            nullSpec.name        = agentxx::plugin::PluginStringView::fromCstr("null_start_tool");
            nullSpec.description = agentxx::plugin::PluginStringView::fromCstr(
                "tool whose start() returns NULL without done"
            );
            nullSpec.parameters_json = agentxx::plugin::PluginStringView::fromCstr("{}");
            nullSpec.execute_start   = +[](void*,
                                         const PluginxxStringView*,
                                         const PluginxxStringView*,
                                         const PluginxxStringView*,
                                         const AgentxxPluginToolNotify*,
                                         PluginxxString*) -> void* {
                return nullptr; ///< 违约: 未 call notify->done 且未设 error_out
            };
            XX_TEST_EXPECT_EQ(ctx->pluginMount->registerTool(inst31.get(), &nullSpec), 0);
            auto nullTool = ctx->toolRegistry->find("null_start_tool");
            XX_TEST_EXPECT_TRUE(nullTool != nullptr);
            if (nullTool) {
                bool failedAsExpected = false;
                try {
                    auto out = (co_await nullTool->execute_async(utilxx_base::Json{
                                    {"sessionId", "t31"}
                    })).text;
                    (void)out;
                } catch (const std::exception&) {
                    failedAsExpected = true;
                }
                XX_TEST_EXPECT_TRUE(failedAsExpected);
            }
            ctx->pluginMount->unregisterTool(inst31.get(), "null_start_tool");
        }

        // 31.5b 超时: 工具声明 `default_timeout_ms` 但业务体比它慢 → 终态为失败,
        //       正文是 `timed out after <n> seconds` (不带 `[Plugin tool timeout]` 前缀)
        {
            struct SlowCtx : public agentxx::plugin::PluginBase {};

            static SlowCtx slowCtx;
            slowCtx.attachHost(inst31->hostView());
            const auto slowRef = scopeRefOf(*ctx->pluginManager);
            co_await agentxx::plugin::toolAsync(
                slowCtx,
                slowRef,
                "timeout_tool",
                "tool slower than its own default timeout",
                "{}",
                agentxx::plugin::onWorkerAsync([](SlowCtx&, std::string_view) -> std::string {
                    // 业务体比 default_timeout_ms 慢: 主程序按超时给失败终态,
                    // 插件侧照旧跑完并上报 (随后释放该次调用的占用)
                    std::this_thread::sleep_for(std::chrono::milliseconds{250});
                    return "slow body finished";
                }),
                100 ///< default_timeout_ms
            );
            auto timeoutTool = ctx->toolRegistry->find("timeout_tool");
            XX_TEST_EXPECT_TRUE(timeoutTool != nullptr);
            if (timeoutTool) {
                const auto result = co_await timeoutTool->execute_async(utilxx_base::Json{});
                XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(result.text.find("timed out after") != std::string::npos);
            }
            // 等业务体自己跑完再注销, 以免卸载阶段还要等这一次未结算的调用
            co_await sleepMs(300);
            ctx->pluginMount->unregisterTool(inst31.get(), "timeout_tool");
        }

        // 31.6 异常守卫: tool 异常守卫保护 —— 用户 execute 抛异常时
        //      适配层转 PLUGINXX_OPERATOR_FAILED, 异常不穿越 C ABI
        {
            struct BoomCtx : public agentxx::plugin::PluginBase {};

            static BoomCtx boomCtx;
            boomCtx.attachHost(inst31->hostView());
            const auto boomRef = scopeRefOf(*ctx->pluginManager);
            co_await agentxx::plugin::toolAsync(
                boomCtx,
                boomRef,
                "boom_tool",
                "boom test",
                "{}",
                agentxx::plugin::onWorkerAsync([](BoomCtx&, std::string_view) -> std::string {
                    throw std::runtime_error("shim boom");
                })
            );
            auto tool = ctx->toolRegistry->find("boom_tool");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                // 插件工具抛异常 → 工具终态为失败, 正文是异常文本 (不再向调用方抛)
                const auto result = co_await tool->execute_async(utilxx_base::Json{});
                XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(result.text.find("shim boom") != std::string::npos);
            }
            ctx->pluginMount->unregisterTool(inst31.get(), "boom_tool");
        }

        // 31.6b 状态与文本分离: 工具返回 "看起来像错误" 的文本但状态是成功时,
        //       终态仍为成功 (判断成败只看状态, 不看文本)
        {
            struct MsgCtx : public agentxx::plugin::PluginBase {};

            static MsgCtx msgCtx;
            msgCtx.attachHost(inst31->hostView());
            const auto msgRef = scopeRefOf(*ctx->pluginManager);
            co_await agentxx::plugin::toolAsync(
                msgCtx,
                msgRef,
                "error_looking_text_tool",
                "returns text that looks like an error but reports success",
                "{}",
                agentxx::plugin::onWorkerAsync([](MsgCtx&, std::string_view) -> std::string {
                    return "[Error: this line only looks like a failure]";
                })
            );
            auto tool = ctx->toolRegistry->find("error_looking_text_tool");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                const auto result = co_await tool->execute_async(utilxx_base::Json{});
                // 状态是成功: 文本原样传递 (不会被再包一层 `[Error: ...]`)
                XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Ok);
                XX_TEST_EXPECT_EQ(
                    result.text,
                    std::string{"[Error: this line only looks like a failure]"}
                );
                XX_TEST_EXPECT_EQ(
                    agentxx::util::toolResultTextForModel(result),
                    std::string{"[Error: this line only looks like a failure]"}
                );
            }
            ctx->pluginMount->unregisterTool(inst31.get(), "error_looking_text_tool");
        }

        // 31.7 异常守卫: handler 违约抛异常 → 主程序在派发时统一保护,
        //      同一频道其他订阅者仍正常收到
        {
            std::atomic<bool> goodHandlerRan{false};
            // 频道由主程序声明 (应用频道): 这一用例只验证派发保护, 与插件归属无关
            ctx->pluginManager->ensureBroadcast("plugin.example_plugin.guard_throw");
            auto* subBad = ctx->pluginManager->subscribeBroadcast(
                inst31.get(),
                nullptr, ///< 主程序总线，进程级事件
                "plugin.example_plugin.guard_throw",
                +[](const PluginxxStringView*, void*) {
                    throw std::runtime_error("bad handler boom");
                },
                nullptr
            );
            auto* subGood = ctx->pluginManager->subscribeBroadcast(
                inst31.get(),
                nullptr, ///< 主程序总线，进程级事件
                "plugin.example_plugin.guard_throw",
                +[](const PluginxxStringView*, void* ud) {
                    static_cast<std::atomic<bool>*>(ud)->store(true, std::memory_order_release);
                },
                &goodHandlerRan
            );
            XX_TEST_EXPECT_TRUE(subBad != nullptr);
            XX_TEST_EXPECT_TRUE(subGood != nullptr);
            ctx->pluginManager->publishBroadcastValue("plugin.example_plugin.guard_throw", "{}");
            // 广播同步派发: 违约异常被逐个订阅者的保护代码忽略, 不影响其他订阅者
            // (处理器可能经插件执行线程派发, 这里等一小段再断言)
            for (int i = 0; i < 200 && !goodHandlerRan.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            XX_TEST_EXPECT_TRUE(goodHandlerRan.load(std::memory_order_acquire));
        }

        auto ok31 = co_await ctx->pluginManager->unloadAsync("example_plugin");
        XX_TEST_EXPECT_TRUE(ok31);
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 31. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 31. threw an unknown exception" << std::endl;
    }

    // ---- 32. exec_command 插件真实调用 (完成回调形驱动) ----
    try {
        namespace fs2        = std::filesystem;
        auto        basePath = findExamplePluginPath();
        std::string execDir
            = (fs2::path(basePath).parent_path() / "agentxx_execute_command").string();
        auto instExec = co_await ctx->pluginManager->loadPluginAsync(execDir);
        XX_TEST_EXPECT_TRUE(instExec != nullptr);
        if (instExec) {
#if XX_IS_WIN_D
            const char* cmdToolName = "agentxx_execute_windows_command";
#else
            const char* cmdToolName = "agentxx_execute_bash_command";
#endif
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains(cmdToolName));
            auto ex = co_await asio::this_coro::executor;

            struct AsyncRes {
                int               status = -1;
                std::string       payload;
                std::atomic<bool> done = false;
            };

            // ---- 32.1 命令真实调用 (无会话令牌): 快速完成且输出正确 ----
            try {
                auto           t0 = std::chrono::steady_clock::now();
                PluginxxString e  = {nullptr, 0};
                AsyncRes       ares;
                auto*          op = ctx->pluginMount->callToolAsync(
                    instExec.get(),
                    cmdToolName,
                    R"({"command":"echo repro_check"})",
                    "t_exec_no_token",
                    [](void*                     ud,
                       int32_t                   st,
                       const PluginxxStringView* res,
                       const PluginxxStringView*) {
                        auto* r   = static_cast<AsyncRes*>(ud);
                        r->status = st;
                        if (res && res->data && res->size > 0) {
                            r->payload.assign(res->data, res->size);
                        }
                        r->done = true;
                    },
                    &ares,
                    &e
                );
                XX_TEST_EXPECT_TRUE(op != nullptr);
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&ares] { return ares.done.load(); }));
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0
                )
                              .count();
                XX_TEST_EXPECT_EQ(ares.status, PLUGINXX_OPERATOR_OK);
                XX_TEST_EXPECT_TRUE(ares.payload.find("repro_check") != std::string::npos);
                XX_TEST_EXPECT_TRUE(ms < 10000);
                if (e.data) {
                    agentxx::plugin::PluginString::free(instExec->hostView(), &e);
                }
            } catch (const std::exception& e) {
                ++g_plugin_failed;
                TEST_FAIL << "[plugins] section 32.1 threw: " << e.what() << std::endl;
            } catch (...) {
                ++g_plugin_failed;
                TEST_FAIL << "[plugins] section 32.1 threw an unknown exception" << std::endl;
            }

            // ---- 32.2 会话取消令牌存在 (真实 agent 运行态) 同样快速 ----
            try {
                auto sess = ctx->sessions->getOrCreate("t_exec_with_token");
                sess->setCancelToken(std::make_shared<neograph::graph::CancelToken>());
                auto           t0 = std::chrono::steady_clock::now();
                PluginxxString e  = {nullptr, 0};
                AsyncRes       ares;
                auto*          op = ctx->pluginMount->callToolAsync(
                    instExec.get(),
                    cmdToolName,
                    R"({"command":"echo token_case"})",
                    "t_exec_with_token",
                    [](void*                     ud,
                       int32_t                   st,
                       const PluginxxStringView* res,
                       const PluginxxStringView*) {
                        auto* r   = static_cast<AsyncRes*>(ud);
                        r->status = st;
                        if (res && res->data && res->size > 0) {
                            r->payload.assign(res->data, res->size);
                        }
                        r->done = true;
                    },
                    &ares,
                    &e
                );
                XX_TEST_EXPECT_TRUE(op != nullptr);
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&ares] { return ares.done.load(); }));
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0
                )
                              .count();
                XX_TEST_EXPECT_EQ(ares.status, PLUGINXX_OPERATOR_OK);
                XX_TEST_EXPECT_TRUE(ares.payload.find("token_case") != std::string::npos);
                XX_TEST_EXPECT_TRUE(ms < 10000);
                if (e.data) {
                    agentxx::plugin::PluginString::free(instExec->hostView(), &e);
                }
            } catch (const std::exception& e) {
                ++g_plugin_failed;
                TEST_FAIL << "[plugins] section 32.2 threw: " << e.what() << std::endl;
            } catch (...) {
                ++g_plugin_failed;
                TEST_FAIL << "[plugins] section 32.2 threw an unknown exception" << std::endl;
            }

            // ---- 32.3 超时参数生效: sleep 超过 timeout → 返回超时结果文本 ----
            try {
                PluginxxString e = {nullptr, 0};
                AsyncRes       ares;
#if XX_IS_WIN_D
                // Windows 工具执行的是 PowerShell 命令; 用 Start-Sleep 保证真的阻塞到超时
                const char* timeoutCmd
                    = R"({"command":"Start-Sleep -Seconds 5","timeout":1})";
#else
                const char* timeoutCmd = R"({"command":"sleep 5","timeout":1})";
#endif
                auto* op = ctx->pluginMount->callToolAsync(
                    instExec.get(),
                    cmdToolName,
                    timeoutCmd,
                    "t_exec_no_token",
                    [](void*                     ud,
                       int32_t                   st,
                       const PluginxxStringView* res,
                       const PluginxxStringView*) {
                        auto* r   = static_cast<AsyncRes*>(ud);
                        r->status = st;
                        if (res && res->data && res->size > 0) {
                            r->payload.assign(res->data, res->size);
                        }
                        r->done = true;
                    },
                    &ares,
                    &e
                );
                XX_TEST_EXPECT_TRUE(op != nullptr);
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&ares] { return ares.done.load(); }));
                XX_TEST_EXPECT_EQ(ares.status, PLUGINXX_OPERATOR_FAILED);
                XX_TEST_EXPECT_TRUE(ares.payload.find("timed out") != std::string::npos);
                if (e.data) {
                    agentxx::plugin::PluginString::free(instExec->hostView(), &e);
                }
            } catch (const std::exception& e) {
                ++g_plugin_failed;
                TEST_FAIL << "[plugins] section 32.3 threw: " << e.what() << std::endl;
            } catch (...) {
                ++g_plugin_failed;
                TEST_FAIL << "[plugins] section 32.3 threw an unknown exception" << std::endl;
            }

            co_await ctx->pluginManager->unloadAsync("agentxx_execute_command");
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 32. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 32. threw an unknown exception" << std::endl;
    }

    // ---- 33. 定时器等待到点才返回 (sleep 50ms; 上界宽松, 不测精度) ----
    try {
        auto instEx = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(instEx != nullptr);
        if (instEx) {
            auto tool = ctx->toolRegistry->find("example_sleep");
            XX_TEST_EXPECT_TRUE(tool != nullptr);
            if (tool) {
                auto t0  = std::chrono::steady_clock::now();
                auto out = (co_await tool->execute_async(utilxx_base::Json{
                                {"durationMs", 50}
                })).text;
                auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0
                )
                              .count();
                // 下界证明真的等到了定时器; 上界只防明显异常 (机器忙时 50ms 的
                // 唤醒很容易被拉到几百毫秒, 这里不检查唤醒精度)
                XX_TEST_EXPECT_TRUE(ms >= 45 && ms <= 1000);
                XX_TEST_EXPECT_TRUE(out.find("50") != std::string::npos);
            }
            co_await ctx->pluginManager->unloadAsync("example_plugin");
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 33. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 33. threw an unknown exception" << std::endl;
    }

    // ---- 34. 卸载主动取消 (挂起中的 60s sleep 工具由 unload 立即取消) ----
    try {
        auto instEx = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(instEx != nullptr);
        if (instEx) {
            auto           ex = co_await asio::this_coro::executor;
            PluginxxString e  = {nullptr, 0};

            struct CancelRes {
                int               status = -1;
                std::string       payload;
                std::atomic<bool> done = false;
            } cres;

            auto* op = ctx->pluginMount->callToolAsync(
                instEx.get(),
                "example_sleep",
                R"({"durationMs":60000})",
                "t_unload_cancel",
                [](void* ud, int32_t st, const PluginxxStringView* res, const PluginxxStringView*) {
                    auto* r   = static_cast<CancelRes*>(ud);
                    r->status = st;
                    if (res && res->data && res->size > 0) {
                        r->payload.assign(res->data, res->size);
                    }
                    r->done = true;
                },
                &cres,
                &e
            );
            XX_TEST_EXPECT_TRUE(op != nullptr);

            auto t0 = std::chrono::steady_clock::now();
            bool ok = co_await ctx->pluginManager->unloadAsync("example_plugin");
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0
            )
                          .count();
            XX_TEST_EXPECT_TRUE(ok);
            XX_TEST_EXPECT_TRUE(ms < 1000); // 卸载立即返回，无需等 30s 超时
            if (e.data) {
                agentxx::plugin::PluginString::free(instEx->hostView(), &e);
            }
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 34. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 34. threw an unknown exception" << std::endl;
    }

    // ---- 35. example_graph_node 插件: 节点注册 + 执行图修改 ----
    try {
        auto graphPath = findPluginDir("example_graph_node");
        XX_TEST_EXPECT_TRUE(graphPath.find("example_graph_node") != std::string::npos);

        // 35.1 构造带 graphRegistry 的上下文 (插件注册节点类型需要)
        auto gctx                     = std::make_shared<agentxx::agent::AgentContext>();
        gctx->agentConfig             = std::make_shared<agentxx::agent::AgentConfig>();
        gctx->middlewareHandleContext = std::make_shared<agentxx::middleware::MiddlewareContext>();
        gctx->bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        gctx->toolRegistry  = std::make_shared<agentxx::plugin::ToolRegistry>();
        gctx->pluginManager = std::make_shared<agentxx::plugin::PluginManager>(gctx);
        gctx->pluginManager->setIoExecutor(co_await asio::this_coro::executor);
        // 建立挂载: 之后加载的插件挂到本 agent (运行期新加载的自动挂上)
        gctx->pluginMount   = co_await gctx->pluginManager->mountAgentAsync(gctx);
        gctx->graphRegistry = std::make_shared<neograph::graph::GraphRegistry>();
        // agentxx 图条件 (与 BaseAgent::initRegisterNodes 一致; 自建 registry 需显式注册,
        // 否则图定义引用的 xx_has_tool_calls 编译报"Unknown condition")
        agentxx::nodes::registerAgentGraphConditions(*gctx->graphRegistry);

        // 默认图 (与 BaseAgent::initGraphDefinition 同构): 名称 agentxx.default
        gctx->graphDefinitionJson = neograph::json{
            {"name", "agentxx.default"},
            {
             "channels", {
                    {"messages", {{"reducer", "append"}}},
                }, },
            {
             "nodes", {
                    {"agent_start", {{"type", "xx_MiddlewareWrapAgentStartCall"}}},
                    {"agent_end", {{"type", "xx_MiddlewareWrapAgentEndCall"}}},
                    {"tools", {{"type", "xx_Toolcall"}}},
                    {"llm", {{"type", "xx_ModelCallWrap"}}},
                }, },
            {
             "edges", neograph::json::array({
                    {{"from", "__start__"}, {"to", "agent_start"}},
                    {{"from", "agent_start"}, {"to", "llm"}},
                    {
                        {"from", "llm"},
                        {"type", "conditional"},
                        // agentxx 条件 (会话持有上下文; 内置 has_tool_calls 读图状态
                        // 的 messages 通道, 在新架构下恒为 false)
                        {"condition", "xx_has_tool_calls"},
                        {"routes", {{"true", "tools"}, {"false", "agent_end"}}},
                    },
                    {{"from", "tools"}, {"to", "llm"}},
                    {{"from", "agent_end"}, {"to", "__end__"}},
                }),
             },
        };

        auto ginst = co_await gctx->pluginManager->loadPluginAsync(graphPath);
        XX_TEST_EXPECT_TRUE(ginst != nullptr);
        if (ginst) {
            XX_TEST_EXPECT_EQ(ginst->name, "example_graph_node");
            // 节点类型已注册到 per-agent GraphRegistry
            XX_TEST_EXPECT_TRUE(gctx->graphRegistry->contains_type("example_intent_router"));
            // 执行图已被插件修改
            XX_TEST_EXPECT_TRUE(gctx->graphDefinitionJson.contains("name"));
            if (gctx->graphDefinitionJson.contains("name")) {
                XX_TEST_EXPECT_EQ(
                    gctx->graphDefinitionJson["name"].get<std::string>(),
                    "example_graph_node.intent"
                );
            }
            XX_TEST_EXPECT_TRUE(gctx->graphDefinitionJson.contains("nodes"));
            if (gctx->graphDefinitionJson.contains("nodes")) {
                XX_TEST_EXPECT_TRUE(gctx->graphDefinitionJson["nodes"].contains("intent_router"));
                XX_TEST_EXPECT_EQ(
                    gctx->graphDefinitionJson["nodes"]["intent_router"]["type"].get<std::string>(),
                    "example_intent_router"
                );
            }

            // 35.2 用修改后的图构建 engine 并执行: 走意图路由流程 (需要
            // mock provider 供 llm 节点输出意图)
            {
                // 注册 4 个基础节点类型 (与 BaseAgent::initRegisterNodes 一致)
                std::weak_ptr<agentxx::agent::AgentContext> agCtx = gctx;
                gctx->graphRegistry->register_type(
                    std::string{"xx_MiddlewareWrapAgentStartCall"},
                    [agCtx](const std::string&, const neograph::json&, const neograph::graph::NodeContext&) {
                        return std::make_unique<agentxx::nodes::AgentStartCallWrapNode>(
                            "agent_start",
                            agCtx.lock()
                        );
                    }
                );
                gctx->graphRegistry->register_type(
                    std::string{"xx_MiddlewareWrapAgentEndCall"},
                    [agCtx](const std::string&, const neograph::json&, const neograph::graph::NodeContext&) {
                        return std::make_unique<agentxx::nodes::AgentEndCallWrapNode>(
                            "agent_end",
                            agCtx.lock()
                        );
                    }
                );
                gctx->graphRegistry->register_type(
                    std::string{"xx_ModelCallWrap"},
                    [agCtx](
                        const std::string&                  name,
                        const neograph::json&               nodeConfig,
                        const neograph::graph::NodeContext& nc
                    ) {
                        // 与 BaseAgent::initRegisterNodes 一致: 节点级配置合并进
                        // NodeContext.extra_config (插件图用 xx_autoRoute=false
                        // 关闭主程序的自动路由)
                        auto merged = nc;
                        if (nodeConfig.is_object()) {
                            if (!merged.extra_config.is_object()) {
                                merged.extra_config = neograph::json::object();
                            }
                            for (const auto& [key, value] : nodeConfig.items()) {
                                if (key == "type") {
                                    continue;
                                }
                                merged.extra_config[key] = value;
                            }
                        }
                        return std::make_unique<agentxx::nodes::ModelCallWrapNode>(
                            name,
                            merged,
                            agCtx.lock()
                        );
                    }
                );
                gctx->graphRegistry->register_type(
                    std::string{"xx_Toolcall"},
                    [agCtx](
                        const std::string& name,
                        const neograph::json&,
                        const neograph::graph::NodeContext& nc
                    ) {
                        return std::make_unique<agentxx::nodes::ToolcallWrapNode>(
                            name,
                            nc,
                            agCtx.lock()
                        );
                    }
                );

                // 构造完整 AgentConfig (llm 节点需要)
                auto cfg                 = gctx->agentConfig;
                cfg->model.modelName     = "test-model";
                cfg->agentName           = "test-agent";
                cfg->prompt.systemPrompt = "You are a test agent.";

                // ModelProviderRegistry 创建 provider: 使用 mock
                // (OpenAIProvider 需网络; 用一个固定返回 provider)
                // 注意: BaseAgent 构造要求 config->model.isValid(), 测试直接
                // 构造 engine 而非 BaseAgent, 用 mock provider
                class MockProvider : public neograph::Provider {
                public:

                    std::string get_name() const override {
                        return "mock";
                    }

                    // 覆写 invoke_format_data: ModelCallWrapNode 经此调用;
                    // 默认实现会经 chunk 回调转发, stream_cb 为空时触发
                    // bad_function_call, 故直接在此返回
                    asio::awaitable<neograph::ChatCompletion> invoke_format_data(
                        const neograph::CompletionParams&  params,
                        neograph::FormatDataStreamCallback on_chunk = nullptr
                    ) override {
                        (void)on_chunk;
                        neograph::ChatCompletion completion;
                        completion.message.role = "assistant";
                        // 意图识别: 检查最后一条 user 消息是否含 "时间"
                        std::string lastUser;
                        for (auto it = params.messages.rbegin(); it != params.messages.rend();
                             ++it) {
                            if (it->role == "user") {
                                lastUser = it->content;
                                break;
                            }
                        }
                        if (lastUser.find("时间") != std::string::npos
                            || lastUser.find("现在几点") != std::string::npos) {
                            completion.message.content = "datetime";
                        } else {
                            completion.message.content = "normal";
                        }
                        co_return completion;
                    }
                };

                auto provider = std::make_shared<MockProvider>();

                neograph::graph::NodeContext nodeCtx;
                nodeCtx.provider     = provider;
                nodeCtx.instructions = cfg->prompt.systemPrompt;
                nodeCtx.extra_config = neograph::json{
                    {agentxx::nodes::ModelCallWrapNode::defUseModelRegistryKey, true},
                };

                // 编译插件修改后的图
                auto topology = neograph::graph::GraphCompiler::parse(
                    gctx->graphDefinitionJson,
                    *gctx->graphRegistry
                );
                auto validated = neograph::graph::GraphValidator::require_valid(
                    std::move(topology),
                    *gctx->graphRegistry
                );
                neograph::graph::EngineConfig engineConfig;
                engineConfig.node_context = nodeCtx;
                neograph::graph::EngineResources resources;
                resources.registry = gctx->graphRegistry;
                auto engine        = neograph::graph::GraphEngine::link(
                    std::move(validated),
                    std::move(engineConfig),
                    std::move(resources)
                );
                XX_TEST_EXPECT_TRUE(engine != nullptr);
                if (engine) {
                    // 运行一轮: "现在几点" → llm 输出意图 "datetime" (不在 intents
                    // 里) → fallback normal → 回到 llm → 无 tool_calls → end
                    // - 上下文以会话为唯一权威 (图状态不再有 messages 通道),
                    //   因此初始上下文写入会话而非 RunConfig.input
                    {
                        auto sess = gctx->getSession("graph-test-intent");
                        sess->replaceMessages({
                            neograph::ChatMessage{.role = "user", .content = "现在几点"}
                        });
                    }
                    neograph::graph::RunConfig runCfg;
                    runCfg.thread_id = "graph-test-intent";
                    /// 插件完成包必须经当前 IO executor 提交；同步 run 会创建嵌套
                    /// io_context 并阻塞当前循环，不能在主程序协程内使用。
                    auto result = co_await engine->run_async(runCfg);
                    XX_TEST_EXPECT_TRUE(false == result.interrupted);
                    // 轮次以 llm 的助手消息收尾 (图节点自己不再往会话写消息)
                    bool hasAssistant = false;
                    try {
                        auto sess = gctx->getSession("graph-test-intent");
                        for (const auto& m : sess->messages()) {
                            if (m.role == "assistant") {
                                hasAssistant = true;
                            }
                        }
                    } catch (...) {
                    }
                    XX_TEST_EXPECT_TRUE(hasAssistant);

                    // 运行 normal 意图: 应进入 agent loop (llm 输出 normal 后
                    // intent_router 路由回 llm → 无 tool_calls → end)
                    {
                        auto sess = gctx->getSession("graph-test-normal");
                        sess->replaceMessages({
                            neograph::ChatMessage{.role = "user", .content = "你好"}
                        });
                    }
                    neograph::graph::RunConfig runCfg2;
                    runCfg2.thread_id = "graph-test-normal";
                    auto result2      = co_await engine->run_async(runCfg2);
                    XX_TEST_EXPECT_TRUE(false == result2.interrupted);
                    try {
                        auto sess         = gctx->getSession("graph-test-normal");
                        bool hasUser      = false;
                        bool sawAssistant = false;
                        for (const auto& m : sess->messages()) {
                            if (m.role == "user") {
                                hasUser = true;
                            }
                            if (m.role == "assistant") {
                                sawAssistant = true;
                            }
                        }
                        // 应包含用户消息与 llm 最终回答
                        XX_TEST_EXPECT_TRUE(hasUser);
                        XX_TEST_EXPECT_TRUE(sawAssistant);
                    } catch (...) {
                        XX_TEST_EXPECT_TRUE(false);
                    }
                }
            }

            co_await gctx->pluginManager->unloadAsync("example_graph_node");
            gctx->graphRegistry.reset();
            gctx->pluginManager->shutdownAll();
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 35. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 35. threw an unknown exception" << std::endl;
    }

    // ---- 36. 插件 SDK 框架级 CancelRegistry 与防 UAF / 并发测试 ----
    try {
        // 36.1 基础功能与幂等性
        agentxx::plugin::CancelRegistry reg;
        XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));
        XX_TEST_EXPECT_FALSE(reg.isCanceled("sess_1"));

        int  cb1_count = 0, cb2_count = 0, cb3_count = 0;
        auto id1 = reg.registerCallback("sess_1", [&cb1_count]() {
            cb1_count++;
        });
        auto id2 = reg.registerCallback("sess_1", [&cb2_count]() {
            cb2_count++;
        });
        auto id3 = reg.registerCallback("sess_2", [&cb3_count]() {
            cb3_count++;
        });
        XX_TEST_EXPECT_TRUE(id1 != 0);
        XX_TEST_EXPECT_TRUE(id2 != 0);
        XX_TEST_EXPECT_TRUE(id3 != 0);
        XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(3));

        // 仅取消 sess_1
        reg.cancel("sess_1");
        XX_TEST_EXPECT_EQ(cb1_count, 1);
        XX_TEST_EXPECT_EQ(cb2_count, 1);
        XX_TEST_EXPECT_EQ(cb3_count, 0);
        XX_TEST_EXPECT_TRUE(reg.isCanceled("sess_1"));
        XX_TEST_EXPECT_FALSE(reg.isCanceled("sess_2"));
        XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(1));

        // 重复 cancel 幂等
        reg.cancel("sess_1");
        XX_TEST_EXPECT_EQ(cb1_count, 1);

        // 预取消状态下新注册: 同步触发并返回 0
        int  cb4_count = 0;
        auto id4       = reg.registerCallback("sess_1", [&cb4_count]() {
            cb4_count++;
        });
        XX_TEST_EXPECT_EQ(cb4_count, 1);
        XX_TEST_EXPECT_EQ(id4, 0ULL);

        // cancelAll: 批量清理与触发剩余回调
        reg.cancelAll();
        XX_TEST_EXPECT_EQ(cb3_count, 1);
        XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));

        // ScopedRegistration RAII 守卫移动与作用域注销
        {
            int scoped_count = 0;
            {
                auto guard = reg.bind("sess_scoped", [&scoped_count]() {
                    scoped_count++;
                });
                XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(1));
                // 测试 move 语义
                auto guard2 = std::move(guard);
                XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(1));
            }
            XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));
            reg.cancel("sess_scoped");
            XX_TEST_EXPECT_EQ(scoped_count, 0);
        }

        // clearCanceled 重置标记
        XX_TEST_EXPECT_TRUE(reg.isCanceled("sess_1"));
        reg.clearCanceled("sess_1");
        XX_TEST_EXPECT_FALSE(reg.isCanceled("sess_1"));

        // 36.2 防 UAF 排空验证 (Anti-UAF Protocol):
        // 验证 unregisterCallback 必须阻塞等待正在并发执行的回调完成，杜绝回调访问被析构对象
        {
            struct ResourceOnStack {
                std::atomic<bool> destroyed{false};
                std::atomic<bool> accessedDuringCb{false};

                ~ResourceOnStack() {
                    destroyed.store(true, std::memory_order_release);
                }
            };

            auto              res = std::make_unique<ResourceOnStack>();
            std::atomic<bool> cbStarted{false};
            std::atomic<bool> unregisterDone{false};

            auto regId = reg.registerCallback("sess_uaf", [&, r = res.get()]() {
                cbStarted.store(true, std::memory_order_release);
                // 模拟耗时外部系统调用/中断流程
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                if (!r->destroyed.load(std::memory_order_acquire)) {
                    r->accessedDuringCb.store(true, std::memory_order_release);
                }
            });

            // 线程 1 触发 cancel
            std::thread tCancel([&reg]() {
                reg.cancel("sess_uaf");
            });

            // 等待回调开始执行 (最多 10 秒, 避免回调未触发时卡死)
            const auto cbDeadline
                = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!cbStarted.load(std::memory_order_acquire)
                   && std::chrono::steady_clock::now() < cbDeadline) {
                std::this_thread::yield();
            }
            XX_TEST_EXPECT_TRUE(cbStarted.load(std::memory_order_acquire));

            // 此时回调正在执行中，本项目在主线程调用 unregisterCallback
            // 由于内部 entry->mu 保护，unregisterCallback 必须等待回调执行完毕
            reg.unregisterCallback(regId);
            unregisterDone.store(true, std::memory_order_release);

            // 销毁资源
            res.reset();

            tCancel.join();
            XX_TEST_EXPECT_TRUE(unregisterDone.load());
        }

        // 36.3 多线程高频并发压力测试 (8 线程并发注册/注销/取消)
        {
            agentxx::plugin::CancelRegistry benchReg;
            std::atomic<int>                triggered{0};
            std::atomic<bool>               stop{false};
            constexpr int                   kThreads = 8;
            std::vector<std::thread>        workers;

            for (int t = 0; t < kThreads; ++t) {
                workers.emplace_back([&benchReg, &triggered, &stop, t]() {
                    std::string key = fmt::format("sess_bench_{}", t % 4);
                    while (!stop.load(std::memory_order_relaxed)) {
                        auto id = benchReg.registerCallback(key, [&triggered]() {
                            triggered.fetch_add(1, std::memory_order_relaxed);
                        });
                        if (id != 0) {
                            std::this_thread::yield();
                            benchReg.unregisterCallback(id);
                        }
                    }
                });
            }

            for (int i = 0; i < 50; ++i) {
                benchReg.cancel("sess_bench_0");
                benchReg.clearCanceled("sess_bench_0");
                benchReg.cancel("sess_bench_1");
                benchReg.clearCanceled("sess_bench_1");
                benchReg.cancel("sess_bench_2");
                benchReg.clearCanceled("sess_bench_2");
                benchReg.cancel("sess_bench_3");
                benchReg.clearCanceled("sess_bench_3");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }

            stop.store(true, std::memory_order_relaxed);
            for (auto& w : workers) {
                w.join();
            }
            benchReg.cancelAll();
            XX_TEST_EXPECT_EQ(benchReg.activeCount(), size_t(0));
        }

        // 36.4 PluginBase 集成与 sessionCanceled 本地优先读取
        {
            struct DummyPlugin : public agentxx::plugin::PluginBase {};

            DummyPlugin plug;
            // 引用为空 = 只能读本地登记 (不问主程序); 会话取消由主程序侧轮次状态给出
            XX_TEST_EXPECT_FALSE(plug.sessionCanceled(nullptr, "test_sess"));

            // 主程序 execute_cancel 或本地登记取消
            plug.cancelRegistry.cancel("test_sess");
            // 本地直接命中, 零跨线程 host 交互
            XX_TEST_EXPECT_TRUE(plug.sessionCanceled(nullptr, "test_sess"));
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 36. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 36. threw an unknown exception" << std::endl;
    }

    // ---- 37. 插件加载失败的事务性回滚 (RAII 回滚验证) ----
    try {
        auto rollbackCtx         = std::make_shared<agentxx::agent::AgentContext>();
        rollbackCtx->agentConfig = std::make_shared<agentxx::agent::AgentConfig>();
        rollbackCtx->middlewareHandleContext
            = std::make_shared<agentxx::middleware::MiddlewareContext>();
        rollbackCtx->bus
            = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        rollbackCtx->toolRegistry  = std::make_shared<agentxx::plugin::ToolRegistry>();
        rollbackCtx->pluginManager = std::make_shared<agentxx::plugin::PluginManager>(rollbackCtx);
        rollbackCtx->pluginManager->setIoExecutor(co_await asio::this_coro::executor);
        // 建立挂载: 之后加载的插件挂到本 agent (运行期新加载的自动挂上)
        rollbackCtx->pluginMount
            = co_await rollbackCtx->pluginManager->mountAgentAsync(rollbackCtx);

        auto fakeInst = std::make_shared<agentxx::plugin::PluginInstance>("fake_rollback_plugin");
        fakeInst->manager     = rollbackCtx->pluginManager;
        fakeInst->self        = fakeInst;
        fakeInst->ownerSelf   = fakeInst;
        auto vtableSv         = agentxx::plugin::PluginStringView::fromCstr("__vtable");
        fakeInst->hostControl = agentxx::plugin::PluginHostControl::create(
            fakeInst,
            (const PluginxxHostVtable*)agentxx::plugin::xx_query_interface(nullptr, &vtableSv)
        );

        struct FakeCtx : public agentxx::plugin::PluginBase {};

        FakeCtx fctx;
        fctx.attachHost(fakeInst->hostView());
        const auto fakeRef = scopeRefOf(*rollbackCtx->pluginManager);
        co_await agentxx::plugin::toolAsync(
            fctx,
            fakeRef,
            "fake_rollback_tool",
            "desc",
            "{}",
            agentxx::plugin::onWorkerAsync([](std::string_view) {
                return "ok";
            })
        );
        XX_TEST_EXPECT_TRUE(rollbackCtx->toolRegistry->contains("fake_rollback_tool"));

        // 验证 detachAll 完全拔除工具与订阅
        rollbackCtx->pluginManager->detachAll(fakeInst.get());
        XX_TEST_EXPECT_FALSE(rollbackCtx->toolRegistry->contains("fake_rollback_tool"));
        XX_TEST_EXPECT_EQ(fakeInst->subscriptions.size(), size_t(0));
        rollbackCtx->pluginManager->shutdownAll();
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 37. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 37. threw an unknown exception" << std::endl;
    }

    // ---- 38. 并发调用 call_tool 零死锁三态机压力测试 ----
    try {
        auto instCall = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(instCall != nullptr);
        auto tool = ctx->toolRegistry->find("example_caller");
        XX_TEST_EXPECT_TRUE(tool != nullptr);
        if (tool) {
            constexpr int kTotalCalls = 1000;
            // 该协程可能比本作用域活得更久: 共享状态用 shared_ptr 持有
            auto completed = std::make_shared<std::atomic<int>>(0);
            auto ex        = co_await asio::this_coro::executor;
            for (int i = 0; i < kTotalCalls; ++i) {
                asio::co_spawn(
                    ex,
                    keepAliveRun([tool, completed, i]() -> asio::awaitable<void> {
                        auto out = (co_await tool->execute_async(utilxx_base::Json{
                                        {"sessionId", fmt::format("conc_{}", i)},
                                        {"x", i},
                        }))
                                       .text;
                        auto j = utilxx_base::Json::parse(out);
                        if (j["via_call_tool"]["echo"]["x"].get<int>() == i) {
                            completed->fetch_add(1, std::memory_order_relaxed);
                        }
                    }),
                    asio::detached
                );
            }
            for (int waitCount = 0;
                 waitCount < 500 && completed->load(std::memory_order_relaxed) < kTotalCalls;
                 ++waitCount) {
                co_await sleepMs(10);
            }
            XX_TEST_EXPECT_EQ(completed->load(), kTotalCalls);
            // 仍有未结束的并发调用时不得卸载 (卸载会与它们交错, 造成 use-after-free)
            if (completed->load() != kTotalCalls) {
                XX_TEST_EXPECT_TRUE(false);
                co_return TestResult{g_plugin_passed, g_plugin_failed};
            }
        }
        co_await ctx->pluginManager->unloadAsync("example_plugin");
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38. threw an unknown exception" << std::endl;
    }

    // ---- 38b. 协程驱动桥全流程: 真实主程序下 driver/wake 交错执行 (plugin.md 6/10) ----
    //
    // `example_bridge` 每步都经"主程序 timer 回调 -> 投递 continuation + wake -> 下一次
    // driver"推进, 因此:
    // - 插件执行期间主程序 IO 线程必须仍能推进其它任务 (hostTicks 递增 = 没有被插件独占);
    // - 结果里 driverAvailable/onHostIoThread 必须为真 (真主程序提供 coroutine_runtime);
    // - 只有真实唤醒源 (timer/callback) 才产生请求, 因此 ticks=3 时不应有自旋。
    try {
        auto instBridge = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(instBridge != nullptr);
        auto bridgeTool = ctx->toolRegistry->find("example_bridge");
        XX_TEST_EXPECT_TRUE(bridgeTool != nullptr);
        if (bridgeTool) {
            // 该协程可能比本作用域活得更久: 共享状态用 shared_ptr 持有
            auto hostTicks  = std::make_shared<std::atomic<int>>(0);
            auto pluginDone = std::make_shared<std::atomic<bool>>(false);
            auto ex         = co_await asio::this_coro::executor;
            asio::co_spawn(
                ex,
                keepAliveRun([hostTicks, pluginDone]() -> asio::awaitable<void> {
                    for (int i = 0; i < 200 && !pluginDone->load(std::memory_order_acquire); ++i) {
                        hostTicks->fetch_add(1, std::memory_order_relaxed);
                        co_await sleepMs(1);
                    }
                }),
                asio::detached
            );

            auto out = (co_await bridgeTool->execute_async(utilxx_base::Json{
                            {"sessionId", "bridge_e2e"},
                            {"ticks",     3           }
            })).text;
            pluginDone->store(true, std::memory_order_release);
            auto j = utilxx_base::Json::parse(out);
            XX_TEST_EXPECT_EQ(j["driverAvailable"].get<bool>(), true);
            XX_TEST_EXPECT_EQ(j["onHostIoThread"].get<bool>(), true);
            XX_TEST_EXPECT_EQ(j["ticks"].get<int>(), 3);
            XX_TEST_EXPECT_EQ(
                j["calls"]["echo"]["from"].get<std::string>(),
                std::string{"example_bridge"}
            );
            // 插件挂起期间主程序任务推进过 => 两者在同一 IO 序列中交错执行
            XX_TEST_EXPECT_GE(hostTicks->load(), 2);
        }
        co_await ctx->pluginManager->unloadAsync("example_plugin");
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38b. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38b. threw an unknown exception" << std::endl;
    }

    // ---- 38c. 受控轮询全流程: 插件本地 reactor 上的 asio 等待由 pump 推进 ----
    //
    // `example_polled_timer` 的等待是插件本地 reactor 上的 asio::steady_timer
    // (没有主程序可见唤醒源), 只能由声明式受控轮询推进。因此:
    // - 计时器必须真正到期 (elapsedMs ≈ ticks*intervalMs), 说明本地 reactor 被
    //   持续驱动, 而不是"挂死在那里等主程序回调";
    // - 插件执行期间主程序 IO 线程必须仍能推进其它任务 (hostTicks 递增 = 未被独占);
    // - pumpOnStart/driverAvailable/onHostIoThread 为真 (真实主程序提供 coroutine_runtime)。
    try {
        auto instPolled = co_await ctx->pluginManager->loadPluginAsync(path);
        XX_TEST_EXPECT_TRUE(instPolled != nullptr);
        auto polledTool = ctx->toolRegistry->find("example_polled_timer");
        XX_TEST_EXPECT_TRUE(polledTool != nullptr);
        if (polledTool) {
            // 该协程可能比本作用域活得更久: 共享状态用 shared_ptr 持有
            auto hostTicks  = std::make_shared<std::atomic<int>>(0);
            auto polledDone = std::make_shared<std::atomic<bool>>(false);
            auto ex         = co_await asio::this_coro::executor;
            asio::co_spawn(
                ex,
                keepAliveRun([hostTicks, polledDone]() -> asio::awaitable<void> {
                    for (int i = 0; i < 600 && !polledDone->load(std::memory_order_acquire); ++i) {
                        hostTicks->fetch_add(1, std::memory_order_relaxed);
                        co_await sleepMs(1);
                    }
                }),
                asio::detached
            );

            auto t0  = std::chrono::steady_clock::now();
            auto out = (co_await polledTool->execute_async(utilxx_base::Json{
                            {"sessionId",  "polled_e2e"},
                            {"ticks",      3           },
                            {"intervalMs", 15          },
            }))
                           .text;
            polledDone->store(true, std::memory_order_release);
            auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0
            )
                              .count();

            auto j = utilxx_base::Json::parse(out);
            XX_TEST_EXPECT_EQ(j["driverAvailable"].get<bool>(), true);
            XX_TEST_EXPECT_EQ(j["onHostIoThread"].get<bool>(), true);
            XX_TEST_EXPECT_EQ(j["pumpOnStart"].get<bool>(), true);
            XX_TEST_EXPECT_EQ(j["ticks"].get<int>(), 3);
            // asio 原生 timer 在 pump 下真正到期 (退避间隔 10ms, 因此放宽下界)
            XX_TEST_EXPECT_GE(j["elapsedMs"].get<int64_t>(), int64_t{40});
            XX_TEST_EXPECT_TRUE(wallMs < 3000);
            // 插件等待期间主程序任务持续推进 => 两者在同一 IO 序列中交错
            XX_TEST_EXPECT_GE(hostTicks->load(), 2);
        }
        XX_TEST_EXPECT_TRUE(co_await ctx->pluginManager->unloadAsync("example_plugin"));
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("example_polled_timer"));
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38c. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38c. threw an unknown exception" << std::endl;
    }

    // ---- 38d. agentxx_filesystem 全流程: read/write/edit 走受控轮询 (asio::stream_file),
    //          list 仍走 offload 阻塞池 —— 两类工具在同一实例内共存 ----
    try {
        auto fsPath = findPluginDir("agentxx_filesystem");
        auto fsInst = co_await ctx->pluginManager->loadPluginAsync(fsPath);
        XX_TEST_EXPECT_TRUE(fsInst != nullptr);
        if (fsInst) {
            namespace fsx = std::filesystem;
            std::error_code ec;
            const auto      uniqueId = std::chrono::steady_clock::now().time_since_epoch().count();
            const auto      dir
                = fsx::temp_directory_path(ec) / fmt::format("agentxx_polled_fs_{}", uniqueId);
            fsx::create_directories(dir, ec);
            const std::string file = (dir / "polled.txt").string();

            auto writeTool = ctx->toolRegistry->find("agentxx_filesystem_write");
            auto readTool  = ctx->toolRegistry->find("agentxx_filesystem_read");
            auto editTool  = ctx->toolRegistry->find("agentxx_filesystem_edit");
            auto listTool  = ctx->toolRegistry->find("agentxx_filesystem_list");
            XX_TEST_EXPECT_TRUE(writeTool != nullptr);
            XX_TEST_EXPECT_TRUE(readTool != nullptr);
            XX_TEST_EXPECT_TRUE(editTool != nullptr);
            XX_TEST_EXPECT_TRUE(listTool != nullptr);

            if (writeTool && readTool && editTool && listTool) {
                // 1. write (受控轮询 + stream_file)
                auto w = (co_await writeTool->execute_async(utilxx_base::Json{
                              {"path",      file                         },
                              {"content",   "hello polled\nsecond line\n"},
                              {"overwrite", true                         },
                }))
                             .text;
                XX_TEST_EXPECT_TRUE(w.find("success") != std::string::npos);

                // 2. read (受控轮询, 带行区间)
                auto r = (co_await readTool->execute_async(utilxx_base::Json{
                              {"path",   file},
                              {"offset", 0   },
                              {"limit",  2   },
                }))
                             .text;
                XX_TEST_EXPECT_TRUE(r.find("hello polled") != std::string::npos);

                // 3. edit (受控轮询: 异步读 + 原子写)
                auto e = (co_await editTool->execute_async(utilxx_base::Json{
                              {"path",    file         },
                              {"old_str", "second line"},
                              {"new_str", "SECOND"     },
                }))
                             .text;
                XX_TEST_EXPECT_TRUE(e.find("success") != std::string::npos);
                auto r2 = (co_await readTool->execute_async(utilxx_base::Json{
                               {"path", file}
                })).text;
                XX_TEST_EXPECT_TRUE(r2.find("SECOND") != std::string::npos);

                // 3b. edit 多段替换 (edits 数组) + 工具模式声明:
                // 注册的工具模式里 edits 必须声明为"元素是对象"的数组
                // (对象数组声明见 ToolSchemaBuilder::objectArray)
                auto editDef  = editTool->get_definition();
                auto editArgs = agentxx::util::fromNeographJson(editDef.parameters);
                XX_TEST_EXPECT_TRUE(editArgs["properties"].contains("edits"));
                XX_TEST_EXPECT_EQ(
                    editArgs["properties"]["edits"]["type"].get<std::string>(),
                    std::string{"array"}
                );
                XX_TEST_EXPECT_EQ(
                    editArgs["properties"]["edits"]["items"]["type"].get<std::string>(),
                    std::string{"object"}
                );
                // 元素模式里 old_str/new_str 都是必须给的字段
                bool requiredOk = false;
                for (const auto& one : editArgs["properties"]["edits"]["items"]["required"]) {
                    if (one.is_string() && one.get<std::string>() == "old_str") {
                        requiredOk = true;
                    }
                }
                XX_TEST_EXPECT_TRUE(requiredOk);
                XX_TEST_EXPECT_TRUE(
                    editArgs["properties"]["edits"]["items"]["properties"].contains("new_str")
                );

                auto eMul
                    = (co_await editTool->execute_async(utilxx_base::Json{
                           {"path",  file},
                           {"edits",
                            utilxx_base::Json::array(
                                {utilxx_base::Json{{"old_str", "hello"}, {"new_str", "HELLO"}},
                                 utilxx_base::Json{{"old_str", "SECOND"}, {"new_str", "second"}}}
                            )            },
                }))
                          .text;
                XX_TEST_EXPECT_EQ(eMul, std::string{"success"});
                auto r3 = (co_await readTool->execute_async(utilxx_base::Json{
                               {"path", file}
                })).text;
                XX_TEST_EXPECT_TRUE(r3.find("HELLO") != std::string::npos);
                XX_TEST_EXPECT_TRUE(r3.find("second") != std::string::npos);

                // 4. list (仍走 offload 阻塞池): 两类工具在同一实例内共存
                auto l = (co_await listTool->execute_async(utilxx_base::Json{
                              {"path", dir.string()}
                })).text;
                XX_TEST_EXPECT_TRUE(l.find("polled.txt") != std::string::npos);
            }
            fsx::remove_all(dir, ec);
            XX_TEST_EXPECT_TRUE(co_await ctx->pluginManager->unloadAsync("agentxx_filesystem"));
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38d. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38d. threw an unknown exception" << std::endl;
    }

    // ---- 38d-2. agentxx_filesystem 备用注册: 关闭文件异步 I/O 后重新加载插件,
    //          read/write/edit 应改注册同步体 (tool, offload 阻塞池) 且功能不变
    //          (对应容器/虚拟化下 io_uring 被 seccomp 拦截的部署环境) ----
    try {
        /// 作用域结束恢复自动探测 (含异常路径)
        struct ScopedDisableAsyncFileIo {
            ScopedDisableAsyncFileIo() {
                utilxx_base::setAsyncFileIoSupported(false);
            }

            ~ScopedDisableAsyncFileIo() {
                utilxx_base::resetAsyncFileIoSupported();
            }
        } scopedDisable;

        auto fsPath = findPluginDir("agentxx_filesystem");
        auto fsInst = co_await ctx->pluginManager->loadPluginAsync(fsPath);
        XX_TEST_EXPECT_TRUE(fsInst != nullptr);
        if (fsInst) {
            namespace fsx = std::filesystem;
            std::error_code ec;
            const auto      uniqueId = std::chrono::steady_clock::now().time_since_epoch().count();
            const auto      dir
                = fsx::temp_directory_path(ec) / fmt::format("agentxx_fallback_fs_{}", uniqueId);
            fsx::create_directories(dir, ec);
            const std::string file = (dir / "fallback.txt").string();

            auto writeTool = ctx->toolRegistry->find("agentxx_filesystem_write");
            auto readTool  = ctx->toolRegistry->find("agentxx_filesystem_read");
            auto editTool  = ctx->toolRegistry->find("agentxx_filesystem_edit");
            XX_TEST_EXPECT_TRUE(writeTool != nullptr);
            XX_TEST_EXPECT_TRUE(readTool != nullptr);
            XX_TEST_EXPECT_TRUE(editTool != nullptr);

            if (writeTool && readTool && editTool) {
                // write / read / edit 全程走同步备用实现 (tool)
                auto w = (co_await writeTool->execute_async(utilxx_base::Json{
                              {"path",      file                           },
                              {"content",   "hello fallback\nsecond line\n"},
                              {"overwrite", true                           },
                }))
                             .text;
                XX_TEST_EXPECT_TRUE(w.find("success") != std::string::npos);

                auto r = (co_await readTool->execute_async(utilxx_base::Json{
                              {"path",   file},
                              {"offset", 0   },
                              {"limit",  2   },
                }))
                             .text;
                XX_TEST_EXPECT_TRUE(r.find("hello fallback") != std::string::npos);

                auto e = (co_await editTool->execute_async(utilxx_base::Json{
                              {"path",    file         },
                              {"old_str", "second line"},
                              {"new_str", "SECOND"     },
                }))
                             .text;
                XX_TEST_EXPECT_TRUE(e.find("success") != std::string::npos);

                auto r2 = (co_await readTool->execute_async(utilxx_base::Json{
                               {"path", file}
                })).text;
                XX_TEST_EXPECT_TRUE(r2.find("SECOND") != std::string::npos);

                // 多段替换同样走同一实现 (edits 数组; 任一段不匹配时整次调用不写盘)
                const auto eMul = co_await editTool->execute_async(utilxx_base::Json{
                    {"path",  file},
                    {"edits",
                     utilxx_base::Json::array(
                         {utilxx_base::Json{{"old_str", "SECOND"}, {"new_str", "second"}},
                          utilxx_base::Json{{"old_str", "not_in_file"}, {"new_str", "x"}}}
                     )            },
                });
                // 失败由状态位表达; 正文是错误内容 (模型看到的 `[Error: ...]` 由执行层加)
                XX_TEST_EXPECT_TRUE(eMul.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(eMul.text.find("not_in_file") != std::string::npos);
                auto r3 = (co_await readTool->execute_async(utilxx_base::Json{
                               {"path", file}
                })).text;
                XX_TEST_EXPECT_TRUE(r3.find("SECOND") != std::string::npos);
            }
            fsx::remove_all(dir, ec);
            XX_TEST_EXPECT_TRUE(co_await ctx->pluginManager->unloadAsync("agentxx_filesystem"));
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38d-2. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38d-2. threw an unknown exception" << std::endl;
    }

    // ---- 38d-3. 单路径工具的运行时自查: read / write / move 在访问前自己向
    //             权限中间件问权限 (ask_paths); 被拒时返回权限不足,
    //             询问允许后照常执行; 卸载插件后工具一并移除 ----
    try {
        namespace fsx = std::filesystem;
        std::error_code ec;
        const auto      uniqueId = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto      root
            = fsx::temp_directory_path(ec) / fmt::format("agentxx_perm_runtime_{}", uniqueId);
        const auto askRoot
            = fsx::temp_directory_path(ec) / fmt::format("agentxx_perm_ask_{}", uniqueId);
        fsx::create_directories(root, ec);
        fsx::create_directories(askRoot, ec);
        {
            std::ofstream(root / "in.txt") << "hello_runtime\n";
        }

        // 加载权限中间件 (真实运行中由 BaseAgent::initMiddleware 加载)
        auto permission = std::make_shared<agentxx::middleware::PermissionMiddlewareHandle>(ctx);
        ctx->middlewareHandleContext->handles.push_back(permission);
        using Mw = agentxx::middleware::PermissionMiddlewareHandle;
        const auto readScope  = Mw::FilesystemPermissionREAD;
        const auto writeScope = Mw::FilesystemPermissionWRITE;
        // 无规则一律拒绝: 用来确认工具确实在运行时询问了权限
        permission->group().noRuleOperator = agentxx::middleware::PermissionOperator::DENY;

        auto fsPath = findPluginDir("agentxx_filesystem");
        auto fsInst = co_await ctx->pluginManager->loadPluginAsync(fsPath);
        XX_TEST_EXPECT_TRUE(fsInst != nullptr);
        if (fsInst) {
            auto readTool  = ctx->toolRegistry->find("agentxx_filesystem_read");
            auto writeTool = ctx->toolRegistry->find("agentxx_filesystem_write");
            auto moveTool  = ctx->toolRegistry->find("agentxx_filesystem_move");
            XX_TEST_EXPECT_TRUE(readTool != nullptr);
            XX_TEST_EXPECT_TRUE(writeTool != nullptr);
            XX_TEST_EXPECT_TRUE(moveTool != nullptr);
            const std::string inPath    = (root / "in.txt").generic_string();
            const std::string outPath   = (root / "out.txt").generic_string();
            const std::string movedPath = (root / "moved.txt").generic_string();
            const std::string denyDir   = (root / "deny").generic_string();
            const std::string denyPath  = (root / "deny" / "d.txt").generic_string();

            // (1) 无规则默认拒绝: 读/写/移动都返回失败, 文本说明权限不足
            if (readTool) {
                auto res = co_await readTool->execute_async(utilxx_base::Json{
                    {"path", inPath},
                });
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(res.text.find("permission denied") != std::string::npos);
                XX_TEST_EXPECT_TRUE(res.text.find(inPath) != std::string::npos);
            }
            if (writeTool) {
                auto res = co_await writeTool->execute_async(utilxx_base::Json{
                    {"path",    inPath},
                    {"content", "x"   },
                });
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(res.text.find("permission denied") != std::string::npos);
            }
            if (moveTool) {
                auto res = co_await moveTool->execute_async(utilxx_base::Json{
                    {"src", inPath   },
                    {"dst", movedPath},
                });
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(res.text.find("permission denied") != std::string::npos);
                XX_TEST_EXPECT_TRUE(
                    res.text.find("source or destination path") != std::string::npos
                );
            }

            // (2) 只放开读作用域: 读成功, 写仍然被拒 (读写作用域互不影响)
            permission->setFilesystemPermission(
                root.generic_string(),
                agentxx::middleware::PermissionOperator::ALLOW,
                readScope
            );
            if (readTool) {
                auto res = co_await readTool->execute_async(utilxx_base::Json{
                    {"path", inPath},
                });
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                XX_TEST_EXPECT_TRUE(res.text.find("hello_runtime") != std::string::npos);
            }
            if (writeTool) {
                auto res = co_await writeTool->execute_async(utilxx_base::Json{
                    {"path",    inPath},
                    {"content", "x"   },
                });
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(res.text.find("permission denied") != std::string::npos);
            }

            // (3) 再放开写作用域: 写成功; 移动的两个路径都查 —— dst 命中更长的
            //     拒绝规则时整体拒绝, 源文件保持原位
            permission->setFilesystemPermission(
                root.generic_string(),
                agentxx::middleware::PermissionOperator::ALLOW,
                writeScope
            );
            if (writeTool) {
                auto res = co_await writeTool->execute_async(utilxx_base::Json{
                    {"path",    outPath  },
                    {"content", "written\n"},
                });
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                XX_TEST_EXPECT_TRUE(fsx::exists(outPath, ec));
            }
            fsx::create_directories(denyDir, ec);
            permission->setFilesystemPermission(
                denyDir,
                agentxx::middleware::PermissionOperator::DENY,
                writeScope
            );
            if (moveTool) {
                auto res = co_await moveTool->execute_async(utilxx_base::Json{
                    {"src", inPath  },
                    {"dst", denyPath},
                });
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Failed);
                XX_TEST_EXPECT_TRUE(res.text.find("permission denied") != std::string::npos);
                XX_TEST_EXPECT_TRUE(res.text.find(denyPath) != std::string::npos);
                XX_TEST_EXPECT_TRUE(fsx::exists(inPath, ec));
                // 两个路径都未被拒绝: 移动成功
                auto okRes = co_await moveTool->execute_async(utilxx_base::Json{
                    {"src", inPath   },
                    {"dst", movedPath},
                });
                XX_TEST_EXPECT_TRUE(okRes.status == agentxx::util::ToolStatus::Ok);
                XX_TEST_EXPECT_TRUE(fsx::exists(movedPath, ec));
                XX_TEST_EXPECT_FALSE(fsx::exists(inPath, ec));
            }

            // (4) 询问模式: 未命中规则的路径向界面出卡片, 允许后执行; 拒绝则失败
            {
                struct RuntimeAskIo : public agentxx::agent::SessionIO {
                    bool        allow          = true;
                    int         interruptCalls = 0;
                    std::string lastArgJson;
                    bool publish(agentxx::agent::WireMessage) override {
                        return true;
                    }
                    asio::awaitable<utilxx_base::Json> requestInterrupt(
                        std::string_view /*sessionId*/,
                        std::string_view interruptNode,
                        std::string_view /*interruptValue*/,
                        std::string_view interruptArgJson
                    ) override {
                        ++interruptCalls;
                        lastArgJson = std::string{interruptArgJson};
                        if (interruptNode == "permission") {
                            co_return agentxx::middleware::makeInterruptResult(
                                utilxx_base::Json{
                                    {"decision", allow ? "true" : "false"},
                                    {"remember", false                    },
                                    {"allowAll", false                    },
                                }
                            );
                        }
                        co_return agentxx::middleware::makeInterruptResult(
                            utilxx_base::Json{{"allow", "true"}}
                        );
                    }
                };

                // 路径不在已注册规则内 → 询问 (ask 模式)
                permission->group().noRuleOperator
                    = agentxx::middleware::PermissionOperator::INTERRUPT;
                auto sessionBus = std::make_shared<agentxx::events::EventBus>(
                    co_await asio::this_coro::executor
                );
                auto io = std::make_shared<RuntimeAskIo>();
                io->registerSessionBus(sessionBus);
                auto askSession = ctx->getSession("runtime_ask_e2e");
                askSession->bus = sessionBus;

                const std::string askPath = (askRoot / "ask.txt").generic_string();
                if (writeTool) {
                    auto res = co_await writeTool->execute_async(utilxx_base::Json{
                        {"path",      askPath          },
                        {"content",   "asked\n"        },
                        {"sessionId", "runtime_ask_e2e"},
                    });
                    XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                    XX_TEST_EXPECT_EQ(io->interruptCalls, 1);
                    XX_TEST_EXPECT_TRUE(fsx::exists(askPath, ec));
                    // 询问卡片的分类按写作用域生成, 目标为规范化后的路径
                    {
                        auto argOpt = agentxx::middleware::InterruptHandleArg::fromJson(
                            utilxx_base::Json::parse(io->lastArgJson)
                        );
                        XX_TEST_EXPECT_TRUE(argOpt.has_value());
                        if (argOpt.has_value()) {
                            XX_TEST_EXPECT_EQ(
                                argOpt->arg.value("category", std::string{}),
                                std::string("filesystem_write")
                            );
                            XX_TEST_EXPECT_EQ(
                                argOpt->arg.value("target", std::string{}),
                                askPath
                            );
                        }
                    }
                    // 用户拒绝: 写失败, 提示权限不足
                    io->allow = false;
                    const std::string askPath2 = (askRoot / "ask2.txt").generic_string();
                    auto res2 = co_await writeTool->execute_async(utilxx_base::Json{
                        {"path",      askPath2         },
                        {"content",   "asked\n"        },
                        {"sessionId", "runtime_ask_e2e"},
                    });
                    XX_TEST_EXPECT_TRUE(res2.status == agentxx::util::ToolStatus::Failed);
                    XX_TEST_EXPECT_TRUE(res2.text.find("permission denied") != std::string::npos);
                    XX_TEST_EXPECT_EQ(io->interruptCalls, 2);
                    XX_TEST_EXPECT_FALSE(fsx::exists(askPath2, ec));
                }
            }

            // (5) 卸载插件: 工具随插件移除
            XX_TEST_EXPECT_TRUE(co_await ctx->pluginManager->unloadAsync("agentxx_filesystem"));
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->find("agentxx_filesystem_read") == nullptr);
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->find("agentxx_filesystem_write") == nullptr);
        }
        // 移除本用例加载的权限中间件 (避免影响后续用例)
        ctx->middlewareHandleContext->handles.pop_back();
        fsx::remove_all(root, ec);
        fsx::remove_all(askRoot, ec);
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38d-3. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38d-3. threw an unknown exception" << std::endl;
    }

    // ---- 38d-4. 模式类工具 (glob / grep) 的路径权限: 扫描起点由工具在运行时
    //             自己询问 (ask_paths), 模式展开出的实际路径再逐项查询过滤
    //             (check_paths, 三态不询问) ----
    try {
        namespace fsx = std::filesystem;
        std::error_code ec;
        const auto      uniqueId = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto      root
            = fsx::temp_directory_path(ec) / fmt::format("agentxx_perm_glob_{}", uniqueId);
        fsx::create_directories(root / "keep", ec);
        fsx::create_directories(root / "secret" / "deep", ec);
        {
            std::ofstream(root / "keep" / "ok.txt") << "needle_keep\n";
            std::ofstream(root / "secret" / "hidden.txt") << "needle_secret\n";
            std::ofstream(root / "secret" / "deep" / "hidden2.txt") << "needle_secret_deep\n";
        }

        auto permission = std::make_shared<agentxx::middleware::PermissionMiddlewareHandle>(ctx);
        ctx->middlewareHandleContext->handles.push_back(permission);
        // 无规则即放行 (对照用例先验证"未拒绝时全部可见")
        permission->group().noRuleOperator = agentxx::middleware::PermissionOperator::ALLOW;

        auto fsPath = findPluginDir("agentxx_filesystem");
        auto fsInst = co_await ctx->pluginManager->loadPluginAsync(fsPath);
        XX_TEST_EXPECT_TRUE(fsInst != nullptr);
        if (fsInst) {
            auto globTool = ctx->toolRegistry->find("agentxx_filesystem_glob");
            auto grepTool = ctx->toolRegistry->find("agentxx_filesystem_grep");
            XX_TEST_EXPECT_TRUE(globTool != nullptr);
            XX_TEST_EXPECT_TRUE(grepTool != nullptr);
            const std::string patternAll = (root / "**" / "*.txt").generic_string();

            // (1) 对照: 未配置拒绝规则 → 被扫目录的文件全部出现在结果中
            if (globTool && grepTool) {
                auto globOut = (co_await globTool->execute_async(utilxx_base::Json{
                                    {"file_patterns", utilxx_base::Json::array({patternAll})},
                }))
                                   .text;
                XX_TEST_EXPECT_TRUE(globOut.find("ok.txt") != std::string::npos);
                XX_TEST_EXPECT_TRUE(globOut.find("hidden.txt") != std::string::npos);
                XX_TEST_EXPECT_TRUE(globOut.find("hidden2.txt") != std::string::npos);

                // 默认输出模式 (files_with_matches): 列出命中的文件路径与计数
                auto grepOut = (co_await grepTool->execute_async(utilxx_base::Json{
                                    {"file_patterns", utilxx_base::Json::array({patternAll})},
                                    {"text_patterns", utilxx_base::Json::array({"needle_"}) },
                }))
                                   .text;
                XX_TEST_EXPECT_TRUE(grepOut.find("hidden.txt") != std::string::npos);
                // content 模式: 命中行内容 (含被拒目录内的内容, 此时尚未配置拒绝规则)
                auto grepContentOut
                    = (co_await grepTool->execute_async(utilxx_base::Json{
                           {"file_patterns", utilxx_base::Json::array({patternAll})},
                           {"text_patterns", utilxx_base::Json::array({"needle_"}) },
                           {"output_mode",   "content"                             },
                }))
                          .text;
                XX_TEST_EXPECT_TRUE(grepContentOut.find("needle_secret") != std::string::npos);
            }

            // (2) 配置拒绝 secret 子目录 (权限黑名单; 见用户场景: 允许 /a/* 但拒绝 /a/b/c)
            permission->addConfigDenyPath((root / "secret").generic_string());

            // (3) glob: 模式仍可匹配到 secret 下文件, 但逐路径过滤后不出现在结果里
            if (globTool) {
                auto globOut = (co_await globTool->execute_async(utilxx_base::Json{
                                    {"file_patterns", utilxx_base::Json::array({patternAll})},
                }))
                                   .text;
                XX_TEST_EXPECT_TRUE(globOut.find("ok.txt") != std::string::npos);
                XX_TEST_EXPECT_TRUE(globOut.find("hidden.txt") == std::string::npos);
                XX_TEST_EXPECT_TRUE(globOut.find("hidden2.txt") == std::string::npos);
            }

            // (4) grep: 被拒目录的文件不读取, 命中行不出现在结果里 (keep 目录仍可搜索)
            if (grepTool) {
                auto grepOut = (co_await grepTool->execute_async(utilxx_base::Json{
                                    {"file_patterns", utilxx_base::Json::array({patternAll})},
                                    {"text_patterns", utilxx_base::Json::array({"needle_"}) },
                                    {"output_mode",   "content"                             },
                }))
                                   .text;
                XX_TEST_EXPECT_TRUE(grepOut.find("needle_keep") != std::string::npos);
                XX_TEST_EXPECT_TRUE(grepOut.find("needle_secret") == std::string::npos);
            }

            // (4b) list: 条目实时过滤 (recursive 逐层展开 + limit 只统计真正输出的条目)
            {
                const auto listRoot = root / "listed";
                fsx::create_directories(listRoot / "deny_dir", ec);
                fsx::create_directories(listRoot / "keep_dir", ec);
                for (int i = 0; i < 10; ++i) {
                    std::ofstream(listRoot / "deny_dir" / fmt::format("d{}.txt", i)) << "x";
                    std::ofstream(listRoot / "keep_dir" / fmt::format("k{}.txt", i)) << "x";
                }
                permission->addConfigDenyPath((listRoot / "deny_dir").generic_string());
                auto listTool = ctx->toolRegistry->find("agentxx_filesystem_list");
                XX_TEST_EXPECT_TRUE(listTool != nullptr);
                if (listTool) {
                    auto listOut = (co_await listTool->execute_async(utilxx_base::Json{
                                        {"path",      listRoot.generic_string()},
                                        {"recursive", true                     },
                                        {"limit",     5                        },
                    }))
                                       .text;
                    // 被拒目录自身与其下条目都不输出
                    XX_TEST_EXPECT_TRUE(listOut.find("deny_dir") == std::string::npos);
                    XX_TEST_EXPECT_TRUE(listOut.find("d0.txt") == std::string::npos);
                    // limit 只统计真正输出的条目: 过滤后仍给出 5 条允许条目
                    const auto lineCount
                        = static_cast<size_t>(std::count(listOut.begin(), listOut.end(), '\n'))
                          + (listOut.empty() ? 0 : 1);
                    XX_TEST_EXPECT_EQ(lineCount, size_t{5});
                    XX_TEST_EXPECT_TRUE(listOut.find("k0.txt") != std::string::npos);
                }
            }

            // (5) C ABI: 批量路径查询 (三态; 不发起询问)
            {
                auto interfacePermission
                    = agentxx::plugin::queryInterface<AgentxxPluginPermissionInterface>(
                        fsInst->hostView(),
                        AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION
                    );
                XX_TEST_EXPECT_TRUE(interfacePermission != nullptr);
                if (interfacePermission) {
                    XX_TEST_EXPECT_TRUE(interfacePermission->check_paths != nullptr);
                    const std::vector<std::string> paths{
                        (root / "keep" / "ok.txt").generic_string(),
                        (root / "secret" / "hidden.txt").generic_string(),
                        "/data/outside_query.txt",
                    };
                    std::vector<PluginxxStringView> views;
                    views.reserve(paths.size());
                    for (const auto& p : paths) {
                        views.push_back(agentxx::plugin::PluginStringView::from(p));
                    }
                    AgentxxPluginPermissionPathQuery query{};
                    query.struct_size = sizeof(AgentxxPluginPermissionPathQuery);
                    query.scope       = AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
                    query.path_count  = static_cast<int32_t>(views.size());
                    query.paths       = views.data();
                    std::vector<int32_t> decisions;
                    const auto           pathRef = scopeRefOf(*ctx->pluginManager);
                    // 表成员是异步约定: 用阻塞形态在同一栈上等结果
                    auto pathOp = agentxx::test::tableOpWait(
                        fsInst->hostView(),
                        nullptr,
                        nullptr,
                        [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                            return interfacePermission->check_paths(
                                fsInst->hostView(),
                                pathRef.ptr(),
                                &query,
                                cb,
                                ud,
                                err
                            );
                        },
                        std::chrono::milliseconds{5000}
                    );
                    XX_TEST_EXPECT_TRUE(pathOp.ok());
                    // 完成时 payload 是判定数组的 JSON 文本
                    {
                        auto arr = utilxx_base::Json::parse(std::string(pathOp.text()));
                        for (const auto& item : arr) {
                            decisions.push_back(item.get<int32_t>());
                        }
                    }
                    XX_TEST_EXPECT_EQ(decisions.size(), views.size());
                    XX_TEST_EXPECT_EQ(decisions[0], AGENTXX_PLUGIN_PERMISSION_DECISION_ALLOW);
                    XX_TEST_EXPECT_EQ(decisions[1], AGENTXX_PLUGIN_PERMISSION_DECISION_DENY);
                    // 未命中任何规则 + noRuleOperator=ALLOW → 已明确允许
                    XX_TEST_EXPECT_EQ(decisions[2], AGENTXX_PLUGIN_PERMISSION_DECISION_ALLOW);

                    // 非法入参: 空数组 / 空指针 → 未受理 (调用方跳过过滤)
                    auto pathOpOf = [&]() {
                        return agentxx::test::tableOpWait(
                            fsInst->hostView(),
                            nullptr,
                            nullptr,
                            [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                                return interfacePermission->check_paths(
                                    fsInst->hostView(),
                                    pathRef.ptr(),
                                    &query,
                                    cb,
                                    ud,
                                    err
                                );
                            },
                            std::chrono::milliseconds{5000}
                        );
                    };
                    query.path_count = 0;
                    XX_TEST_EXPECT_FALSE(pathOpOf().accepted());

                    // 空指针路径数组同样未受理
                    query.paths      = nullptr;
                    query.path_count = 1;
                    XX_TEST_EXPECT_FALSE(pathOpOf().accepted());
                }
            }

            // (5b) ask_paths: 扫描起点与未获批准条目各问一次
            // - 切到 ask 模式后 list 一个目录: 先问 path 参数 (扫描起点),
            //   条目中已明确拒绝的直接排除, 未获批准的合并成**一次**询问;
            //   允许后出现在结果里, 拒绝时被过滤
            {
                struct AskAnswerIo : public agentxx::agent::SessionIO {
                    bool        allow          = true;
                    /// 条目卡片 (targets) 的应答; 与单路径卡片 (path 参数) 分开控制
                    bool        allowTargets   = true;
                    int         interruptCalls = 0;
                    std::vector<std::string> argJsons;
                    bool publish(agentxx::agent::WireMessage) override {
                        return true;
                    }
                    asio::awaitable<utilxx_base::Json> requestInterrupt(
                        std::string_view /*sessionId*/,
                        std::string_view interruptNode,
                        std::string_view /*interruptValue*/,
                        std::string_view interruptArgJson
                    ) override {
                        ++interruptCalls;
                        argJsons.push_back(std::string{interruptArgJson});
                        if (interruptNode == "permission") {
                            bool allowNow = allow;
                            if (auto argOpt
                                = agentxx::middleware::InterruptHandleArg::fromJson(
                                    utilxx_base::Json::parse(interruptArgJson)
                                );
                                argOpt.has_value()) {
                                if (!utilxx_base::jsonGetStringArray(argOpt->arg, "targets")
                                         .empty()) {
                                    allowNow = allowTargets;
                                }
                            }
                            co_return agentxx::middleware::makeInterruptResult(
                                utilxx_base::Json{
                                    {"decision", allowNow ? "true" : "false"},
                                    {"remember", false                       },
                                    {"allowAll", false                       },
                                }
                            );
                        }
                        co_return agentxx::middleware::makeInterruptResult(
                            utilxx_base::Json{{"allow", "true"}}
                        );
                    }
                };

                permission->group().noRuleOperator
                    = agentxx::middleware::PermissionOperator::INTERRUPT;
                auto sessionBus = std::make_shared<agentxx::events::EventBus>(
                    co_await asio::this_coro::executor
                );
                auto io = std::make_shared<AskAnswerIo>();
                io->registerSessionBus(sessionBus);
                auto askSession = ctx->getSession("ask_paths_e2e");
                askSession->bus = sessionBus;

                const auto interfacePermission
                    = agentxx::plugin::queryInterface<AgentxxPluginPermissionInterface>(
                        fsInst->hostView(),
                        AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION
                    );
                XX_TEST_EXPECT_TRUE(interfacePermission != nullptr);
                XX_TEST_EXPECT_TRUE(
                    interfacePermission != nullptr && interfacePermission->ask_paths != nullptr
                );
                auto listTool = ctx->toolRegistry->find("agentxx_filesystem_list");
                XX_TEST_EXPECT_TRUE(listTool != nullptr);
                if (listTool) {
                    const auto listRoot = root / "listed";
                    auto       listOut  = (co_await listTool->execute_async(utilxx_base::Json{
                                             {"path", listRoot.generic_string()},
                                             {"recursive", true                 },
                                             {"sessionId", "ask_paths_e2e"    },
                    }))
                                             .text;
                    // 第一张卡片问扫描起点 (path 参数), 第二张卡片把未获批准条目
                    // (keep_dir + k0..k9) 合并成一次询问
                    XX_TEST_EXPECT_EQ(io->interruptCalls, 2);
                    XX_TEST_EXPECT_TRUE(listOut.find("k0.txt") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(listOut.find("d0.txt") == std::string::npos);
                    XX_TEST_EXPECT_EQ(io->argJsons.size(), size_t{2});
                    if (io->argJsons.size() == 2) {
                        auto pathArg = agentxx::middleware::InterruptHandleArg::fromJson(
                            utilxx_base::Json::parse(io->argJsons[0])
                        );
                        XX_TEST_EXPECT_TRUE(pathArg.has_value());
                        if (pathArg.has_value()) {
                            // 目录路径规范化后带尾斜杠
                            XX_TEST_EXPECT_EQ(
                                pathArg->arg.value("category", std::string{}),
                                std::string("filesystem_read")
                            );
                            XX_TEST_EXPECT_EQ(
                                pathArg->arg.value("target", std::string{}),
                                listRoot.generic_string() + "/"
                            );
                        }
                        // 卡片里是去重后的未获批准条目 (不含已明确拒绝的 d 文件)
                        auto entriesArg = agentxx::middleware::InterruptHandleArg::fromJson(
                            utilxx_base::Json::parse(io->argJsons[1])
                        );
                        XX_TEST_EXPECT_TRUE(entriesArg.has_value());
                        if (entriesArg.has_value()) {
                            auto targets = utilxx_base::jsonGetStringArray(
                                entriesArg->arg,
                                "targets"
                            );
                            XX_TEST_EXPECT_EQ(targets.size(), size_t{11});
                        }
                    }
                    // 用户拒绝条目卡片 (仍允许扫描起点): 未批准条目一律不进结果,
                    // 且条目仍然只问一次
                    io->allowTargets = false;
                    auto listOut2    = (co_await listTool->execute_async(utilxx_base::Json{
                                         {"path", listRoot.generic_string()},
                                         {"recursive", true                 },
                                         {"sessionId", "ask_paths_e2e"    },
                    }))
                                           .text;
                    XX_TEST_EXPECT_EQ(io->interruptCalls, 4);
                    XX_TEST_EXPECT_TRUE(listOut2.find("k0.txt") == std::string::npos);
                    XX_TEST_EXPECT_TRUE(listOut2.find("d0.txt") == std::string::npos);
                }
                // 非法入参: 空路径数组 → 未受理
                if (interfacePermission && interfacePermission->ask_paths) {
                    AgentxxPluginPermissionAskPathsQuery bad{};
                    bad.struct_size = sizeof(AgentxxPluginPermissionAskPathsQuery);
                    bad.scope       = AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
                    bad.path_count  = 0;
                    const auto askRef = scopeRefOf(*ctx->pluginManager);
                    auto       badOp  = agentxx::test::tableOpWait(
                        fsInst->hostView(),
                        nullptr,
                        nullptr,
                        [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                            return interfacePermission->ask_paths(
                                fsInst->hostView(),
                                askRef.ptr(),
                                &bad,
                                cb,
                                ud,
                                err
                            );
                        },
                        std::chrono::milliseconds{5000}
                    );
                    XX_TEST_EXPECT_FALSE(badOp.accepted());
                }
            }

            // (6) 主程序未加载权限中间件: 查询返回失败 → 工具跳过过滤 (保持原行为)
            ctx->middlewareHandleContext->handles.pop_back();
            if (globTool) {
                auto globOut = (co_await globTool->execute_async(utilxx_base::Json{
                                    {"file_patterns", utilxx_base::Json::array({patternAll})},
                }))
                                   .text;
                XX_TEST_EXPECT_TRUE(globOut.find("ok.txt") != std::string::npos);
                XX_TEST_EXPECT_TRUE(globOut.find("hidden.txt") != std::string::npos);
            }
            {
                // list 同样按"不过滤"处理 (查询不可用时不把条目当成拒绝)
                auto listTool = ctx->toolRegistry->find("agentxx_filesystem_list");
                if (listTool) {
                    auto listOut = (co_await listTool->execute_async(utilxx_base::Json{
                                        {"path",      root.generic_string()},
                                        {"recursive", true                 },
                    }))
                                       .text;
                    XX_TEST_EXPECT_TRUE(listOut.find("keep") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(listOut.find("hidden.txt") != std::string::npos);
                }
            }
            {
                auto interfacePermission
                    = agentxx::plugin::queryInterface<AgentxxPluginPermissionInterface>(
                        fsInst->hostView(),
                        AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION
                    );
                if (interfacePermission) {
                    const std::vector<std::string>  paths{(root / "keep" / "ok.txt").string()};
                    std::vector<PluginxxStringView> views;
                    for (const auto& p : paths) {
                        views.push_back(agentxx::plugin::PluginStringView::from(p));
                    }
                    AgentxxPluginPermissionPathQuery query{};
                    query.struct_size  = sizeof(AgentxxPluginPermissionPathQuery);
                    query.scope        = AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
                    query.path_count   = 1;
                    query.paths        = views.data();
                    const auto pathRef = scopeRefOf(*ctx->pluginManager);
                    // 表成员是异步约定: 权限中间件未加载时完成回调给失败
                    auto pathOp = agentxx::test::tableOpWait(
                        fsInst->hostView(),
                        nullptr,
                        nullptr,
                        [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                            return interfacePermission->check_paths(
                                fsInst->hostView(),
                                pathRef.ptr(),
                                &query,
                                cb,
                                ud,
                                err
                            );
                        },
                        std::chrono::milliseconds{5000}
                    );
                    XX_TEST_EXPECT_FALSE(pathOp.ok());
                }
            }

            XX_TEST_EXPECT_TRUE(co_await ctx->pluginManager->unloadAsync("agentxx_filesystem"));
        }
        fsx::remove_all(root, ec);
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38d-4. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38d-4. threw an unknown exception" << std::endl;
    }

    // ---- 38e. agentxx_websearch 全流程: 网络等待走受控轮询 (本地回环 HTTP 服务) ----
    //
    // 覆盖: 单请求完成、并发多请求 (共享同一 polled 驱动序列与 HTTP keep-alive 池,
    // 互不阻塞)、插件等待期间主程序 IO 线程仍在推进。
    try {
        using Server = utilxx::HttpServer;
        Server server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
        server.router().add(
            "/hello",
            0,
            std::make_shared<Server::Handler>(
                [](Server::Request&, Server::Response& resp, std::string_view
                ) -> asio::awaitable<void> {
                    resp.result(boost::beast::http::status::ok);
                    resp.set(boost::beast::http::field::content_type, "text/plain");
                    resp.body() = "polled_web_ok";
                    resp.prepare_payload();
                    co_return;
                }
            )
        );
        std::thread serverThread([&server]() {
            server.start();
        });
        uint16_t    port = 0;
        for (int i = 0; i < 200; ++i) {
            port = server.port();
            if (port != 0) {
                break;
            }
            co_await sleepMs(10);
        }
        XX_TEST_EXPECT_TRUE(port != 0);

        auto webPath = findPluginDir("agentxx_websearch");
        auto webInst = co_await ctx->pluginManager->loadPluginAsync(webPath);
        XX_TEST_EXPECT_TRUE(webInst != nullptr);
        /// 并发 fetch 是否已全部结束 (仍有挂起协程时不得卸载插件, 否则与其交错)
        bool webFetchesSettled = false;
        if (webInst && port != 0) {
            const std::string baseUrl   = "http://127.0.0.1:" + std::to_string(port);
            auto              fetchTool = ctx->toolRegistry->find("agentxx_web_fetch");
            XX_TEST_EXPECT_TRUE(fetchTool != nullptr);

            if (fetchTool) {
                // 注: 下面所有 co_spawn(..., detached) 协程都可能比本作用域活得更久,
                // 共享状态一律用 shared_ptr 持有 (捕获引用会在作用域结束后写坏内存;
                // Release 实测为堆对象被写坏后释放野指针崩溃), 且卸载插件前必须等它们全部结束
                auto hostTicks = std::make_shared<std::atomic<int>>(0);
                auto netDone   = std::make_shared<std::atomic<bool>>(false);
                auto ex        = co_await asio::this_coro::executor;
                asio::co_spawn(
                    ex,
                    keepAliveRun([hostTicks, netDone]() -> asio::awaitable<void> {
                        for (int i = 0; i < 2000 && !netDone->load(std::memory_order_acquire);
                             ++i) {
                            hostTicks->fetch_add(1, std::memory_order_relaxed);
                            co_await sleepMs(1);
                        }
                    }),
                    asio::detached
                );

                // 1. 单请求 (受控轮询驱动 socket 收发)
                // 1. raw 路径
                auto out1 = (co_await fetchTool->execute_async(utilxx_base::Json{
                                 {"url",     baseUrl + "/hello"},
                                 {"timeout", 10                },
                                 {"format",  "raw"             },
                }))
                                .text;
                XX_TEST_EXPECT_TRUE(out1.find("polled_web_ok") != std::string::npos);

                // 2. markdown 路径
                auto out2 = (co_await fetchTool->execute_async(utilxx_base::Json{
                                 {"url",     baseUrl + "/hello"},
                                 {"timeout", 10                },
                                 {"format",  "markdown"        },
                }))
                                .text;
                XX_TEST_EXPECT_TRUE(out2.find("polled_web_ok") != std::string::npos);

                // 3. 并发 6 路请求: 共享同一实例的 polled 驱动序列, 互不阻塞
                constexpr int kConcurrent = 6;
                auto          okCount     = std::make_shared<std::atomic<int>>(0);
                auto          doneCount   = std::make_shared<std::atomic<int>>(0);
                for (int i = 0; i < kConcurrent; ++i) {
                    asio::co_spawn(
                        ex,
                        keepAliveRun(
                            [fetchTool, okCount, doneCount, baseUrl]() -> asio::awaitable<void> {
                                auto out = (co_await fetchTool->execute_async(utilxx_base::Json{
                                                {"url",     baseUrl + "/hello"},
                                                {"timeout", 10                },
                                }))
                                               .text;
                                if (out.find("polled_web_ok") != std::string::npos) {
                                    okCount->fetch_add(1, std::memory_order_relaxed);
                                }
                                doneCount->fetch_add(1, std::memory_order_release);
                            }
                        ),
                        asio::detached
                    );
                }
                // 必须等到 6 路**全部**结束, 而不是"计数达标或超时即继续": 否则后面
                // (可能)执行的插件卸载会与仍在运行的 fetch 协程交错, 造成 use-after-free
                for (int i = 0;
                     i < 4000 && doneCount->load(std::memory_order_acquire) < kConcurrent;
                     ++i) {
                    co_await sleepMs(5);
                }
                netDone->store(true, std::memory_order_release);
                const bool allFetchesDone
                    = doneCount->load(std::memory_order_acquire) == kConcurrent;
                webFetchesSettled = allFetchesDone;
                XX_TEST_EXPECT_EQ(doneCount->load(), kConcurrent);
                XX_TEST_EXPECT_EQ(okCount->load(), kConcurrent);
                // 插件等待网络期间主程序任务仍在推进
                XX_TEST_EXPECT_GE(hostTicks->load(), 2);
                if (!allFetchesDone) {
                    XX_TEST_EXPECT_TRUE(false); // 已有断言失败; 此时卸载会遇到未结束的协程
                }
            }
            // 卸载: 无未完成操作 -> pump 已停止, 无残留
            // (仅在上面的并发 fetch 已全部结束时执行; 仍有挂起协程时卸载会与其交错)
            if (webFetchesSettled) {
                XX_TEST_EXPECT_TRUE(co_await ctx->pluginManager->unloadAsync("agentxx_websearch"));
                XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("agentxx_web_fetch"));
            }
        }
        server.stop();
        serverThread.join();
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38e. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38e. threw an unknown exception" << std::endl;
    }

    // ---- 38f. 受控轮询未完成时卸载: 命令挂起时卸载, pump 停止且不泄漏 ----
    try {
        auto instExec2
            = co_await ctx->pluginManager->loadPluginAsync(findPluginDir("agentxx_execute_command")
            );
        XX_TEST_EXPECT_TRUE(instExec2 != nullptr);
        if (instExec2) {
#if XX_IS_WIN_D
            const char* cmdToolName2 = "agentxx_execute_windows_command";
            const char* slowCommand  = "ping -n 6 127.0.0.1 > nul";
#else
            const char* cmdToolName2 = "agentxx_execute_bash_command";
            const char* slowCommand  = "sleep 5";
#endif
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains(cmdToolName2));
            auto           ex = co_await asio::this_coro::executor;
            PluginxxString e2{nullptr, 0};

            struct UnloadRes {
                int               status = -1;
                std::atomic<bool> done{false};
            } ures;

            auto* op2 = ctx->pluginMount->callToolAsync(
                instExec2.get(),
                cmdToolName2,
                utilxx_base::Json{
                    {"command", slowCommand},
                    {"timeout", 20         }
            }.dump(),
                "t_polled_unload",
                [](void* ud, int32_t st, const PluginxxStringView*, const PluginxxStringView*) {
                    auto* r   = static_cast<UnloadRes*>(ud);
                    r->status = st;
                    r->done.store(true, std::memory_order_release);
                },
                &ures,
                &e2
            );
            XX_TEST_EXPECT_TRUE(op2 != nullptr);
            // 让子进程真正跑起来 (pump 已进入轮询等待)
            co_await sleepMs(150);
            XX_TEST_EXPECT_FALSE(ures.done.load());
            auto t0 = std::chrono::steady_clock::now();
            // 卸载: 主程序取消操作 -> 插件结束 (kill 进程组) -> pump 停止 -> inflight 归零
            XX_TEST_EXPECT_TRUE(co_await ctx->pluginManager->unloadAsync("agentxx_execute_command")
            );
            auto unloadMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0
            )
                                .count();
            XX_TEST_EXPECT_TRUE(unloadMs < 5000);
            for (int i = 0; i < 200 && !ures.done.load(std::memory_order_acquire); ++i) {
                co_await sleepMs(5);
            }
            XX_TEST_EXPECT_TRUE(ures.done.load());
            XX_TEST_EXPECT_TRUE(ures.status != PLUGINXX_OPERATOR_OK);
            XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains(cmdToolName2));
            if (e2.data) {
                agentxx::plugin::PluginString::free(instExec2->hostView(), &e2);
            }
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38f. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 38f. threw an unknown exception" << std::endl;
    }

    // ---- 39. 多实例并发隔离 (10 个独立 AgentContext 并行加载 agentxx_system_monitor) ----
    try {
        auto sysMonPath = findPluginDir("agentxx_system_monitor");
        if (std::filesystem::exists(sysMonPath)) {
            constexpr int kInstances = 10;
            auto          ex         = co_await asio::this_coro::executor;
            std::vector<std::shared_ptr<agent::AgentContext>>    contexts;
            std::vector<std::shared_ptr<plugin::PluginInstance>> instances;
            contexts.reserve(kInstances);
            instances.reserve(kInstances);

            for (int i = 0; i < kInstances; ++i) {
                auto c                     = std::make_shared<agent::AgentContext>();
                c->agentConfig             = std::make_shared<agent::AgentConfig>();
                c->middlewareHandleContext = std::make_shared<middleware::MiddlewareContext>();
                c->bus                     = std::make_shared<event::EventBus>(ex);
                c->toolRegistry            = std::make_shared<plugin::ToolRegistry>();
                c->pluginManager           = std::make_shared<plugin::PluginManager>(c);
                c->pluginManager->setIoExecutor(ex);
                // 建立挂载: 之后加载的插件挂到本 agent (运行期新加载的自动挂上)
                c->pluginMount = co_await c->pluginManager->mountAgentAsync(c);

                auto sysMonInst = co_await c->pluginManager->loadPluginAsync(sysMonPath);
                XX_TEST_EXPECT_TRUE(sysMonInst != nullptr);
                XX_TEST_EXPECT_TRUE(c->toolRegistry->contains("agentxx_get_system_core_info"));
                contexts.push_back(c);
                instances.push_back(sysMonInst);
            }

            // 每个实例独立调用其工具
            for (int i = 0; i < kInstances; ++i) {
                auto tool = contexts[i]->toolRegistry->find("agentxx_get_system_core_info");
                XX_TEST_EXPECT_TRUE(tool != nullptr);
                if (tool) {
                    auto out = (co_await tool->execute_async(utilxx_base::Json{})).text;
                    XX_TEST_EXPECT_TRUE(out.find("CPU Usage:") != std::string::npos);
                }
            }

            // 全部卸载
            for (int i = 0; i < kInstances; ++i) {
                co_await contexts[i]->pluginManager->unloadAsync("agentxx_system_monitor");
                XX_TEST_EXPECT_FALSE(
                    contexts[i]->toolRegistry->contains("agentxx_get_system_core_info")
                );
                contexts[i]->pluginManager->shutdownAll();
            }
        } else {
            TEST_SKIP << "[plugins] section 39: agentxx_system_monitor not built, skipped"
                      << std::endl;
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 39. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 39. threw an unknown exception" << std::endl;
    }

    // ---- 40. 挂载期 (mount) 失败的真实 DSO 回滚 ----
    // 测试插件在 mount 里依次注册 工具/图类型/订阅/prompt/功能埋点订阅/能力/资源 后主动失败:
    // - v2 起 agent 级注册只能在 mount 里做, 因此"加载成功"之后才有这次失败事务;
    //   主程序必须回滚该 agent 上全部已生效注册 (工具/图类型/订阅/prompt/功能埋点订阅/能力/资源);
    // - 再次加载同一 DSO, 同名注册必须全部重新成功 (插件经 probe 事件
    //   `{"step":"all","ok":true}` 证明走到了最后一步)。
    try {
#ifdef AGENTXX_TEST_START_FAIL_PLUGIN_PATH
        std::vector<std::string> reports; ///< 先声明: 保证晚于 bus 析构 (回调安全)
        auto                     sctx = std::make_shared<agent::AgentContext>();
        sctx->agentConfig             = std::make_shared<agent::AgentConfig>();
        sctx->middlewareHandleContext = std::make_shared<middleware::MiddlewareContext>();
        sctx->bus           = std::make_shared<event::EventBus>(co_await asio::this_coro::executor);
        sctx->toolRegistry  = std::make_shared<plugin::ToolRegistry>();
        sctx->pluginManager = std::make_shared<plugin::PluginManager>(sctx);
        sctx->pluginManager->setIoExecutor(co_await asio::this_coro::executor);
        // 建立挂载: 之后加载的插件挂到本 agent (运行期新加载的自动挂上)
        sctx->pluginMount   = co_await sctx->pluginManager->mountAgentAsync(sctx);
        sctx->graphRegistry = std::make_shared<neograph::graph::GraphRegistry>();
        // 资源应用器 (skill/memory 中间件): 插件 start 经 vtable 注册 skill 目录,
        // 回滚后所有权记录必须为空。
        auto skillMw = std::make_shared<agentxx::middleware::SkillMiddlewareHandle>(
            std::vector<std::string>{},
            sctx
        );
        auto memMw = std::make_shared<agentxx::middleware::MemoryFileMiddlewareHandle>(
            std::vector<std::string>{},
            sctx
        );
        auto applier = std::make_shared<agentxx::agent::AgentResourceApplier>(
            sctx,
            co_await asio::this_coro::executor,
            skillMw,
            memMw
        );
        sctx->resourceApplier = applier;

        // 插件在最后一个步骤发布进度 (`plugin.test_start_fail_plugin.probe`):
        // 进度必须在加载前就有人听, 所以主程序先把频道声明成“任何人可发”再订阅
        // (插件自己的 declare 会被忽略, 发布权已由这条声明给足)
        sctx->pluginManager->ensureBroadcast(
            "plugin.test_start_fail_plugin.probe",
            pluginxx::BroadcastCache_e::Latest,
            /*anyonePublish=*/true
        );
        const auto probeToken = sctx->pluginManager->broadcasts()->subscribe(
            "plugin.test_start_fail_plugin.probe",
            std::string{},
            [&reports](std::string_view data) {
                reports.push_back(std::string{data});
            }
        );
        XX_TEST_EXPECT_TRUE(probeToken != 0);
        const std::string promptBefore = sctx->pluginMount->getPromptJson();
        auto              waitReports  = [&](size_t count) -> asio::awaitable<void> {
            for (int i = 0; i < 500 && reports.size() < count; ++i) {
                co_await sleepMs(2);
            }
        };

        // 第一次挂载: 全注册后失败, 主程序回滚 (加载本身成功: 实例在, 挂载失败)
        auto fail1
            = co_await sctx->pluginManager->loadPluginAsync(AGENTXX_TEST_START_FAIL_PLUGIN_PATH);
        XX_TEST_EXPECT_TRUE(fail1 != nullptr);
        XX_TEST_EXPECT_FALSE(fail1 && fail1->anyMounted());
        co_await waitReports(1);
        XX_TEST_EXPECT_EQ(reports.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(
            !reports.empty() && reports[0].find("\"step\":\"all\"") != std::string::npos
        );
        XX_TEST_EXPECT_TRUE(
            !reports.empty() && reports[0].find("\"ok\":true") != std::string::npos
        );
        XX_TEST_EXPECT_FALSE(sctx->toolRegistry->contains("dso_rollback_tool"));
        // 注: GraphRegistry 无删除类型接口 (设计如此), 类型名保留在注册表中;
        // 回滚语义由 GraphTypeSlot 失效 + 第二次加载能重新注册同名类型共同证明。
        XX_TEST_EXPECT_EQ(sctx->pluginMount->getPromptJson(), promptBefore);
        // 订阅已撤销: 挂载失败回滚按挂载摘掉广播订阅 —— 频道声明本身留着
        // (频道不随挂载失败删除), 但订阅数归零, 之后的发布不会再回调已失效的 handler
        {
            auto       registry = sctx->pluginManager->broadcasts();
            const auto infoJson = registry->infoJson("plugin.test_start_fail_plugin.watch");
            XX_TEST_EXPECT_FALSE(infoJson.empty());
            if (!infoJson.empty()) {
                const auto info = utilxx_base::Json::parse(infoJson);
                XX_TEST_EXPECT_EQ(info.value<int>("subscribers", -1), 0);
                XX_TEST_EXPECT_EQ(info.value<std::string>("owner", ""), "test_start_fail_plugin");
            }
        }
        // 能力已注销: 失败加载不得留下能力注册 (短名 `dso.rollback.cap` 注册时被补全)
        XX_TEST_EXPECT_FALSE(
            sctx->pluginManager->hasCapability("plugin.test_start_fail_plugin.dso.rollback.cap")
            != 0
        );
        // 派发器常驻: 它属于挂载而不是插件, 失败实例既不会带走它, 也不会让它停用
        {
            sctx->pluginManager->flushPendingCleanup();
            const auto& handles = sctx->middlewareHandleContext->handles;
            const bool  found   = std::any_of(handles.begin(), handles.end(), [](const auto& h) {
                return h->name == "plugin_points" && !h->disabled;
            });
            XX_TEST_EXPECT_TRUE(found);
        }
        // 资源已移除: 失败实例不得留下 skill 目录所有权记录
        XX_TEST_EXPECT_TRUE(applier->ownedBy("test_start_fail_plugin").skillDirs.empty());
        co_await sleepMs(5);
        XX_TEST_EXPECT_EQ(reports.size(), size_t{1});

        // 第二次加载: 同名注册必须全部重新成功 (无残留冲突)
        // - 先卸载上一次的实例 (它的 mount 已经失败, 但实例本身仍然加载着)
        XX_TEST_EXPECT_TRUE(co_await sctx->pluginManager->unloadAsync("test_start_fail_plugin"));
        auto fail2
            = co_await sctx->pluginManager->loadPluginAsync(AGENTXX_TEST_START_FAIL_PLUGIN_PATH);
        XX_TEST_EXPECT_TRUE(fail2 != nullptr);
        XX_TEST_EXPECT_FALSE(fail2 && fail2->anyMounted());
        co_await waitReports(2);
        XX_TEST_EXPECT_EQ(reports.size(), size_t{2});
        XX_TEST_EXPECT_TRUE(
            reports.size() >= 2 && reports[1].find("\"step\":\"all\"") != std::string::npos
        );
        XX_TEST_EXPECT_FALSE(sctx->toolRegistry->contains("dso_rollback_tool"));
        // 第二次 start 仍走到 "all": 同名工具/图类型注册均未因残留而冲突
        XX_TEST_EXPECT_TRUE(
            reports.size() >= 2 && reports[1].find("\"ok\":true") != std::string::npos
        );
        XX_TEST_EXPECT_EQ(sctx->pluginMount->getPromptJson(), promptBefore);
        XX_TEST_EXPECT_FALSE(sctx->pluginManager->hasCapability("dso.rollback.cap") != 0);
        XX_TEST_EXPECT_TRUE(applier->ownedBy("test_start_fail_plugin").skillDirs.empty());
        // 收尾用异步路径: 同步 shutdownAll 不等待 stop 事务, 实例会被按"保留上下文与
        // 动态库"留着, 进程退出时 ASan 会把那块算成泄漏
        XX_TEST_EXPECT_TRUE(co_await sctx->pluginManager->shutdownAsync(std::chrono::seconds{15}));
#else
        // 独立构建未接线测试插件: 记一条跳过
        TEST_SKIP << "[plugins] section 40: AGENTXX_TEST_START_FAIL_PLUGIN_PATH not defined, skipped"
                  << std::endl;
#endif
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 40. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 40. threw an unknown exception" << std::endl;
    }

    // ---- 41. agentxx_planning 插件: 提示词迁移与 todos 无 summary 验证 ----
    try {
        // 41.1 验证主程序初始状态下无 planning 提示词 (已从 prompt.h 剥离)
        auto planCtx                     = std::make_shared<agent::AgentContext>();
        planCtx->agentConfig             = std::make_shared<agent::AgentConfig>();
        planCtx->middlewareHandleContext = std::make_shared<middleware::MiddlewareContext>();
        planCtx->bus = std::make_shared<event::EventBus>(co_await asio::this_coro::executor);
        planCtx->toolRegistry  = std::make_shared<plugin::ToolRegistry>();
        planCtx->pluginManager = std::make_shared<plugin::PluginManager>(planCtx);
        planCtx->pluginManager->setIoExecutor(co_await asio::this_coro::executor);
        // 建立挂载: 之后加载的插件挂到本 agent (运行期新加载的自动挂上)
        planCtx->pluginMount = co_await planCtx->pluginManager->mountAgentAsync(planCtx);

        XX_TEST_EXPECT_TRUE(
            planCtx->agentConfig->prompt.appendSystemPrompts.find("plugin.planning")
            == planCtx->agentConfig->prompt.appendSystemPrompts.end()
        );
        XX_TEST_EXPECT_TRUE(
            planCtx->agentConfig->prompt.toolPrompt.find("agentxx_planning")
            == planCtx->agentConfig->prompt.toolPrompt.end()
        );

        // 41.2 加载 agentxx_planning 插件: 验证 appendSystemPrompts 与 toolPrompt 注入
        auto planPath = findPluginDir("agentxx_planning");
        auto instPlan = co_await planCtx->pluginManager->loadPluginAsync(planPath);
        XX_TEST_EXPECT_TRUE(instPlan != nullptr);
        if (instPlan) {
            // appendSystemPrompts 中有 plugin.planning
            auto itApp = planCtx->agentConfig->prompt.appendSystemPrompts.find("plugin.planning");
            XX_TEST_EXPECT_TRUE(itApp != planCtx->agentConfig->prompt.appendSystemPrompts.end());
            if (itApp != planCtx->agentConfig->prompt.appendSystemPrompts.end()) {
                XX_TEST_EXPECT_TRUE(itApp->second.find("## Planning") != std::string::npos);
            }

            // toolPrompt 中有 agentxx_planning
            auto itTool = planCtx->agentConfig->prompt.toolPrompt.find("agentxx_planning");
            XX_TEST_EXPECT_TRUE(itTool != planCtx->agentConfig->prompt.toolPrompt.end());
            if (itTool != planCtx->agentConfig->prompt.toolPrompt.end()) {
                // depict 包含两层规划描述
                XX_TEST_EXPECT_TRUE(
                    itTool->second.depict.find("Two-level task planning tool") != std::string::npos
                );
                // todos 参数描述与 depict 示例均不包含 summary
                XX_TEST_EXPECT_TRUE(itTool->second.args.find("todos") != itTool->second.args.end());
                auto todosDesc = itTool->second.getArg("todos");
                XX_TEST_EXPECT_TRUE(todosDesc.find("\"summary\"") == std::string::npos);
                XX_TEST_EXPECT_TRUE(itTool->second.depict.find("\"summary\"") == std::string::npos);
            }

            // 工具注册成功
            XX_TEST_EXPECT_TRUE(planCtx->toolRegistry->contains("agentxx_planning"));

            // todos 声明为对象数组 (元素含 state 枚举与 content), 不再是一个裸 object 数组
            if (auto planTool = planCtx->toolRegistry->find("agentxx_planning")) {
                auto        def    = planTool->get_definition();
                auto        params = agentxx::util::fromNeographJson(def.parameters);
                const auto& todos  = params["properties"]["todos"];
                XX_TEST_EXPECT_EQ(todos["type"].get<std::string>(), std::string{"array"});
                const auto& items = todos["items"];
                XX_TEST_EXPECT_EQ(items["type"].get<std::string>(), std::string{"object"});
                XX_TEST_EXPECT_TRUE(items["properties"].contains("state"));
                XX_TEST_EXPECT_TRUE(items["properties"].contains("content"));
                XX_TEST_EXPECT_TRUE(items["properties"]["state"].contains("enum"));
            }

            // 41.3 卸载插件: prompt 贡献被自动撤销
            XX_TEST_EXPECT_TRUE(co_await planCtx->pluginManager->unloadAsync("agentxx_planning"));
            XX_TEST_EXPECT_TRUE(
                planCtx->agentConfig->prompt.appendSystemPrompts.find("plugin.planning")
                == planCtx->agentConfig->prompt.appendSystemPrompts.end()
            );
            XX_TEST_EXPECT_TRUE(
                planCtx->agentConfig->prompt.toolPrompt.find("agentxx_planning")
                == planCtx->agentConfig->prompt.toolPrompt.end()
            );
            XX_TEST_EXPECT_FALSE(planCtx->toolRegistry->contains("agentxx_planning"));
        }
        planCtx->pluginManager->shutdownAll();
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 41. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 41. threw an unknown exception" << std::endl;
    }

    // ---- 42. 轮次开始事件清理会话级取消标记 (agentxx.agent.round.start) ----
    //
    // 背景: 会话取消发生时框架把会话键写进实例 CancelRegistry; 该标记必须在下一轮
    // 开始时清掉, 否则该会话之后的每次工具调用都会被判为"已取消" (命令工具直接
    // 被杀, 表现为 [User canceled])。
    try {
        auto roundCtx         = std::make_shared<agentxx::agent::AgentContext>();
        roundCtx->agentConfig = std::make_shared<agentxx::agent::AgentConfig>();
        roundCtx->middlewareHandleContext
            = std::make_shared<agentxx::middleware::MiddlewareContext>();
        roundCtx->bus
            = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        roundCtx->toolRegistry  = std::make_shared<agentxx::plugin::ToolRegistry>();
        roundCtx->pluginManager = std::make_shared<agentxx::plugin::PluginManager>(roundCtx);
        roundCtx->pluginManager->setIoExecutor(co_await asio::this_coro::executor);
        roundCtx->pluginMount = co_await roundCtx->pluginManager->mountAgentAsync(roundCtx);

        auto probeInst     = std::make_shared<agentxx::plugin::PluginInstance>("round_start_probe");
        probeInst->manager = roundCtx->pluginManager;
        probeInst->self    = probeInst;
        probeInst->ownerSelf = probeInst;
        // 事件投递会校验实例处于 Ready (acceptsOperations): 手工构造的实例需要显式给
        // 出生周期与 Ready 状态, 否则回调被静默丢弃
        probeInst->lifetime = std::make_shared<pluginxx::InstanceLifetime>(
            co_await asio::this_coro::executor,
            probeInst->name,
            uint64_t{1}
        );
        probeInst->lifetime->setState(pluginxx::PluginInstanceState::Ready);
        auto vtableSv          = agentxx::plugin::PluginStringView::fromCstr("__vtable");
        probeInst->hostControl = agentxx::plugin::PluginHostControl::create(
            probeInst,
            (const PluginxxHostVtable*)agentxx::plugin::xx_query_interface(nullptr, &vtableSv)
        );

        struct RoundProbeCtx : public agentxx::plugin::PluginBase {};

        RoundProbeCtx probe;
        probe.attachHost(probeInst->hostView());

        // 1) 广播表可用
        auto* bcInterface = agentxx::plugin::queryInterface<PluginxxBroadcastsInterface>(
            probeInst->hostView(),
            PLUGINXX_INTERFACE_BROADCASTS
        );
        XX_TEST_EXPECT_TRUE(bcInterface != nullptr);

        // 2) round_start 值能经广播频道送达订阅者 (验证发布/订阅流程本身)
        std::atomic<int> hits{0};
        // 表成员是异步约定: 用例用 fixtures/table_op.h 的同步等待包一眼 (句柄经完成回调交回)
        auto* sub = agentxx::test::subscribeBroadcastWait(
            probeInst->hostView(),
            bcInterface,
            nullptr,
            "agentxx.agent.round.start",
            [](const PluginxxStringView*, void* ud) {
                static_cast<std::atomic<int>*>(ud)->fetch_add(1);
            },
            &hits
        );
        XX_TEST_EXPECT_TRUE(sub != nullptr);

        // 3) PluginBase 订阅的清理回调生效: 已取消标记在轮次开始后被清掉
        //    (create 事务里由 `onHostReady` 自动订阅; 这里直接订阅同一个处理器)
        auto* roundSub = agentxx::test::subscribeBroadcastWait(
            probeInst->hostView(),
            bcInterface,
            nullptr,
            "agentxx.agent.round.start",
            &agentxx::plugin::PluginBase::onRoundStartEvent,
            &probe
        );
        XX_TEST_EXPECT_TRUE(roundSub != nullptr);
        const std::string sid = "sess-round-start";
        probe.cancelRegistry.cancel(sid);
        XX_TEST_EXPECT_TRUE(probe.cancelRegistry.isCanceled(sid));

        auto payload = utilxx_base::Json{
            {"sessionId", sid}
        }.dump();
        // 轮次开始的通知面就是这个广播频道 (事件中心的值会镜像到这里)
        roundCtx->pluginManager->publishBroadcastValue("agentxx.agent.round.start", payload);
        XX_TEST_EXPECT_EQ(hits.load(), 1);
        XX_TEST_EXPECT_FALSE(probe.cancelRegistry.isCanceled(sid));

        // 收尾: 先撤订阅 (与卸载路径一致)。订阅句柄持有注册表、注册表里的回调又持有句柄,
        // 不撤的话两边互相留着, 进程退出时 ASan 会算成泄漏
        roundCtx->pluginManager->detachAll(probeInst.get());
        roundCtx->pluginManager->shutdownAll();
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 42. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 42. threw an unknown exception" << std::endl;
    }

    // ---- 43. 端声明 (sides 列表): 只列 client 的插件不在 agent 侧加载 ----
    try {
        namespace fs = std::filesystem;
        auto            mathDir = findPluginDir("agentxx_math");
        std::error_code ec;
        if (fs::is_directory(mathDir, ec)) {
            auto sidesDir
                = fs::temp_directory_path(ec)
                  / fmt::format(
                      "agentxx_agent_sides_{}",
                      std::chrono::steady_clock::now().time_since_epoch().count()
                  );
            fs::create_directories(sidesDir, ec);
            bool copied = false;
            for (fs::directory_iterator it(mathDir, ec), end; it != end; it.increment(ec)) {
                auto ext = it->path().extension().string();
                if (ext == ".so" || ext == ".dll" || ext == ".dylib") {
                    fs::copy_file(
                        it->path(),
                        sidesDir / it->path().filename(),
                        fs::copy_options::overwrite_existing,
                        ec
                    );
                    copied = !ec;
                    break;
                }
            }
            XX_TEST_EXPECT_TRUE(copied);
            if (copied) {
                // 清单只列 client: agent 侧不加载 (不注册进插件表)
                {
                    std::ofstream f(sidesDir / "plugin.yaml", std::ios::binary | std::ios::trunc);
                    f << "name: agentxx_math\nentry: libagentxx_math.so\ndepends:\n"
                         "sides: [client]\n";
                }
                auto skipped = co_await ctx->pluginManager->loadPluginAsync(sidesDir.string());
                XX_TEST_EXPECT_TRUE(skipped == nullptr);
                XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_math") == nullptr);
                // 清单列了 agent: 正常加载, 卸载后从插件表移除
                {
                    std::ofstream f(sidesDir / "plugin.yaml", std::ios::binary | std::ios::trunc);
                    f << "name: agentxx_math\nentry: libagentxx_math.so\ndepends:\n"
                         "sides: [agent]\n";
                }
                auto loaded = co_await ctx->pluginManager->loadPluginAsync(sidesDir.string());
                XX_TEST_EXPECT_TRUE(loaded != nullptr);
                if (loaded) {
                    co_await ctx->pluginManager->unloadAsync("agentxx_math");
                    XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_math") == nullptr);
                }
            }
            fs::remove_all(sidesDir, ec);
        } else {
            TEST_SKIP << "[plugins] section 43: agentxx_math not built, skipped" << std::endl;
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 43. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 43. threw an unknown exception" << std::endl;
    }

    // ---- 43b. 双端插件的 agent 侧能力: 媒体 (agentxx_mediaxx) 与 OCR ----
    // 能力与端无关: 这两份插件的 agent 入口 (start) 与 client 入口 (create) 各自登记
    // 同名能力, 装在哪一端就进哪一端的能力表 (client 侧的同名校验在 client_plugins)
    try {
        namespace fsx = std::filesystem;
        auto hasLib   = [](const std::string& dir) {
            std::error_code ec;
            if (!fsx::is_directory(dir, ec)) {
                return false;
            }
            for (const auto& entry : fsx::directory_iterator(dir, ec)) {
                if (!entry.is_regular_file(ec)) {
                    continue;
                }
                const std::string name = entry.path().filename().string();
                if (name.rfind("lib", 0) == 0
                    && (name.find(".dll") != std::string::npos
                        || name.find(".so") != std::string::npos
                        || name.find(".dylib") != std::string::npos)) {
                    return true;
                }
            }
            return false;
        };

        auto mxPath = findPluginDir("agentxx_mediaxx");
        if (hasLib(mxPath)) {
            auto mxInst = co_await ctx->pluginManager->loadPluginAsync(mxPath);
            XX_TEST_EXPECT_TRUE(mxInst != nullptr);
            if (mxInst) {
                constexpr const char* kMediaCaps[] = {
                    "plugin.agentxx_mediaxx.ffmpeg_path",
                    "plugin.agentxx_mediaxx.ffprobe_path",
                    "plugin.agentxx_mediaxx.execute_ffmpeg",
                    "plugin.agentxx_mediaxx.execute_ffprobe",
                    "plugin.agentxx_mediaxx.fftools_cancel",
                    "plugin.agentxx_mediaxx.audio_visualization",
                    "plugin.agentxx_mediaxx.analyse_audio_chorus",
                    "plugin.agentxx_mediaxx.analyse_picture_color",
                };
                for (const auto* name : kMediaCaps) {
                    XX_TEST_EXPECT_TRUE(ctx->pluginManager->hasCapability(name) > 0);
                }
                co_await ctx->pluginManager->unloadAsync("agentxx_mediaxx");
                XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_mediaxx") == nullptr);
                for (const auto* name : kMediaCaps) {
                    XX_TEST_EXPECT_EQ(ctx->pluginManager->hasCapability(name), 0);
                }
            }
        } else {
            TEST_SKIP << "[plugins] section 43b: agentxx_mediaxx not built, skipped" << std::endl;
        }

        auto ocrPath = findPluginDir("agentxx_paddle_ocr");
        if (hasLib(ocrPath)) {
            auto ocrInst = co_await ctx->pluginManager->loadPluginAsync(ocrPath);
            XX_TEST_EXPECT_TRUE(ocrInst != nullptr);
            if (ocrInst) {
                XX_TEST_EXPECT_TRUE(
                    ctx->pluginManager->hasCapability("plugin.agentxx_paddle_ocr.ocr") > 0
                );
                co_await ctx->pluginManager->unloadAsync("agentxx_paddle_ocr");
                XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_paddle_ocr") == nullptr);
                XX_TEST_EXPECT_EQ(
                    ctx->pluginManager->hasCapability("plugin.agentxx_paddle_ocr.ocr"),
                    0
                );
            }
        } else {
            TEST_SKIP << "[plugins] section 43b: agentxx_paddle_ocr not built, skipped" << std::endl;
        }
    } catch (const std::exception& e) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 43b. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_plugin_failed;
        TEST_FAIL << "[plugins] section 43b. threw an unknown exception" << std::endl;
    }

    ctx->pluginManager->shutdownAll();
    // 管理器先析构, 再停插件线程与工作池 (必须按这个顺序)
    ctx->pluginManager.reset();
    threads.stop();

    co_return TestResult{g_plugin_passed, g_plugin_failed};
}

} // namespace test
} // namespace agentxx
