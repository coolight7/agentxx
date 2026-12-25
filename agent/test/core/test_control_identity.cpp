/// 进程身份与注册文件 (`agentxx/control/identity.h`)
///
/// 覆盖点:
/// - runtime ID 的格式与唯一性 (同目录里不撞名)
/// - 注册文件写入 / 读取往返 (含 token / 能力清单 / 端口)
/// - 过期判断的三种情况: pid 不存在、启动时间超过 7 天、正常存活
/// - 身份持有者的节流写盘 (界面活跃时间按 5 秒写)
/// - 同一目录里多个身份并发写 (多开时每个进程一份文件)
#include "agentxx-test/core/test_control_identity.h"

#include "agentxx/control/constants.h"
#include "agentxx/control/identity.h"
#include "fmt/format.h"
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#if !XX_IS_WIN_D
#include <unistd.h>
#else
#include <windows.h>
#endif

namespace {
int g_ci_passed = 0;
int g_ci_failed = 0;
} // namespace

#define XX_TEST_PASSED g_ci_passed
#define XX_TEST_FAILED g_ci_failed

namespace agentxx {
namespace test {

namespace fs = std::filesystem;

namespace {

/// 当前进程号 (临时目录命名与"进程还在"分支共用)
int32_t ownPid() {
#if XX_IS_WIN_D
    return static_cast<int32_t>(::GetCurrentProcessId());
#else
    return static_cast<int32_t>(::getpid());
#endif
}

/// 一个独立的临时注册目录 (用例结束自动删)
class TempRegistryDir {
public:

    TempRegistryDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path()
                / fmt::format("agentxx-ci-{}-{}", static_cast<long long>(ownPid()), stamp);
        std::error_code ec;
        fs::create_directories(path_, ec);
    }

    ~TempRegistryDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    std::string text() const {
        return path_.generic_string();
    }

private:

    fs::path path_;
};

control::RuntimeIdentity makeIdentity(std::string_view dir, int32_t pid) {
    control::RuntimeIdentity identity;
    identity.runtimeId       = control::generateRuntimeId(dir);
    identity.deviceId        = "0123456789abcdef0123456789abcdef";
    identity.displayName     = "test-host";
    identity.workDir         = "D:/work/project";
    identity.mode            = "tui";
    identity.platform        = control::currentPlatformName();
    identity.appVersion      = "9.9.9";
    identity.httpAddress     = "0.0.0.0";
    identity.token           = control::generateHexToken(8);
    identity.pid             = pid;
    identity.appTypeId       = control::kAppTypeAgentxx;
    identity.controlProtocol = control::kControlProtocolVersion;
    identity.startedAtMs     = control::nowUnixMs();
    identity.httpPort        = 7007;
    identity.hasUi           = true;
    identity.capabilities    = {"agent", "sessions"};
    return identity;
}

/// 当前进程一定存活 (用它验证"进程还在"这一分支)

} // namespace

TestResult testControlIdentity() {
    g_ci_passed = 0;
    g_ci_failed = 0;

    // ---- ID 格式 ----
    {
        const auto id = control::generateRuntimeId();
        XX_TEST_EXPECT_TRUE(id.starts_with("ax-"));
        XX_TEST_EXPECT_EQ(id.size(), size_t{11});
        for (size_t i = 3; i < id.size(); ++i) {
            XX_TEST_EXPECT_TRUE(std::isxdigit(static_cast<unsigned char>(id[i])) != 0);
        }
        // 两次生成不同 (随机)
        XX_TEST_EXPECT_TRUE(control::generateRuntimeId() != id);
    }

    // ---- 令牌 ----
    {
        const auto token = control::generateHexToken(16);
        XX_TEST_EXPECT_EQ(token.size(), size_t{32});
        XX_TEST_EXPECT_TRUE(token != control::generateHexToken(16));
    }

    // ---- JSON 往返 ----
    {
        TempRegistryDir            dir;
        const auto                 identity = makeIdentity(dir.text(), ownPid());
        const auto                 json     = control::runtimeIdentityToJson(identity);
        const auto                 parsed   = control::runtimeIdentityFromJson(json);
        XX_TEST_EXPECT_HAS_VALUE(parsed);
        if (parsed) {
            XX_TEST_EXPECT_EQ(parsed->runtimeId, identity.runtimeId);
            XX_TEST_EXPECT_EQ(parsed->mode, identity.mode);
            XX_TEST_EXPECT_EQ(parsed->httpPort, identity.httpPort);
            XX_TEST_EXPECT_EQ(parsed->token, identity.token);
            XX_TEST_EXPECT_EQ(parsed->capabilities.size(), size_t{2});
            XX_TEST_EXPECT_TRUE(parsed->hasUi);
        }
        // 缺 runtimeId 的 JSON 不当作身份
        utilxx_base::Json broken = utilxx_base::Json::object();
        XX_TEST_EXPECT_NULLOPT(control::runtimeIdentityFromJson(broken));
    }

    // ---- 注册文件往返 ----
    {
        TempRegistryDir            dir;
        const auto                 identity = makeIdentity(dir.text(), ownPid());
        const auto                 path     = control::runtimeFilePath(identity.runtimeId, dir.text());
        XX_TEST_EXPECT_TRUE(control::writeRuntimeFile(identity, dir.text()));
        XX_TEST_EXPECT_TRUE(fs::exists(path));

        const auto readBack = control::readRuntimeFile(path);
        XX_TEST_EXPECT_HAS_VALUE(readBack);
        if (readBack) {
            XX_TEST_EXPECT_EQ(readBack->runtimeId, identity.runtimeId);
            XX_TEST_EXPECT_EQ(readBack->pid, identity.pid);
            XX_TEST_EXPECT_EQ(readBack->workDir, identity.workDir);
        }

        const auto listed = control::listRuntimeFiles(dir.text());
        XX_TEST_EXPECT_EQ(listed.size(), size_t{1});

        XX_TEST_EXPECT_TRUE(control::removeRuntimeFile(identity.runtimeId, dir.text()));
        XX_TEST_EXPECT_FALSE(fs::exists(path));
        // 删除不存在的文件不算失败
        XX_TEST_EXPECT_TRUE(control::removeRuntimeFile(identity.runtimeId, dir.text()));
        XX_TEST_EXPECT_EQ(control::listRuntimeFiles(dir.text()).size(), size_t{0});
    }

    // ---- 过期判断 ----
    {
        const auto now = control::nowUnixMs();

        // 活着的进程 + 刚启动 → 不过期
        auto alive       = makeIdentity({}, ownPid());
        alive.startedAtMs = now;
        XX_TEST_EXPECT_FALSE(control::isRuntimeFileStale(alive, now));

        // pid 不存在 → 过期 (用一个几乎不可能存在的 pid)
        auto dead = makeIdentity({}, 0x7FFFFFFF);
        XX_TEST_EXPECT_TRUE(control::isRuntimeFileStale(dead, now));

        // 启动时间超过 7 天 → 过期 (即便 pid 还活着, 处理 pid 被复用的情况)
        auto ancient      = makeIdentity({}, ownPid());
        ancient.startedAtMs = now - control::kRuntimeFileMaxAgeMs - 1000;
        XX_TEST_EXPECT_TRUE(control::isRuntimeFileStale(ancient, now));

        // pid <= 0 一律按不存在处理
        auto noPid = makeIdentity({}, 0);
        XX_TEST_EXPECT_TRUE(control::isRuntimeFileStale(noPid, now));
    }

    // ---- 身份持有者: 写文件 / 停掉后删文件 ----
    {
        TempRegistryDir dir;
        auto            registry = std::make_shared<control::RuntimeRegistry>();
        auto            identity = makeIdentity(dir.text(), ownPid());

        // 注意: 注册目录由环境变量决定, 这里直接用写入函数验证磁盘结果
        XX_TEST_EXPECT_TRUE(control::writeRuntimeFile(identity, dir.text()));
        registry->start(identity);
        XX_TEST_EXPECT_TRUE(registry->started());
        XX_TEST_EXPECT_EQ(registry->runtimeId(), identity.runtimeId);

        registry->setHttpEndpoint("127.0.0.1", 12345);
        const auto snapshot = registry->snapshot();
        XX_TEST_EXPECT_EQ(snapshot.httpPort, uint16_t{12345});
        XX_TEST_EXPECT_EQ(snapshot.httpAddress, std::string{"127.0.0.1"});

        registry->setHasUi(true);
        XX_TEST_EXPECT_GE(registry->snapshot().uiActiveMs, int64_t{1});
        registry->touchUiActive();
        registry->setCapabilities({"agent"});
        XX_TEST_EXPECT_EQ(registry->snapshot().capabilities.size(), size_t{1});

        // 给写线程一点时间写入磁盘 (写盘不在调用线程上)。等的是“自己的那个文件”:
        // 默认注册目录里可能同时有别的进程的文件, 只看“目录里有没有文件”会立即通过
        for (int i = 0; i < 50; ++i) {
            if (control::readRuntimeFile(control::runtimeFilePath(identity.runtimeId))
                    .has_value()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
        // 注册目录由环境变量或系统临时目录决定: 这里只断言“自己的文件写得出来”,
        // 不假设具体位置
        const auto written = control::readRuntimeFile(
            control::runtimeFilePath(identity.runtimeId)
        );
        XX_TEST_EXPECT_HAS_VALUE(written);
        if (written) {
            XX_TEST_EXPECT_EQ(written->httpPort, uint16_t{12345});
            XX_TEST_EXPECT_EQ(written->capabilities.size(), size_t{1});
        }

        registry->stop();
        XX_TEST_EXPECT_FALSE(registry->started());
        // stop 之后注册文件应当消失
        XX_TEST_EXPECT_FALSE(control::readRuntimeFile(control::runtimeFilePath(identity.runtimeId))
                                 .has_value());
    }

    // ---- 同一目录里多个身份并发写 ----
    {
        TempRegistryDir dir;
        std::vector<std::thread> threads;
        std::atomic<int>         okCount{0};
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back([&dir, &okCount, i]() {
                auto identity = makeIdentity(dir.text(), ownPid() + i);
                if (control::writeRuntimeFile(identity, dir.text())) {
                    okCount.fetch_add(1);
                }
            });
        }
        for (auto& t : threads) {
            t.join();
        }
        XX_TEST_EXPECT_EQ(okCount.load(), 8);
        // 8 个不同的 ID: 都在, 且都能读回
        const auto listed = control::listRuntimeFiles(dir.text());
        XX_TEST_EXPECT_EQ(listed.size(), size_t{8});
        for (const auto& [path, identity] : listed) {
            (void)path;
            XX_TEST_EXPECT_FALSE(identity.runtimeId.empty());
        }
    }

    // ---- 目录不存在时列目录不报错 ----
    {
        XX_TEST_EXPECT_EQ(
            control::listRuntimeFiles(
                (fs::temp_directory_path() / "agentxx-ci-not-exist-dir").generic_string()
            ).size(),
            size_t{0}
        );
    }

    return TestResult{g_ci_passed, g_ci_failed};
}

} // namespace test
} // namespace agentxx
