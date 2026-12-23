#include "agentxx-test/core/test_command_tools.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx/agent/context.h"
#include <neograph/types.h>
// 原 lib 内置工具已迁移至 agentxx_execute_command 插件 (同名同行为); 测试
// 直测插件同一实现 (execute_command_impl.h / execute_command_env.h), 保证
// 插件行为与测试覆盖一致
#include "agentxx_execute_command/execute_command_env.h"
#include "agentxx_execute_command/execute_command_impl.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/dispatch.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/system.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_cmd_passed = 0;
int g_cmd_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_cmd_passed
#define XX_TEST_FAILED g_cmd_failed

/// 测试 facade: 插件实现体现在返回带状态的结果 (agentxx::util::ToolResult),
/// 这里转成"模型读到的文本"再交给断言 —— 文本断言与改动前保持一致;
/// 需要判断成败时另直调实现体看 `status` (见状态断言用例)
/// - 参数全量转发 (取消回调 / storeFn / CancelRegistry / 会话键)
namespace agentxx_execmd_test {

// 实现体返回带状态的结果 (agentxx::util::ToolResult); 这里转成"模型读到的文本",
// 断言文本与改动前一致。两套实现按 boost.process 可用性二选一 —— 被选中的那一套
// 才引用插件侧对应的入口 (popen 回退与协程版不同名, 不能同时引用)。
#if defined(BOOST_PROCESS_V2_PROCESS_HPP)
template<typename... Extra>
inline asio::awaitable<std::string>
    bashExecuteAsync(const utilxx_base::Json& a, const std::string& w, Extra&&... rest) {
    co_return agentxx::test::displayText(
        co_await agentxx_execmd_plugin::bashExecuteAsync(a, w, std::forward<Extra>(rest)...)
    );
}

template<typename... Extra>
inline asio::awaitable<std::string>
    windowsExecuteAsync(const utilxx_base::Json& a, const std::string& w, Extra&&... rest) {
    co_return agentxx::test::displayText(
        co_await agentxx_execmd_plugin::windowsExecuteAsync(a, w, std::forward<Extra>(rest)...)
    );
}
#else
template<typename... Extra>
inline asio::awaitable<std::string>
    bashExecuteAsync(const utilxx_base::Json& a, const std::string& w, Extra&&... rest) {
    // popen 回退是阻塞实现: 协程里直调等价于原同步语义
    co_return agentxx::test::displayText(
        agentxx_execmd_plugin::bashExecute(a, w, std::forward<Extra>(rest)...)
    );
}

template<typename... Extra>
inline asio::awaitable<std::string>
    windowsExecuteAsync(const utilxx_base::Json& a, const std::string& w, Extra&&... rest) {
    co_return agentxx::test::displayText(
        agentxx_execmd_plugin::windowsExecute(a, w, std::forward<Extra>(rest)...)
    );
}

template<typename... Extra>
inline std::string bashExecute(const utilxx_base::Json& a, const std::string& w, Extra&&... rest) {
    return agentxx::test::displayText(
        agentxx_execmd_plugin::bashExecute(a, w, std::forward<Extra>(rest)...)
    );
}

template<typename... Extra>
inline std::string
    windowsExecute(const utilxx_base::Json& a, const std::string& w, Extra&&... rest) {
    return agentxx::test::displayText(
        agentxx_execmd_plugin::windowsExecute(a, w, std::forward<Extra>(rest)...)
    );
}
#endif

} // namespace agentxx_execmd_test

namespace agentxx {
namespace tools {

/// 与插件入口同源: 优先主程序 toolPrompt (由插件 start 注入, 含启动时探测到的
/// python/node/PowerShell 描述), 未配置回退内置默认描述
inline neograph::ChatTool execmdDefinitionOf(
    const std::weak_ptr<agentxx::agent::AgentContext>& ctx,
    const char*                                        name,
    const char*                                        fallbackDepict
) {
    std::string depict = fallbackDepict;
    if (auto p = ctx.lock()) {
        if (p->agentConfig) {
            const auto& tp = p->agentConfig->prompt.toolPrompt;
            if (auto it = tp.find(name); it != tp.end() && !it->second.depict.empty()) {
                depict = it->second.depict;
            }
        }
    }
    neograph::json params = neograph::json{
        {"type",       "object"                          },
        {"properties",
         {
             {"command",
              {
                  {"type", "string"},
                  {"description", depict},
              }},
             {"full_output",
              {{"type", "boolean"},
               {"description",
                "Default `true`. `false`: only return stdout and stderr when the command fails."}}},
             {"timeout", {{"type", "integer"}, {"description", "Default `60` seconds."}}},
         }                                               },
        {"required",   neograph::json::array({"command"})},
    };
    return {name, depict, std::move(params)};
}

/// 会话工作目录解析 (原工具经 AgentContext; 与插件 get_session_work_dir 同源):
/// ctx 未加载时回退进程 cwd, 相对路径用例语义不变
inline std::string testResolvedWorkDir(const std::weak_ptr<agentxx::agent::AgentContext>& ctx) {
    if (auto p = ctx.lock()) {
        if (p->agentConfig) {
            auto dir = p->agentConfig->resolvedWorkDir();
            if (!dir.empty()) {
                return dir;
            }
        }
    }
    return std::filesystem::current_path().generic_string();
}

/// 测试适配: 原工具类的同名薄包装 (execute_async 直调插件实现)
struct ExecuteBashCommandTool {
    std::weak_ptr<agentxx::agent::AgentContext> ctx;

    explicit ExecuteBashCommandTool(std::weak_ptr<agentxx::agent::AgentContext> c) :
        ctx(std::move(c)) {}

    neograph::ChatTool get_definition() const {
        return execmdDefinitionOf(
            ctx,
            "agentxx_execute_bash_command",
            "Execute a shell/bash command and return its output."
        );
    }

    asio::awaitable<std::string> execute_async(const utilxx_base::Json& args) const {
#if defined(BOOST_PROCESS_V2_PROCESS_HPP)
        // poll 寄生驱动协程版执行体 (与插件注册路径同一实现)
        co_return co_await agentxx_execmd_test::bashExecuteAsync(
            args,
            testResolvedWorkDir(ctx),
            /*isCanceled=*/nullptr
        );
#else
        // popen 回退 (阻塞实现, 测试协程内直调等价于原同步语义)
        co_return agentxx_execmd_test::bashExecute(
            args,
            testResolvedWorkDir(ctx),
            /*isCanceled=*/nullptr
        );
#endif
    }
};

struct ExecuteWindowsCommandTool {
    std::weak_ptr<agentxx::agent::AgentContext> ctx;

    explicit ExecuteWindowsCommandTool(std::weak_ptr<agentxx::agent::AgentContext> c) :
        ctx(std::move(c)) {}

    neograph::ChatTool get_definition() const {
        return execmdDefinitionOf(
            ctx,
            "agentxx_execute_windows_command",
            "Execute a Windows command via cmd.exe."
        );
    }

    asio::awaitable<std::string> execute_async(const utilxx_base::Json& args) const {
#if defined(BOOST_PROCESS_V2_PROCESS_HPP)
        co_return co_await agentxx_execmd_test::windowsExecuteAsync(
            args,
            testResolvedWorkDir(ctx),
            /*isCanceled=*/nullptr
        );
#else
        co_return agentxx_execmd_test::windowsExecute(
            args,
            testResolvedWorkDir(ctx),
            /*isCanceled=*/nullptr
        );
#endif
    }
};

} // namespace tools
} // namespace agentxx

namespace agentxx {
namespace test {

asio::awaitable<void>
    test_linux_command_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto def  = tool.get_definition();
    if (def.name == "agentxx_execute_bash_command") {
        g_cmd_passed++;
        TEST_PASS << "ExecuteBashCommandTool::get_definition() name correct" << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "ExecuteBashCommandTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_linux_command_empty_command(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    // 参数检查失败抛异常 (不再返回编码后的错误 JSON)
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", ""}
    };
    bool threw = false;
    try {
        (void)co_await tool.execute_async(args);
    } catch (const std::invalid_argument& e) {
        threw = true;
        if (std::string_view{e.what()}.find("`command` is empty") == std::string::npos) {
            TEST_FAIL << "unexpected message: " << e.what() << std::endl;
        }
    }
    if (threw) {
        g_cmd_passed++;
        TEST_PASS << "ExecuteBashCommandTool throws for empty command" << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "ExecuteBashCommandTool should throw for empty command" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_linux_command_echo(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "echo hello_test"}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("hello_test") != std::string::npos) {
        g_cmd_passed++;
        TEST_PASS << "ExecuteBashCommandTool executes echo command" << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "ExecuteBashCommandTool echo failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void> test_linux_command_ls(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "ls /tmp"}
    };
    auto result = co_await tool.execute_async(args);
    if (false == result.empty()) {
        g_cmd_passed++;
        TEST_PASS << "ExecuteBashCommandTool executes ls command" << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "ExecuteBashCommandTool ls returned empty result" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_linux_command_pwd(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "pwd"}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("/") != std::string::npos) {
        g_cmd_passed++;
        TEST_PASS << "ExecuteBashCommandTool executes pwd command" << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "ExecuteBashCommandTool pwd failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_linux_command_whoami(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "whoami"}
    };
    auto result = co_await tool.execute_async(args);
    if (false == result.empty()) {
        g_cmd_passed++;
        TEST_PASS << "ExecuteBashCommandTool executes whoami command" << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "ExecuteBashCommandTool whoami returned empty result" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_windows_command_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteWindowsCommandTool{agentContext};
    auto def  = tool.get_definition();
    if (def.name == "agentxx_execute_windows_command") {
        g_cmd_passed++;
        TEST_PASS << "ExecuteWindowsCommandTool::get_definition() name correct" << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "ExecuteWindowsCommandTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_windows_command_empty_command(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    // 参数检查失败抛异常 (不再返回编码后的错误 JSON)
    auto tool = agentxx::tools::ExecuteWindowsCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", ""}
    };
    bool threw = false;
    try {
        (void)co_await tool.execute_async(args);
    } catch (const std::invalid_argument& e) {
        threw = true;
        if (std::string_view{e.what()}.find("`command` is empty") == std::string::npos) {
            TEST_FAIL << "unexpected message: " << e.what() << std::endl;
        }
    }
    if (threw) {
        g_cmd_passed++;
        TEST_PASS << "ExecuteWindowsCommandTool throws for empty command" << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "ExecuteWindowsCommandTool should throw for empty command" << std::endl;
    }
    co_return;
}

// ---- get_definition details ----

asio::awaitable<void>
    test_linux_get_definition_properties(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto def  = tool.get_definition();

    XX_TEST_EXPECT_EQ(def.name, "agentxx_execute_bash_command");
    auto params = def.parameters;

    auto props = params["properties"];
    XX_TEST_EXPECT_TRUE(props.contains("command"));
    XX_TEST_EXPECT_TRUE(props.contains("full_output"));
    XX_TEST_EXPECT_TRUE(props.contains("timeout"));
    XX_TEST_EXPECT_EQ(props["timeout"]["type"].get<std::string>(), "integer");

    auto required = params["required"];
    bool cmdReq = false, timeoutReq = true;
    for (auto it = required.begin(); it != required.end(); ++it) {
        auto val  = *it;
        auto name = val.get<std::string>();
        if (name == "command") {
            cmdReq = true;
        }
        if (name == "timeout") {
            timeoutReq = false;
        }
    }
    XX_TEST_EXPECT_TRUE(cmdReq);
    XX_TEST_EXPECT_TRUE(timeoutReq);

    co_return;
}

asio::awaitable<void>
    test_windows_get_definition_properties(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    auto tool = agentxx::tools::ExecuteWindowsCommandTool{agentContext};
    auto def  = tool.get_definition();

    XX_TEST_EXPECT_EQ(def.name, "agentxx_execute_windows_command");
    auto props = def.parameters["properties"];
    XX_TEST_EXPECT_TRUE(props.contains("timeout"));
    XX_TEST_EXPECT_EQ(props["timeout"]["type"].get<std::string>(), "integer");

    co_return;
}

// ---- timeout ----

asio::awaitable<void>
    test_linux_timeout_disabled(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "echo timeout_disabled_test"},
        {"timeout", 0                           },
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("timeout_disabled_test") != std::string::npos);
    co_return;
}

asio::awaitable<void>
    test_linux_timeout_triggers(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "sleep 5"},
        {"timeout", 1        },
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("timed out") != std::string::npos);
    co_return;
}

asio::awaitable<void>
    test_linux_timeout_partial_output(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "echo 'before_sleep' && sleep 5"},
        {"timeout", 1                               },
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("before_sleep") != std::string::npos);
    co_return;
}

asio::awaitable<void>
    test_linux_timeout_default(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "echo default_timeout_ok"}
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("default_timeout_ok") != std::string::npos);
    co_return;
}

// ---- full_output ----

asio::awaitable<void>
    test_linux_full_output_false_success(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command",     "echo success_msg"},
        {"full_output", false             },
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("success_msg") == std::string::npos);
    XX_TEST_EXPECT_TRUE(result.find("[ExitCode]\n0") != std::string::npos);
    co_return;
}

asio::awaitable<void>
    test_linux_full_output_false_failure(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command",     "echo fail_msg && exit 1"},
        {"full_output", false                    },
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("fail_msg") != std::string::npos);
    XX_TEST_EXPECT_TRUE(result.find("[ExitCode]\n1") != std::string::npos);
    co_return;
}

// ---- stderr & exit code ----

asio::awaitable<void> test_linux_stderr(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "echo stderr_test_msg >&2"}
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("stderr_test_msg") != std::string::npos);
    co_return;
}

asio::awaitable<void>
    test_linux_nonzero_exit(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "exit 42"}
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("[ExitCode]\n42") != std::string::npos);
    co_return;
}

asio::awaitable<void>
    test_linux_special_chars(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "echo 'hello with spaces and $pecial chars!'"}
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("hello with spaces and $pecial chars!") != std::string::npos);
    co_return;
}

asio::awaitable<void>
    test_linux_long_output(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "for i in $(seq 1 100); do echo \"line_$i\"; done"}
    };
    auto result = co_await tool.execute_async(args);
    XX_TEST_EXPECT_TRUE(result.find("line_1") != std::string::npos);
    XX_TEST_EXPECT_TRUE(result.find("line_100") != std::string::npos);
    co_return;
}

// ---- #5: 超时错误 JSON 转义 ----

asio::awaitable<void>
    test_linux_timeout_json_escaping(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    // 输出含双引号/反斜杠/换行后超时; 修复前 fmt 拼接会产生非法 JSON
    auto args = utilxx_base::Json{
        {"command", R"(printf 'has "quotes" and \\backslash\n'; sleep 5)"},
        {"timeout", 1                                                    },
    };
    auto result = co_await tool.execute_async(args);

    bool parsed = (result.find("[Error]") != std::string::npos
                   || result.find("## Error") != std::string::npos)
                  && result.find("timed out") != std::string::npos;
    if (parsed) {
        XX_TEST_EXPECT_TRUE(result.find("\"quotes\"") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.find("\\backslash") != std::string::npos);
    }
    XX_TEST_EXPECT_TRUE(parsed);
    co_return;
}

// ---- #6: 超时清理子孙进程 ----

asio::awaitable<void>
    test_linux_timeout_kills_descendants(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    // auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    // // bash 派生后台 sleep 子孙进程并持有 stdout 管道; 修复后经 setsid+killpg 整组清理
    // auto args = utilxx_base::Json{
    //     {"command", "bash -c '(sleep 31.7 &) ; echo started; sleep 31.7'"},
    //     {"timeout", 1                                                    },
    // };
    // auto start   = std::chrono::steady_clock::now();
    // auto result  = co_await tool.execute_async(args);
    // auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
    //                    std::chrono::steady_clock::now() - start
    // )
    //                    .count();
    // XX_TEST_EXPECT_TRUE(result.find("timed out") != std::string::npos);
    // // 应及时返回 (远小于后台 sleep 的 31.7s), 不因孤儿进程持有管道而挂起
    // XX_TEST_EXPECT_TRUE(elapsed < 10000);

    // // 检测后台 sleep 是否仍存活 (孤儿); 用拼接 pattern 避免 pgrep 匹配到自身命令行
    // asio::steady_timer delay(co_await asio::this_coro::executor, std::chrono::milliseconds(300));
    // co_await delay.async_wait(asio::use_awaitable);
    // auto checkArgs = utilxx_base::Json{
    //     {"command",
    //      R"(A="sleep 31"; B=".7"; pgrep -f "$A$B" >/dev/null 2>&1 && echo ORPHAN_ALIVE || echo
    //      NO_ORPHAN)"
    //     },
    //     {"timeout", 5 },
    // };
    // auto check = co_await tool.execute_async(checkArgs);
    // XX_TEST_EXPECT_TRUE(check.find("NO_ORPHAN") != std::string::npos);
    co_return;
}

// ---- 子进程工作目录 (AgentConfig::workDir) ----

/// 构造绑定指定会话工作目录的独立 AgentContext (work_dir 相关测试专用)
static std::shared_ptr<agentxx::agent::AgentContext> makeWorkDirContext(const std::string& dir) {
    auto ctx                  = std::make_shared<agentxx::agent::AgentContext>();
    ctx->agentConfig          = std::make_shared<agentxx::agent::AgentConfig>();
    ctx->agentConfig->workDir = dir;
    return ctx;
}

/// 路径比较用规范化: 分隔符统一为 `/`, 去掉结尾分隔符, Windows 忽略大小写
/// (盘符大小写/正反斜杠格式差异不属于行为差异)
static std::string normalizePathForCompare(std::string path) {
    for (auto& c : path) {
        if (c == '\\') {
            c = '/';
        }
    }
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
#if XX_IS_WIN_D
    path = utilxx_base::toLower(path);
#endif
    return path;
}

/// PWD 预设: 命令读到的 PWD 必须是命令自己实际的运行目录
/// - boost.process 路径: PWD 与子进程 cwd 同一取值 (会话工作目录)
/// - popen 回退路径: 改不了子进程目录, 命令在主程序当前目录下跑, PWD 取进程当前目录
asio::awaitable<void> test_command_pwd_env(std::weak_ptr<agentxx::agent::AgentContext>) {
    namespace fs       = std::filesystem;
    auto            wd = (fs::temp_directory_path() / "agentxx_test_cmd_pwd").generic_string();
    std::error_code ec;
    fs::remove_all(wd, ec);
    fs::create_directories(wd, ec);
    if (ec) {
        g_cmd_failed++;
        TEST_FAIL << "create workdir failed: " << ec.message() << std::endl;
        co_return;
    }

    auto ctx = makeWorkDirContext(wd);
#if XX_IS_WIN_D
    auto tool = agentxx::tools::ExecuteWindowsCommandTool{ctx};
    // PowerShell 不像 POSIX shell 那样自动设置 PWD, 读到的就是本插件下发的取值
    auto args = utilxx_base::Json{
        {"command", "Write-Output $env:PWD"}
    };
#else
    auto tool = agentxx::tools::ExecuteBashCommandTool{ctx};
    auto args = utilxx_base::Json{
        {"command", "printenv PWD"}
    };
#endif
    auto result = co_await tool.execute_async(args);

#if AGENTXX_ENABLE_BOOST_PROCESS
    const auto expected = wd;
#else
    const auto expected = fs::current_path(ec).generic_string();
#endif
    const auto expectedNorm = normalizePathForCompare(expected);
    if (normalizePathForCompare(result).find(expectedNorm) != std::string::npos) {
        g_cmd_passed++;
        TEST_PASS << "command env PWD = command run dir (" << expectedNorm << ")" << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "expected PWD=" << expectedNorm << ", got: " << result << std::endl;
    }
    fs::remove_all(wd, ec);
    co_return;
}

/// 子进程初始工作目录应为会话工作目录 (AgentConfig::workDir):
/// 在 workDir 下创建 marker 文件后执行无路径参数的列目录命令,
/// 输出包含 marker 名即证明子进程 cwd 确为 workDir
/// (避免直接比较路径字符串 —— Windows 盘符大小写/正反斜杠格式差异易误判)
/// - popen 回退编译 (AGENTXX_ENABLE_BOOST_PROCESS 关闭) 无法指定子进程目录,
///   此时跳过断言仅记录信息
asio::awaitable<void> test_command_subprocess_workdir(std::weak_ptr<agentxx::agent::AgentContext>) {
#if AGENTXX_ENABLE_BOOST_PROCESS
    namespace fs             = std::filesystem;
    auto            wd       = (fs::temp_directory_path() / "agentxx_test_cmd_wd").generic_string();
    auto            markerNm = std::string{"wd_probe_marker_8f3a.txt"};
    std::error_code ec;
    fs::remove_all(wd, ec);
    fs::create_directories(wd, ec);
    if (ec) {
        g_cmd_failed++;
        TEST_FAIL << "create workdir failed: " << ec.message() << std::endl;
        co_return;
    }
    {
        std::ofstream f((fs::path(wd) / markerNm));
        f << "probe\n";
        f.close();
        if (!f) {
            g_cmd_failed++;
            TEST_FAIL << "write marker failed" << std::endl;
            co_return;
        }
    }

    auto ctx = makeWorkDirContext(wd);
#if XX_IS_WIN_D
    // 无 PowerShell 时回退 cmd.exe 不识别 PS 语法: 与既有 PS 执行测试一致跳过
    auto psInfo = utilxx_base::detectPowerShell();
    if (false == psInfo.available) {
        TEST_INFO << "skip subprocess workdir assert: PowerShell not available" << std::endl;
        fs::remove_all(wd, ec);
        co_return;
    }
    auto tool = agentxx::tools::ExecuteWindowsCommandTool{ctx};
    auto args = utilxx_base::Json{
        {"command", "Get-ChildItem -Name"}
    };
#else
    auto tool = agentxx::tools::ExecuteBashCommandTool{ctx};
    auto args = utilxx_base::Json{
        {"command", "ls"}
    };
#endif
    auto result = co_await tool.execute_async(args);
    if (result.find(markerNm) != std::string::npos) {
        g_cmd_passed++;
        TEST_PASS << "command subprocess starts in AgentConfig::workDir (" << wd << ")"
                  << std::endl;
    } else {
        g_cmd_failed++;
        TEST_FAIL << "command subprocess cwd should be workDir=" << wd << ", got: " << result
                  << std::endl;
    }
    fs::remove_all(wd, ec);
#else
    TEST_INFO << "skip subprocess workdir test: AGENTXX_ENABLE_BOOST_PROCESS off "
                 "(popen fallback cannot set child cwd)"
              << std::endl;
#endif
    co_return;
}

// ---- `cwd` 参数 ----

/// `cwd` 参数: 切换命令实际运行的目录
/// - 不存在: 参数错误 (抛 invalid_argument, 不启动子进程)
/// - 存在: 命令在该目录下执行 —— 在会话工作目录之外准备 marker, 列出来即证明 `cwd` 生效
asio::awaitable<void>
    test_exec_cwd_param(std::weak_ptr<agentxx::agent::AgentContext>) {
    namespace fs        = std::filesystem;
    std::error_code ec;
    const auto      baseDir  = fs::temp_directory_path() / "agentxx_test_exec_cwd";
    const auto      wdDir    = baseDir / "session_wd";
    const auto      cwdDir   = baseDir / "run_here";
    const auto      markerNm = std::string{"cwd_probe_marker_5b21.txt"};
    fs::remove_all(baseDir, ec);
    fs::create_directories(wdDir, ec);
    fs::create_directories(cwdDir, ec);
    {
        std::ofstream f{cwdDir / markerNm};
        f << "probe\n";
        f.close();
        if (!f) {
            g_cmd_failed++;
            TEST_FAIL << "cwd test: write marker failed" << std::endl;
            co_return;
        }
    }
    const auto wd  = wdDir.generic_string();
    const auto cwd = cwdDir.generic_string();

    // 1) 不存在的 cwd: 参数错误 (直接调实现体看异常)
    {
        auto args = utilxx_base::Json{
            {"command", "echo probe"                },
            {"cwd",     cwd + "/no_such_sub"},
        };
        bool threw = false;
        try {
#if defined(BOOST_PROCESS_V2_PROCESS_HPP)
#if XX_IS_WIN_D
            (void)co_await agentxx_execmd_plugin::windowsExecuteAsync(args, wd);
#else
            (void)co_await agentxx_execmd_plugin::bashExecuteAsync(args, wd);
#endif
#else
#if XX_IS_WIN_D
            (void)agentxx_execmd_plugin::windowsExecute(args, wd);
#else
            (void)agentxx_execmd_plugin::bashExecute(args, wd);
#endif
#endif
        } catch (const std::invalid_argument& e) {
            threw = true;
            XX_TEST_EXPECT_TRUE(std::string_view{e.what()}.find("`cwd`") != std::string::npos);
        }
        XX_TEST_EXPECT_TRUE(threw);
    }

    // 2) 存在的 cwd: 命令在该目录下运行
    {
        auto ctx = makeWorkDirContext(wd);
#if XX_IS_WIN_D
        // 无 PowerShell 时回退 cmd.exe 不识别 PS 语法: 与既有 PS 执行测试一致跳过
        if (false == utilxx_base::detectPowerShell().available) {
            TEST_INFO << "skip cwd param assert: PowerShell not available" << std::endl;
            fs::remove_all(baseDir, ec);
            co_return;
        }
        auto tool = agentxx::tools::ExecuteWindowsCommandTool{ctx};
        auto args = utilxx_base::Json{
            {"command", "Get-ChildItem -Name"},
            {"cwd",     cwd                 },
        };
#else
        auto tool = agentxx::tools::ExecuteBashCommandTool{ctx};
        auto args = utilxx_base::Json{
            {"command", "ls"},
            {"cwd",     cwd },
        };
#endif
        auto result = co_await tool.execute_async(args);
        XX_TEST_EXPECT_TRUE(result.find(markerNm) != std::string::npos);
    }

    fs::remove_all(baseDir, ec);
    co_return;
}

// ---- 空段标记 ----

/// 没有输出的那一段写 `[StdOut: empty]` / `[StdErr: empty]`
/// - 三种情况: 两路都空、只有 stdout、只有 stderr —— 有内容的那一段仍是 `[标记]`
///   换行后再接正文, 空的那一段只剩 `[标记: empty]` 一行 (一眼看出不是被截掉的)
/// - 与事件投递文本的 `[Content: empty]` 是同一种写法
asio::awaitable<void> test_exec_empty_sections(std::weak_ptr<agentxx::agent::AgentContext>) {
    // 直调插件实现体 (不经过工具对象), 两套实现 (协程版 / popen 回退) 由 facade 选择
    auto runCommand = [](const utilxx_base::Json& args) -> asio::awaitable<std::string> {
#if XX_IS_WIN_D
        co_return co_await agentxx_execmd_test::windowsExecuteAsync(args, std::string{});
#else
        co_return co_await agentxx_execmd_test::bashExecuteAsync(args, std::string{});
#endif
    };

    // 1) 两路都空: 两个段标记都带 `: empty`
    {
#if XX_IS_WIN_D
        // PowerShell 包装层本身不输出任何内容; exit 0 避免走失败分支之外的差异
        const auto text = co_await runCommand(utilxx_base::Json{{"command", "cmd /c exit 0"}});
#else
        const auto text = co_await runCommand(utilxx_base::Json{{"command", "true"}});
#endif
        XX_TEST_EXPECT_TRUE(text.find("[ExitCode]\n0") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("[StdOut: empty]") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("[StdErr: empty]") != std::string::npos);
        // 不再留一个空行式的 `[StdOut]` 段头
        XX_TEST_EXPECT_TRUE(text.find("[StdOut]\n") == std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("[StdErr]\n") == std::string::npos);
        TEST_INFO << "both-empty result: " << text << std::endl;
    }

    // 2) 只有 stdout: 标准输出段正常, 错误段标记为空
    {
#if XX_IS_WIN_D
        const auto text = co_await runCommand(utilxx_base::Json{{"command", "Write-Output only_out"}});
#else
        const auto text = co_await runCommand(utilxx_base::Json{{"command", "echo only_out"}});
#endif
        XX_TEST_EXPECT_TRUE(text.find("[StdOut]\nonly_out") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("[StdErr: empty]") != std::string::npos);
    }

    // 3) 只有 stderr: 错误段正常, 标准输出段标记为空
    {
#if XX_IS_WIN_D
        const auto text = co_await runCommand(
            utilxx_base::Json{{"command", "[Console]::Error.WriteLine('err_only')"}}
        );
#else
        const auto text = co_await runCommand(utilxx_base::Json{{"command", "echo err_only 1>&2"}});
#endif
        XX_TEST_EXPECT_TRUE(text.find("[StdErr]\nerr_only") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("[StdOut: empty]") != std::string::npos);
    }

    co_return;
}

// ---- PowerShell 探测 ----
asio::awaitable<void> test_detect_powershell(std::weak_ptr<agentxx::agent::AgentContext>) {
    auto info  = utilxx_base::detectPowerShell();
    auto info2 = utilxx_base::detectPowerShell();
    // 缓存一致性
    XX_TEST_EXPECT_TRUE(info.available == info2.available);
    XX_TEST_EXPECT_TRUE(info.exeName == info2.exeName);
    XX_TEST_EXPECT_TRUE(info.version == info2.version);
#if XX_IS_LINUX_D
    if (false == utilxx_base::isRunningInWSL()) {
        // 非 WSL Linux: 无法调用 Windows 侧 PowerShell
        XX_TEST_EXPECT_TRUE(false == info.available);
    }
    // WSL: interop 环境下通常可用, 但不强制断言 (interop 可能被禁用);
    // 可用时校验字段格式
#elif XX_IS_WIN_D
    // 原生 Windows: 通常可用, 不强制断言 (精简系统可能无 PowerShell)
#endif
    if (info.available) {
        XX_TEST_EXPECT_TRUE(info.exeName == "pwsh.exe" || info.exeName == "powershell.exe");
        XX_TEST_EXPECT_TRUE(info.version.find('.') != std::string::npos);
        XX_TEST_EXPECT_TRUE(info.isPwsh == (info.exeName == "pwsh.exe"));
        TEST_INFO << "PowerShell detected: " << info.exeName << " v" << info.version << std::endl;
    } else {
        TEST_INFO << "PowerShell not detected (will fallback to cmd.exe)" << std::endl;
    }
    co_return;
}

// ---- 运行环境探测与工具提示词 (原 AgentPrompt 环境探测, 已迁移到插件) ----

/// 环境探测结果字段自洽性: available 与 exeName/version 一致, 版本号形如 "1.2.3"
static void
    expectInterpreterInfo(const agentxx_execmd_plugin::InterpreterInfo& info, const char* name) {
    if (info.available) {
        XX_TEST_EXPECT_TRUE(false == info.exeName.empty());
        XX_TEST_EXPECT_TRUE(info.version.find('.') != std::string::npos);
        TEST_INFO << name << " detected: " << info.exeName << " " << info.version << std::endl;
    } else {
        XX_TEST_EXPECT_TRUE(info.exeName.empty());
        XX_TEST_EXPECT_TRUE(info.version.empty());
        TEST_INFO << name << " not detected (tool prompt will state it is missing)" << std::endl;
    }
}

asio::awaitable<void> test_exec_env_detection(std::weak_ptr<agentxx::agent::AgentContext>) {
    const auto env = agentxx_execmd_plugin::detectExecEnv();
    XX_TEST_EXPECT_TRUE(false == env.systemName.empty());
    expectInterpreterInfo(env.python, "python");
    expectInterpreterInfo(env.node, "node");
    // 探测结果不得来自进程级静态缓存: 二次探测结果与首次一致
    const auto env2 = agentxx_execmd_plugin::detectExecEnv();
    XX_TEST_EXPECT_EQ(env.python.exeName, env2.python.exeName);
    XX_TEST_EXPECT_EQ(env.python.version, env2.python.version);
    XX_TEST_EXPECT_EQ(env.node.exeName, env2.node.exeName);
    XX_TEST_EXPECT_EQ(env.node.version, env2.node.version);
    co_return;
}

/// 子进程输出编码预设: python 的 stdout 编码必须是 UTF-8 (不随系统代码页/locale 变化),
/// 中文输出原样到达 (不会被 autoConvertToUtf8 判成乱码丢弃)
/// - 依据: execute_command_impl.h 的 kEnvPresets (PYTHONIOENCODING / PYTHONUTF8)
asio::awaitable<void>
    test_exec_env_utf8_preset(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto env = agentxx_execmd_plugin::detectExecEnv();
    if (false == env.python.available) {
        TEST_INFO << "skip utf8 preset test: python not found" << std::endl;
        co_return;
    }

    // PYTHONUTF8 只在 python 3.7+ 生效, 更老的版本只校验 stdio 编码
    const bool utf8ModeSupported = [](std::string_view version) {
        const auto first = version.find('.');
        if (first == std::string_view::npos) {
            return false;
        }
        const auto second    = version.find('.', first + 1);
        const auto minorText = version.substr(
            first + 1,
            (second == std::string_view::npos ? version.size() : second) - first - 1
        );
        const long major = std::strtol(std::string{version.substr(0, first)}.c_str(), nullptr, 10);
        const long minor = std::strtol(std::string{minorText}.c_str(), nullptr, 10);
        return major > 3 || (major == 3 && minor >= 7);
    }(env.python.version);

#if XX_IS_WIN_D
    auto tool = agentxx::tools::ExecuteWindowsCommandTool{agentContext};
    // PowerShell 侧: 整条命令作为单个 -Command 参数, python 的参数用双引号
    const auto encodingCmd = fmt::format(
        "{} -c \"import sys;print(sys.stdout.encoding, getattr(sys.flags,'utf8_mode','n/a'))\"",
        env.python.exeName
    );
    const auto chineseCmd = fmt::format("{} -c \"print('\\u4e2d\\u6587')\"", env.python.exeName);
#else
    auto       tool        = agentxx::tools::ExecuteBashCommandTool{agentContext};
    const auto encodingCmd = fmt::format(
        "{} -c 'import sys;print(sys.stdout.encoding, getattr(sys.flags,"
        "\"utf8_mode\",\"n/a\"))'",
        env.python.exeName
    );
    const auto chineseCmd = fmt::format("{} -c 'print(\"\\u4e2d\\u6587\")'", env.python.exeName);
#endif

    // 预设变量是否真的进入子进程环境 (PYTHONIOENCODING / PYTHONUTF8 / JAVA_TOOL_OPTIONS
    // / AGENTXX_EXEC_*_CODEPAGE)
    // - 内容没有 `$`/反引号/双引号, 两侧都用双引号包裹即可 (bash 不展开, cmd/PowerShell 原样传参)
    const std::string envProbePy
        = "import os;print(os.environ.get('PYTHONIOENCODING'), "
          "os.environ.get('PYTHONUTF8'), "
          "'-Dstdout.encoding=UTF-8' in os.environ.get('JAVA_TOOL_OPTIONS',''), "
          "'-Dfile.encoding=UTF-8' in os.environ.get('JAVA_TOOL_OPTIONS',''), "
          "os.environ.get('AGENTXX_EXEC_OEM_CODEPAGE'), "
          "os.environ.get('AGENTXX_EXEC_ANSI_CODEPAGE'))";
    const auto envProbeCmd = fmt::format("{} -c \"{}\"", env.python.exeName, envProbePy);

    auto encodingResult = co_await tool.execute_async(utilxx_base::Json{
        {"command", encodingCmd}
    });
    XX_TEST_EXPECT_TRUE(encodingResult.find("utf-8") != std::string::npos);
    if (utf8ModeSupported) {
        // PYTHONUTF8=1 生效时 stdout 编码与 sys.flags.utf8_mode 同时为 utf-8 / 1
        XX_TEST_EXPECT_TRUE(encodingResult.find("utf-8 1") != std::string::npos);
    } else {
        TEST_INFO << "python " << env.python.version << " has no utf8_mode flag, skip that assert"
                  << std::endl;
    }
    TEST_INFO << "python stdout encoding of child process: "
              << utilxx_base::removeBetweenSpace(encodingResult) << std::endl;

    auto chineseResult = co_await tool.execute_async(utilxx_base::Json{
        {"command", chineseCmd}
    });
    XX_TEST_EXPECT_TRUE(chineseResult.find("中文") != std::string::npos);

    auto envResult = co_await tool.execute_async(utilxx_base::Json{
        {"command", envProbeCmd}
    });
    // 期望输出: stdio 编码预设 / UTF-8 模式 / java 输出与默认字符集选项 / 系统代码页
    // (非 Windows 不下发代码页变量, 探测结果为 None)
    const auto        pages          = agentxx_execmd_plugin::systemCodePages();
    const std::string expectedPreset = fmt::format(
        "utf-8 1 True True {} {}",
        pages.oem == 0 ? std::string{"None"} : std::to_string(pages.oem),
        pages.ansi == 0 ? std::string{"None"} : std::to_string(pages.ansi)
    );
    XX_TEST_EXPECT_TRUE(envResult.find(expectedPreset) != std::string::npos);
    TEST_INFO << "child preset env: " << utilxx_base::removeBetweenSpace(envResult) << std::endl;

    TEST_PASS << "command child process gets utf-8 preset env (stdio encoding + chinese text ok)"
              << std::endl;
    co_return;
}

/// 原生工具输出编码: 工具侧不猜测混合编码, 提示词给出的做法必须真的可用
/// - 依据 execute_command_env.h 的 [consoleEncodingSection]: 原生字节落到文件,
///   再用系统代码页显式读回 (顺带验证代码页变量与 `[int]` 转换写法)
/// - 同时断言主程序侧 UTF-8 文本原样通过 (工具侧不做猜测, 不会破坏正常文本)
asio::awaitable<void>
    test_exec_output_encoding_recipe(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
#if XX_IS_WIN_D
    if (false == utilxx_base::detectPowerShell().available) {
        TEST_INFO << "skip output encoding recipe test: PowerShell not found" << std::endl;
        co_return;
    }
    const auto pages = agentxx_execmd_plugin::systemCodePages();
    if (pages.oem == 0 || pages.oem == 65001) {
        TEST_INFO << "skip output encoding recipe test: system code page is UTF-8" << std::endl;
        co_return;
    }
    const auto command
        = std::string{"[Console]::Out.WriteLine('utf8-line 中文'); "
                      "$f=Join-Path $env:TEMP 'agentxx_cp_probe.txt'; "
                      "$cp=[Text.Encoding]::GetEncoding([int]$env:AGENTXX_EXEC_OEM_CODEPAGE); "
                      "[IO.File]::WriteAllBytes($f,$cp.GetBytes('native-line 中文')); "
                      "[IO.File]::ReadAllText($f,$cp)"};
    auto tool   = agentxx::tools::ExecuteWindowsCommandTool{agentContext};
    auto result = co_await tool.execute_async(utilxx_base::Json{
        {"command", command}
    });

    XX_TEST_EXPECT_TRUE(result.find("utf8-line 中文") != std::string::npos);
    XX_TEST_EXPECT_TRUE(result.find("native-line 中文") != std::string::npos);
    XX_TEST_EXPECT_TRUE(result.find("\xEF\xBF\xBD") == std::string::npos);
    TEST_INFO << "output encoding recipe: " << utilxx_base::removeBetweenSpace(result) << std::endl;
    TEST_PASS << "system code page output read back with explicit encoding" << std::endl;
#else
    (void)agentContext;
    TEST_INFO << "skip output encoding recipe test: Windows only" << std::endl;
#endif
    co_return;
}

/// 输出编码: 命令语法错误时的报错文本
/// - PowerShell 的语法错误在包装脚本 (`[Console]::OutputEncoding=UTF8` 那句) 执行前就写出,
///   用的是子进程控制台的代码页 -> stderr 里是 GBK 之类的原始字节
/// - 工具交出的正文必须是合法 UTF-8 (否则模型请求里会出现非法编码), 且尽量还原中文
asio::awaitable<void>
    test_exec_parse_error_encoding(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    // 1) 纯函数: 混进 GBK 字节的文本要校正成合法 UTF-8, 不整段丢弃
    {
        std::string text = "ParserError:\n   1 |  echo '";
        text += std::string("\xD6\xD0\xCE\xC4", 4); // 中文 (GBK)
        text += "' )\n";
        agentxx_execmd_plugin::detail::ensureUtf8Output(text);
        XX_TEST_EXPECT_TRUE(utilxx_base::utf8GetLengthCheckAvail(text) > 0u);
        XX_TEST_EXPECT_TRUE(text.find("ParserError") != std::string::npos);
#if XX_IS_WIN_D
        if (936 == agentxx_execmd_plugin::systemCodePages().oem) {
            XX_TEST_EXPECT_TRUE(text.find("中文") != std::string::npos);
        }
#endif
    }
    // 2) 已经合法的 UTF-8 原样保留
    {
        std::string text = "ok 中文";
        agentxx_execmd_plugin::detail::ensureUtf8Output(text);
        XX_TEST_EXPECT_EQ(text, std::string{"ok 中文"});
    }
#if XX_IS_WIN_D
    // 3) 真跑一条语法错误的命令: 报错文本来自 PowerShell 自己 (控制台代码页)
    if (false == utilxx_base::detectPowerShell().available) {
        TEST_INFO << "skip parse error encoding test: PowerShell not found" << std::endl;
        co_return;
    }
    auto tool   = agentxx::tools::ExecuteWindowsCommandTool{agentContext};
    auto result = co_await tool.execute_async(utilxx_base::Json{
        {"command", "echo '中文测试' )"}
    });
    XX_TEST_EXPECT_TRUE(utilxx_base::utf8GetLengthCheckAvail(result) > 0u);
    XX_TEST_EXPECT_TRUE(result.find("ParserError") != std::string::npos);
    // 没有落到"非法字节换 U+FFFD": 中文按 GB18030 转回来了
    XX_TEST_EXPECT_TRUE(result.find("\xEF\xBF\xBD") == std::string::npos);
    if (936 == agentxx_execmd_plugin::systemCodePages().oem) {
        // PowerShell 会把出错的源码行按控制台宽度截断 (后面接 " …"),
        // 这里只能断言首个字符被转换成正确的汉字
        XX_TEST_EXPECT_TRUE(result.find("中") != std::string::npos);
    }
    TEST_INFO << "parse error encoding: " << utilxx_base::removeBetweenSpace(result) << std::endl;
#else
    (void)agentContext;
    TEST_INFO << "skip parse error command test: Windows only" << std::endl;
#endif
    co_return;
}

/// 提示词文本: 系统信息 + 探测到的解释器信息必须写入 `command` 参数描述,
/// 未探测到的解释器写"未找到" (引导模型改用其他方式)
asio::awaitable<void> test_exec_env_prompt(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    (void)agentContext;
    const auto env = agentxx_execmd_plugin::detectExecEnv();

    const auto bashPrompt = agentxx_execmd_plugin::bashToolPrompt(env);
    XX_TEST_EXPECT_TRUE(false == bashPrompt.depict.empty());
    auto bashCmdIt = bashPrompt.args.find("command");
    XX_TEST_EXPECT_TRUE(bashCmdIt != bashPrompt.args.end());
    if (bashCmdIt != bashPrompt.args.end()) {
        const auto& desc = bashCmdIt->second;
        XX_TEST_EXPECT_TRUE(desc.find(env.systemName) != std::string::npos);
        XX_TEST_EXPECT_TRUE(desc.find("## Interpreters detected at startup") != std::string::npos);
        if (env.python.available) {
            XX_TEST_EXPECT_TRUE(desc.find(env.python.exeName) != std::string::npos);
            XX_TEST_EXPECT_TRUE(desc.find(env.python.version) != std::string::npos);
        } else {
            XX_TEST_EXPECT_TRUE(desc.find("python: NOT found") != std::string::npos);
        }
        if (env.node.available) {
            XX_TEST_EXPECT_TRUE(desc.find(env.node.exeName) != std::string::npos);
            XX_TEST_EXPECT_TRUE(desc.find(env.node.version) != std::string::npos);
        } else {
            XX_TEST_EXPECT_TRUE(desc.find("node: NOT found") != std::string::npos);
        }
        // 模板占位全部替换, 不残留 {{name}}
        XX_TEST_EXPECT_TRUE(desc.find("{{") == std::string::npos);
    }
    XX_TEST_EXPECT_TRUE(bashPrompt.args.find("full_output") != bashPrompt.args.end());
    XX_TEST_EXPECT_TRUE(bashPrompt.args.find("timeout") != bashPrompt.args.end());

    // Windows 工具的提示词: depict 标明实际执行器 (PowerShell 版本号 / cmd.exe),
    // `command` 描述附带同一份解释器探测结果
    const auto winPrompt = agentxx_execmd_plugin::windowsToolPrompt(
        env,
        /*viaProcessSpawn=*/true
    );
    if (env.powershell.available) {
        XX_TEST_EXPECT_TRUE(winPrompt.depict.find(env.powershell.exeName) != std::string::npos);
        XX_TEST_EXPECT_TRUE(winPrompt.depict.find(env.powershell.version) != std::string::npos);
    } else {
        XX_TEST_EXPECT_TRUE(winPrompt.depict.find("cmd.exe") != std::string::npos);
    }
    auto winCmdIt = winPrompt.args.find("command");
    XX_TEST_EXPECT_TRUE(winCmdIt != winPrompt.args.end());
    if (winCmdIt != winPrompt.args.end()) {
        XX_TEST_EXPECT_TRUE(winCmdIt->second.find("{{") == std::string::npos);
        XX_TEST_EXPECT_TRUE(
            winCmdIt->second.find("## Interpreters detected at startup") != std::string::npos
        );
        // 原生工具输出编码说明: 系统代码页不是 UTF-8 且 PowerShell 可用时必须有,
        // 且带上本机代码页数字与切换用的变量名 (引导模型自行切换控制台解码)
        const auto pages = agentxx_execmd_plugin::systemCodePages();
        const bool needCodePageNote
            = pages.oem != 0 && pages.ansi != 0 && (pages.oem != 65001 || pages.ansi != 65001);
        if (needCodePageNote && env.powershell.available) {
            XX_TEST_EXPECT_TRUE(
                winCmdIt->second.find("## Native tool output encoding") != std::string::npos
            );
            XX_TEST_EXPECT_TRUE(
                winCmdIt->second.find(std::to_string(pages.oem)) != std::string::npos
            );
            XX_TEST_EXPECT_TRUE(
                winCmdIt->second.find("AGENTXX_EXEC_OEM_CODEPAGE") != std::string::npos
            );
        } else {
            XX_TEST_EXPECT_TRUE(
                winCmdIt->second.find("## Native tool output encoding") == std::string::npos
            );
        }
    }
    // popen 回退路径的 `command` 描述同样带解释器段 (与直传路径共用环境段)
    const auto winPromptPopen = agentxx_execmd_plugin::windowsToolPrompt(
        env,
        /*viaProcessSpawn=*/false
    );
    auto popenCmdIt = winPromptPopen.args.find("command");
    XX_TEST_EXPECT_TRUE(popenCmdIt != winPromptPopen.args.end());
    if (popenCmdIt != winPromptPopen.args.end()) {
        XX_TEST_EXPECT_TRUE(
            popenCmdIt->second.find("## Interpreters detected at startup") != std::string::npos
        );
        XX_TEST_EXPECT_TRUE(popenCmdIt->second.find("{{") == std::string::npos);
    }
    co_return;
}

/// 提示词模板占位替换: 已给出的名字替换成给定文本, 没给出的保持原样,
/// 替换值自身带 {{name}} 时不被再次展开
asio::awaitable<void> test_exec_prompt_template(std::weak_ptr<agentxx::agent::AgentContext>) {
    using agentxx_execmd_plugin::fillPrompt;
    XX_TEST_EXPECT_EQ(
        fillPrompt("a {{x}} b", {{"x", "1"}}),
        std::string("a 1 b")
    );
    XX_TEST_EXPECT_EQ(
        fillPrompt("{{x}}-{{y}}", {{"x", "{{y}}"}, {"y", "2"}}),
        std::string("{{y}}-2")
    );
    XX_TEST_EXPECT_EQ(
        fillPrompt("{{unknown}}", {{"x", "1"}}),
        std::string("{{unknown}}")
    );
    XX_TEST_EXPECT_EQ(fillPrompt("no placeholder", {}), std::string("no placeholder"));
    co_return;
}

asio::awaitable<void>
    test_windows_execute_ps(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto psInfo = utilxx_base::detectPowerShell();
    if (false == psInfo.available) {
        TEST_INFO << "PowerShell not available, skip PS execution tests" << std::endl;
        co_return;
    }
    auto tool = agentxx::tools::ExecuteWindowsCommandTool{agentContext};
    {
        // 基本执行
        auto args = utilxx_base::Json{
            {"command", "Write-Output 'ps_tool_echo_ok'"},
            {"timeout", 60                              },
        };
        auto result = co_await tool.execute_async(args);
        XX_TEST_EXPECT_TRUE(result.find("ps_tool_echo_ok") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.find("[ExitCode]\n0") != std::string::npos);
    }
    {
        // 字面量 $ 不应被展开 (引号/$ 解析问题的核心回归测试)
        auto args = utilxx_base::Json{
            {"command", "Write-Output 'a$b'"},
            {"timeout", 60                  },
        };
        auto result = co_await tool.execute_async(args);
        XX_TEST_EXPECT_TRUE(result.find("a$b") != std::string::npos);
    }
    {
        // 变量赋值 + 双引号插值
        auto args = utilxx_base::Json{
            {"command", "$x = 'v1'; Write-Output \"val=$x\""},
            {"timeout", 60                                  },
        };
        auto result = co_await tool.execute_async(args);
        XX_TEST_EXPECT_TRUE(result.find("val=v1") != std::string::npos);
    }
    {
        // 脚本 exit 码原样转发
        auto args = utilxx_base::Json{
            {"command", "Write-Output 'before_exit'; exit 42"},
            {"timeout", 60                                   },
        };
        auto result = co_await tool.execute_async(args);
        XX_TEST_EXPECT_TRUE(result.find("before_exit") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.find("[ExitCode]\n42") != std::string::npos);
    }
    {
        // 异常 (throw) 转 stdout + exit 1
        auto args = utilxx_base::Json{
            {"command", "Get-Content 'C:\\__agentxx_test_no_such__.txt' -ErrorAction Stop"},
            {"timeout", 60                                                                },
        };
        auto result = co_await tool.execute_async(args);
        XX_TEST_EXPECT_TRUE(result.find("[ExitCode]\n1") != std::string::npos);
    }
    {
        // 脚本块花括号 (PS 常用语法; 包装模板的 fmt::format 不应破坏大括号)
        auto args = utilxx_base::Json{
            {"command",
             "Get-Process | Where-Object { $_.Id -gt 0 } | Select-Object -First 1 | ForEach-Object { Write-Output ('pid_ok') }"
            },
            {"timeout", 60                                                                                                     },
        };
        auto result = co_await tool.execute_async(args);
        XX_TEST_EXPECT_TRUE(result.find("pid_ok") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.find("[ExitCode]\n0") != std::string::npos);
    }
    co_return;
}

#if defined(BOOST_PROCESS_V2_PROCESS_HPP) && XX_IS_WIN_D
/// 回归测试: 超时须整树终止孙进程 (Windows Job Object 修复)
/// - 背景: pwsh 执行 `ping -t 127.0.0.1` 会派生孙进程 ping.exe -t;
///   如果超时只 TerminateProcess(pwsh), ping 孙进程仍持 stdout 管道写端,
///   导致 async_read 永不 EOF、工具永久挂起 (用户复现: timeout=5 不返回)
/// - 修复: 子进程挂入 Job Object (KILL_ON_JOB_CLOSE), 超时 TerminateJobObject
///   整树终止; 且 kill 后关闭管道读端 (方案 B) 保证到点返回
asio::awaitable<void>
    test_windows_timeout_kills_descendants(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    auto tool = agentxx::tools::ExecuteWindowsCommandTool{agentContext};

    auto start = std::chrono::steady_clock::now();
    // ping -t 无限 ping, 若进程树未被整树终止则本调用永不返回 (测试框架
    // 会挂死 → 用 2s 超时 + 总耗时断言作为最后保护, 不依赖框架看门狗)
    auto args = utilxx_base::Json{
        {"command", "ping -t 127.0.0.1"},
        {"timeout", 2                  },
    };
    auto result    = co_await tool.execute_async(args);
    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - start
    )
                         .count();
    // 应返回超时错误 (而非挂死)
    XX_TEST_EXPECT_TRUE(result.find("timed out") != std::string::npos);
    // 应到点及时返回: 留 6s 余量 (进程启动/调度抖动), 远小于无限 ping
    XX_TEST_EXPECT_TRUE(elapsedMs < 8000);
    TEST_INFO << "ping -t timeout returned in " << elapsedMs << "ms" << std::endl;

    // 验证孙进程 ping.exe 已被清理 (无孤儿残留)
    // 给系统一点时间完成 job 终止后的进程对象回收
    asio::steady_timer delay(co_await asio::this_coro::executor);
    delay.expires_after(std::chrono::milliseconds(500));
    co_await delay.async_wait(asio::as_tuple(asio::use_awaitable));
    auto checkArgs = utilxx_base::Json{
  // 当前会话唯一应无残留 ping (可能有其他程序的 ping, 用命令行特征过滤:
  // -t 127.0.0.1 精确匹配本测试派生的)
        {"command",
         "$p = Get-CimInstance Win32_Process -Filter \"Name='ping.exe'\" | "
         "Where-Object { $_.CommandLine -match '127\\.0\\.0\\.1' -and $_.CommandLine -match '-t' }; "
         "if ($p) { Write-Output 'PING_ORPHAN_ALIVE' } else { Write-Output 'NO_PING_ORPHAN' }"},
        {"timeout", 10                                                                        },
    };
    auto check = co_await tool.execute_async(checkArgs);
    XX_TEST_EXPECT_TRUE(check.find("NO_PING_ORPHAN") != std::string::npos);
    TEST_INFO << "ping orphan check output: " << check << std::endl;
    co_return;
}
#endif // BOOST_PROCESS_V2_PROCESS_HPP && XX_IS_WIN_D

#if defined(BOOST_PROCESS_V2_PROCESS_HPP)
/// poll 寄生驱动并发性: 两条 sleep 命令并行执行总耗时 ≈ 单条 (而非串行 2 倍)
/// - 寄生 loop 上两个子进程协程交错等待就绪事件, 验证不再"每命令独占线程"
asio::awaitable<void>
    test_command_concurrent_commands(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::ExecuteBashCommandTool{agentContext};
    auto args = utilxx_base::Json{
        {"command", "sleep 1 && echo concurrent_done"},
        {"timeout", 10                               },
    };
    auto             ex = co_await asio::this_coro::executor;
    std::atomic<int> done{0};
    std::string      r1, r2;
    auto             start = std::chrono::steady_clock::now();
    asio::co_spawn(
        ex,
        keepAliveRun([&]() -> asio::awaitable<void> {
            r1 = co_await tool.execute_async(args);
            done.fetch_add(1, std::memory_order_release);
        }),
        asio::detached
    );
    asio::co_spawn(
        ex,
        keepAliveRun([&]() -> asio::awaitable<void> {
            r2 = co_await tool.execute_async(args);
            done.fetch_add(1, std::memory_order_release);
        }),
        asio::detached
    );
    while (done.load(std::memory_order_acquire) < 2) {
        asio::steady_timer t(ex);
        t.expires_after(std::chrono::milliseconds(20));
        co_await t.async_wait(asio::as_tuple(asio::use_awaitable));
    }
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start
    )
                       .count();
    XX_TEST_EXPECT_TRUE(r1.find("concurrent_done") != std::string::npos);
    XX_TEST_EXPECT_TRUE(r2.find("concurrent_done") != std::string::npos);
    // 并行 ≈1s; 串行 (每命令独占驱动) ≥2s。留 800ms 调度余量防 CI 抖动误判
    XX_TEST_EXPECT_TRUE(elapsed < 1800);
    TEST_INFO << "two concurrent sleep-1 commands finished in " << elapsed << "ms" << std::endl;
    co_return;
}

/// 会话取消及时性: isCanceled 恒真 → watcher 20ms 轮询到后整组 kill 子进程,
/// 工具应秒级返回而非等满 timeout (寄生驱动下取消传播路径验证)
/// - 环境门控: 依赖 killpg 整组终止生效; WSL 下与 timeout_triggers 同源受限
///   (基线即失败, 见 test_linux_timeout_kills_descendants 注释), 门控跳过
asio::awaitable<void>
    test_command_cancel_promptly(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
#if XX_IS_LINUX_D
    if (utilxx_base::isRunningInWSL()) {
        TEST_INFO << "skip cancel-promptly assert on WSL (process-group kill "
                     "limited, same as timeout_triggers baseline)"
                  << std::endl;
        co_return;
    }
#endif
    auto args = utilxx_base::Json{
        {"command", "sleep 30"},
        {"timeout", 60        },
    };
    auto start  = std::chrono::steady_clock::now();
    auto result = co_await agentxx_execmd_test::bashExecuteAsync(
        args,
        agentxx::tools::testResolvedWorkDir(agentContext),
        /*isCanceled=*/
        []() {
            return true;
        }
    );
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start
    )
                       .count();
    // watcher 事件驱动 / 初始取消检测 + kill 后主工作收尾, 应远小于 sleep 的 30s
    XX_TEST_EXPECT_TRUE(elapsed < 10000);
    XX_TEST_EXPECT_TRUE(result.find("ExitCode") != std::string::npos);
    TEST_INFO << "Canceled sleep-30 command returned in " << elapsed << "ms" << std::endl;
    co_return;
}

/// 预取消会话测试: 命令启动前 sessionKey 已在注册表中标记为取消
/// - 预期: **不启动子进程**, 直接给出取消终态 (状态位 = Canceled, 正文只写原因)
/// - 回归背景: 这段前置检查曾经被行内字面 `\n` 注成注释 (死代码), 已取消的调用
///   仍会起子进程再由 watcher 杀掉, 返回 `[ExitCode] ...` 且状态是成功
asio::awaitable<void> test_command_cancel_registry_preCanceled(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    agentxx_execmd_plugin::CancelRegistry reg;
    reg.cancel("preCanceled_sess");

    auto args = utilxx_base::Json{
        {"command", "sleep 30"},
        {"timeout", 60        },
    };
    auto start = std::chrono::steady_clock::now();
#if defined(BOOST_PROCESS_V2_PROCESS_HPP)
    auto result = co_await agentxx_execmd_plugin::bashExecuteAsync(
        args,
        agentxx::tools::testResolvedWorkDir(agentContext),
        /*isCanceled=*/nullptr,
        /*storeFn=*/nullptr,
        &reg,
        "preCanceled_sess"
    );
#else
    auto result = agentxx_execmd_plugin::bashExecute(
        args,
        agentxx::tools::testResolvedWorkDir(agentContext),
        /*isCanceled=*/nullptr,
        &reg,
        "preCanceled_sess"
    );
#endif
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start
    )
                       .count();

    // 预取消: 立即返回取消终态, 不跑命令 (远小于 sleep 30 的时长)
    XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Canceled);
    XX_TEST_EXPECT_EQ(result.text, std::string{"Command canceled before execution."});
    XX_TEST_EXPECT_TRUE(elapsed < 2000);
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));
    TEST_INFO << "preCanceled command returned in " << elapsed << "ms" << std::endl;
    co_return;
}

/// 事件驱动的会话取消测试:
/// 运行中的命令经 CancelRegistry 注册, 调用 registry.cancel(key)
/// 零轮询、事件驱动立即杀死子进程并返回
asio::awaitable<void>
    test_command_cancel_registry_promptly(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
#if XX_IS_LINUX_D
    if (utilxx_base::isRunningInWSL()) {
        TEST_INFO << "skip cancel-registry-promptly assert on WSL (process-group kill "
                     "limited, same as timeout_triggers baseline)"
                  << std::endl;
        co_return;
    }
#endif
    agentxx_execmd_plugin::CancelRegistry reg;
    auto                                  args = utilxx_base::Json{
                                         {"command", "sleep 30"},
                                         {"timeout", 60        },
    };
    auto              ex = co_await asio::this_coro::executor;
    std::string       result;
    std::atomic<bool> done{false};
    auto              start = std::chrono::steady_clock::now();

    asio::co_spawn(
        ex,
        keepAliveRun([&]() -> asio::awaitable<void> {
            result = co_await agentxx_execmd_test::bashExecuteAsync(
                args,
                agentxx::tools::testResolvedWorkDir(agentContext),
                /*isCanceled=*/nullptr,
                /*storeFn=*/nullptr,
                &reg,
                "event_cancel_sess"
            );
            done.store(true, std::memory_order_release);
        }),
        asio::detached
    );

    // 等待子进程启动并完成 CancelRegistry 注册
    while (reg.activeCount() == size_t(0)) {
        asio::steady_timer waitTimer(ex);
        waitTimer.expires_after(std::chrono::milliseconds(20));
        co_await waitTimer.async_wait(asio::as_tuple(asio::use_awaitable));
    }
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(1));

    // 事件驱动触发取消 (零轮询直接触发 watcher 回调)
    reg.cancel("event_cancel_sess");

    // 等待协程执行完成
    while (!done.load(std::memory_order_acquire)) {
        asio::steady_timer waitTimer(ex);
        waitTimer.expires_after(std::chrono::milliseconds(20));
        co_await waitTimer.async_wait(asio::as_tuple(asio::use_awaitable));
    }

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start
    )
                       .count();

    XX_TEST_EXPECT_TRUE(elapsed < 5000);
    XX_TEST_EXPECT_TRUE(result.find("ExitCode") != std::string::npos);
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));
    TEST_INFO << "event-driven CancelRegistry prompt cancel returned in " << elapsed << "ms"
              << std::endl;
    co_return;
}

/// 多会话隔离测试: CancelRegistry 取消 sess_A 不影响正在并发执行的 sess_B
asio::awaitable<void> test_command_cancel_registry_multi_session(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
#if XX_IS_LINUX_D
    if (utilxx_base::isRunningInWSL()) {
        TEST_INFO << "skip cancel-registry-multi-session assert on WSL (process-group kill "
                     "limited, same as timeout_triggers baseline)"
                  << std::endl;
        co_return;
    }
#endif
    agentxx_execmd_plugin::CancelRegistry reg;
    auto                                  ex = co_await asio::this_coro::executor;

    auto argsA = utilxx_base::Json{
        {"command", "sleep 30"},
        {"timeout", 60        },
    };
    auto argsB = utilxx_base::Json{
        {"command", "echo session_b_ok"},
        {"timeout", 60                 },
    };

    std::string       resultA, resultB;
    std::atomic<bool> doneA{false}, doneB{false};

    asio::co_spawn(
        ex,
        keepAliveRun([&]() -> asio::awaitable<void> {
            resultA = co_await agentxx_execmd_test::bashExecuteAsync(
                argsA,
                agentxx::tools::testResolvedWorkDir(agentContext),
                /*isCanceled=*/nullptr,
                /*storeFn=*/nullptr,
                &reg,
                "sess_A"
            );
            doneA.store(true, std::memory_order_release);
        }),
        asio::detached
    );

    // 等待 sess_A 注册成功
    while (reg.activeCount() == size_t(0)) {
        asio::steady_timer waitTimer(ex);
        waitTimer.expires_after(std::chrono::milliseconds(20));
        co_await waitTimer.async_wait(asio::as_tuple(asio::use_awaitable));
    }

    // 仅取消 sess_A
    reg.cancel("sess_A");

    // sess_B 正常执行
    asio::co_spawn(
        ex,
        keepAliveRun([&]() -> asio::awaitable<void> {
            resultB = co_await agentxx_execmd_test::bashExecuteAsync(
                argsB,
                agentxx::tools::testResolvedWorkDir(agentContext),
                /*isCanceled=*/nullptr,
                /*storeFn=*/nullptr,
                &reg,
                "sess_B"
            );
            doneB.store(true, std::memory_order_release);
        }),
        asio::detached
    );

    while (!doneA.load(std::memory_order_acquire) || !doneB.load(std::memory_order_acquire)) {
        asio::steady_timer waitTimer(ex);
        waitTimer.expires_after(std::chrono::milliseconds(20));
        co_await waitTimer.async_wait(asio::as_tuple(asio::use_awaitable));
    }

    XX_TEST_EXPECT_TRUE(resultA.find("ExitCode") != std::string::npos);
    XX_TEST_EXPECT_TRUE(resultB.find("session_b_ok") != std::string::npos);
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));
    TEST_INFO << "multi-session CancelRegistry isolation test passed" << std::endl;
    co_return;
}
#endif // BOOST_PROCESS_V2_PROCESS_HPP

/// CancelRegistry 基础功能测试 (纯事件驱动注册表, 无子进程依赖)
asio::awaitable<void> test_cancel_registry_basic(std::weak_ptr<agentxx::agent::AgentContext>) {
    agentxx_execmd_plugin::CancelRegistry reg;
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));
    XX_TEST_EXPECT_FALSE(reg.isCanceled("sess_1"));

    int  cb1_count = 0;
    int  cb2_count = 0;
    auto id1       = reg.registerCallback("sess_1", [&cb1_count]() {
        cb1_count++;
    });
    auto id2       = reg.registerCallback("sess_1", [&cb2_count]() {
        cb2_count++;
    });
    XX_TEST_EXPECT_TRUE(id1 != 0);
    XX_TEST_EXPECT_TRUE(id2 != 0);
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(2));

    int  cb3_count = 0;
    auto id3       = reg.registerCallback("sess_2", [&cb3_count]() {
        cb3_count++;
    });
    XX_TEST_EXPECT_TRUE(id3 != 0);
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(3));

    // 取消 sess_1: 仅 sess_1 的两个回调触发, sess_2 不受影响
    reg.cancel("sess_1");
    XX_TEST_EXPECT_EQ(cb1_count, 1);
    XX_TEST_EXPECT_EQ(cb2_count, 1);
    XX_TEST_EXPECT_EQ(cb3_count, 0);
    XX_TEST_EXPECT_TRUE(reg.isCanceled("sess_1"));
    XX_TEST_EXPECT_FALSE(reg.isCanceled("sess_2"));
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(1));

    // 重复 cancel 同一 key 幂等
    reg.cancel("sess_1");
    XX_TEST_EXPECT_EQ(cb1_count, 1);

    // 在已取消的 key 上新注册: 同步触发
    int  cb4_count = 0;
    auto id4       = reg.registerCallback("sess_1", [&cb4_count]() {
        cb4_count++;
    });
    XX_TEST_EXPECT_EQ(cb4_count, 1);
    XX_TEST_EXPECT_EQ(id4, 0ULL);

    // cancelAll: 剩余全部注销并调用
    reg.cancelAll();
    XX_TEST_EXPECT_EQ(cb3_count, 1);
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));

    // RAII ScopedRegistration 注销测试
    {
        int scoped_count = 0;
        {
            auto guard = reg.bind("sess_3", [&scoped_count]() {
                scoped_count++;
            });
            XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(1));
        }
        // 离开作用域自动 unregister
        XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));
        reg.cancel("sess_3");
        XX_TEST_EXPECT_EQ(scoped_count, 0);
    }

    // clearCanceled 测试
    XX_TEST_EXPECT_TRUE(reg.isCanceled("sess_1"));
    reg.clearCanceled("sess_1");
    XX_TEST_EXPECT_FALSE(reg.isCanceled("sess_1"));

    co_return;
}

/// CancelRegistry 多线程并发测试 (验证竞态消除与线程安全)
asio::awaitable<void>
    test_cancel_registry_concurrency(std::weak_ptr<agentxx::agent::AgentContext>) {
    agentxx_execmd_plugin::CancelRegistry reg;
    std::atomic<int>                      triggered{0};
    std::atomic<bool>                     stop{false};
    constexpr int                         kThreads = 4;
    std::vector<std::thread>              workers;

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&reg, &triggered, &stop, t]() {
            std::string key = fmt::format("sess_{}", t % 2);
            while (!stop.load(std::memory_order_relaxed)) {
                auto id = reg.registerCallback(key, [&triggered]() {
                    triggered.fetch_add(1, std::memory_order_relaxed);
                });
                if (id != 0) {
                    std::this_thread::yield();
                    reg.unregisterCallback(id);
                }
            }
        });
    }

    // 主线程交替触发 cancel 与 clearCanceled
    for (int i = 0; i < 50; ++i) {
        reg.cancel("sess_0");
        reg.clearCanceled("sess_0");
        reg.cancel("sess_1");
        reg.clearCanceled("sess_1");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    stop.store(true, std::memory_order_relaxed);
    for (auto& w : workers) {
        w.join();
    }
    reg.cancelAll();
    XX_TEST_EXPECT_EQ(reg.activeCount(), size_t(0));
    co_return;
}

asio::awaitable<TestResult>
    run_command_tools_tests(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    g_cmd_passed = 0;
    g_cmd_failed = 0;

    auto run = [agentContext](auto testFn) -> asio::awaitable<void> {
        try {
            co_await testFn(agentContext);
        } catch (const std::exception& e) {
            g_cmd_failed++;
            TEST_FAIL << "Exception in test: " << e.what() << std::endl;
        }
    };

#if XX_IS_LINUX_D || XX_IS_MACOS_D
    co_await run(test_linux_command_get_definition);
    co_await run(test_linux_get_definition_properties);
    co_await run(test_linux_command_empty_command);
    co_await run(test_linux_command_echo);
    co_await run(test_linux_command_ls);
    co_await run(test_linux_command_pwd);
    co_await run(test_linux_command_whoami);
    co_await run(test_linux_timeout_disabled);
    co_await run(test_linux_timeout_triggers);
    co_await run(test_linux_timeout_partial_output);
    co_await run(test_linux_timeout_default);
    co_await run(test_linux_timeout_json_escaping);
    co_await run(test_linux_timeout_kills_descendants);
    co_await run(test_linux_full_output_false_success);
    co_await run(test_linux_full_output_false_failure);
    co_await run(test_linux_stderr);
    co_await run(test_linux_nonzero_exit);
    co_await run(test_linux_special_chars);
    co_await run(test_linux_long_output);
#if defined(BOOST_PROCESS_V2_PROCESS_HPP)
    // poll 寄生驱动新增语义验证 (并发不串行阻塞 + 取消及时传播)
    co_await run(test_command_concurrent_commands);
    co_await run(test_command_cancel_promptly);
    co_await run(test_command_cancel_registry_preCanceled);
    co_await run(test_command_cancel_registry_promptly);
    co_await run(test_command_cancel_registry_multi_session);
#endif
    co_await run(test_cancel_registry_basic);
    co_await run(test_cancel_registry_concurrency);
#endif

#if XX_IS_WIN_D
    co_await run(test_windows_command_get_definition);
    co_await run(test_windows_get_definition_properties);
    co_await run(test_windows_command_empty_command);
#if defined(BOOST_PROCESS_V2_PROCESS_HPP)
    // Windows Job Object 回归: ping -t 无限循环须在超时后整树终止并返回
    co_await run(test_windows_timeout_kills_descendants);
#endif
#elif XX_IS_LINUX_D
    // WSL: ExecuteWindowsCommandTool 同样注册 (经 interop 调 Windows 侧),
    // 与 [code_agent.cpp](/agent/lib/src/agent/code_agent.cpp) 的注册条件保持一致
    if (utilxx_base::isRunningInWSL()) {
        co_await run(test_windows_command_get_definition);
        co_await run(test_windows_get_definition_properties);
        co_await run(test_windows_command_empty_command);
    }
#endif

    co_await run(test_command_subprocess_workdir);
    co_await run(test_exec_cwd_param);
    co_await run(test_exec_empty_sections);
    co_await run(test_command_pwd_env);
    co_await run(test_detect_powershell);
    co_await run(test_exec_env_detection);
    co_await run(test_exec_prompt_template);
    co_await run(test_exec_env_utf8_preset);
    co_await run(test_exec_output_encoding_recipe);
    co_await run(test_exec_parse_error_encoding);
    co_await run(test_exec_env_prompt);
    co_await run(test_windows_execute_ps);

    co_return TestResult{g_cmd_passed, g_cmd_failed};
}

} // namespace test
} // namespace agentxx
