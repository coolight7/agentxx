/// 配置键名映射测试 (yaml 配置与 FFI 的 JSON 共用一份映射)
///
/// 覆盖:
/// - 键名表: yaml 的点分路径与 JSON 的驼峰别名都能取到值; JSON 侧接受 yaml 名字
///   (旧调用方写 image_input 也读到)
/// - 模型 / 插件 / MCP 条目: 同一份内容分别写成两种格式, 读出的结构体逐字段一致
/// - 顶层标量 / 权限 / 路径列表: 两种格式读出的结果一致
/// - 取值规则: 整数文本解析、小数与文本拒绝、minValue 下限、布尔严格/宽松两档、
///   权限模式忽略大小写
#include "agentxx-test/core/test_config_map.h"

#include "agentxx/agent/config_fragments.h"
#include "agentxx/agent/config_map.h"
#include "utilxx_base/json.h"
#include <chrono>
#include <string>

namespace {
int g_cm_passed = 0;
int g_cm_failed = 0;
} // namespace

#define XX_TEST_PASSED g_cm_passed
#define XX_TEST_FAILED g_cm_failed

namespace agentxx {
namespace test {

namespace {

using agentxx::agent::ConfigBoolRule;
using agentxx::agent::ConfigKeyStyle;
using utilxx_base::Json;

} // namespace

TestResult testConfigMap() {
    const int passedBefore = g_cm_passed;
    const int failedBefore = g_cm_failed;

    // ---- 键名表与按格式取值 ----
    {
        const auto yamlDoc = Json::parse(R"({
            "permission": {"mode": "pass", "whitelist": {"list": ["/a", "/b"]}},
            "skill": {"list": ["/skills"]},
            "dev_mode": true
        })");
        const auto jsonDoc = Json::parse(R"({
            "permissionMode": "pass",
            "permissionAllowPaths": ["/a", "/b"],
            "skills": ["/skills"],
            "devMode": true
        })");
        const auto yamlBasic
            = agent::readAgentBasicKeys(yamlDoc, ConfigKeyStyle::Yaml);
        const auto jsonBasic
            = agent::readAgentBasicKeys(jsonDoc, ConfigKeyStyle::Json);
        XX_TEST_EXPECT_TRUE(yamlBasic.devMode.has_value());
        XX_TEST_EXPECT_TRUE(jsonBasic.devMode.has_value());
        if (yamlBasic.devMode.has_value() && jsonBasic.devMode.has_value()) {
            XX_TEST_EXPECT_TRUE(*yamlBasic.devMode);
            XX_TEST_EXPECT_TRUE(*jsonBasic.devMode);
        }
        XX_TEST_EXPECT_FALSE(yamlBasic.dataDir.has_value());
        XX_TEST_EXPECT_FALSE(jsonBasic.workDir.has_value());

        const auto yamlPerm
            = agent::readAgentPermissionKeys(yamlDoc, ConfigKeyStyle::Yaml);
        const auto jsonPerm
            = agent::readAgentPermissionKeys(jsonDoc, ConfigKeyStyle::Json);
        XX_TEST_EXPECT_TRUE(yamlPerm.mode.has_value());
        XX_TEST_EXPECT_TRUE(jsonPerm.mode.has_value());
        if (yamlPerm.mode.has_value() && jsonPerm.mode.has_value()) {
            XX_TEST_EXPECT_TRUE(*yamlPerm.mode == agent::PermissionMode::Pass);
            XX_TEST_EXPECT_TRUE(*jsonPerm.mode == agent::PermissionMode::Pass);
        }
        XX_TEST_EXPECT_EQ(yamlPerm.allowPaths.size(), size_t{2});
        XX_TEST_EXPECT_EQ(jsonPerm.allowPaths.size(), size_t{2});
        XX_TEST_EXPECT_EQ(yamlPerm.denyPaths.size(), size_t{0});

        const auto yamlPaths = agent::readAgentPathKeys(yamlDoc, ConfigKeyStyle::Yaml);
        const auto jsonPaths = agent::readAgentPathKeys(jsonDoc, ConfigKeyStyle::Json);
        XX_TEST_EXPECT_EQ(yamlPaths.skillDirs.size(), size_t{1});
        XX_TEST_EXPECT_EQ(jsonPaths.skillDirs.size(), size_t{1});
        if (!yamlPaths.skillDirs.empty() && !jsonPaths.skillDirs.empty()) {
            XX_TEST_EXPECT_EQ(yamlPaths.skillDirs[0], std::string{"/skills"});
            XX_TEST_EXPECT_EQ(jsonPaths.skillDirs[0], std::string{"/skills"});
        }
        XX_TEST_EXPECT_EQ(yamlPaths.memoryFiles.size(), size_t{0});
    }

    // ---- 模型条目: 两种格式读出同一个 ModelConfig ----
    {
        const auto yamlEntry = Json::parse(R"({
            "name": "m1", "type": "anthropic", "base_url": "https://x/v1",
            "api_key": "k-1", "model_name": "claude", "api_path": "/v1/messages",
            "send_thinking": true, "request_reasoning_summary": false,
            "cache_control": true, "connect_timeout": 21, "read_chunk_timeout": 42,
            "output_idle_timeout": 123, "ssl_verify": false,
            "max_concurrent_connections": 7, "model_context_max_token": 200000,
            "image_input": true, "audio_input": true, "video_input": false,
            "extra_headers": {"X-A": "1", "X-B": "2"},
            "extra_api_config": {"temperature": 0.7}
        })");
        const auto jsonEntry = Json::parse(R"({
            "name": "m1", "type": "anthropic", "baseUrl": "https://x/v1",
            "apiKey": "k-1", "modelName": "claude", "apiPath": "/v1/messages",
            "sendThinking": true, "requestReasoningSummary": false,
            "cacheControl": true, "connectTimeoutSeconds": 21,
            "readChunkTimeoutSeconds": 42, "outputIdleTimeoutSeconds": 123,
            "sslVerify": false, "maxConcurrentConnections": 7,
            "modelContextMaxToken": 200000,
            "imageInput": true, "audioInput": true, "videoInput": false,
            "extraHeaders": {"X-A": "1", "X-B": "2"},
            "extraConfig": {"temperature": 0.7}
        })");
        agent::ModelConfig a;
        agent::ModelConfig b;
        a.apiKey.clear();
        a.modelName.clear();
        b.apiKey.clear();
        b.modelName.clear();
        agent::readModelEntry(a, yamlEntry, ConfigKeyStyle::Yaml);
        agent::readModelEntry(b, jsonEntry, ConfigKeyStyle::Json);
        XX_TEST_EXPECT_EQ(a.name, b.name);
        XX_TEST_EXPECT_EQ(a.type, b.type);
        XX_TEST_EXPECT_EQ(a.baseUrl, b.baseUrl);
        XX_TEST_EXPECT_EQ(a.apiKey, b.apiKey);
        XX_TEST_EXPECT_EQ(a.modelName, b.modelName);
        XX_TEST_EXPECT_EQ(a.apiPath, b.apiPath);
        XX_TEST_EXPECT_EQ(a.sendThinking, b.sendThinking);
        XX_TEST_EXPECT_EQ(a.requestReasoningSummary, b.requestReasoningSummary);
        XX_TEST_EXPECT_EQ(a.cacheControl, b.cacheControl);
        XX_TEST_EXPECT_EQ(a.connectTimeoutSeconds, b.connectTimeoutSeconds);
        XX_TEST_EXPECT_EQ(a.readChunkTimeoutSeconds, b.readChunkTimeoutSeconds);
        XX_TEST_EXPECT_EQ(a.outputIdleTimeoutSeconds, b.outputIdleTimeoutSeconds);
        XX_TEST_EXPECT_EQ(a.maxConcurrentConnections, b.maxConcurrentConnections);
        XX_TEST_EXPECT_EQ(a.modelContextMaxToken, b.modelContextMaxToken);
        XX_TEST_EXPECT_EQ(a.imageInput, b.imageInput);
        XX_TEST_EXPECT_EQ(a.audioInput, b.audioInput);
        XX_TEST_EXPECT_EQ(a.videoInput, b.videoInput);
        XX_TEST_EXPECT_TRUE(a.sslVerify.has_value() && b.sslVerify.has_value());
        XX_TEST_EXPECT_EQ(a.extraHeaders.size(), size_t{2});
        XX_TEST_EXPECT_EQ(b.extraHeaders.size(), size_t{2});
        XX_TEST_EXPECT_EQ(
            std::string{a.extraConfig["temperature"].dump()},
            std::string{"0.7"}
        );
        XX_TEST_EXPECT_EQ(
            std::string{b.extraConfig["temperature"].dump()},
            std::string{"0.7"}
        );
        XX_TEST_EXPECT_EQ(a.connectTimeoutSeconds, 21);
        XX_TEST_EXPECT_EQ(a.readChunkTimeoutSeconds, 42);
        XX_TEST_EXPECT_EQ(a.outputIdleTimeoutSeconds, 123);

        // 没出现的键不改 mc 原有值 (调用方自己定的默认值保留)
        agent::ModelConfig pre;
        pre.connectTimeoutSeconds   = 16;
        pre.readChunkTimeoutSeconds = 100;
        agent::readModelEntry(pre, Json::parse(R"({"baseUrl": "https://only"})"), ConfigKeyStyle::Json);
        XX_TEST_EXPECT_EQ(pre.connectTimeoutSeconds, 16);
        XX_TEST_EXPECT_EQ(pre.readChunkTimeoutSeconds, 100);
        XX_TEST_EXPECT_EQ(pre.baseUrl, std::string{"https://only"});

        // JSON 侧也接受 yaml 的下划线名字 (旧写法)
        agent::ModelConfig alias;
        agent::readModelEntry(
            alias,
            Json::parse(R"({"image_input": true, "audio_input": true, "connect_timeout": 9})"),
            ConfigKeyStyle::Json
        );
        XX_TEST_EXPECT_TRUE(alias.imageInput);
        XX_TEST_EXPECT_TRUE(alias.audioInput);
        XX_TEST_EXPECT_EQ(alias.connectTimeoutSeconds, 9);

        // 非法整数: 记警告并当没写 (保留原值)
        agent::ModelConfig bad;
        agent::readModelEntry(
            bad,
            Json::parse(R"({"connectTimeoutSeconds": "abc", "readChunkTimeoutSeconds": 1.5,
                           "maxConcurrentConnections": -1})"),
            ConfigKeyStyle::Json
        );
        XX_TEST_EXPECT_EQ(bad.connectTimeoutSeconds, 30);
        XX_TEST_EXPECT_EQ(bad.readChunkTimeoutSeconds, 60);
        XX_TEST_EXPECT_EQ(bad.maxConcurrentConnections, size_t{5});

        // ssl_verify 写成非布尔文本: 当没写 (保持 nullopt)
        agent::ModelConfig ssl;
        agent::readModelEntry(ssl, Json::parse(R"({"sslVerify": "maybe"})"), ConfigKeyStyle::Json);
        XX_TEST_EXPECT_FALSE(ssl.sslVerify.has_value());
    }

    // ---- 插件条目 ----
    {
        const auto yamlDoc = Json::parse(R"({
            "plugin": {"list": [
                {"path": "plugA.dll", "enabled": false, "sides": ["agent"],
                 "args": {"k": 1}, "config": "/cfg/a"},
                {"name": "agentxx_filesystem"},
                {"enabled": true}
            ]}
        })");
        const auto jsonDoc = Json::parse(R"({
            "plugins": [
                {"path": "plugA.dll", "enabled": false, "sides": ["agent"],
                 "args": {"k": 1}, "config": "/cfg/a"},
                {"name": "agentxx_filesystem"},
                {"enabled": true}
            ]
        })");
        const auto a = agent::readAgentPlugins(yamlDoc, ConfigKeyStyle::Yaml);
        const auto b = agent::readAgentPlugins(jsonDoc, ConfigKeyStyle::Json);
        XX_TEST_EXPECT_EQ(a.size(), size_t{2});
        XX_TEST_EXPECT_EQ(b.size(), size_t{2});
        if (a.size() == 2 && b.size() == 2) {
            XX_TEST_EXPECT_EQ(a[0].path, b[0].path);
            XX_TEST_EXPECT_EQ(a[0].enabled, b[0].enabled);
            XX_TEST_EXPECT_EQ(a[0].enabled, false);
            XX_TEST_EXPECT_TRUE(a[0].sides.agentOnly());
            XX_TEST_EXPECT_TRUE(b[0].sides.agentOnly());
            XX_TEST_EXPECT_EQ(a[0].args["k"].dump(), std::string{"1"});
            XX_TEST_EXPECT_EQ(b[0].args["k"].dump(), std::string{"1"});
            XX_TEST_EXPECT_EQ(a[0].configPath, std::string{"/cfg/a"});
            XX_TEST_EXPECT_EQ(b[0].configPath, std::string{"/cfg/a"});
            // name 简写等价 builtin://<name>; enabled 缺省 true
            XX_TEST_EXPECT_EQ(a[1].path, std::string{"builtin://agentxx_filesystem"});
            XX_TEST_EXPECT_EQ(b[1].path, std::string{"builtin://agentxx_filesystem"});
            XX_TEST_EXPECT_EQ(a[1].enabled, true);
            XX_TEST_EXPECT_EQ(b[1].enabled, true);
        }
        // 缺 path (也没有 name) 的条目被跳过
        const auto none = agent::readAgentPlugins(
            Json::parse(R"({"plugins": [{"enabled": false}]})"),
            ConfigKeyStyle::Json
        );
        XX_TEST_EXPECT_EQ(none.size(), size_t{0});
    }

    // ---- MCP 条目 ----
    {
        const auto yamlDoc = Json::parse(R"({
            "mcp": {"list": [
                {"namespace": "web", "url": "https://mcp", "timeout": 30,
                 "headers": {"Authorization": "Bearer t"}},
                {"namespace": "local", "command": "mcp-bin", "args": ["--x", "1"]},
                {"namespace": "bad"}
            ]}
        })");
        const auto jsonDoc = Json::parse(R"({
            "mcpServers": {
                "web": {"url": "https://mcp", "timeoutSec": 30,
                        "headers": {"Authorization": "Bearer t"}},
                "local": {"command": "mcp-bin", "args": ["--x", "1"]},
                "bad": {}
            }
        })");
        const auto a = agent::readAgentMcpServers(yamlDoc, ConfigKeyStyle::Yaml);
        const auto b = agent::readAgentMcpServers(jsonDoc, ConfigKeyStyle::Json);
        XX_TEST_EXPECT_EQ(a.size(), size_t{2}); // yaml 侧缺 url 与 command 的条目被跳过
        XX_TEST_EXPECT_EQ(b.size(), size_t{3}); // FFI 侧不跳过 (旧行为)
        const auto itA = a.find("agentxx.web");
        const auto itB = b.find("agentxx.web");
        XX_TEST_EXPECT_TRUE(itA != a.end() && itB != b.end());
        if (itA != a.end() && itB != b.end()) {
            XX_TEST_EXPECT_EQ(itA->second.url, std::string{"https://mcp"});
            XX_TEST_EXPECT_EQ(itB->second.url, std::string{"https://mcp"});
            XX_TEST_EXPECT_EQ(itA->second.toolTimeout.count(), 30000);
            XX_TEST_EXPECT_EQ(itB->second.toolTimeout.count(), 30000);
            XX_TEST_EXPECT_EQ(itA->second.headers.size(), size_t{1});
            XX_TEST_EXPECT_EQ(itB->second.headers.size(), size_t{1});
        }
        const auto stdio = a.find("agentxx.local");
        XX_TEST_EXPECT_TRUE(stdio != a.end());
        if (stdio != a.end()) {
            XX_TEST_EXPECT_EQ(stdio->second.command, std::string{"mcp-bin"});
            XX_TEST_EXPECT_EQ(stdio->second.args.size(), size_t{2});
            XX_TEST_EXPECT_TRUE(stdio->second.isStdio());
            // 没写 timeout: 保持默认 120 秒
            XX_TEST_EXPECT_EQ(stdio->second.toolTimeout.count(), 120000);
        }
    }

    // ---- MCP 命名空间统一成 agentxx.<名字> ----
    {
        std::string err;
        XX_TEST_EXPECT_EQ(
            agent::normalizeMcpNamespace("my_mcp", &err),
            std::string{"agentxx.my_mcp"}
        );
        XX_TEST_EXPECT_EQ(err, std::string{});
        // 已经带前缀的原样返回, 不重复加
        XX_TEST_EXPECT_EQ(
            agent::normalizeMcpNamespace("agentxx.my_mcp", &err),
            std::string{"agentxx.my_mcp"}
        );
        // 空名字 / 只有前缀 / 保留段都拒绝, 原因写进 err
        XX_TEST_EXPECT_TRUE(agent::normalizeMcpNamespace("", &err).empty());
        XX_TEST_EXPECT_FALSE(err.empty());
        err.clear();
        XX_TEST_EXPECT_TRUE(agent::normalizeMcpNamespace("agentxx.", &err).empty());
        XX_TEST_EXPECT_FALSE(err.empty());
        err.clear();
        XX_TEST_EXPECT_TRUE(agent::normalizeMcpNamespace("agentxx.protect.tool", &err).empty());
        XX_TEST_EXPECT_FALSE(err.empty());
        err.clear();
        XX_TEST_EXPECT_TRUE(agent::normalizeMcpNamespace("protect.tool", &err).empty());
        XX_TEST_EXPECT_FALSE(err.empty());
        // `agentxx.protect` 本身不在保留段下面
        XX_TEST_EXPECT_EQ(
            agent::normalizeMcpNamespace("agentxx.protect"),
            std::string{"agentxx.protect"}
        );

        // 配置里的保留段条目被跳过, 其余条目接着读
        const auto doc = Json::parse(R"({
            "mcp": {"list": [
                {"namespace": "agentxx.protect.x", "url": "https://a"},
                {"namespace": "agentxx.keep", "url": "https://b"}
            ]}
        })");
        const auto read = agent::readAgentMcpServers(doc, ConfigKeyStyle::Yaml);
        XX_TEST_EXPECT_EQ(read.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(read.contains("agentxx.keep"));
    }

    // ---- 取值规则 ----
    {
        const auto doc = Json::parse(R"({
            "s_int": 5, "s_str": "30", "s_float": 1.5, "s_text": "abc",
            "s_neg": -3, "b_true": "TRUE", "b_yes": "yes", "b_bad": "maybe"
        })");
        using agentxx::agent::config_keys::kDataDir;
        XX_TEST_EXPECT_TRUE(
            agent::configInt(doc, {"s_int", "s_int"}, ConfigKeyStyle::Json, "x").has_value()
        );
        XX_TEST_EXPECT_EQ(
            agent::configInt(doc, {"s_str", "s_str"}, ConfigKeyStyle::Json, "x").value_or(-1),
            int64_t{30}
        );
        XX_TEST_EXPECT_FALSE(
            agent::configInt(doc, {"s_float", "s_float"}, ConfigKeyStyle::Json, "x").has_value()
        );
        XX_TEST_EXPECT_FALSE(
            agent::configInt(doc, {"s_text", "s_text"}, ConfigKeyStyle::Json, "x").has_value()
        );
        XX_TEST_EXPECT_FALSE(
            agent::configInt(doc, {"s_neg", "s_neg"}, ConfigKeyStyle::Json, "x", 0).has_value()
        );
        XX_TEST_EXPECT_EQ(
            agent::configInt(doc, {"s_neg", "s_neg"}, ConfigKeyStyle::Json, "x").value_or(0),
            int64_t{-3}
        );
        // 严格布尔: 只认 true/false (不区分大小写); 宽松布尔另认 yes/no 等
        XX_TEST_EXPECT_TRUE(
            agent::configBool(doc, {"b_true", "b_true"}, ConfigKeyStyle::Json).value_or(false)
        );
        XX_TEST_EXPECT_FALSE(
            agent::configBool(doc, {"b_yes", "b_yes"}, ConfigKeyStyle::Json).has_value()
        );
        XX_TEST_EXPECT_TRUE(agent::configBool(
                                doc,
                                {"b_yes", "b_yes"},
                                ConfigKeyStyle::Json,
                                ConfigBoolRule::Lenient
                            )
                                .value_or(false));
        XX_TEST_EXPECT_FALSE(
            agent::configBool(doc, {"b_bad", "b_bad"}, ConfigKeyStyle::Json).has_value()
        );
        // 键不存在: 各读取函数都返回空 (不改调用方原值)
        XX_TEST_EXPECT_FALSE(
            agent::configString(doc, kDataDir, ConfigKeyStyle::Json).has_value()
        );
        XX_TEST_EXPECT_FALSE(agent::configInt(doc, {"no_such", "no_such"}, ConfigKeyStyle::Json, "")
                                 .has_value());

        // 权限模式文本: 忽略大小写, 认不出返回 nullopt
        XX_TEST_EXPECT_TRUE(
            agent::permissionModeFromText("ALL_ASK").value_or(agent::PermissionMode::Ask)
            == agent::PermissionMode::AllAsk
        );
        XX_TEST_EXPECT_TRUE(
            agent::permissionModeFromText("Deny").value_or(agent::PermissionMode::Ask)
            == agent::PermissionMode::Deny
        );
        XX_TEST_EXPECT_FALSE(agent::permissionModeFromText("whatever").has_value());
    }

    // ---- 字符串列表 / 映射 ----
    {
        const auto doc = Json::parse(R"({
            "permission": {"whitelist": {"list": ["/a", 3, {"x": 1}, true]}},
            "extra_headers": {"A": "1", "B": 2, "C": {"nested": true}}
        })");
        const auto allow = agent::configStringList(
            doc,
            agentxx::agent::config_keys::kPermissionAllowPaths,
            ConfigKeyStyle::Yaml
        );
        XX_TEST_EXPECT_EQ(allow.size(), size_t{3}); // 对象元素被跳过
        if (allow.size() == 3) {
            XX_TEST_EXPECT_EQ(allow[0], std::string{"/a"});
            XX_TEST_EXPECT_EQ(allow[1], std::string{"3"});
            XX_TEST_EXPECT_EQ(allow[2], std::string{"true"});
        }
        const auto headers = agent::configStringMap(
            doc,
            {"extra_headers", "extra_headers"},
            ConfigKeyStyle::Yaml
        );
        XX_TEST_EXPECT_EQ(headers.size(), size_t{2}); // 嵌套对象被跳过
        XX_TEST_EXPECT_EQ(headers.at("A"), std::string{"1"});
        XX_TEST_EXPECT_EQ(headers.at("B"), std::string{"2"});
    }

    return TestResult{g_cm_passed - passedBefore, g_cm_failed - failedBefore};
}

} // namespace test
} // namespace agentxx
