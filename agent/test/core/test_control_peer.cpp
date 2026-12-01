/// musicxx / lumenxx 的 `/control` 兼容层 (`agentxx/control/peer_compat.h`)
///
/// 覆盖点:
/// - 指令号映射: 认识的四条 + `app.info`, 其余一律不认识 (对方据此显示"不支持")
/// - 参数转换: `input.send` 取正文并固定 `wait=false`, `session.select` 取会话 id
/// - 会话 id 的两种写法 (`sessionId` / `session`)
/// - 应答结构 `{code, tip, data}` 与各错误码
#include "agentxx-test/core/test_control_peer.h"

#include "agentxx/control/peer_compat.h"
#include <string>

namespace {
int g_cp_passed = 0;
int g_cp_failed = 0;
} // namespace

#define XX_TEST_PASSED g_cp_passed
#define XX_TEST_FAILED g_cp_failed

namespace agentxx {
namespace test {

namespace {
namespace compat = agentxx::control::peer_compat;
}

TestResult testControlPeer() {
    // ---- 指令号映射 ----
    {
        auto send = compat::lookup(100001);
        XX_TEST_EXPECT_HAS_VALUE(send);
        XX_TEST_EXPECT_EQ(std::string{send->cmd}, std::string{"input.send"});

        auto cancel = compat::lookup(100002);
        XX_TEST_EXPECT_HAS_VALUE(cancel);
        XX_TEST_EXPECT_EQ(std::string{cancel->cmd}, std::string{"input.cancel"});

        auto list = compat::lookup(100003);
        XX_TEST_EXPECT_HAS_VALUE(list);
        XX_TEST_EXPECT_EQ(std::string{list->cmd}, std::string{"session.list"});

        auto select = compat::lookup(100004);
        XX_TEST_EXPECT_HAS_VALUE(select);
        XX_TEST_EXPECT_EQ(std::string{select->cmd}, std::string{"session.select"});

        auto info = compat::lookup(100010);
        XX_TEST_EXPECT_HAS_VALUE(info);
        XX_TEST_EXPECT_EQ(std::string{info->cmd}, std::string{"app.info"});

        XX_TEST_EXPECT_FALSE(compat::lookup(999999).has_value());
        XX_TEST_EXPECT_FALSE(compat::lookup(1).has_value());
    }

    // ---- 参数转换 ----
    {
        auto entry = compat::lookup(100001);
        XX_TEST_EXPECT_HAS_VALUE(entry);
        utilxx_base::Json body = utilxx_base::Json::object();
        body["id"]             = 100001;
        body["text"]           = "下一首";
        body["model"]          = "gpt";
        auto args              = compat::argsFor(*entry, body);
        XX_TEST_EXPECT_EQ(args.value("text", std::string{}), std::string{"下一首"});
        XX_TEST_EXPECT_EQ(args.value("model", std::string{}), std::string{"gpt"});
        // 对方的控制入口是"发一句话", 不等回答
        XX_TEST_EXPECT_FALSE(args.value("wait", true));
    }
    {
        auto entry = compat::lookup(100004);
        XX_TEST_EXPECT_HAS_VALUE(entry);
        utilxx_base::Json body = utilxx_base::Json::object();
        body["sessionId"]      = "s-1";
        auto args              = compat::argsFor(*entry, body);
        XX_TEST_EXPECT_EQ(args.value("id", std::string{}), std::string{"s-1"});
    }
    {
        // 不带参数的指令: 得到空对象, 不把整个请求体抄进来
        auto entry = compat::lookup(100003);
        XX_TEST_EXPECT_HAS_VALUE(entry);
        utilxx_base::Json body = utilxx_base::Json::object();
        body["id"]             = 100003;
        body["extra"]          = "x";
        auto args              = compat::argsFor(*entry, body);
        XX_TEST_EXPECT_TRUE(args.is_object());
        XX_TEST_EXPECT_EQ(args.size(), static_cast<size_t>(0));
    }

    // ---- 会话 id 的两种写法 ----
    {
        utilxx_base::Json body = utilxx_base::Json::object();
        body["sessionId"]      = "a";
        body["session"]        = "b";
        XX_TEST_EXPECT_EQ(compat::sessionIdOf(body), std::string{"a"});
        body.erase("sessionId");
        XX_TEST_EXPECT_EQ(compat::sessionIdOf(body), std::string{"b"});
        utilxx_base::Json empty = utilxx_base::Json::object();
        XX_TEST_EXPECT_EQ(compat::sessionIdOf(empty), std::string{});
    }

    // ---- 应答结构 ----
    {
        utilxx_base::Json data = utilxx_base::Json::object();
        data["session"]        = "s-1";
        auto reply             = compat::reply(compat::kCodeOk, std::move(data));
        XX_TEST_EXPECT_EQ(reply.value("code", 0), compat::kCodeOk);
        XX_TEST_EXPECT_EQ(reply.value("tip", std::string{}), std::string{});
        XX_TEST_EXPECT_EQ(
            reply.value("data", utilxx_base::Json::object()).value("session", std::string{}),
            std::string{"s-1"}
        );

        auto unknown = compat::reply(compat::kCodeUnknownCommand, {}, "不支持");
        XX_TEST_EXPECT_EQ(unknown.value("code", 0), 4004);
        XX_TEST_EXPECT_EQ(unknown.value("tip", std::string{}), std::string{"不支持"});
        // data 缺省也要是对象, 对方的解析器不接受 null
        XX_TEST_EXPECT_TRUE(unknown.value("data", utilxx_base::Json{}).is_object());
    }

    return TestResult{g_cp_passed, g_cp_failed};
}

} // namespace test
} // namespace agentxx
