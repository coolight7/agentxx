/// 深链接解析与目标选择 (`agentxx/control/deeplink.h`)
///
/// 覆盖点:
/// - 链接形式: `send` / `call` / `open` / `session` / `devices` 与 `target/…` 简写
/// - 百分号解码 (`%20` 换成空格, `+` 不当空格, 非法转义原样保留)
/// - 报错分支: 缺字段、`args` 不是 JSON、不认识的 host、非 agentxx://、超长
/// - 目标选择四条规则: 带 target、最近活跃的带界面 runtime、唯一 runtime、有歧义时报错
#include "agentxx-test/core/test_control_uri.h"

#include "agentxx/control/deeplink.h"
#include "agentxx/control/uri_scheme.h"
#include "fmt/format.h"
#include <string>
#include <vector>

namespace {
int g_cu_passed = 0;
int g_cu_failed = 0;
} // namespace

#define XX_TEST_PASSED g_cu_passed
#define XX_TEST_FAILED g_cu_failed

namespace agentxx {
namespace test {

namespace {

using agentxx::control::RuntimeIdentity;
namespace deeplink = agentxx::control::deeplink;

RuntimeIdentity makeRuntime(
    std::string  id,
    std::string  mode,
    bool         hasUi,
    int64_t      uiActiveMs,
    int64_t      startedAtMs,
    std::string  workDir = {}
) {
    RuntimeIdentity identity;
    identity.runtimeId   = std::move(id);
    identity.mode        = std::move(mode);
    identity.displayName = identity.runtimeId + "-host";
    identity.hasUi       = hasUi;
    identity.uiActiveMs  = uiActiveMs;
    identity.startedAtMs = startedAtMs;
    identity.workDir     = std::move(workDir);
    return identity;
}

/// 解析成功并取出参数
std::string argOf(const deeplink::Request& request, std::string_view key) {
    auto it = request.args.find(std::string{key});
    if (it == request.args.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

} // namespace

TestResult testControlUri() {
    g_cu_passed = 0;
    g_cu_failed = 0;

    // ---- 百分号解码 ----
    {
        XX_TEST_EXPECT_EQ(deeplink::percentDecode("a%20b"), (std::string{"a b"}));
        // `+` 不当空格: 正文里的加号原样保留
        XX_TEST_EXPECT_EQ(deeplink::percentDecode("a+b"), (std::string{"a+b"}));
        // 非法转义原样保留, 不吞字符
        XX_TEST_EXPECT_EQ(deeplink::percentDecode("100%zz"), (std::string{"100%zz"}));
        XX_TEST_EXPECT_EQ(deeplink::percentDecode("%E4%BD%A0"), (std::string{"你"}));
        XX_TEST_EXPECT_EQ(deeplink::percentDecode("plain"), (std::string{"plain"}));
        XX_TEST_EXPECT_EQ(deeplink::percentDecode("%4"), (std::string{"%4"}));
    }

    // ---- send ----
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://send/?text=hi", error);
        XX_TEST_EXPECT_HAS_VALUE(link);
        XX_TEST_EXPECT_TRUE(error.empty());
        XX_TEST_EXPECT_EQ(link->cmd, (std::string{"input.send"}));
        XX_TEST_EXPECT_EQ(argOf(*link, "text"), (std::string{"hi"}));
        XX_TEST_EXPECT_FALSE(link->wait);
    }
    {
        // scheme 与 host 大小写不敏感; 参数做百分号解码
        std::string error;
        auto        link = deeplink::parse("AGENTXX://SEND/?text=%E4%BD%A0%E5%A5%BD&model=gpt", error);
        XX_TEST_EXPECT_HAS_VALUE(link);
        XX_TEST_EXPECT_EQ(argOf(*link, "text"), (std::string{"你好"}));
        XX_TEST_EXPECT_EQ(argOf(*link, "model"), (std::string{"gpt"}));
    }
    {
        // 没有尾部斜杠也认; wait 由查询参数控制; session 单独取
        std::string error;
        auto link = deeplink::parse("agentxx://send?text=a&session=s1&wait=true", error);
        XX_TEST_EXPECT_HAS_VALUE(link);
        XX_TEST_EXPECT_EQ(link->sessionId, (std::string{"s1"}));
        XX_TEST_EXPECT_TRUE(link->wait);
    }
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://send/?text=", error);
        XX_TEST_EXPECT_NULLOPT(link);
        XX_TEST_EXPECT_TRUE(error.find("text") != std::string::npos);
    }
    // ---- 带 target 的简写 ----
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://target/ax-7f3c9a12/send/?text=hi", error);
        XX_TEST_EXPECT_HAS_VALUE(link);
        XX_TEST_EXPECT_EQ(link->target, (std::string{"ax-7f3c9a12"}));
        XX_TEST_EXPECT_EQ(link->cmd, (std::string{"input.send"}));
    }
    {
        // 查询参数里的 target 覆盖路径里的
        std::string error;
        auto        link = deeplink::parse("agentxx://target/ax-1/send/?text=hi&target=ax-2", error);
        XX_TEST_EXPECT_HAS_VALUE(link);
        XX_TEST_EXPECT_EQ(link->target, (std::string{"ax-2"}));
    }
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://target/ax-1/", error);
        XX_TEST_EXPECT_NULLOPT(link);
        XX_TEST_EXPECT_TRUE(!error.empty());
        XX_TEST_EXPECT_EQ(link.has_value(), false);
        auto again = deeplink::parse("agentxx://target/ax-1/", error);
        XX_TEST_EXPECT_FALSE(again.has_value());
    }
    // ---- call ----
    {
        std::string error;
        auto        link = deeplink::parse(
            "agentxx://call/?cmd=app.ping&args=%7B%22a%22%3A1%7D",
            error
        );
        XX_TEST_EXPECT_HAS_VALUE(link);
        XX_TEST_EXPECT_EQ(link->cmd, (std::string{"app.ping"}));
        XX_TEST_EXPECT_EQ(link->args.value("a", 0), 1);
    }
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://call/?cmd=input.send&args=notjson", error);
        XX_TEST_EXPECT_NULLOPT(link);
        XX_TEST_EXPECT_TRUE(error.find("args") != std::string::npos);
    }
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://call/?args=%7B%7D", error);
        XX_TEST_EXPECT_NULLOPT(link);
        XX_TEST_EXPECT_TRUE(error.find("cmd") != std::string::npos);
    }
    // ---- open ----
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://open/?path=D:/shots/a.png", error);
        XX_TEST_EXPECT_HAS_VALUE(link);
        XX_TEST_EXPECT_EQ(link->cmd, (std::string{"input.send"}));
        XX_TEST_EXPECT_EQ(argOf(*link, "text"), std::string{});
        auto attachments = link->args.find("attachments");
        XX_TEST_EXPECT_TRUE(attachments != link->args.end());
        XX_TEST_EXPECT_TRUE(attachments->is_array());
        XX_TEST_EXPECT_EQ(attachments->size(), static_cast<size_t>(1));
        XX_TEST_EXPECT_EQ((*attachments)[0].value("path", std::string{}), (std::string{"D:/shots/a.png"}));
    }
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://open/", error);
        XX_TEST_EXPECT_NULLOPT(link);
        XX_TEST_EXPECT_TRUE(error.find("path") != std::string::npos);
    }
    // ---- session / devices ----
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://session/?id=s1", error);
        XX_TEST_EXPECT_HAS_VALUE(link);
        XX_TEST_EXPECT_EQ(link->cmd, (std::string{"session.select"}));
        XX_TEST_EXPECT_EQ(argOf(*link, "id"), (std::string{"s1"}));
    }
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://devices/", error);
        XX_TEST_EXPECT_HAS_VALUE(link);
        XX_TEST_EXPECT_EQ(link->cmd, (std::string{"lan.devices"}));
        XX_TEST_EXPECT_TRUE(link->args.value("refresh", false));
    }
    // ---- 报错分支 ----
    {
        std::string error;
        auto        link = deeplink::parse("agentxx://nosuch/?a=1", error);
        XX_TEST_EXPECT_NULLOPT(link);
        XX_TEST_EXPECT_TRUE(error.find("nosuch") != std::string::npos);
        // 提示里要列出支持的几种
        XX_TEST_EXPECT_TRUE(error.find("send") != std::string::npos);
    }
    {
        std::string error;
        auto        link = deeplink::parse("https://example.com/send", error);
        XX_TEST_EXPECT_NULLOPT(link);
        XX_TEST_EXPECT_TRUE(error.find("agentxx://") != std::string::npos);
    }
    {
        std::string error;
        XX_TEST_EXPECT_NULLOPT(deeplink::parse("", error));
        XX_TEST_EXPECT_TRUE(!error.empty());
    }
    {
        std::string text(agentxx::control::deeplink::kMaxLinkBytes + 10, 'a');
        std::string error;
        auto        link = deeplink::parse(text, error);
        XX_TEST_EXPECT_NULLOPT(link);
        XX_TEST_EXPECT_TRUE(error.find("过长") != std::string::npos);
    }

    // ---- 目标选择: 带 target 精确命中 ----
    const int64_t now = 1'700'000'000'000;
    {
        std::vector<RuntimeIdentity> candidates = {
            makeRuntime("ax-1", "tui", true, now - 1000, now - 60000),
            makeRuntime("ax-2", "tui", true, now - 2000, now - 30000),
        };
        auto choice = deeplink::chooseTarget(candidates, "ax-2", now);
        XX_TEST_EXPECT_TRUE(choice.error.empty());
        XX_TEST_EXPECT_HAS_VALUE(choice.runtime);
        XX_TEST_EXPECT_EQ(choice.runtime->runtimeId, (std::string{"ax-2"}));
    }
    {
        // 显示名也能指定
        std::vector<RuntimeIdentity> candidates = {
            makeRuntime("ax-1", "tui", true, now - 1000, now - 60000),
            makeRuntime("ax-2", "tui", true, now - 2000, now - 30000),
        };
        auto choice = deeplink::chooseTarget(candidates, "ax-1-host", now);
        XX_TEST_EXPECT_HAS_VALUE(choice.runtime);
        XX_TEST_EXPECT_EQ(choice.runtime->runtimeId, (std::string{"ax-1"}));
    }
    {
        // 指定的目标不存在: 报错, 不改选别的
        std::vector<RuntimeIdentity> candidates = {
            makeRuntime("ax-1", "tui", true, now - 1000, now - 60000),
        };
        auto choice = deeplink::chooseTarget(candidates, "ax-404", now);
        XX_TEST_EXPECT_FALSE(choice.runtime.has_value());
        XX_TEST_EXPECT_TRUE(choice.error.find("ax-404") != std::string::npos);
    }
    // ---- 目标选择: 最近活跃的带界面 runtime ----
    {
        std::vector<RuntimeIdentity> candidates = {
            makeRuntime("ax-1", "tui", true, now - 3000, now - 60000),
            makeRuntime("ax-2", "tui", true, now - 1000, now - 30000),
            makeRuntime("ax-3", "server", false, 0, now - 30000),
        };
        auto choice = deeplink::chooseTarget(candidates, {}, now);
        XX_TEST_EXPECT_HAS_VALUE(choice.runtime);
        XX_TEST_EXPECT_EQ(choice.runtime->runtimeId, (std::string{"ax-2"}));
    }
    {
        // 活跃时间相同: 取后启动的那个 (结果稳定, 不随遍历顺序变)
        std::vector<RuntimeIdentity> candidates = {
            makeRuntime("ax-1", "tui", true, now - 1000, now - 60000),
            makeRuntime("ax-2", "tui", true, now - 1000, now - 30000),
        };
        auto choice = deeplink::chooseTarget(candidates, {}, now);
        XX_TEST_EXPECT_HAS_VALUE(choice.runtime);
        XX_TEST_EXPECT_EQ(choice.runtime->runtimeId, (std::string{"ax-2"}));
    }
    {
        // 界面活跃时间超出窗口 (5 分钟) 后不再算"正在用"
        const int64_t old = now - (deeplink::kActiveWindowMs + 1000);
        std::vector<RuntimeIdentity> candidates = {
            makeRuntime("ax-1", "tui", true, old, now - 600000),
            makeRuntime("ax-2", "server", false, 0, now - 600000),
        };
        auto choice = deeplink::chooseTarget(candidates, {}, now);
        XX_TEST_EXPECT_FALSE(choice.runtime.has_value());
        XX_TEST_EXPECT_TRUE(choice.error.find("ax-1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(choice.error.find("ax-2") != std::string::npos);
    }
    // ---- 目标选择: 唯一 runtime / 没有 runtime ----
    {
        std::vector<RuntimeIdentity> candidates = {
            makeRuntime("ax-1", "server", false, 0, now - 600000, "D:/work/a"),
        };
        auto choice = deeplink::chooseTarget(candidates, {}, now);
        XX_TEST_EXPECT_HAS_VALUE(choice.runtime);
        XX_TEST_EXPECT_EQ(choice.runtime->runtimeId, (std::string{"ax-1"}));
    }
    {
        std::vector<RuntimeIdentity> candidates;
        auto                         choice = deeplink::chooseTarget(candidates, {}, now);
        XX_TEST_EXPECT_FALSE(choice.runtime.has_value());
        XX_TEST_EXPECT_TRUE(choice.error.find("没有运行中的") != std::string::npos);
    }
    {
        // 多个都没有界面: 报错并列出候选与工作目录
        std::vector<RuntimeIdentity> candidates = {
            makeRuntime("ax-1", "server", false, 0, now - 600000, "D:/work/a"),
            makeRuntime("ax-2", "stdio", false, 0, now - 600000, "D:/work/b"),
        };
        auto choice = deeplink::chooseTarget(candidates, {}, now);
        XX_TEST_EXPECT_FALSE(choice.runtime.has_value());
        XX_TEST_EXPECT_TRUE(choice.error.find("D:/work/a") != std::string::npos);
        XX_TEST_EXPECT_TRUE(choice.error.find("D:/work/b") != std::string::npos);
    }

    // ---- Linux desktop 文件内容与 Exec 行解析 ----
    {
        const auto content = control::schemeDesktopFileContent("/opt/agent apps/agentxx");
        XX_TEST_EXPECT_TRUE(content.find("[Desktop Entry]") != std::string::npos);
        XX_TEST_EXPECT_TRUE(content.find("Exec=\"/opt/agent apps/agentxx\" cli open %u") != std::string::npos);
        XX_TEST_EXPECT_EQ(
            control::schemeDesktopExecValue(content),
            std::string{"\"/opt/agent apps/agentxx\" cli open %u"}
        );
        // 路径里的引号 / 反斜杠 / 美元符转义
        const auto escaped = control::schemeDesktopFileContent("/tmp/a\"b\\c$d");
        XX_TEST_EXPECT_EQ(
            control::schemeDesktopExecValue(escaped),
            std::string{"\"/tmp/a\\\"b\\\\c\\$d\" cli open %u"}
        );
        // 没有 Exec 行 / 空内容时返回空; CRLF 也认
        XX_TEST_EXPECT_EQ(control::schemeDesktopExecValue("[Desktop Entry]\nName=x\n"), std::string{});
        XX_TEST_EXPECT_EQ(control::schemeDesktopExecValue(""), std::string{});
        XX_TEST_EXPECT_EQ(
            control::schemeDesktopExecValue("[Desktop Entry]\r\nExec= /usr/bin/x cli open %u \r\n"),
            std::string{"/usr/bin/x cli open %u"}
        );
    }

    return TestResult{g_cu_passed, g_cu_failed};
}

} // namespace test
} // namespace agentxx
