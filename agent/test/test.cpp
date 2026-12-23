#include "agentxx-test/core/test_a2a.h"
#include "agentxx-test/core/test_acp.h"
#include "agentxx-test/core/test_agent.h"
#include "agentxx-test/core/test_agent_host.h"
#include "agentxx-test/core/test_aho_corasick.h"
#include "agentxx-test/core/test_anthropic_provider.h"
#include "agentxx-test/core/test_assembly_snapshot.h"
#include "agentxx-test/core/test_async_work.h"
#include "agentxx-test/core/test_async_tools.h"
#include "agentxx-test/core/test_boundaries.h"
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
#include "agentxx-test/test_coro_util.h"
#include <chrono>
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

asio::io_context ioCtx;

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

    // 界面描述层的客户端定义（本客户端的语义色）：与正式启动一致，跑测试前先装好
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
        runSync("boundaries", agentxx::test::testBoundaries);
        runSync("assembly_snapshot", agentxx::test::testAssemblySnapshotConfig);
        runSync("config_validation", agentxx::test::testConfigValidation);
        runSync("control_identity", agentxx::test::testControlIdentity);
        runSync("control_info", agentxx::test::testControlInfo);
        runSync("control_uri", agentxx::test::testControlUri);
        runSync("control_mcp", agentxx::test::testControlMcp);
        runSync("config_keys", agentxx::test::testConfigKeys);
        runSync("config_map", agentxx::test::testConfigMap);
        runSync("log_modules", agentxx::test::testLogModuleLevels);
        runSync("task_scope", agentxx::test::testTaskScopeSemantics);
        runSync("string_util", agentxx::test::testStringUtil);
        runSync("invisible_text", agentxx::test::testInvisibleText);
        runSync("chatbot_core", agentxx::test::testChatbotCore);
        runSync("chatbot_task", agentxx::test::testChatbotTask);
        runSync("chatbot_qq", agentxx::test::testChatbotQq);
        runSync("chatbot_media", agentxx::test::testChatbotMedia);
        runSync("regex", agentxx::test::testRegex);
        runSync("json", agentxx::test::testJson);
        runSync("persist_semantics", agentxx::test::testPersistSemantics);
        runSync("prompt_stability", agentxx::test::testPromptSectionOrder);
        runSync("json_view", agentxx::test::testJsonView);
        runSync("json_reflection", agentxx::test::testJsonReflection);
        runSync("llm_error", agentxx::test::testLlmError);
        runSync("provider_call_scope", agentxx::test::testProviderCallScope);
        runSync("diff_util", agentxx::test::testDiffUtil);
        runSync("events", agentxx::test::test_events);
        runSync("concurrency", agentxx::test::testConcurrency);
        runSync("misc_fixes", agentxx::test::testMiscFixes);
        runSync("graph_data", agentxx::test::testGraphData);
        runSync("aho_corasick", agentxx::test::testAhoCorasick);
        runSync("observability", agentxx::test::testObservability);
        runSync("util_misc", agentxx::test::testUtilMisc);
        runSync("training", agentxx::test::testTraining);
        runSync("settings_db", agentxx::test::testSettingsDb);
        runSync("session_schema", agentxx::test::testSessionSchema);
        runSync("storage_consistency", agentxx::test::testStorageConsistency);
        runSync("writer_lease", agentxx::test::testWriterLease);
        runSync("toolcall_args", agentxx::test::testToolcallArgs);
        runSync("view_replica", agentxx::test::testViewReplica);
        runSync("wire_roundtrip", agentxx::test::testWireRoundtrip);
        runSync("wire_schema", agentxx::test::testWireSchema);
        runSync("test_modules", agentxx::test::testTestModules);
        runSync("interrupt_ui", agentxx::test::testInterruptUi);
        runSync("ui_items", agentxx::test::testUiItems);
        runSync("ui_kit", agentxx::test::testUiKit);
        runSync("ffi_c_api", agentxx::test::testFfiCApi);
        runSync("plugin_runtime", agentxx::test::testPluginRuntime);
        runSync("plugin_sdk", agentxx::test::testPluginSdk);
        runSync("plugin_bridge", agentxx::test::testPluginBridge);
#ifdef AGENTXX_BUILD_CLIENT
        runSync("config_loader", agentxx::test::testConfigLoader);
        runSync("banner_art", agentxx::test::testBannerArt);
        runSync("tui_settings", agentxx::test::testTuiSettings);
        runSync("update_check", agentxx::test::testUpdateCheck);
        runSync("tui_input", agentxx::test::testTuiInput);
        runSync("tui_interrupt", agentxx::test::testTuiInterrupt);
        runSync("tui_scroll", agentxx::test::testTuiScroll);
        runSync("tui_lazy_view", agentxx::test::testTuiLazyView);
        runSync("tui_sidebar", agentxx::test::testTuiSidebar);
        runSync("tui_context_overlay", agentxx::test::testTuiContextOverlay);
        runSync("tui_form", agentxx::test::testTuiForm);
        runSync("tui_stream", agentxx::test::testTuiStream);
        runSync("tui_surface", agentxx::test::testTuiSurface);
        runSync("console_state", agentxx::test::testConsoleState);
        runSync("tui_theme", agentxx::test::testTuiTheme);
        runSync("tui_tool_header", agentxx::test::testTuiToolHeader);
        runSync("tui_ui_items", agentxx::test::testTuiUiItems);
        runSync("tui_widget", agentxx::test::testTuiWidget);
        runSync("ui_snapshot", agentxx::test::testUiSnapshots);
        runSync("tui_model", agentxx::test::testTuiModels);
        runSync("jsonl_runner", agentxx::test::testJsonlRunner);
        runSync("training_mode", agentxx::test::testTrainingMode);
        runSync("ui_capabilities", agentxx::test::testUiCapabilities);
        runSync("sessionId", agentxx::test::testSessionId);
        runSync("mermaid_state", agentxx::test::testMermaidState);
        runSync("markdown_block", agentxx::test::testMarkdownBlock);
        runSync("ftxui_text", agentxx::test::testFtxuiText);
        runSync("markdown_flow", agentxx::test::testMarkdownFlow);
#endif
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

                co_await run("event_stream", agentxx::test::run_event_stream_tests);
                co_await run("event_hub", agentxx::test::run_event_hub_tests);
                co_await run("event_tools", agentxx::test::run_event_tools_tests);
                co_await run("event_delivery", agentxx::test::run_event_delivery_tests);
                co_await run("event_subagent", agentxx::test::run_event_subagent_tests);
                co_await run("async_work", agentxx::test::run_async_work_tests);
                co_await run("async_tools", agentxx::test::run_async_tools_tests);
                co_await run("feature_points", agentxx::test::run_feature_points_tests);
                co_await run("media_prepare", agentxx::test::run_media_prepare_tests);
                co_await run("event_bridge", agentxx::test::run_event_bridge_tests);
                co_await run("interrupt_bus", agentxx::test::run_interrupt_bus_tests);
                co_await run("subagent_bus", agentxx::test::run_subagent_bus_tests);
                co_await run("subagent_tool", agentxx::test::run_subagent_tool_tests);
                co_await run("agent_host", agentxx::test::run_agent_host_tests);
                co_await runCtx(
                    "string_tools",
                    agentxx::test::run_string_tools_tests,
                    agentContext
                );
                co_await runCtx("math_tools", agentxx::test::run_math_tools_tests, agentContext);
                co_await run("share_store", agentxx::test::run_share_store_tests);
                co_await run("session_persistence", agentxx::test::run_session_persistence_tests);
                co_await run("local_host_runtime", agentxx::test::run_local_host_runtime_tests);
                co_await runCtx(
                    "rag_search",
                    agentxx::test::run_rag_search_tools_tests,
                    agentContext
                );
                co_await runCtx("datetime", agentxx::test::run_datetime_tool_tests, agentContext);
                co_await runCtx(
                    "filesystem",
                    agentxx::test::run_filesystem_tools_tests,
                    agentContext
                );
                co_await runCtx("command", agentxx::test::run_command_tools_tests, agentContext);
                co_await run("worktree", agentxx::test::run_worktree_tests);
                co_await runCtx(
                    "web_search",
                    agentxx::test::run_web_search_tools_tests,
                    agentContext
                );
                co_await runCtx(
                    "codegraph",
                    agentxx::test::run_codegraph_tools_tests,
                    agentContext
                );
                co_await runCtx(
                    "screen_capture",
                    agentxx::test::run_screen_capture_tests,
                    agentContext
                );
                co_await runCtx("cpu_gpu", agentxx::test::run_cpu_gpu_use_tests, agentContext);
                co_await runCtx(
                    "text_selection",
                    agentxx::test::run_text_selection_monitor_tests,
                    agentContext
                );
                co_await run("http", agentxx::test::run_http_client_tests);
                co_await run("chatbot_media_io", agentxx::test::testChatbotMediaIo);
                co_await run("network_timeout", agentxx::test::run_network_timeout_tests);
                co_await run("websocket", agentxx::test::run_websocket_tests);
                co_await run("control_commands", agentxx::test::run_control_command_tests);
                co_await run("remote_agent", agentxx::test::run_remote_agent_tests);
                co_await run("mcp", agentxx::test::run_mcp_tests);
                co_await run("acp", agentxx::test::run_acp_tests);
                co_await run("a2a", agentxx::test::run_a2a_tests);
                co_await run("openai_provider", agentxx::test::run_openai_provider_tests);
                co_await run("permission", agentxx::test::run_permission_tests);
                co_await run("input_delivery", agentxx::test::run_input_delivery_tests);
                co_await run("fake_provider", agentxx::test::run_fake_provider_tests);
                co_await run("session_admin", agentxx::test::run_session_admin_tests);
                co_await run("session_sync", agentxx::test::run_session_sync_tests);
                co_await run("prompt_stability_io", agentxx::test::run_prompt_stability_tests);
                co_await run("prompt_sources", agentxx::test::run_prompt_source_tests);
                co_await run("prompt_cache_prefix", agentxx::test::run_prompt_cache_prefix_tests);
                co_await run("assembly_snapshot_io", agentxx::test::run_assembly_snapshot_tests);
                co_await run("startup_check", agentxx::test::run_startup_check_tests);
                co_await run("shutdown_stages", agentxx::test::run_shutdown_stage_tests);

                co_await run("anthropic_provider", agentxx::test::run_anthropic_provider_tests);
                co_await run("plugins", agentxx::test::run_plugin_tests);
                co_await run("plugin_llm_uncensored", agentxx::test::run_llm_uncensored_tests);
                co_await run("plugin_cleanup", agentxx::test::run_plugin_cleanup_tests);
                co_await run("plugin_feature", agentxx::test::run_plugin_feature_tests);
                co_await run("paddle_ocr", agentxx::test::run_paddle_ocr_tests);
        co_await run("plugin_point", agentxx::test::run_plugin_point_tests);
        co_await run("plugin_net", agentxx::test::run_plugin_net_tests);
        co_await run("ggml_runtime", agentxx::test::run_ggml_runtime_tests);
                co_await run("plugin_broadcast", agentxx::test::run_plugin_broadcast_tests);
                co_await run("plugin_dispatch", agentxx::test::run_plugin_dispatch_tests);
                co_await run("plugin_executor", agentxx::test::run_plugin_executor_tests);
                co_await run("plugin_resources", agentxx::test::run_plugin_resource_tests);
                co_await run("plugin_host_mount", agentxx::test::run_plugin_host_mount_tests);
                co_await run(
                    "plugin_agent_runtime",
                    agentxx::test::run_plugin_agent_runtime_tests
                );
                co_await run(
                    "plugin_example_runtime",
                    agentxx::test::run_plugin_example_runtime_tests
                );
                co_await run(
                    "plugin_example_chatbot",
                    agentxx::test::run_plugin_example_chatbot_tests
                );
                co_await run("plugin_multi_mount", agentxx::test::run_plugin_multi_mount_tests);
                co_await run(
                    "plugin_multi_instance",
                    agentxx::test::run_plugin_multi_instance_tests
                );
                co_await run("client_plugins", agentxx::test::run_client_plugin_tests);
                co_await run("cancel", agentxx::test::run_cancel_tests);
                co_await run("race_guards", agentxx::test::run_race_guard_tests);
                co_await run("message_supplement", agentxx::test::run_message_supplement_tests);
                co_await run("summarization", agentxx::test::run_summarization_tests);
                co_await run("checkpoint_store", agentxx::test::run_checkpoint_store_tests);
                co_await run("agent", agentxx::test::run_agent_tests);
                co_await run("usage_ledger", agentxx::test::test_usage_ledger);
                co_await run("toolcall_parallel", agentxx::test::run_toolcall_parallel_tests);
                co_await run("http_recorder", agentxx::test::run_http_recorder_tests);
                co_await run("jsonl_mode", agentxx::test::run_jsonl_mode_tests);
                co_await run("memgrowth", agentxx::test::run_memgrowth_tests);

                ioCtx.stop();
            }),
            asio::detached
        );
        ioCtx.run();
    }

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
