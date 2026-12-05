/// 启动检查测试
///
/// 覆盖:
/// - 启用但路径不存在的插件: 启动检查记录“路径不存在, 将被跳过”
/// - 禁用且路径不存在的插件: 不加载也不检查, 不产生任何警告
/// - 禁用且 path 为空的插件: 同样不告警 (禁用条目整体不参与检查)
#include "agentxx-test/core/test_startup_check.h"

#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/config.h"
#include <chrono>
#include <filesystem>
#include <fmt/format.h>
#include <memory>
#include <string>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见)
int g_sc_passed = 0;
int g_sc_failed = 0;
} // namespace

#define XX_TEST_PASSED g_sc_passed
#define XX_TEST_FAILED g_sc_failed

namespace fs = std::filesystem;

namespace agentxx {
namespace test {

namespace {

/// 收集 Warn/Error 日志文本 (启动检查只写 WARN, 其他级别不参与断言)
class WarnCaptureSink : public utilxx_base::LogSink {
public:

    /// 是否存在一条 Warn/Error 日志包含指定文本
    bool contains(std::string_view text) const {
        for (const auto& line : lines) {
            if (line.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    /// 已收到的 Warn/Error 日志文本
    std::vector<std::string> lines;

protected:

    void onLog(const utilxx_base::LogEntry& entry) override {
        if (entry.level == utilxx_base::LogLevel::Warn
            || entry.level == utilxx_base::LogLevel::Error) {
            lines.push_back(entry.message);
        }
    }
};

/// 一个"保证不存在"的插件路径: 只在临时目录下拼名字, 不创建任何文件
std::string missingPluginPath(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return (fs::temp_directory_path() / fmt::format("agentxx_startup_check_{}_{}", tag, stamp))
        .string();
}

/// 最小可用配置: 一个不发起网络请求的模型; 不配 data_dir 走内存模式 (init 不写磁盘)
std::shared_ptr<agentxx::agent::AgentConfig> makeConfig() {
    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.type      = "openai";
    cfg->model.name      = "test-model";
    cfg->model.modelName = "test-model";
    cfg->model.baseUrl   = "http://127.0.0.1:1/v1";
    cfg->model.apiKey    = "EMPTY";
    return cfg;
}

} // namespace

asio::awaitable<TestResult> run_startup_check_tests() {
    const int passedBefore = g_sc_passed;
    const int failedBefore = g_sc_failed;

    const auto disabledMissingPath = missingPluginPath("disabled");
    const auto enabledMissingPath  = missingPluginPath("enabled");

    auto cfg = makeConfig();
    {
        // 禁用 + 路径不存在: 不加载, 也不该报路径问题
        agentxx::agent::PluginConfig disabledMissing;
        disabledMissing.path    = disabledMissingPath;
        disabledMissing.enabled = false;
        cfg->plugins.push_back(std::move(disabledMissing));

        // 禁用 + path 为空: 同样整体跳过, 不报“空 path 被忽略”
        agentxx::agent::PluginConfig disabledEmpty;
        disabledEmpty.enabled = false;
        cfg->plugins.push_back(std::move(disabledEmpty));

        // 启用 + 路径不存在: 启动检查要说明“将被跳过”
        agentxx::agent::PluginConfig enabledMissing;
        enabledMissing.path = enabledMissingPath;
        cfg->plugins.push_back(std::move(enabledMissing));
    }

    auto sink = std::make_shared<WarnCaptureSink>();
    utilxx_base::LogDispatcher::instance().addSink(sink);

    auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
    co_await agent->init();

    // dispatch 只入队: pump 之后 onLog 才会执行
    sink->pump();
    utilxx_base::LogDispatcher::instance().removeSink(sink);

    // 启用条目: 有告警, 且告警里带着该路径
    XX_TEST_EXPECT_TRUE(
        sink->contains(fmt::format("startup check: plugin path not found: {}", enabledMissingPath))
    );

    // 禁用条目: 不加载就不该被检查, 任何警告里都不应出现
    XX_TEST_EXPECT_FALSE(sink->contains(disabledMissingPath));
    XX_TEST_EXPECT_FALSE(sink->contains("startup check: plugin entry with empty path is ignored"));

    co_return TestResult{g_sc_passed - passedBefore, g_sc_failed - failedBefore};
}

} // namespace test
} // namespace agentxx
