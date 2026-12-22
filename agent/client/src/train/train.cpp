#include "agentxx-client/train/train.h"

#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/control/uri_scheme.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/signal_set.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <chrono>
#include <csignal>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx::client {

std::string findProjectRoot(std::string_view overrideRoot) {
    namespace fs = std::filesystem;
    if (!overrideRoot.empty()) {
        return fs::path(overrideRoot).lexically_normal().generic_string();
    }
    // 项目根的标志: 同时有 `agent/` 与 `resource/` 两个目录
    const auto looksLikeRoot = [](const fs::path& dir) {
        std::error_code ec;
        return fs::is_directory(dir / "agent", ec) && fs::is_directory(dir / "resource", ec);
    };
    const auto searchUp = [&looksLikeRoot](fs::path start) -> std::string {
        for (int i = 0; i < 8 && !start.empty(); ++i) {
            if (looksLikeRoot(start)) {
                return start.lexically_normal().generic_string();
            }
            const auto parent = start.parent_path();
            if (parent == start) {
                break;
            }
            start = parent;
        }
        return {};
    };
    // 先按可执行文件位置找: 开发构建里 exe 在 `agent/build/...` 下, 向上就能找到仓库
    if (const auto exe = control::currentExecutablePath(); !exe.empty()) {
        if (auto found = searchUp(fs::path(exe).parent_path()); !found.empty()) {
            return found;
        }
    }
    // 再按当前工作目录找 (旧行为); 都找不到就返回当前工作目录
    std::error_code ec;
    const auto      cwd = fs::current_path(ec);
    if (ec) {
        return {};
    }
    if (auto found = searchUp(cwd); !found.empty()) {
        return found;
    }
    return cwd.lexically_normal().generic_string();
}

void replacePlaceholders(
    std::vector<agentxx::agent::TrainingTestCase>& cases,
    std::string_view                               projectRoot
) {
    constexpr std::string_view placeholder = "{agentxx_root}";
    for (auto& tc : cases) {
        for (auto* field : {&tc.input, &tc.expectedOutput}) {
            // 每处都要替: 插入的 projectRoot 本身可能含占位符文本, 替换后跳过它
            size_t pos = 0;
            while ((pos = field->find(placeholder, pos)) != std::string::npos) {
                field->replace(pos, placeholder.size(), projectRoot);
                pos += projectRoot.size();
            }
        }
    }
}

namespace {

/// 把新加载的用例追加到现有列表, 重名时补 `#N` 后缀
/// - 评测按用例名记分, 两批用例重名会互相覆盖
void appendUniqueCases(
    std::vector<agentxx::agent::TrainingTestCase>& dest,
    std::vector<agentxx::agent::TrainingTestCase>  more
) {
    std::set<std::string> used;
    for (const auto& tc : dest) {
        used.insert(tc.name);
    }
    for (auto& tc : more) {
        int         suffix     = 1;
        std::string uniqueName = tc.name;
        while (!used.insert(uniqueName).second) {
            uniqueName = fmt::format("{}#{}", tc.name, ++suffix);
        }
        tc.name = std::move(uniqueName);
        dest.push_back(std::move(tc));
    }
}

} // namespace

void runTrainingMode(
    std::shared_ptr<agentxx::agent::AgentConfig> baseConfig,
    std::shared_ptr<agentxx::agent::AgentConfig> scorerConfig,
    std::shared_ptr<agentxx::agent::AgentConfig> optimizerConfig,
    const TrainingModeOptions&                   options
) {
    XX_OUT("======= Agentxx Training Mode =======");

    // 训练主代理需要完整工具链, 使用 CodeAgent;
    // 评分器/优化器只需一次纯文本补全, 使用轻量 BaseAgent:
    // 不注册编程工具与中间件栈, 避免评分模型误调工具导致输出为空/被污染,
    // 也省去权限 HIL / summarization 等无谓开销。
    // (system prompt 由 EvolutionTrainingAgent.runLLMAgent 每次调用时写入 config)
    auto trainAgent     = std::make_shared<agentxx::agent::CodeAgent>(baseConfig);
    auto scorerAgent    = std::make_shared<agentxx::agent::BaseAgent>(scorerConfig);
    auto optimizerAgent = std::make_shared<agentxx::agent::BaseAgent>(optimizerConfig);

    const std::string projectRoot = findProjectRoot(options.projectRoot);
    const std::string dataDir     = fmt::format("{}/resource/train/data", projectRoot);
    const std::string resultsDir  = fmt::format("{}/resource/train/results", projectRoot);

    agentxx::agent::EvolutionTrainingConfig trainCfg;

    trainCfg.topK                 = options.topK;
    trainCfg.mutateCount          = options.mutateCount;
    trainCfg.childrenPerParent    = options.childrenPerParent;
    trainCfg.convergenceThreshold = options.convergenceThreshold;
    trainCfg.verbose              = options.verbose;
    {
        auto now = std::chrono::system_clock::now();
#if XX_IS_WIN_D || defined(_LIBCPP_VERSION)
        std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm     tm{};
#if XX_IS_WIN_D
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
        std::string timestamp(buf);
#else
        std::chrono::zoned_time local_time{std::chrono::current_zone(), now};
        std::string             timestamp = std::format("{:%Y%m%d_%H%M%S}", local_time);
#endif

        trainCfg.saveFilePath = (std::filesystem::path(resultsDir)
                                 / fmt::format("training_prompts_{}.json", timestamp))
                                    .generic_string();
    }

    {
        XX_OUT("[Training] Project root: {}", projectRoot);
        XX_OUT("[Training] Loading test cases from: {}", dataDir);

        if (std::filesystem::exists(dataDir)) {
            // 库内递归加载器 (含子目录), 并做用例名唯一化
            trainCfg.testCases = agentxx::agent::loadTestCasesFromDirectory(dataDir, true);
            replacePlaceholders(trainCfg.testCases, projectRoot);
            XX_OUT(
                "[Training] Loaded {} test cases from resource/train/data",
                trainCfg.testCases.size()
            );
        } else {
            XX_LOGE("[Training] Data directory not found: {}", dataDir);
        }
    }

    {
        // 额外用例文件: 默认看当前目录的 ./training_testcases.json, 存在就追加
        // (不是替掉目录里加载的用例); 显式指定的文件不存在算错误
        const bool  explicitFile = !options.testCasesFile.empty();
        const auto  tcFileName   = explicitFile ? std::string{options.testCasesFile}
                                                : std::string{"./training_testcases.json"};
        std::ifstream tcFile(tcFileName);
        if (tcFile.is_open()) {
            agentxx::util::catchError<bool>(
                [&]() -> bool {
                    std::string content(
                        (std::istreambuf_iterator<char>(tcFile)),
                        std::istreambuf_iterator<char>()
                    );
                    auto j = utilxx_base::Json::parse(content);
                    if (j.is_array()) {
                        // 复用库内解析: 字段语义与文件加载完全一致, 含重名唯一化
                        auto more = agentxx::agent::testCasesFromJson(j);
                        replacePlaceholders(more, projectRoot);
                        appendUniqueCases(trainCfg.testCases, std::move(more));
                        XX_OUT(
                            "[Training] Loaded {} test cases from {}",
                            trainCfg.testCases.size(),
                            tcFileName
                        );
                    }
                    return true;
                },
                [&tcFileName](std::string errmsg) -> bool {
                    XX_LOGE("[Training] Failed to parse {}: {}", tcFileName, errmsg);
                    return false;
                }
            );
        } else if (explicitFile) {
            XX_LOGE("[Training] Test case file not found: {}", tcFileName);
            return;
        }
    }

    if (trainCfg.testCases.empty()) {
        XX_LOGE("[Training] No test cases available. Aborting.");
        return;
    }

    XX_OUT("[Training] Test cases: {}", trainCfg.testCases.size());
    XX_OUT("[Training] Save path: {}", trainCfg.saveFilePath);
    XX_OUT("[Training] Top K: {}", trainCfg.topK);
    XX_OUT("[Training] Starting evolution loop...");

    asio::io_context trainIoCtx;

    // 取消令牌: Ctrl+C(SIGINT)/SIGTERM 时优雅停止训练 (保存当前进度后退出)
    auto cancelToken     = std::make_shared<neograph::graph::CancelToken>();
    trainCfg.cancelToken = cancelToken;

    asio::signal_set signals(trainIoCtx, SIGINT, SIGTERM);
    signals.async_wait([&cancelToken, &signals](const std::error_code& ec, int sig) {
        if (ec) {
            return; // 被主动 cancel, 正常退出路径
        }
        XX_LOGW(
            "[Training] Received signal {}, cancelling training gracefully "
            "(progress will be saved)...",
            sig
        );
        if (cancelToken) {
            cancelToken->cancel();
        }
        // 注销信号监听: 之后再次 Ctrl+C 按默认行为立即终止进程
        signals.clear();
    });

    asio::co_spawn(
        trainIoCtx,
        [&]() -> asio::awaitable<void> {
            // catchErrorAsync: 初始化/训练中的普通错误记录日志后结束;
            // 取消与中断类异常默认放行 (本项目异常处理约定)
            co_await agentxx::util::catchErrorAsync<bool>(
                [&]() -> asio::awaitable<bool> {
                    XX_OUT("[Training] Initializing agents...");
                    co_await trainAgent->init();
                    co_await scorerAgent->init();
                    co_await optimizerAgent->init();
                    XX_OUT("[Training] All agents initialized.");

                    agentxx::agent::EvolutionTrainingAgent trainer(
                        scorerAgent,
                        trainAgent,
                        optimizerAgent
                    );
                    trainer.seedInitialPopulationFromAgent();

                    XX_OUT("[Training] Entering evolution loop...");
                    co_await trainer.runEvolutionLoop(trainCfg);
                    co_return true;
                },
                [](std::string errmsg) -> asio::awaitable<bool> {
                    XX_LOGE("[Training] Training stopped by error: {}", errmsg);
                    co_return false;
                }
            );
            XX_OUT("[Training] Finished.");
            // 收尾: 三个 agent 都走一遍安全关闭 (卸载插件、写完会话)
            co_await trainAgent->shutdownAsync();
            co_await scorerAgent->shutdownAsync();
            co_await optimizerAgent->shutdownAsync();
            // 结束信号监听, 让 io_context::run() 可以返回
            signals.cancel();
            co_return;
        },
        asio::detached
    );

    trainIoCtx.run();
}

} // namespace agentxx::client
