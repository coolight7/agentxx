#include "agentxx-test/test_toolcall_args.h"

#include "agentxx/agent/config.h"
#include "agentxx/nodes/toolcall.h"
#include "agentxx/plugin/tool_registry.h"
#include "agentxx/tools/tool.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "agentxx/util/tool_args_fix.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace agentxx {
namespace test {

namespace {

// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_tca_passed = 0;
int g_tca_failed = 0;

} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_tca_passed
#define XX_TEST_FAILED g_tca_failed

namespace {

/// 构造参数 schema: { "type": "object", "properties": { name: propSchema } }
/// - 返回图边界类型 (ChatTool::parameters 为 neograph::json)
neograph::json makeParams(const std::pair<std::string, utilxx_base::Json>& prop) {
    return agentxx::util::toNeographJson(utilxx_base::Json{
        {"type",       "object"                                    },
        {"properties", utilxx_base::Json{{prop.first, prop.second}}},
    });
}

/// 常用测试参数 JSON 字符串 (重复检测用例共用)
const std::string KEY_A_TXT = R"({"path":"a.txt"})";

/// 构造带 tool_calls 的 assistant 消息 (llm 轮)
neograph::ChatMessage makeAssistantMsg(const std::vector<std::pair<std::string, std::string>>& calls
) {
    neograph::ChatMessage msg;
    msg.role    = "assistant";
    msg.content = "";
    for (const auto& [name, args] : calls) {
        neograph::ToolCall tc;
        tc.id        = fmt::format("call_{}_{}", name, args);
        tc.name      = name;
        tc.arguments = args;
        msg.tool_calls.push_back(std::move(tc));
    }
    return msg;
}

/// 构造 tool 结果消息 (与上一条 assistant 的 tool_calls 对应)
neograph::ChatMessage makeToolResultMsg() {
    neograph::ChatMessage msg;
    msg.role         = "tool";
    msg.content      = "ok";
    msg.tool_call_id = "call_x";
    msg.tool_name    = "some_tool";
    return msg;
}

/// 构造普通文本消息 (user/system)
neograph::ChatMessage makeTextMsg(std::string_view role) {
    neograph::ChatMessage msg;
    msg.role    = std::string{role};
    msg.content = "hello";
    return msg;
}

/// 构造参数 schema (可写多个参数): { "type": "object", "properties": props }
neograph::json makeParamsOf(const utilxx_base::Json& props) {
    return agentxx::util::toNeographJson(utilxx_base::Json{
        {"type",       "object"},
        {"properties", props   },
    });
}

/// 测试用工具: 只提供名字与参数 schema, 不执行任何操作 (工具注册表用例用)
class MockRegistryTool : public agentxx::tools::XXToolBase {
public:

    MockRegistryTool(std::string_view name, utilxx_base::Json parameters) :
        XXToolBase(name, {}), parameters_(std::move(parameters)) {
    }

    neograph::ChatTool get_definition() const override {
        neograph::ChatTool def;
        def.name       = get_name();
        def.parameters = agentxx::util::toNeographJson(parameters_);
        return def;
    }

private:

    utilxx_base::Json parameters_;
};

} // namespace

TestResult testToolcallArgs() {
    g_tca_passed = 0;
    g_tca_failed = 0;

    // ===================== string <-> 字符串数组 =====================
    // #1 字符串数组: 字符串参数自动包装为 [字符串]
    {
        neograph::ChatTool def;
        def.name       = "tool_a";
        def.parameters = makeParams({
            "paths",
            {{"type", "array"}, {"items", {{"type", "string"}}}}
        });
        auto args      = utilxx_base::Json{
                 {"paths", "a.txt"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["paths"].is_array());
        XX_TEST_EXPECT_EQ(args["paths"].size(), size_t{1});
        XX_TEST_EXPECT_EQ(args["paths"][0].get<std::string>(), std::string{"a.txt"});
    }

    // #2 未声明 items 的数组: 同样转换
    {
        neograph::ChatTool def;
        def.name       = "tool_b";
        def.parameters = makeParams({"tags", {{"type", "array"}}});
        auto args      = utilxx_base::Json{
                 {"tags", "x"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["tags"].is_array());
        XX_TEST_EXPECT_EQ(args["tags"][0].get<std::string>(), std::string{"x"});
    }

    // #3 对象数组 (items.type == object): 字符串不转换
    {
        neograph::ChatTool def;
        def.name       = "tool_c";
        def.parameters = makeParams({
            "commands",
            {{"type", "array"}, {"items", {{"type", "object"}}}}
        });
        auto args      = utilxx_base::Json{
                 {"commands", "click"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["commands"].is_string());
    }

    // #4 联合类型 {"type": ["array", "string"]}: 字符串转换为数组
    {
        neograph::ChatTool def;
        def.name = "tool_e";
        def.parameters
            = makeParams({"items", {{"type", utilxx_base::Json::array({"array", "string"})}}});
        auto args = utilxx_base::Json{
            {"items", "s"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["items"].is_array());
    }

    // #5 已是数组: 保持原样
    {
        neograph::ChatTool def;
        def.name       = "tool_f";
        def.parameters = makeParams({
            "tags",
            {{"type", "array"}, {"items", {{"type", "string"}}}}
        });
        auto args      = utilxx_base::Json{
                 {"tags", utilxx_base::Json::array({"a", "b"})}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["tags"].size(), size_t{2});
    }

    // ===================== string <-> number/integer =====================
    // #6 string "42" -> integer schema: 转为整数
    {
        neograph::ChatTool def;
        def.name       = "tool_g";
        def.parameters = makeParams({"count", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"count", "42"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["count"].is_number_integer());
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), 42);
    }

    // #7 string "3.14" -> number schema: 转为浮点
    {
        neograph::ChatTool def;
        def.name       = "tool_h";
        def.parameters = makeParams({"ratio", {{"type", "number"}}});
        auto args      = utilxx_base::Json{
                 {"ratio", "3.14"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["ratio"].is_number_float());
        XX_TEST_EXPECT_EQ(args["ratio"].get<double>(), 3.14);
    }

    // #8 string 负数/前导+号/首尾空白: 均按数值解析
    {
        neograph::ChatTool def;
        def.name       = "tool_i";
        def.parameters = makeParams({"a", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"a", "  -7  "}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["a"].get<long long>(), -7);

        def.parameters = makeParams({"b", {{"type", "integer"}}});
        args           = utilxx_base::Json{
                      {"b", "+5"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["b"].get<long long>(), 5);
    }

    // #9 integer schema 接受整串是数值的小数写法, 取“相近整数”
    // (以前 "3.5" 一律不转, 工具就拿到一个字符串参数直接报错)
    {
        neograph::ChatTool def;
        def.name       = "tool_j";
        def.parameters = makeParams({"count", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"count", "3.5"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), 3);

        // 整串必须是数值: 带别的文字不转
        args = utilxx_base::Json{
            {"count", "3.5 files"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["count"].is_string());
    }

    // #9b integer schema 接受小数写法 "50.0" 与“差一丁点”的写法 "49.9999999"
    {
        neograph::ChatTool def;
        def.name       = "tool_j2";
        def.parameters = makeParams({"count", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"count", "50.0"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), 50);

        args = utilxx_base::Json{
            {"count", "49.9999999"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), 50);
    }

    // #10 非数值字符串: 不转换
    {
        neograph::ChatTool def;
        def.name       = "tool_k";
        def.parameters = makeParams({"count", {{"type", "number"}}});
        auto args      = utilxx_base::Json{
                 {"count", "abc"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["count"].is_string());
    }

    // #11 空字符串 / 十六进制写法: 不转换 (避免 "0x10" 被解析为浮点 16.0)
    {
        neograph::ChatTool def;
        def.name       = "tool_l";
        def.parameters = makeParams({"n", {{"type", "number"}}});
        auto args      = utilxx_base::Json{
                 {"n", ""}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));

        args = utilxx_base::Json{
            {"n", "0x10"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["n"].is_string());
    }

    // #12 number schema 接受整数写法的字符串: "7" -> 7.0
    {
        neograph::ChatTool def;
        def.name       = "tool_m";
        def.parameters = makeParams({"n", {{"type", "number"}}});
        auto args      = utilxx_base::Json{
                 {"n", "7"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["n"].is_number());
    }

    // #13 number/integer -> string: 数值转为字符串
    {
        neograph::ChatTool def;
        def.name       = "tool_n";
        def.parameters = makeParams({"text", {{"type", "string"}}});
        auto args      = utilxx_base::Json{
                 {"text", 42}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["text"].is_string());
        XX_TEST_EXPECT_EQ(args["text"].get<std::string>(), std::string{"42"});

        args = utilxx_base::Json{
            {"text", 3.5}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["text"].get<std::string>(), std::string{"3.5"});
    }

    // #14 联合类型 ["string", "number"]: string 与 number 均已合法, 不做转换
    {
        neograph::ChatTool def;
        def.name = "tool_o";
        def.parameters
            = makeParams({"v", {{"type", utilxx_base::Json::array({"string", "number"})}}});
        auto args = utilxx_base::Json{
            {"v", "42"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["v"].is_string());

        args = utilxx_base::Json{
            {"v", 42}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["v"].is_number());
    }

    // #15 联合类型 ["number", "integer"]: 按 number 解析, 小数写法可转换
    {
        neograph::ChatTool def;
        def.name = "tool_p";
        def.parameters
            = makeParams({"v", {{"type", utilxx_base::Json::array({"number", "integer"})}}});
        auto args = utilxx_base::Json{
            {"v", "3.5"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["v"].is_number_float());
        XX_TEST_EXPECT_EQ(args["v"].get<double>(), 3.5);
    }

    // ===================== bool <-> string =====================
    // #16 string "true"/"false" -> boolean schema: 转为布尔
    {
        neograph::ChatTool def;
        def.name       = "tool_q";
        def.parameters = makeParams({"flag", {{"type", "boolean"}}});
        auto args      = utilxx_base::Json{
                 {"flag", "true"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["flag"].get<bool>(), true);

        args = utilxx_base::Json{
            {"flag", "false"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["flag"].get<bool>(), false);
    }

    // #17 boolean schema 认常见肯定/否定词 (以前的 "yes" 不转)
    {
        neograph::ChatTool def;
        def.name       = "tool_r";
        def.parameters = makeParams({"flag", {{"type", "boolean"}}});

        for (const auto* yesText : {"yes", "Yes", "on", "enable", "ENABLED", "y"}) {
            auto args = utilxx_base::Json{{"flag", yesText}};
            XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
            XX_TEST_EXPECT_EQ(args["flag"].get<bool>(), true);
        }
        for (const auto* noText : {"no", "OFF", "disable", "disabled", "n"}) {
            auto args = utilxx_base::Json{{"flag", noText}};
            XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
            XX_TEST_EXPECT_EQ(args["flag"].get<bool>(), false);
        }

        // 说不上真假的词不转换 (留给工具参数校验报错)
        auto args = utilxx_base::Json{
            {"flag", "maybe"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["flag"].is_string());
    }

    // #17b boolean schema 忽略首尾空白与大小写, 并接受 1/0 写法
    // (模型常写 "True"/" FALSE "/"1"; 以前只有精确的 true/false 才转,
    //  "True" 会原样传给工具, 插件侧读 bool 时静默变成 false)
    {
        neograph::ChatTool def;
        def.name       = "tool_r_case";
        def.parameters = makeParams({"flag", {{"type", "boolean"}}});

        auto args = utilxx_base::Json{
            {"flag", "True"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["flag"].get<bool>(), true);

        args = utilxx_base::Json{
            {"flag", " FALSE "}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["flag"].get<bool>(), false);

        args = utilxx_base::Json{
            {"flag", "1"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["flag"].get<bool>(), true);

        args = utilxx_base::Json{
            {"flag", "0"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["flag"].get<bool>(), false);

        // 说不上真假的词仍不转换; 已经是布尔的参数不动
        args = utilxx_base::Json{
            {"flag", "ok"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["flag"].is_string());

        args = utilxx_base::Json{
            {"flag", true}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["flag"].is_boolean());
    }

    // #18 bool -> string schema: 转为 "true"/"false"
    {
        neograph::ChatTool def;
        def.name       = "tool_s";
        def.parameters = makeParams({"text", {{"type", "string"}}});
        auto args      = utilxx_base::Json{
                 {"text", true}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["text"].get<std::string>(), std::string{"true"});

        args = utilxx_base::Json{
            {"text", false}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["text"].get<std::string>(), std::string{"false"});
    }

    // ===================== [单字符串数组] -> string =====================
    // #19 string schema 传入单元素字符串数组: 解包为字符串
    {
        neograph::ChatTool def;
        def.name       = "tool_t";
        def.parameters = makeParams({"text", {{"type", "string"}}});
        auto args      = utilxx_base::Json{
                 {"text", utilxx_base::Json::array({"hello"})}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["text"].is_string());
        XX_TEST_EXPECT_EQ(args["text"].get<std::string>(), std::string{"hello"});
    }

    // #20 多元素数组: 不转换
    {
        neograph::ChatTool def;
        def.name       = "tool_u";
        def.parameters = makeParams({"text", {{"type", "string"}}});
        auto args      = utilxx_base::Json{
                 {"text", utilxx_base::Json::array({"a", "b"})}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["text"].is_array());
    }

    // ===================== 边界场景 =====================
    // #21 字符串参数 (schema 也是 string): 不转换
    {
        neograph::ChatTool def;
        def.name       = "tool_v";
        def.parameters = makeParams({"content", {{"type", "string"}}});
        auto args      = utilxx_base::Json{
                 {"content", "hello"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["content"].is_string());
    }

    // #22 参数未传入: 不转换不报错
    {
        neograph::ChatTool def;
        def.name       = "tool_w";
        def.parameters = makeParams({"tags", {{"type", "array"}}});
        auto args      = utilxx_base::Json{
                 {"other", "x"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
    }

    // #23 数字数组 (items.type == number): 字符串不包装
    {
        neograph::ChatTool def;
        def.name       = "tool_x";
        def.parameters = makeParams({
            "scores",
            {{"type", "array"}, {"items", {{"type", "number"}}}}
        });
        auto args      = utilxx_base::Json{
                 {"scores", "42"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["scores"].is_string());
    }

    // #24 args 非对象: 不转换不报错
    {
        neograph::ChatTool def;
        def.name       = "tool_y";
        def.parameters = makeParams({"tags", {{"type", "array"}}});
        auto args      = utilxx_base::Json{"not_object"};
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
    }

    // #25 parameters 非对象: 不转换不报错
    {
        neograph::ChatTool def;
        def.name       = "tool_z";
        def.parameters = neograph::json::array();
        auto args      = utilxx_base::Json{
                 {"tags", "x"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
    }

    // #26 多参数混合: 每个参数独立按 schema 转换, 其他参数不受影响
    {
        neograph::ChatTool def;
        def.name       = "tool_aa";
        def.parameters = agentxx::util::toNeographJson(utilxx_base::Json{
            {"type",       "object"},
            {"properties",
             utilxx_base::Json{
                 {"tags", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                 {"name", {{"type", "string"}}},
                 {"count", {{"type", "integer"}}},
                 {"ratio", {{"type", "string"}}},
             }                     },
        });
        auto args      = utilxx_base::Json{
                 {"tags",  "t1"},
                 {"name",  "n" },
                 {"count", "3" },
                 {"ratio", 0.5 }
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["tags"].is_array());
        XX_TEST_EXPECT_EQ(args["tags"][0].get<std::string>(), std::string{"t1"});
        XX_TEST_EXPECT_EQ(args["name"].get<std::string>(), std::string{"n"});
        XX_TEST_EXPECT_TRUE(args["count"].is_number_integer());
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), 3);
        XX_TEST_EXPECT_TRUE(args["ratio"].is_string());
        XX_TEST_EXPECT_EQ(args["ratio"].get<std::string>(), std::string{"0.5"});
    }

    // #27 多元素字符串数组不受影响
    {
        neograph::ChatTool def;
        def.name       = "tool_ab";
        def.parameters = makeParams({
            "paths",
            {{"type", "array"}, {"items", {{"type", "string"}}}}
        });
        auto args      = utilxx_base::Json{
                 {"paths", utilxx_base::Json::array({"a", "b", "c"})}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["paths"].size(), size_t{3});
    }

    // ===================== number(double) <-> integer =====================
    // #28 integer -> number: 整数参数按声明转为 double
    {
        neograph::ChatTool def;
        def.name       = "tool_ac";
        def.parameters = makeParams({"ratio", {{"type", "number"}}});
        auto args      = utilxx_base::Json{
                 {"ratio", 42}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["ratio"].is_number_float());
        XX_TEST_EXPECT_EQ(args["ratio"].get<double>(), 42.0);
    }

    // #29 unsigned -> number: 无符号整数同样转为 double
    {
        neograph::ChatTool def;
        def.name       = "tool_ad";
        def.parameters = makeParams({"size", {{"type", "number"}}});
        auto args      = utilxx_base::Json{
                 {"size", 12345678901ULL}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["size"].is_number_float());
        XX_TEST_EXPECT_EQ(args["size"].get<double>(), 12345678901.0);
    }

    // #30 number -> integer: 整值浮点直接转换 (3.0 -> 3)
    {
        neograph::ChatTool def;
        def.name       = "tool_ae";
        def.parameters = makeParams({"count", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"count", 3.0}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["count"].is_number_integer());
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), 3);
    }

    // #31 number -> integer: 负数整值浮点同样转换 (-3.0 -> -3)
    {
        neograph::ChatTool def;
        def.name       = "tool_af";
        def.parameters = makeParams({"count", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"count", -3.0}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["count"].is_number_integer());
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), -3);
    }

    // #32 number -> integer: 非整数值浮点取“相近整数”
    // (3.5 -> 3, -3.5 -> -4, 4.999999999 -> 5)
    {
        neograph::ChatTool def;
        def.name       = "tool_ag";
        def.parameters = makeParams({"count", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"count", 3.5}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["count"].is_number_integer());
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), 3);

        // 与向上取整只差浮点误差: 取向上取整
        args = utilxx_base::Json{
            {"count", 4.999999999}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), 5);

        // 负数是向下取整
        args = utilxx_base::Json{
            {"count", -3.5}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["count"].get<long long>(), -4);
    }

    // #33 number -> integer: 超出 int64 表示范围保持原样 (1e20)
    {
        neograph::ChatTool def;
        def.name       = "tool_ah";
        def.parameters = makeParams({"count", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"count", 1e20}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["count"].is_number_float());
    }

    // #34 联合类型 ["number", "integer"]: 整数已合法不转换; 整值浮点转为整数
    {
        neograph::ChatTool def;
        def.name = "tool_ai";
        def.parameters
            = makeParams({"v", {{"type", utilxx_base::Json::array({"number", "integer"})}}});
        auto args = utilxx_base::Json{
            {"v", 7}
        };
        // 整数同时满足两种声明, 不转换
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["v"].is_number_integer());

        args = utilxx_base::Json{
            {"v", 2.0}
        };
        // 声明含 integer, 整值浮点转为整数后对两种声明均合法
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["v"].is_number_integer());
        XX_TEST_EXPECT_EQ(args["v"].get<long long>(), 2);
    }

    // #35 联合类型 ["string", "number"]: 数值参数已合法, 不做数值间转换
    {
        neograph::ChatTool def;
        def.name = "tool_aj";
        def.parameters
            = makeParams({"v", {{"type", utilxx_base::Json::array({"string", "number"})}}});
        auto args = utilxx_base::Json{
            {"v", 5}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["v"].is_number_integer());
        XX_TEST_EXPECT_EQ(args["v"].get<long long>(), 5);
    }

    // ===================== 连续重复调用检测 =====================
    using nodes::ToolcallWrapNode;

    // #36 makeRepeatCallKey: 相同 tool + 相同参数得到相同 key
    {
        const auto key1 = ToolcallWrapNode::makeRepeatCallKey("tool_a", R"({"p":1})");
        const auto key2 = ToolcallWrapNode::makeRepeatCallKey("tool_a", R"({"p":1})");
        XX_TEST_EXPECT_EQ(key1, key2);
    }
    // #37 makeRepeatCallKey: 不同 tool / 不同参数得到不同 key
    {
        const auto base  = ToolcallWrapNode::makeRepeatCallKey("tool_a", R"({"p":1})");
        const auto other = ToolcallWrapNode::makeRepeatCallKey("tool_b", R"({"p":1})");
        XX_TEST_EXPECT_TRUE(base != other);
        // 参数内容不同 (长度也不同): key 必须不同
        XX_TEST_EXPECT_TRUE(base != ToolcallWrapNode::makeRepeatCallKey("tool_a", R"({"p":2})"));
        // key 格式: {toolName}_{arg长度}_{hash}, 以 toolName_ 开头且包含参数长度段
        XX_TEST_EXPECT_TRUE(base.starts_with("tool_a_7_"));
    }
    // #38 makeRepeatCallKey: 长度相同但内容不同的参数 (降低哈希碰撞误判的验证定义)
    {
        const auto k1 = ToolcallWrapNode::makeRepeatCallKey("tool_a", "abcdefgh");
        const auto k2 = ToolcallWrapNode::makeRepeatCallKey("tool_a", "abcdefgi");
        XX_TEST_EXPECT_TRUE(k1 != k2);
    }

    // ---- findConsecutiveRepeatCallKeys ----
    // 取实现里的默认阈值, 不自己写死一个数
    const size_t T5 = agentxx::agent::AgentConfig{}.toolcallRepeatCheckThreshold;

    // #39 空入参 / 阈值为 0 (禁用) 防御
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, 0, T5).empty());
        auto assistant = makeAssistantMsg({
            {"t", "{}"}
        });
        msgs.push_back(assistant);
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, 0, T5).empty());
        auto last = msgs.size() - 1;
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, 0).empty());
    }
    // #40 单次调用不触发 (未达阈值)
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        msgs.push_back(makeAssistantMsg({
            {"read_file", KEY_A_TXT}
        }));
        auto last = msgs.size() - 1;
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5).empty()
        );
    }
    // #41 连续 5 次相同调用 (llm -> tool 交替): 触发且返回正确 key
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        for (size_t i = 0; i < 4; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        msgs.push_back(makeAssistantMsg({
            {"read_file", KEY_A_TXT}
        }));
        auto last = msgs.size() - 1;
        auto hit  = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5);
        XX_TEST_EXPECT_EQ(hit.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(
            hit.count(ToolcallWrapNode::makeRepeatCallKey("read_file", KEY_A_TXT)) > 0
        );
    }
    // #42 连续 4 次不触发 (差一次达阈值)
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        for (size_t i = 0; i < 3; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        msgs.push_back(makeAssistantMsg({
            {"read_file", KEY_A_TXT}
        }));
        auto last = msgs.size() - 1;
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5).empty()
        );
    }
    // #43 中间有用户消息打断: 仅统计最后一条用户消息之后的连续部分
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        for (size_t i = 0; i < 6; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        msgs.push_back(makeTextMsg("user")); // 用户介入, 打断连续性
        for (size_t i = 0; i < 2; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        msgs.push_back(makeAssistantMsg({
            {"read_file", KEY_A_TXT}
        }));
        auto last = msgs.size() - 1;
        // 仅统计用户消息之后的 3 次 (< 5), 不触发
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5).empty()
        );

        // 用户消息之后补足到 5 次: 触发
        for (size_t i = 0; i < 2; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        last     = msgs.size() - 1;
        auto hit = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5);
        XX_TEST_EXPECT_EQ(hit.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(
            hit.count(ToolcallWrapNode::makeRepeatCallKey("read_file", KEY_A_TXT)) > 0
        );
    }
    // #44 system 消息同样打断连续性
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        for (size_t i = 0; i < 6; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"run", R"({"cmd":"ls"})"}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        msgs.push_back(makeTextMsg("system"));
        msgs.push_back(makeAssistantMsg({
            {"run", R"({"cmd":"ls"})"}
        }));
        auto last = msgs.size() - 1;
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5).empty()
        );
    }
    // #45 不带 tool_calls 的最终回复 assistant 打断连续性
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        for (size_t i = 0; i < 6; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        neograph::ChatMessage finalReply;
        finalReply.role    = "assistant";
        finalReply.content = "done";
        msgs.push_back(finalReply);
        msgs.push_back(makeTextMsg("user"));
        msgs.push_back(makeAssistantMsg({
            {"read_file", KEY_A_TXT}
        }));
        auto last = msgs.size() - 1;
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5).empty()
        );
    }
    // #46 并行 tool_calls: 同一 assistant 内多个相同调用均计数
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        const auto grepKey = R"({"pattern":"x"})";
        for (size_t i = 0; i < 2; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"grep", grepKey},
                {"grep", grepKey},
            }));
            msgs.push_back(makeToolResultMsg());
        }
        auto last = msgs.size() - 1;
        // 两轮各 2 次, 共 4 次: 阈值 4 时触发
        auto hit = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, 4);
        XX_TEST_EXPECT_EQ(hit.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(hit.count(ToolcallWrapNode::makeRepeatCallKey("grep", grepKey)) > 0);
        // 阈值 5 时不触发
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, 5).empty());
    }
    // #47 不同参数/不同工具分开计数, 仅达标者入选
    // (b.txt 与 a.txt 同轮出现: 避免纯新 key 轮触发零重叠截断, 见 #48)
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        for (size_t i = 0; i < 5; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        for (size_t i = 0; i < 2; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT            },
                {"read_file", R"({"path":"b.txt"})"},
            }));
            msgs.push_back(makeToolResultMsg());
        }
        msgs.push_back(makeAssistantMsg({
            {"read_file", KEY_A_TXT        },
            {"list_dir",  R"({"path":"."})"},
        }));
        auto last = msgs.size() - 1;
        auto hit  = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5);
        // a.txt 达标 (8 次); b.txt (2 次) 与 list_dir (1 次) 不入选
        XX_TEST_EXPECT_EQ(hit.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(
            hit.count(ToolcallWrapNode::makeRepeatCallKey("read_file", KEY_A_TXT)) > 0
        );
    }
    // #48 提前终止 - 全新 key 的 assistant 截断重复计数:
    // 某条 assistant 的所有 tool_call key 均未出现过时, 该条开启了全新调用,
    // 重复计数至多延续到这里 (即使更早还有相同调用也不计入)
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        for (size_t i = 0; i < 3; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        // 全新调用的一轮: 截断回溯
        msgs.push_back(makeAssistantMsg({
            {"write_file", R"({"path":"b.txt"})"}
        }));
        msgs.push_back(makeToolResultMsg());
        for (size_t i = 0; i < 3; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        auto last = msgs.size() - 1;
        // write_file 轮之后仅 3 次 (< 5); 更早的 3 次已被截断, 不触发
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5).empty()
        );

        // 截断点之后的连续部分补足到 5 次: 触发
        for (size_t i = 0; i < 2; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        last     = msgs.size() - 1;
        auto hit = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5);
        XX_TEST_EXPECT_EQ(hit.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(
            hit.count(ToolcallWrapNode::makeRepeatCallKey("read_file", KEY_A_TXT)) > 0
        );
    }
    // #49 提前终止 - 回溯上限 threshold 条 assistant:
    // 某 key 若真的连续出现达 threshold 次, 最近 threshold 条 assistant 每条必含该 key,
    // 因此检查满 threshold 条仍未确定循环时即可终止 (更早的消息不可能补足缺口)
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        // 4 轮 assistant 各含 a.txt/b.txt 两种调用: a/b 各出现 4 次 (< 5)
        for (size_t i = 0; i < 4; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT            },
                {"read_file", R"({"path":"b.txt"})"},
            }));
            msgs.push_back(makeToolResultMsg());
        }
        auto last = msgs.size() - 1;
        // a/b 均不足 5 次, 不触发; 链内消息数超过回溯上限时同样正确终止
        XX_TEST_EXPECT_TRUE(ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5).empty()
        );
    }
    // #50 同轮并行即可直接达到阈值 (无需历史)
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        const auto grepKey = R"({"pattern":"x"})";
        msgs.push_back(makeAssistantMsg({
            {"grep", grepKey},
            {"grep", grepKey},
            {"grep", grepKey},
            {"grep", grepKey},
            {"grep", grepKey},
        }));
        auto last = msgs.size() - 1;
        auto hit  = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5);
        XX_TEST_EXPECT_EQ(hit.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(hit.count(ToolcallWrapNode::makeRepeatCallKey("grep", grepKey)) > 0);
    }

    // #51 正向下标 vs 倒数距离 (回归):
    // 过去 baseRun 中使用 `++assistantMsgIndex` 随 `rbegin()` 递增,
    // 当目标 assistant 位于消息列表末尾 (messages.back()) 时, 错误得到倒数距离 0;
    // 传入 0 后 findConsecutiveRepeatCallKeys 仅查 messages[0] (通常是 user/system 消息),
    // 导致重复检测大面积失效。
    // 修复后直接计算正向下标, 正确触发连续重复调用检测。
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        for (size_t i = 0; i < 4; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        // 第 5 次调用: 位于末尾 (正向下标 messages.size() = 9)
        msgs.push_back(makeAssistantMsg({
            {"read_file", KEY_A_TXT}
        }));

        // 模拟正向下标查找 (与修复后的 baseRun 逻辑一致)
        size_t forwardIndex = 0;
        for (size_t i = msgs.size(); i > 0; --i) {
            const auto& m = msgs[i - 1];
            if (m.role == "assistant" && !m.tool_calls.empty()) {
                forwardIndex = i - 1;
                break;
            }
        }
        XX_TEST_EXPECT_EQ(forwardIndex, msgs.size() - 1);
        XX_TEST_EXPECT_EQ(forwardIndex, size_t{9});

        // 错误传入 0 -> 查 messages[0] 是 user 消息 -> 返回空
        auto hitWrong = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, 0, T5);
        XX_TEST_EXPECT_TRUE(hitWrong.empty());

        // 正确传入正向下标 -> 触发
        auto hitCorrect = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, forwardIndex, T5);
        XX_TEST_EXPECT_EQ(hitCorrect.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(
            hitCorrect.count(ToolcallWrapNode::makeRepeatCallKey("read_file", KEY_A_TXT)) > 0
        );
    }

    // #52 末尾非 assistant 时正向下标依然正确回溯定位 (如后接 tool 消息)
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        for (size_t i = 0; i < 5; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file", KEY_A_TXT}
            }));
            msgs.push_back(makeToolResultMsg());
        }
        // 当前末尾是 tool 消息, 目标 assistant 位于倒数第 2 条 (正向下标 msgs.size() - 2)
        size_t forwardIndex = 0;
        for (size_t i = msgs.size(); i > 0; --i) {
            const auto& m = msgs[i - 1];
            if (m.role == "assistant" && !m.tool_calls.empty()) {
                forwardIndex = i - 1;
                break;
            }
        }
        XX_TEST_EXPECT_EQ(forwardIndex, msgs.size() - 2);

        auto hit = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, forwardIndex, T5);
        XX_TEST_EXPECT_EQ(hit.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(
            hit.count(ToolcallWrapNode::makeRepeatCallKey("read_file", KEY_A_TXT)) > 0
        );
    }

    // #53 repeatCallCheck 工具属性配置语义
    {
        struct MockTool : public neograph::Tool {
            std::string get_name() const override {
                return "mock";
            }

            neograph::ChatTool get_definition() const override {
                return {};
            }

            std::string execute(const neograph::json&) override {
                return {};
            }
        };

        MockTool toolWithCheck;
        toolWithCheck.extra["repeatCallCheck"] = "true";

        MockTool toolWithoutCheck;

        auto isRepeatCheckEnabled = [](const neograph::Tool& t) -> bool {
            auto it = t.extra.find("repeatCallCheck");
            return it != t.extra.end() && it->second == "true";
        };

        XX_TEST_EXPECT_TRUE(isRepeatCheckEnabled(toolWithCheck));
        XX_TEST_EXPECT_FALSE(isRepeatCheckEnabled(toolWithoutCheck));
    }

    // #54 多 key 并行循环检测: 每轮 assistant 同时包含多个不同 toolcall,
    // 连续交替达 threshold 轮时, 所有达标 key 均必须被正确检出 (多 key 并行)
    {
        auto msgs = std::vector<neograph::ChatMessage>{};
        msgs.push_back(makeTextMsg("user"));
        const auto keyReadFile = KEY_A_TXT;
        const auto keyBashCmd  = R"({"command":"git status"})";
        for (size_t i = 0; i < 4; ++i) {
            msgs.push_back(makeAssistantMsg({
                {"read_file",    keyReadFile},
                {"bash_command", keyBashCmd }
            }));
            msgs.push_back(makeToolResultMsg());
            msgs.push_back(makeToolResultMsg());
        }
        // 第 5 轮: 两者均达标
        msgs.push_back(makeAssistantMsg({
            {"read_file",    keyReadFile},
            {"bash_command", keyBashCmd }
        }));
        auto last = msgs.size() - 1;
        auto hit  = ToolcallWrapNode::findConsecutiveRepeatCallKeys(msgs, last, T5);
        XX_TEST_EXPECT_EQ(hit.size(), size_t{2});
        XX_TEST_EXPECT_TRUE(
            hit.count(ToolcallWrapNode::makeRepeatCallKey("read_file", keyReadFile)) > 0
        );
        XX_TEST_EXPECT_TRUE(
            hit.count(ToolcallWrapNode::makeRepeatCallKey("bash_command", keyBashCmd)) > 0
        );
    }

    // ===================== 枚举字符串大小写自动修正 =====================
    // #55 单值枚举: 传入值大小写与枚举规范值不同 -> 改写为规范值
    {
        neograph::ChatTool def;
        def.name       = "tool_enum1";
        def.parameters = makeParams({
            "mode",
            {{"type", "string"}, {"enum", utilxx_base::Json::array({"file", "dir"})}}
        });
        auto args      = utilxx_base::Json{
                 {"mode", "File"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["mode"].get<std::string>(), std::string{"file"});
    }

    // #56 单值枚举全大写: 缩写形式同样命中 (FILE -> file)
    {
        neograph::ChatTool def;
        def.name       = "tool_enum2";
        def.parameters = makeParams({
            "mode",
            {{"type", "string"}, {"enum", utilxx_base::Json::array({"file", "dir"})}}
        });
        auto args      = utilxx_base::Json{
                 {"mode", "FILE"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["mode"].get<std::string>(), std::string{"file"});
    }

    // #57 大小写已一致 / 未命中枚举: 保持原样 (未命中交由工具自身报错)
    {
        neograph::ChatTool def;
        def.name       = "tool_enum3";
        def.parameters = makeParams({
            "mode",
            {{"type", "string"}, {"enum", utilxx_base::Json::array({"file", "dir"})}}
        });
        auto argsSame  = utilxx_base::Json{
             {"mode", "file"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, argsSame));
        XX_TEST_EXPECT_EQ(argsSame["mode"].get<std::string>(), std::string{"file"});

        auto argsMiss = utilxx_base::Json{
            {"mode", "socket"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, argsMiss));
        XX_TEST_EXPECT_EQ(argsMiss["mode"].get<std::string>(), std::string{"socket"});
    }

    // #58 混合枚举 (含数值/布尔项): 仅字符串项参与, 规范值以枚举声明为准
    {
        neograph::ChatTool def;
        def.name       = "tool_enum4";
        def.parameters = makeParams({
            "level",
            {{"type", "string"}, {"enum", utilxx_base::Json::array({"Low", 1, true, "High"})}}
        });
        auto args      = utilxx_base::Json{
                 {"level", "HIGH"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["level"].get<std::string>(), std::string{"High"});
    }

    // #59 无 enum 声明的参数: 不做大小写改写
    {
        neograph::ChatTool def;
        def.name       = "tool_enum5";
        def.parameters = makeParams({"mode", {{"type", "string"}}});
        auto args      = utilxx_base::Json{
                 {"mode", "File"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["mode"].get<std::string>(), std::string{"File"});
    }

    // #60 枚举 + 数值类型转换互不影响: 枚举为数值时不参与字符串改写
    {
        neograph::ChatTool def;
        def.name       = "tool_enum6";
        def.parameters = makeParams({
            "code",
            {{"type", "integer"}, {"enum", utilxx_base::Json::array({1, 2, 3})}}
        });
        auto args      = utilxx_base::Json{
                 {"code", "2"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["code"].is_number_integer());
        XX_TEST_EXPECT_EQ(args["code"].get<long long>(), 2);
    }

    // #61 数组元素枚举: 字符串被包装为数组后, 按 items.enum 逐项改写
    {
        neograph::ChatTool def;
        def.name       = "tool_enum7";
        def.parameters = makeParams({
            "perms",
            {{"type", "array"},
              {"items", {{"type", "string"}, {"enum", utilxx_base::Json::array({"read", "write"})}}}}
        });
        auto args      = utilxx_base::Json{
                 {"perms", "READ"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["perms"].is_array());
        XX_TEST_EXPECT_EQ(args["perms"].size(), size_t{1});
        XX_TEST_EXPECT_EQ(args["perms"][0].get<std::string>(), std::string{"read"});
    }

    // #62 数组元素枚举: 已为数组时逐项改写, 未命中的元素保持原样
    {
        neograph::ChatTool def;
        def.name       = "tool_enum8";
        def.parameters = makeParams({
            "perms",
            {{"type", "array"},
              {"items", {{"type", "string"}, {"enum", utilxx_base::Json::array({"read", "write"})}}}}
        });
        auto args      = utilxx_base::Json{
                 {"perms", utilxx_base::Json::array({"WRITE", "read", "other", 7})}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["perms"][0].get<std::string>(), std::string{"write"});
        XX_TEST_EXPECT_EQ(args["perms"][1].get<std::string>(), std::string{"read"});
        XX_TEST_EXPECT_EQ(args["perms"][2].get<std::string>(), std::string{"other"});
        XX_TEST_EXPECT_TRUE(args["perms"][3].is_number_integer());
    }

    // #63 数组元素枚举全部为规范值: 不发生改写 (返回 false)
    {
        neograph::ChatTool def;
        def.name       = "tool_enum9";
        def.parameters = makeParams({
            "perms",
            {{"type", "array"},
              {"items", {{"type", "string"}, {"enum", utilxx_base::Json::array({"read", "write"})}}}}
        });
        auto args      = utilxx_base::Json{
                 {"perms", utilxx_base::Json::array({"read", "write"})}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
    }

    // #64 联合类型 + 枚举: 字符串分支仍做大小写改写
    {
        neograph::ChatTool def;
        def.name       = "tool_enum10";
        def.parameters = makeParams({
            "mode",
            {{"type", utilxx_base::Json::array({"string", "null"})},
              {"enum", utilxx_base::Json::array({"Auto", "Manual"})}}
        });
        auto args      = utilxx_base::Json{
                 {"mode", "AUTO"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["mode"].get<std::string>(), std::string{"Auto"});
    }

    // #65 枚举声明大小写重复项 (["A","a"]): 保留先出现项, 不产生不确定改写
    {
        neograph::ChatTool def;
        def.name       = "tool_enum11";
        def.parameters = makeParams({
            "mode",
            {{"type", "string"}, {"enum", utilxx_base::Json::array({"A", "a"})}}
        });
        auto args      = utilxx_base::Json{
                 {"mode", "a"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["mode"].get<std::string>(), std::string{"A"});
    }

    // #66 空字符串枚举值: 不参与改写 (避免把参数改为空串)
    {
        neograph::ChatTool def;
        def.name       = "tool_enum12";
        def.parameters = makeParams({
            "mode",
            {{"type", "string"}, {"enum", utilxx_base::Json::array({"", "on"})}}
        });
        auto args      = utilxx_base::Json{
                 {"mode", "ON"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["mode"].get<std::string>(), std::string{"on"});
    }

    // ===================== object <-> 对象数组 =====================
    // (目标声明为对象数组时单个对象自动包装, 目标声明为对象时单元素对象数组自动解包)
    // #67 对象数组 (items.type == object): 单个对象包装为 [对象]
    {
        neograph::ChatTool def;
        def.name       = "tool_obj_a";
        def.parameters = makeParams({
            "edits",
            {{"type", "array"},
              {"items", {{"type", "object"}, {"properties", {{"old_str", {{"type", "string"}}}}}}}}
        });
        auto args      = utilxx_base::Json{
                 {"edits", {{"old_str", "a"}, {"new_str", "b"}}}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["edits"].is_array());
        XX_TEST_EXPECT_EQ(args["edits"].size(), size_t{1});
        XX_TEST_EXPECT_EQ(args["edits"][0].value("old_str", std::string{}), std::string{"a"});
        XX_TEST_EXPECT_EQ(args["edits"][0].value("new_str", std::string{}), std::string{"b"});
    }

    // #68 items 未声明 type 但写了对象关键字 (properties/required): 同样包装 [对象]
    {
        neograph::ChatTool def;
        def.name       = "tool_obj_b";
        def.parameters = makeParams({
            "actions",
            {{"type", "array"}, {"items", {{"properties", {{"action", {{"type", "string"}}}}}}}}
        });
        auto args      = utilxx_base::Json{
                 {"actions", {{"action", "click"}}}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["actions"].is_array());
        XX_TEST_EXPECT_EQ(args["actions"][0].value("action", std::string{}), std::string{"click"});
    }

    // #69 元素为字符串的数组: 对象不包装 (目标不是对象数组, 交由工具自身报错)
    {
        neograph::ChatTool def;
        def.name       = "tool_obj_c";
        def.parameters = makeParams({
            "tags",
            {{"type", "array"}, {"items", {{"type", "string"}}}}
        });
        auto args      = utilxx_base::Json{
                 {"tags", {{"k", "v"}}}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["tags"].is_object());
    }

    // #70 联合类型 ["array", "object"]: 对象本身已合法, 不包装
    {
        neograph::ChatTool def;
        def.name       = "tool_obj_d";
        def.parameters = makeParams({
            "value",
            {{"type", utilxx_base::Json::array({"array", "object"})},
              {"items", {{"type", "object"}}}}
        });
        auto args      = utilxx_base::Json{
                 {"value", {{"k", "v"}}}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["value"].is_object());
    }

    // #71 已是对象数组: 保持原样 (多元素也不动)
    {
        neograph::ChatTool def;
        def.name       = "tool_obj_e";
        def.parameters = makeParams({
            "edits",
            {{"type", "array"}, {"items", {{"type", "object"}}}}
        });
        auto args      = utilxx_base::Json{
                 {"edits",
                  utilxx_base::Json::array(
                 {utilxx_base::Json{{"old_str", "a"}}, utilxx_base::Json{{"old_str", "b"}}}
             )}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["edits"].size(), size_t{2});
    }

    // #72 对象参数 (type == object): 单元素对象数组解包为对象
    {
        neograph::ChatTool def;
        def.name       = "tool_obj_f";
        def.parameters = makeParams({
            "config",
            {{"type", "object"}, {"properties", {{"name", {{"type", "string"}}}}}}
        });
        auto args      = utilxx_base::Json{
                 {"config", utilxx_base::Json::array({utilxx_base::Json{{"name", "x"}}})}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["config"].is_object());
        XX_TEST_EXPECT_EQ(args["config"].value("name", std::string{}), std::string{"x"});
    }

    // #73 对象参数 + 多元素对象数组: 无法判断取哪一个, 保持原样 (工具自身报错)
    {
        neograph::ChatTool def;
        def.name       = "tool_obj_g";
        def.parameters = makeParams({"config", {{"type", "object"}}});
        auto args      = utilxx_base::Json{
                 {"config",
                  utilxx_base::Json::array(
                 {utilxx_base::Json{{"name", "x"}}, utilxx_base::Json{{"name", "y"}}}
             )}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["config"].is_array());
    }

    // #74 对象参数 + 单元素非对象数组 (字符串/数值): 不转换
    {
        neograph::ChatTool def;
        def.name       = "tool_obj_h";
        def.parameters = makeParams({"config", {{"type", "object"}}});
        auto args      = utilxx_base::Json{
                 {"config", utilxx_base::Json::array({"x"})}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["config"].is_array());

        args = utilxx_base::Json{
            {"config", utilxx_base::Json::array({42})}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["config"].is_array());
    }

    // #75 对象参数 + 对象 (已合法) / 联合 ["object", "array"]: 不转换
    {
        neograph::ChatTool def;
        def.name       = "tool_obj_i";
        def.parameters = makeParams({"config", {{"type", "object"}}});
        auto args      = utilxx_base::Json{
                 {"config", {{"name", "x"}}}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["config"].is_object());

        def.parameters
            = makeParams({"config", {{"type", utilxx_base::Json::array({"object", "array"})}}});
        args = utilxx_base::Json{
            {"config", utilxx_base::Json::array({utilxx_base::Json{{"name", "x"}}})}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["config"].is_array());
    }

    // #76 共享实现 (autoFixToolArgsTypes): 直接传参数 schema, 与节点包装同一结果
    {
        const auto params = utilxx_base::Json{
            {"type",       "object"                                        },
            {"properties",
             utilxx_base::Json{
                 {"paths",
                  utilxx_base::Json{
                      {"type", "array"},
                      {"items", utilxx_base::Json{{"type", "string"}}},
                  }},
             }                                                              },
        };
        auto args = utilxx_base::Json{
            {"paths", "a.txt"}
        };
        XX_TEST_EXPECT_TRUE(
            agentxx::util::autoFixToolArgsTypes(params, args, "tool_shared")
        );
        XX_TEST_EXPECT_TRUE(args["paths"].is_array());
        XX_TEST_EXPECT_EQ(args["paths"][0].get<std::string>(), std::string{"a.txt"});

        // 已经是合法类型: 不再转换
        XX_TEST_EXPECT_FALSE(
            agentxx::util::autoFixToolArgsTypes(params, args, "tool_shared")
        );
        // schema 不是对象 / 参数不是对象: 直接不处理
        auto notObject = utilxx_base::Json{
            {"paths", "a.txt"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::util::autoFixToolArgsTypes(
            utilxx_base::Json{},
            notObject,
            "tool_shared"
        ));
        XX_TEST_EXPECT_TRUE(notObject["paths"].is_string());
    }

    // #77 文本级入口 (autoFixedToolArgsJson): 有转换才重写文本, 否则原样返回
    {
        const auto params = utilxx_base::Json{
            {"type",       "object"                                      },
            {"properties",
             utilxx_base::Json{
                 {"limit", utilxx_base::Json{{"type", "integer"}}},
             }                                                            },
        };
        // 发生转换: 字符串数字 -> 数值, 文本重新 dump
        XX_TEST_EXPECT_EQ(
            agentxx::util::autoFixedToolArgsJson(params, R"({"limit":"10"})"),
            std::string{R"({"limit":10})"}
        );
        // 无转换: 原样返回 (逐字节相同, 不重新格式化)
        const std::string alreadyOk = R"(  { "limit" : 10 }  )";
        XX_TEST_EXPECT_EQ(
            agentxx::util::autoFixedToolArgsJson(params, alreadyOk),
            alreadyOk
        );
        // 空文本 / 非法 JSON / 非对象 / 无 schema: 原样返回
        XX_TEST_EXPECT_EQ(
            agentxx::util::autoFixedToolArgsJson(params, std::string_view{}),
            std::string{}
        );
        XX_TEST_EXPECT_EQ(
            agentxx::util::autoFixedToolArgsJson(params, R"({"limit":)"),
            std::string{R"({"limit":)"}
        );
        XX_TEST_EXPECT_EQ(
            agentxx::util::autoFixedToolArgsJson(params, R"([1,2])"),
            std::string{R"([1,2])"}
        );
        XX_TEST_EXPECT_EQ(
            agentxx::util::autoFixedToolArgsJson(utilxx_base::Json{}, R"({"limit":"10"})"),
            std::string{R"({"limit":"10"})"}
        );
    }

    // ===================== 参数名改正 (忽略大小写与下划线) =====================
    // #78 声明 delayMs, 传入 delayms: 改名为声明写法
    {
        neograph::ChatTool def;
        def.name       = "tool_key_a";
        def.parameters = makeParams({"delayMs", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"delayms", 100}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args.contains("delayMs"));
        XX_TEST_EXPECT_FALSE(args.contains("delayms"));
        XX_TEST_EXPECT_EQ(args["delayMs"].get<long long>(), 100);
    }

    // #79 声明 TIMEOUT, 传入 timeout: 改名后接着按声明类型转换 (字符串 -> 整数)
    {
        neograph::ChatTool def;
        def.name       = "tool_key_b";
        def.parameters = makeParams({"TIMEOUT", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"timeout", "30"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args.contains("TIMEOUT"));
        XX_TEST_EXPECT_FALSE(args.contains("timeout"));
        XX_TEST_EXPECT_TRUE(args["TIMEOUT"].is_number_integer());
        XX_TEST_EXPECT_EQ(args["TIMEOUT"].get<long long>(), 30);
    }

    // #80 声明 target_ARGS, 传入 targetArgs (驼峰 -> 下划线写法)
    {
        neograph::ChatTool def;
        def.name       = "tool_key_c";
        def.parameters = makeParams({"target_ARGS", {{"type", "string"}}});
        auto args      = utilxx_base::Json{
                 {"targetArgs", "x"}
        };
        XX_TEST_EXPECT_TRUE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args.contains("target_ARGS"));
        XX_TEST_EXPECT_FALSE(args.contains("targetArgs"));
        XX_TEST_EXPECT_EQ(args["target_ARGS"].get<std::string>(), std::string{"x"});
    }

    // #81 已经是声明写法: 不改名, 也不重新写值
    {
        neograph::ChatTool def;
        def.name       = "tool_key_d";
        def.parameters = makeParams({"delayMs", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"delayMs", 5}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_EQ(args["delayMs"].get<long long>(), 5);
    }

    // #82 多个候选 (delayms 与 delay_ms 同时传入): 无法判断用哪个, 不改名
    {
        neograph::ChatTool def;
        def.name       = "tool_key_e";
        def.parameters = makeParams({"delayMs", {{"type", "integer"}}});
        auto args      = utilxx_base::Json{
                 {"delayms", 1},
                 {"delay_ms", 2}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_FALSE(args.contains("delayMs"));
        XX_TEST_EXPECT_EQ(args["delayms"].get<long long>(), 1);
        XX_TEST_EXPECT_EQ(args["delay_ms"].get<long long>(), 2);
    }

    // #83 声明本身有歧义 (delay_ms 与 delayMs 同时声明): 传入的精确写法不能被抢走
    {
        neograph::ChatTool def;
        def.name       = "tool_key_f";
        def.parameters = makeParamsOf(utilxx_base::Json{
            {"delay_ms", utilxx_base::Json{{"type", "integer"}}},
            {"delayMs", utilxx_base::Json{{"type", "integer"}}},
        });
        auto args      = utilxx_base::Json{
                 {"delay_ms", 7}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args.contains("delay_ms"));
        XX_TEST_EXPECT_FALSE(args.contains("delayMs"));
        XX_TEST_EXPECT_EQ(args["delay_ms"].get<long long>(), 7);
    }

    // #84 执行层注入的 sessionId 不参与改名 (声明 session_id 也拿不走它)
    {
        neograph::ChatTool def;
        def.name       = "tool_key_g";
        def.parameters = makeParams({"session_id", {{"type", "string"}}});
        auto args      = utilxx_base::Json{
                 {"sessionId", "s1"}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args.contains("sessionId"));
        XX_TEST_EXPECT_FALSE(args.contains("session_id"));
        XX_TEST_EXPECT_EQ(args["sessionId"].get<std::string>(), std::string{"s1"});
    }

    // #85 只改正顶层参数名: 对象参数内部的键不动
    {
        neograph::ChatTool def;
        def.name               = "tool_key_h";
        const auto configProps = utilxx_base::Json{
            {"oldStr", utilxx_base::Json{{"type", "string"}}},
        };
        const auto configSchema = utilxx_base::Json{
            {"type",       "object"    },
            {"properties", configProps},
        };
        def.parameters = makeParams({"config", configSchema});
        auto args      = utilxx_base::Json{
                 {"config", {{"oldstr", "x"}}}
        };
        XX_TEST_EXPECT_FALSE(agentxx::nodes::ToolcallWrapNode::autoFixArgsType(def, args));
        XX_TEST_EXPECT_TRUE(args["config"].contains("oldstr"));
        XX_TEST_EXPECT_FALSE(args["config"].contains("oldStr"));
    }

    // #86 文本级入口: 改名后重新 dump 文本, 特化渲染器按声明名读参数
    {
        const auto params = utilxx_base::Json{
            {"type",       "object"                                        },
            {"properties", utilxx_base::Json{{"delayMs", utilxx_base::Json{{"type", "integer"}}}}},
        };
        XX_TEST_EXPECT_EQ(
            agentxx::util::autoFixedToolArgsJson(params, R"({"delayms":100})"),
            std::string{R"({"delayMs":100})"}
        );
    }

    // ===================== 工具注册表按名字查找 (忽略大小写) =====================
    // #87 精确与忽略大小写都能找到; 工具名不忽略下划线
    {
        auto registry = agentxx::plugin::ToolRegistry{};
        auto tool     = std::make_shared<MockRegistryTool>(
            "read_file",
            utilxx_base::Json{
                {"type",       "object"                                               },
                {"properties", utilxx_base::Json{{"limit", utilxx_base::Json{{"type", "integer"}}}}},
            }
        );
        XX_TEST_EXPECT_TRUE(registry.registerTool("read_file", tool));
        XX_TEST_EXPECT_TRUE(registry.find("read_file") == tool);
        XX_TEST_EXPECT_TRUE(registry.find("READ_FILE") == tool);
        XX_TEST_EXPECT_TRUE(registry.find("Read_File") == tool);
        // 工具名只忽略大小写, 不忽略下划线
        XX_TEST_EXPECT_TRUE(registry.find("readfile") == nullptr);
        XX_TEST_EXPECT_FALSE(registry.contains("readfile"));
        XX_TEST_EXPECT_TRUE(registry.contains("Read_File"));
    }

    // #88 只差大小写的名字拒绝注册 (否则查找会变成歧义)
    {
        auto registry = agentxx::plugin::ToolRegistry{};
        auto tool     = std::make_shared<MockRegistryTool>("read_file", utilxx_base::Json::object());
        XX_TEST_EXPECT_TRUE(registry.registerTool("read_file", tool));
        XX_TEST_EXPECT_FALSE(registry.registerTool(
            "READ_FILE",
            std::make_shared<MockRegistryTool>("READ_FILE", utilxx_base::Json::object())
        ));
        // 静态工具名同样按忽略大小写判冲突
        registry.setStaticToolNames({"agentxx_planning"});
        XX_TEST_EXPECT_FALSE(registry.registerTool(
            "Agentxx_Planning",
            std::make_shared<MockRegistryTool>("Agentxx_Planning", utilxx_base::Json::object())
        ));
    }

    // #89 parametersOf 忽略大小写 (插件工具定义与静态登记表)
    {
        auto registry = agentxx::plugin::ToolRegistry{};
        auto tool     = std::make_shared<MockRegistryTool>(
            "read_file",
            utilxx_base::Json{
                {"type",       "object"                                               },
                {"properties", utilxx_base::Json{{"limit", utilxx_base::Json{{"type", "integer"}}}}},
            }
        );
        registry.registerTool("read_file", tool);

        utilxx_base::Json params;
        XX_TEST_EXPECT_TRUE(registry.parametersOf("READ_FILE", params));
        XX_TEST_EXPECT_TRUE(params.contains("properties"));

        registry.setStaticToolSchemas(
            {{"agentxx_static_tool", utilxx_base::Json{{"type", "object"}}}}
        );
        utilxx_base::Json staticParams;
        XX_TEST_EXPECT_TRUE(registry.parametersOf("Agentxx_Static_Tool", staticParams));
        XX_TEST_EXPECT_EQ(staticParams.value("type", std::string{}), std::string{"object"});

        utilxx_base::Json missing;
        XX_TEST_EXPECT_FALSE(registry.parametersOf("nope_tool", missing));
    }

    // #90 白名单按登记名判断; 按不同大小写移除同样生效
    {
        auto registry = agentxx::plugin::ToolRegistry{};
        auto tool     = std::make_shared<MockRegistryTool>("read_file", utilxx_base::Json::object());
        registry.registerTool("read_file", tool);

        registry.setNameFilter(std::vector<std::string>{"read_file"});
        XX_TEST_EXPECT_TRUE(registry.find("READ_FILE") == tool);

        registry.setNameFilter(std::vector<std::string>{"other_tool"});
        XX_TEST_EXPECT_TRUE(registry.find("READ_FILE") == nullptr);

        registry.setNameFilter(std::nullopt);
        XX_TEST_EXPECT_TRUE(registry.unregisterTool("READ_FILE") == tool);
        XX_TEST_EXPECT_FALSE(registry.contains("read_file"));
    }

    return TestResult{g_tca_passed, g_tca_failed};
}

} // namespace test
} // namespace agentxx
