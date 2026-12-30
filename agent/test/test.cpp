#include "agentxx-test/core/test_a2a.h"
#include "agentxx-test/core/test_acp.h"
#include "agentxx-test/core/test_agent.h"
#include "agentxx-test/core/test_agent_host.h"
#include "agentxx-test/core/test_agent_session.h"
#include "agentxx-test/core/test_aho_corasick.h"
#include "agentxx-test/core/test_anthropic_provider.h"
#include "agentxx-test/core/test_assembly_snapshot.h"
#include "agentxx-test/core/test_async_work.h"
#include "agentxx-test/core/test_async_tools.h"
#include "agentxx-test/core/test_boundaries.h"
#include "agentxx-test/core/test_state_machine.h"
#include "agentxx-test/core/test_cancel.h"
#include "agentxx-test/core/test_chatbot_core.h"
#include "agentxx-test/core/test_chatbot_media.h"
#include "agentxx-test/core/test_chatbot_task.h"
#include "agentxx-test/core/test_media_prepare.h"
#include "agentxx-test/core/test_chatbot_media_io.h"
#include "agentxx-test/core/test_chatbot_qq.h"
#include "agentxx-test/core/test_checkpoint_store.h"
#include "agentxx-test/core/test_command_tools.h"
#include "agentxx-test/core/test_concurrency.h"
#include "agentxx-test/core/test_config_keys.h"
#include "agentxx-test/core/test_config_map.h"
#include "agentxx-test/core/test_config_validation.h"
#include "agentxx-test/core/test_control_mcp.h"
#include "agentxx-test/core/test_control_commands.h"
#include "agentxx-test/core/test_control_identity.h"
#include "agentxx-test/core/test_control_info.h"
#include "agentxx-test/core/test_control_uri.h"
#include "agentxx-test/core/test_datetime_tool.h"
#include "agentxx-test/core/test_diff_util.h"
#include "agentxx-test/core/test_event_bridge.h"
#include "agentxx-test/core/test_event_stream.h"
#include "agentxx-test/core/test_event_hub.h"
#include "agentxx-test/core/test_events.h"
#include "agentxx-test/core/test_fake_provider.h"
#include "agentxx-test/core/test_feature_points.h"
#include "agentxx-test/core/test_filesystem_tools.h"
#include "agentxx-test/core/test_graph_data.h"
#include "agentxx-test/core/test_http.h"
#include "agentxx-test/core/test_http_recorder.h"
#include "agentxx-test/core/test_input_delivery.h"
#include "agentxx-test/core/test_interrupt_bus.h"
#include "agentxx-test/core/test_interrupt_ui.h"
#include "agentxx-test/core/test_json.h"
#include "agentxx-test/core/test_json_reflection.h"
#include "agentxx-test/core/test_json_view.h"
#include "agentxx-test/core/test_jsonl_mode.h"
#include "agentxx-test/core/test_llm_error.h"
#include "agentxx-test/core/test_log_modules.h"
#include "agentxx-test/core/test_math_tools.h"
#include "agentxx-test/core/test_mcp.h"
#include "agentxx-test/core/test_memgrowth.h"
#include "agentxx-test/core/test_message_supplement.h"
#include "agentxx-test/core/test_misc_fixes.h"
#include "agentxx-test/core/test_network_timeout.h"
#include "agentxx-test/core/test_observability.h"
#include "agentxx-test/core/test_openai_provider.h"
#include "agentxx-test/core/test_permission.h"
#include "agentxx-test/core/test_persist_semantics.h"
#include "agentxx-test/core/test_prompt_cache_prefix.h"
#include "agentxx-test/core/test_prompt_sources.h"
#include "agentxx-test/core/test_prompt_stability.h"
#include "agentxx-test/core/test_provider_call_scope.h"
#include "agentxx-test/core/test_race_guards.h"
#include "agentxx-test/core/test_rag_search_tools.h"
#include "agentxx-test/core/test_regex.h"
#include "agentxx-test/core/test_remote_agent.h"
#include "agentxx-test/core/test_session_admin.h"
#include "agentxx-test/core/test_session_persistence.h"
#include "agentxx-test/core/test_session_schema.h"
#include "agentxx-test/core/test_local_host_runtime.h"
#include "agentxx-test/core/test_session_sync.h"
#include "agentxx-test/core/test_settings_db.h"
#include "agentxx-test/core/test_share_store.h"
#include "agentxx-test/core/test_shutdown_stages.h"
#include "agentxx-test/core/test_startup_check.h"
#include "agentxx-test/core/test_storage_consistency.h"
#include "agentxx-test/core/test_string_tools.h"
#include "agentxx-test/core/test_string_util.h"
#include "agentxx-test/core/test_invisible_text.h"
#include "agentxx-test/core/test_subagent_bus.h"
#include "agentxx-test/core/test_subagent_tool.h"
#include "agentxx-test/core/test_summarization.h"
#include "agentxx-test/core/test_test_modules.h"
#include "agentxx-test/test_module_list.h"
#include "agentxx-test/core/test_toolcall_parallel.h"
#include "agentxx-test/core/test_training.h"
#include "agentxx-test/core/test_ui_items.h"
#include "agentxx-test/core/test_ui_kit.h"
#include "agentxx-test/core/test_usage_ledger.h"
#include "agentxx-test/core/test_util_misc.h"
#include "agentxx-test/core/test_view_replica.h"
#include "agentxx-test/core/test_wire_roundtrip.h"
#include "agentxx-test/core/test_wire_schema.h"
#include "agentxx-test/core/test_worktree.h"
#include "agentxx-test/core/test_writer_lease.h"
#include "agentxx-test/plugin/test_client_plugins.h"
#include "agentxx-test/plugin/test_codegraph_tools.h"
#include "agentxx-test/plugin/test_cpu_gpu_use.h"
#include "agentxx-test/plugin/test_llm_uncensored.h"
#include "agentxx-test/plugin/test_plugin_example_runtime.h"
#include "agentxx-test/plugin/test_plugin_example_chatbot.h"
#include "agentxx-test/plugin/test_plugin_agent_runtime.h"
#include "agentxx-test/plugin/test_plugin_bridge.h"
#include "agentxx-test/plugin/test_plugin_cleanup.h"
#include "agentxx-test/plugin/test_plugin_broadcast.h"
#include "agentxx-test/plugin/test_plugin_feature.h"
#include "agentxx-test/plugin/test_paddle_ocr.h"
#include "agentxx-test/plugin/test_ggml_runtime.h"
#include "agentxx-test/plugin/test_plugin_point.h"
#include "agentxx-test/plugin/test_plugin_net.h"
#include "agentxx-test/plugin/test_plugin_dispatch.h"
#include "agentxx-test/plugin/test_plugin_executor.h"
#include "agentxx-test/plugin/test_plugin_host_mount.h"
#include "agentxx-test/plugin/test_plugin_multi_instance.h"
#include "agentxx-test/plugin/test_plugin_multi_mount.h"
#include "agentxx-test/plugin/test_plugin_resources.h"
#include "agentxx-test/plugin/test_plugin_runtime.h"
#include "agentxx-test/plugin/test_plugin_sdk.h"
#include "agentxx-test/plugin/test_plugins.h"
#include "agentxx-test/plugin/test_screen_capture.h"
#include "agentxx-test/plugin/test_text_selection_monitor.h"
#include "agentxx-test/test_ffi_c_api.h"
#include "agentxx-test/test_toolcall_args.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/verify/runtime.h"
#include "agentxx/plugin/client/client_ui_content.h"
#include "asio/awaitable.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#ifdef AGENTXX_BUILD_CLIENT
#include "agentxx-test/client/test_banner_art.h"
#include "agentxx-test/client/test_config_loader.h"
#include "agentxx-test/client/test_console_state.h"
#include "agentxx-test/client/test_ftxui_text.h"
#include "agentxx-test/client/test_jsonl_runner.h"
#include "agentxx-test/client/test_markdown_block.h"
#include "agentxx-test/client/test_markdown_flow.h"
#include "agentxx-test/client/test_mermaid_state.h"
#include "agentxx-test/client/test_thread_id.h"
#include "agentxx-test/client/test_training_mode.h"
#include "agentxx-test/client/test_tui_context_overlay.h"
#include "agentxx-test/client/test_tui_form.h"
#include "agentxx-test/client/test_tui_input.h"
#include "agentxx-test/client/test_tui_interrupt.h"
#include "agentxx-test/client/test_tui_lazy_view.h"
#include "agentxx-test/client/test_tui_model.h"
#include "agentxx-test/client/test_tui_scroll.h"
#include "agentxx-test/client/test_tui_settings.h"
#include "agentxx-test/client/test_tui_sidebar.h"
#include "agentxx-test/client/test_tui_stream.h"
#include "agentxx-test/client/test_tui_surface.h"
#include "agentxx-test/client/test_tui_theme.h"
#include "agentxx-test/client/test_tui_tool_header.h"
#include "agentxx-test/client/test_tui_ui_items.h"
#include "agentxx-test/client/test_tui_widget.h"
#include "agentxx-test/client/test_ui_capabilities.h"
#include "agentxx-test/client/test_ui_snapshot.h"
#include "agentxx-test/client/test_update_check.h"
#endif
#include "agentxx-test/core/test_web_search_tools.h"
#include "agentxx-test/core/test_websocket.h"
#include "agentxx-test/fixtures/coro_util.h"
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#if XX_IS_WIN_D && defined(_DEBUG)
#include <crtdbg.h>
#endif
// 模块注册：清单在 test_module_list.h，这里把条目展开成对 runSync / run / runCtx 的调用
// - 同步段只展开 Sync 项，异步协程里只展开 Async / Ctx 项
// - Client 项只在带 client 的构建里注册
#define AGENTXX_TEST_SYNC_ENTRY(name, kind, build, fn) AGENTXX_TEST_SYNC_K_##kind(name, build, fn)
#define AGENTXX_TEST_SYNC_K_Sync(name, build, fn) AGENTXX_TEST_SYNC_B_##build(name, fn)
#define AGENTXX_TEST_SYNC_K_Async(name, build, fn)
#define AGENTXX_TEST_SYNC_K_Ctx(name, build, fn)
#define AGENTXX_TEST_SYNC_B_Common(name, fn) runSync(name, agentxx::test::fn);
#ifdef AGENTXX_BUILD_CLIENT
#define AGENTXX_TEST_SYNC_B_Client(name, fn) runSync(name, agentxx::test::fn);
#else
#define AGENTXX_TEST_SYNC_B_Client(name, fn)
#endif
#define AGENTXX_TEST_RUN_ENTRY(name, kind, build, fn) AGENTXX_TEST_RUN_B_##build(name, kind, fn)
#define AGENTXX_TEST_RUN_B_Common(name, kind, fn) AGENTXX_TEST_RUN_K_##kind(name, fn)
#ifdef AGENTXX_BUILD_CLIENT
#define AGENTXX_TEST_RUN_B_Client(name, kind, fn) AGENTXX_TEST_RUN_K_##kind(name, fn)
#else
#define AGENTXX_TEST_RUN_B_Client(name, kind, fn)
#endif
#define AGENTXX_TEST_RUN_K_Sync(name, fn)
#define AGENTXX_TEST_RUN_K_Async(name, fn) co_await run(name, agentxx::test::fn);
#define AGENTXX_TEST_RUN_K_Ctx(name, fn) co_await runCtx(name, agentxx::test::fn, agentContext);

namespace {

/// 测试期日志 sink: 仅把 Warn/Error 输出到 stderr
/// - 库内错误 (如插件 LoadLibrary 失败 / entry 返回非零) 经 XX_LOGE 上报,
///   测试进程默认无 sink 时会被静默丢弃, 失败原因不可见; 此处打印便于诊断
class TestWarnErrorLogSink : public utilxx_base::ThreadedLogSink {
public:

    ~TestWarnErrorLogSink() override {
        // 在虚表仍为本类时停止日志线程 (避免延迟到基类析构触发 purecall)
        shutdownThread();
    }

    void onLog(const utilxx_base::LogEntry& entry) override {
        if (entry.level != utilxx_base::LogLevel::Warn
            && entry.level != utilxx_base::LogLevel::Error) {
            return;
        }
        const bool isError = entry.level == utilxx_base::LogLevel::Error;
        // 与测试侧输出同一套前缀与级别 (--log-level error 时只留错误)
        if (false == agentxx::test::logEnabled(
                isError ? utilxx_base::LogLevel::Error : utilxx_base::LogLevel::Warn
            )) {
            return;
        }
        std::cerr << (isError ? "[Error] " : "[Warn] ") << entry.message << std::endl;
    }
};

} // namespace

// ASan 默认选项 (仅链接了 AddressSanitizer 时生效)。
//
// macOS/iOS 的 ASan 运行库默认开启 ODR 检查与全局变量红区。本项目架构下每个
// 插件动态库都会**静态**链接一份 cxx_utilxx(_base) (见 AGENTS.md 插件设计),
// 于是 simdjson 等库的全局符号会在 libagentxx 与各插件 dylib 中重复出现;
// Apple 平台 ASan 对跨镜像重复全局的处理会误报 (odr-violation 中止 /
// 全局红区误判为全局越界), 导致插件相关测试无法运行。
// 这里在 Apple 平台关闭 ODR 检查与全局变量登记 (堆/栈/越界检查不受影响),
// 其它平台保持 ASan 默认行为。
extern "C" const char* __asan_default_options() {
#if XX_IS_MACOS_D || XX_IS_IOS_D
    return "detect_odr_violation=0:report_globals=0";
#else
    return nullptr;
#endif
}

int main(int argn, char** argv) {
    // 异步模块共用的事件循环: 只在本进程测试入口里用, 不再做成全局变量
    asio::io_context ioCtx;
#if XX_IS_WIN_D
    SetConsoleOutputCP(CP_UTF8);
#endif
#if XX_IS_WIN_D && defined(_DEBUG)
    // 调试 CRT 的断言默认弹模态对话框: 自动跑测试时会卡住, 而且对话框会创建
    // 输入法窗口 —— 装了搜狗输入法的机器上, 该窗口过程在 ASan 下会报自己的
    // heap-use-after-free, 把真正的断言信息盖掉。改成写 stderr:
    // 断言文本进日志, 终止语义不变 (STL 的 _STL_REPORT_ERROR 报完仍会 abort)。
    for (const int reportType : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        _CrtSetReportMode(reportType, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(reportType, _CRTDBG_FILE_STDERR);
    }
#endif
    // 隐藏模式: 当子进程跑一个最小 MCP stdio 服务器
    // (mcp 模块的 stdio 传输入口用例把本程序当子进程启动, 不依赖 python/node)
    for (int i = 1; i < argn; ++i) {
        if (strcmp(argv[i], "--mcp-stdio-server") == 0) {
            agentxx::test::runMcpStdioServerProcess();
            return 0;
        }
        // 隐藏模式: 按操作文件求值受检模块状态机, 给 verify_shrink 缩短失败序列用
        if (strcmp(argv[i], "--verify-eval") == 0) {
            if (i + 1 >= argn) {
                std::cerr << "[Error] --verify-eval 需要操作文件路径" << std::endl;
                return 2;
            }
            return agentxx::test::runVerifyEval(argv[i + 1]);
        }
    }
    // 子进程用例要启动本程序自身: 先取绝对路径 (相对路径在切换工作目录后会失效)
    if (argn > 0 && argv[0] != nullptr) {
        std::error_code ec;
        auto abs = std::filesystem::absolute(
            utilxx_base::utf8ToPath(argv[0]),
            ec
        );
        agentxx::test::g_testExecutablePath
            = ec ? std::string{argv[0]} : utilxx_base::pathToUtf8Generic(abs);
    }
#if XX_IS_DEBUG_D && (XX_IS_LINUX_D || XX_IS_WIN_D)
    utilxx_base::signalError(argv[0]);
#endif

    // 注册库日志 sink (Warn/Error → stderr): 插件加载失败等原因不再被静默丢弃
    auto testLogSink = std::make_shared<TestWarnErrorLogSink>();
    utilxx_base::LogDispatcher::instance().addSink(testLogSink);

    // 界面描述层的客户端定义, 即本客户端的语义色: 与正式启动一致, 跑测试前先装好
    agentxx::plugin::installAgentxxUiDefinition();

    // 凭据环境清理: 见 clearCredentialEnv 说明
    {
        const auto cleared = agentxx::test::clearCredentialEnv();
        if (!cleared.empty()) {
            std::cout << "[INFO] cleared credential env vars (" << cleared.size() << "):";
            for (const auto& name : cleared) {
                std::cout << " " << name;
            }
            std::cout << std::endl;
        }
    }

    // 解析参数
    // - `--log-level <level>`: 输出过滤级别 (debug/info/warn/error, 默认 info);
    //   `[PASS]` 与 `[INFO]` / `[SKIP]` 视为 info, `[Warn]` / `[Error]` 是警告与错误,
    //   `[FAIL]` 不受级别影响 (测试失败必须可见)
    // - `--skip-allow <a,b>`: 允许跳过的模块名 (逗号分隔, 空表示都不允许);
    //   给出该选项后, 名单外模块报告的跳过算失败 (gate 用它要求跳过为 0 或白名单)
    std::vector<std::string> selectedModules;
    bool                     skipAllowGiven = false;
    std::vector<std::string> skipAllowedModules;
    for (int i = 1; i < argn; ++i) {
        const std::string_view arg{argv[i]};
        if (strcmp(argv[i], "--fail-fast") == 0 || strcmp(argv[i], "-f") == 0) {
            agentxx::test::g_failFast = true;
        } else if (arg == "--skip-allow" || arg.starts_with("--skip-allow=")) {
            std::string_view value;
            if (arg.starts_with("--skip-allow=")) {
                value = arg.substr(std::string_view{"--skip-allow="}.size());
            } else if (i + 1 < argn) {
                value = argv[++i];
            }
            skipAllowGiven = true;
            // 逗号分隔的模块名, 忽略空项与首尾空白
            size_t pos = 0;
            while (pos <= value.size()) {
                const auto comma = value.find(',', pos);
                const auto end   = (comma == std::string_view::npos) ? value.size() : comma;
                auto       item  = value.substr(pos, end - pos);
                while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) {
                    item.remove_prefix(1);
                }
                while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) {
                    item.remove_suffix(1);
                }
                if (!item.empty()) {
                    skipAllowedModules.emplace_back(item);
                }
                if (comma == std::string_view::npos) {
                    break;
                }
                pos = comma + 1;
            }
        } else if (arg == "--log-level" || arg.starts_with("--log-level=")) {
            std::string_view value;
            if (arg.starts_with("--log-level=")) {
                value = arg.substr(std::string_view{"--log-level="}.size());
            } else if (i + 1 < argn) {
                value = argv[++i];
            }
            auto lower = utilxx_base::toLower(value);
            if (lower == "debug") {
                agentxx::test::g_logLevel = utilxx_base::LogLevel::Debug;
            } else if (lower == "info") {
                agentxx::test::g_logLevel = utilxx_base::LogLevel::Info;
            } else if (lower == "warn" || lower == "warning") {
                agentxx::test::g_logLevel = utilxx_base::LogLevel::Warn;
            } else if (lower == "error") {
                agentxx::test::g_logLevel = utilxx_base::LogLevel::Error;
            } else {
                std::cerr << "[Error] --log-level expects debug|info|warn|error, got `" << value
                          << "`" << std::endl;
                return 2;
            }
        } else if (argv[i][0] != '-') {
            selectedModules.emplace_back(argv[i]);
        }
    }

    // 受检模块的运行时检查选项: 环境变量覆盖默认的 中/警告, 供回归时切到断言模式
    // - AGENTXX_VERIFY_CHECK_LEVEL=low|medium|high
    // - AGENTXX_VERIFY_ON_FAIL=warn|assert
    // 断言模式下核对不一致会让进程中止, 用来确认整套用例没有漏报的不一致
    {
        auto options = agentxx::verify::runtimeOptions();
        if (const char* levelText = std::getenv("AGENTXX_VERIFY_CHECK_LEVEL");
            nullptr != levelText) {
            const auto level = agentxx::verify::checkLevelFromText(levelText);
            if (!level.has_value()) {
                std::cerr << "[Error] AGENTXX_VERIFY_CHECK_LEVEL expects low|medium|high, got `"
                          << levelText << "`" << std::endl;
                return 2;
            }
            options.level = *level;
        }
        if (const char* actionText = std::getenv("AGENTXX_VERIFY_ON_FAIL");
            nullptr != actionText) {
            const auto action = agentxx::verify::checkActionFromText(actionText);
            if (!action.has_value()) {
                std::cerr << "[Error] AGENTXX_VERIFY_ON_FAIL expects warn|assert, got `"
                          << actionText << "`" << std::endl;
                return 2;
            }
            options.action = *action;
        }
        agentxx::verify::setRuntimeOptions(options);
    }

    bool runAll    = selectedModules.empty();
    auto shouldRun = [&](const std::string& name) {
        if (runAll) {
            return true;
        }
        for (const auto& m : selectedModules) {
            if (m == name) {
                return true;
            }
        }
        return false;
    };

    agentxx::test::TestResult total;
    bool                      failFastTriggered = false;
    // 各模块报告的跳过数 (TEST_SKIP 调用次数): 结束时列出清单
    std::vector<std::pair<std::string, int>> skippedModules;

    struct FailFastException : public std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    std::cout << "======= Test Start =======" << std::endl;

    // ---- 同步测试模块 ----
    auto runSync = [&](const std::string& name, auto fn) {
        if (failFastTriggered) {
            return;
        }
        if (!shouldRun(name)) {
            TEST_INFO << name << ": skipped" << std::endl;
            return;
        }
        std::cout << "--- " << name << " ---" << std::endl;
        const auto _t0             = std::chrono::steady_clock::now();
        const int  skipCountBefore = agentxx::test::g_skipCount;
        auto       r               = fn();
        r.skipped += agentxx::test::g_skipCount - skipCountBefore;
        if (r.skipped > 0) {
            skippedModules.emplace_back(name, r.skipped);
        }
        total += r;
        std::cout << "--- " << name << " done: passed=" << r.passed << " failed=" << r.failed
                  << " skipped=" << r.skipped << " ("
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - _t0
                     )
                         .count()
                  << " ms) ---" << std::endl;
        if (r.failed > 0 && agentxx::test::g_failFast) {
            std::cout << "======= FAIL-FAST: aborting after " << name << " =======" << std::endl;
            failFastTriggered = true;
            throw FailFastException("fail-fast aborted");
        }
    };

    try {
        // 架构边界检查放在最前: 分层约定被破坏时立即失败, 不再跑后续用例
        // 同步项在这里注册, 只有 client 模块会由宏按构建过滤
        AGENTXX_TEST_MODULE_LIST(AGENTXX_TEST_SYNC_ENTRY)
    } catch (const FailFastException&) {
        // fail-fast: 同步模块失败, 已标记 failFastTriggered 并跳过后续测试
    }

    // ---- 异步测试模块 ----
    if (!failFastTriggered) {
        asio::co_spawn(
            ioCtx,
            agentxx::test::keepAliveRun([&]() -> asio::awaitable<void> {
                auto agentConfig          = std::make_shared<agentxx::agent::AgentConfig>();
                auto agentContext         = std::make_shared<agentxx::agent::AgentContext>();
                agentContext->agentConfig = agentConfig;

                auto run = [&](const std::string& name, auto testFn) -> asio::awaitable<void> {
                    if (failFastTriggered) {
                        co_return;
                    }
                    if (!shouldRun(name)) {
                        TEST_INFO << name << ": skipped" << std::endl;
                        co_return;
                    }
                    std::cout << "--- " << name << " ---" << std::endl;
                    try {
                        const auto _t0             = std::chrono::steady_clock::now();
                        const int  skipCountBefore = agentxx::test::g_skipCount;
                        auto       r               = co_await testFn();
                        r.skipped += agentxx::test::g_skipCount - skipCountBefore;
                        if (r.skipped > 0) {
                            skippedModules.emplace_back(name, r.skipped);
                        }
                        total += r;
                        std::cout << "--- " << name << " done: passed=" << r.passed
                                  << " failed=" << r.failed << " skipped=" << r.skipped << " ("
                                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - _t0
                                     )
                                         .count()
                                  << " ms) ---" << std::endl;
                        if (r.failed > 0 && agentxx::test::g_failFast) {
                            std::cout << "======= FAIL-FAST: aborting after " << name
                                      << " =======" << std::endl;
                            failFastTriggered = true;
                            ioCtx.stop();
                            co_return;
                        }
                    } catch (const std::exception& e) {
                        TEST_FAIL << name << " suite exception: " << e.what() << std::endl;
                        total.failed++;
                        if (agentxx::test::g_failFast) {
                            std::cout << "======= FAIL-FAST: aborting after " << name
                                      << " =======" << std::endl;
                            failFastTriggered = true;
                            ioCtx.stop();
                            co_return;
                        }
                    }
                };

                auto runCtx
                    = [&](const std::string& name, auto testFn, auto ctx) -> asio::awaitable<void> {
                    if (failFastTriggered) {
                        co_return;
                    }
                    if (!shouldRun(name)) {
                        TEST_INFO << name << ": skipped" << std::endl;
                        co_return;
                    }
                    std::cout << "--- " << name << " ---" << std::endl;
                    try {
                        const auto _t0             = std::chrono::steady_clock::now();
                        const int  skipCountBefore = agentxx::test::g_skipCount;
                        auto       r               = co_await testFn(ctx);
                        r.skipped += agentxx::test::g_skipCount - skipCountBefore;
                        if (r.skipped > 0) {
                            skippedModules.emplace_back(name, r.skipped);
                        }
                        total += r;
                        std::cout << "--- " << name << " done: passed=" << r.passed
                                  << " failed=" << r.failed << " skipped=" << r.skipped << " ("
                                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - _t0
                                     )
                                         .count()
                                  << " ms) ---" << std::endl;
                        if (r.failed > 0 && agentxx::test::g_failFast) {
                            std::cout << "======= FAIL-FAST: aborting after " << name
                                      << " =======" << std::endl;
                            failFastTriggered = true;
                            ioCtx.stop();
                            co_return;
                        }
                    } catch (const std::exception& e) {
                        TEST_FAIL << name << " suite exception: " << e.what() << std::endl;
                        total.failed++;
                        if (agentxx::test::g_failFast) {
                            std::cout << "======= FAIL-FAST: aborting after " << name
                                      << " =======" << std::endl;
                            failFastTriggered = true;
                            ioCtx.stop();
                            co_return;
                        }
                    }
                };

                // 异步项在这里注册, Async / Ctx 分别展开成 run / runCtx
                AGENTXX_TEST_MODULE_LIST(AGENTXX_TEST_RUN_ENTRY)

                ioCtx.stop();
            }),
            asio::detached
        );
        ioCtx.run();
    }

#undef AGENTXX_TEST_SYNC_ENTRY
#undef AGENTXX_TEST_SYNC_K_Sync
#undef AGENTXX_TEST_SYNC_K_Async
#undef AGENTXX_TEST_SYNC_K_Ctx
#undef AGENTXX_TEST_SYNC_B_Common
#undef AGENTXX_TEST_SYNC_B_Client
#undef AGENTXX_TEST_RUN_ENTRY
#undef AGENTXX_TEST_RUN_B_Common
#undef AGENTXX_TEST_RUN_B_Client
#undef AGENTXX_TEST_RUN_K_Sync
#undef AGENTXX_TEST_RUN_K_Async
#undef AGENTXX_TEST_RUN_K_Ctx

    if (failFastTriggered) {
        std::cout << "======= FAIL-FAST: Tests aborted =======" << std::endl;
    } else {
        std::cout << "======= Test Done =======" << std::endl;
    }
    if (!skippedModules.empty()) {
        std::cout << "======= Skipped modules =======" << std::endl;
        for (const auto& item : skippedModules) {
            std::cout << "  " << item.first << ": " << item.second << " skipped" << std::endl;
        }
    }
    // 跳过的白名单: 给出 --skip-allow 时, 名单外模块报告跳过算失败
    int unallowedSkips = 0;
    if (skipAllowGiven) {
        for (const auto& item : skippedModules) {
            bool allowed = false;
            for (const auto& allow : skipAllowedModules) {
                if (allow == item.first) {
                    allowed = true;
                    break;
                }
            }
            if (!allowed) {
                unallowedSkips += item.second;
                std::cout << "[FAIL] " << item.first << ": " << item.second
                          << " skipped test(s) not in --skip-allow" << std::endl;
            }
        }
    }
    std::cout << "Total: passed=" << total.passed << " failed=" << total.failed
              << " skipped=" << total.skipped << std::endl;
    std::cout.flush();

    // 正常退出: 从 main 返回以刷新 stdout 并运行析构 (避免 _Exit 丢失末尾输出/掩盖资源泄漏)
    return (total.failed > 0 || unallowedSkips > 0) ? 1 : 0;
}
