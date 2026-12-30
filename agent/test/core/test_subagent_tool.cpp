// SubAgentManagerTool (`agentxx_subagent` 工具) 单元测试
//
// 设计要点 (见 [subagent.h](/agent/lib/include/agentxx/tools/subagent.h)):
// - 注册表只保存静态元数据 (SubAgentTaskBase); 实际执行由 AgentHost 派生
//   独立 agent 完成 (中断委派), 本模块聚焦工具层行为:
//   1) 可用性: 工具名/定义 schema (enum 列表随注册表更新, required 字段,
//      tasks 数组结构)
//   2) 参数校验错误: 空 subagent / 空 message+messages / 未知 subagent
//      名 / AgentContext 失效 → 均抛异常 (std::invalid_argument /
//      std::runtime_error), 而非返回编码后的错误 JSON 或崩溃
//   3) 中断流程: 合法请求首次调用抛 NodeInterrupt 并存储中断参数
//      (interruptArgs: name="subagent", tasks 数组字段完整映射, resultId)
//   4) resume 结果提取: 预置 interruptResult 后按 makeSubagentResumeKey 规则
//      提取; 单任务返回纯文本 / 多任务返回 json 数组 / 缺失 key 的任务跳过 /
//      resultId 为空时按任务序号生成默认值 (summarization 直接调用路径)
//   5) parseSubagentBatchFromInterrupt: 统一批量语义解析 + 旧单发格式兼容
//   6) 写入侧 buildSubagentResumeValues 与读取侧 execute_async 的 key 规则
//      一致 (含 hasError 任务写 {"error": ...})

#include "agentxx-test/core/test_subagent_tool.h"

#include "agentxx/agent/agent_type.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/event/events.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/tools/subagent.h"
#include "agentxx/util/exception.h"
#include "utilxx_base/json.h"
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_sat_passed = 0;
int g_sat_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_sat_passed
#define XX_TEST_FAILED g_sat_failed

namespace agentxx {
namespace test {

namespace {

/// 构造带最小依赖的测试环境: AgentConfig (prompt 默认表) + MiddlewareContext
struct SubagentToolEnv {
    std::shared_ptr<agentxx::agent::AgentContext>        ctx       = nullptr;
    std::shared_ptr<agentxx::tools::SubAgentManagerTool> tool      = nullptr;
    std::string                                          sessionId = "sat_test_thread";

    SubagentToolEnv() {
        ctx                          = std::make_shared<agentxx::agent::AgentContext>();
        ctx->agentConfig             = std::make_shared<agentxx::agent::AgentConfig>();
        ctx->middlewareHandleContext = std::make_shared<agentxx::middleware::MiddlewareContext>();
        tool = std::make_shared<agentxx::tools::SubAgentManagerTool>("subagent_manager", ctx);
    }

    /// 注册一个 agent 类型模板 (名字按 `agentxx.` 族给出)
    void registerTask(const std::string& name, const std::string& depict) {
        agentxx::agent::AgentTypeSpec spec;
        spec.name   = name;
        spec.depict = depict;
        std::string err;
        if (!ctx->agentTypes->registerType(std::move(spec), &err)) {
            XX_LOGW("registerTask `{}` failed: {}", name, err);
        }
    }

    /// 清空指定会话的中断参数/结果 (各用例隔离)
    void resetInterruptState() {
        auto* mctx = ctx->middlewareHandleContext.get();
        mctx->removeGraphDataItem(
            sessionId,
            agentxx::middleware::MiddlewareContext::graphDataKey_interruptArgs
        );
        mctx->removeGraphDataItem(
            sessionId,
            agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult
        );
    }

    /// 读取已存储的中断参数列表 (首次调用抛 NodeInterrupt 后写入)
    std::vector<agentxx::middleware::InterruptHandleArg>& interruptArgs() {
        return ctx->middlewareHandleContext
            ->getGraphDataItemValue<std::vector<agentxx::middleware::InterruptHandleArg>>(
                sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptArgs
            );
    }
};

} // namespace

asio::awaitable<TestResult> run_subagent_tool_tests() {
    g_sat_passed = 0;
    g_sat_failed = 0;

    // ==================== 可用性: 工具名与定义 schema ====================

    {
        auto env = std::make_shared<SubagentToolEnv>();

        // 工具名固定为 agentxx_subagent (LLM 侧调用名)
        XX_TEST_EXPECT_EQ(env->tool->get_name(), std::string{"agentxx_subagent"});

        // 未额外登记时定义即可生成: enum 只有内置的 `agentxx.agent_task`
        {
            const auto def = env->tool->get_definition();
            XX_TEST_EXPECT_EQ(def.name, std::string{"agentxx_subagent"});
            const auto& params = def.parameters;
            XX_TEST_EXPECT_TRUE(params.is_object());
            XX_TEST_EXPECT_EQ(params.value("type", std::string{}), std::string{"object"});
            // required 字段: LLM 必须提供 subagent 与 message
            const auto& required = params["required"];
            XX_TEST_EXPECT_TRUE(required.is_array() && required.size() == 2);
            bool hasSubagentReq = false, hasMessageReq = false;
            for (const auto& r : required) {
                if (r == "subagent") {
                    hasSubagentReq = true;
                }
                if (r == "message") {
                    hasMessageReq = true;
                }
            }
            XX_TEST_EXPECT_TRUE(hasSubagentReq && hasMessageReq);
            // 顶层属性齐备
            const auto& props = params["properties"];
            for (const char* key :
                 {"tasks", "subagent", "message", "messages", "session_id"}) {
                XX_TEST_EXPECT_TRUE(props.contains(key));
            }
            // 系统提示词 / 工具 / 上下文压缩三项不由模型选: 工具定义里没有这三个参数
            for (const char* removed : {"system_prompt", "tools", "enable_summarization"}) {
                XX_TEST_EXPECT_FALSE(props.contains(removed));
            }
            // enum 只有内置模板
            XX_TEST_EXPECT_TRUE(props["subagent"]["enum"].is_array());
            XX_TEST_EXPECT_EQ(props["subagent"]["enum"].size(), size_t{1});
            XX_TEST_EXPECT_EQ(
                props["subagent"]["enum"][0].get<std::string>(),
                std::string{agentxx::agent::kDefaultAgentType}
            );
        }

        // 注册后 enum 同步更新且描述携带注册表内容
        env->registerTask("agentxx.researcher", "Do research");
        env->registerTask("agentxx.coder", "Write code");
        {
            const auto  def     = env->tool->get_definition();
            const auto& topEnum = def.parameters["properties"]["subagent"]["enum"];
            XX_TEST_EXPECT_EQ(topEnum.size(), size_t{3});
            bool hasResearcher = false, hasCoder = false;
            for (const auto& e : topEnum) {
                if (e == "agentxx.researcher") {
                    hasResearcher = true;
                }
                if (e == "agentxx.coder") {
                    hasCoder = true;
                }
            }
            XX_TEST_EXPECT_TRUE(hasResearcher && hasCoder);
            // 描述中包含注册表的 depict 文本 (LLM 据此选择)
            const auto& desc = def.parameters["properties"]["subagent"]["description"];
            XX_TEST_EXPECT_TRUE(desc.is_string());
            XX_TEST_EXPECT_TRUE(desc.get<std::string>().find("Do research") != std::string::npos);
            XX_TEST_EXPECT_TRUE(desc.get<std::string>().find("Write code") != std::string::npos);

            // tasks 数组元素 schema 同样携带 enum
            const auto& taskItems = def.parameters["properties"]["tasks"]["items"];
            XX_TEST_EXPECT_TRUE(taskItems.is_object());
            const auto& taskEnum = taskItems["properties"]["subagent"]["enum"];
            XX_TEST_EXPECT_EQ(taskEnum.size(), size_t{3});
            // 任务项 required: subagent + message
            const auto& taskRequired = taskItems["required"];
            bool        tHasSubagent = false, tHasMessage = false;
            for (const auto& r : taskRequired) {
                if (r == "subagent") {
                    tHasSubagent = true;
                }
                if (r == "message") {
                    tHasMessage = true;
                }
            }
            XX_TEST_EXPECT_TRUE(tHasSubagent && tHasMessage);
            // 任务项 schema 同样没有那三个参数
            const auto& taskProps = taskItems["properties"];
            for (const char* removed : {"system_prompt", "tools", "enable_summarization"}) {
                XX_TEST_EXPECT_FALSE(taskProps.contains(removed));
            }
        }

        // 注册表: 内置项 + 命名规则 + 重名拒绝
        {
            const auto* builtin = env->ctx->agentTypes->find(agentxx::agent::kDefaultAgentType);
            XX_TEST_EXPECT_TRUE(builtin != nullptr);
            if (builtin != nullptr) {
                XX_TEST_EXPECT_TRUE(builtin->owner.empty());
                XX_TEST_EXPECT_TRUE(builtin->systemPrompt.empty());
            }
            std::string err;
            XX_TEST_EXPECT_FALSE(agentxx::agent::validateAgentTypeName("bare_name", false, &err));
            XX_TEST_EXPECT_TRUE(
                agentxx::agent::validateAgentTypeName("agentxx.custom", false, nullptr)
            );
            XX_TEST_EXPECT_TRUE(
                agentxx::agent::validateAgentTypeName("plugin.demo.custom", true, nullptr)
            );
            XX_TEST_EXPECT_FALSE(
                agentxx::agent::validateAgentTypeName("agentxx.custom", true, nullptr)
            );
            XX_TEST_EXPECT_FALSE(
                agentxx::agent::validateAgentTypeName("plugin.demo", true, nullptr)
            );
            agentxx::agent::AgentTypeSpec bad;
            bad.name = "bad_name";
            XX_TEST_EXPECT_FALSE(env->ctx->agentTypes->registerType(std::move(bad), &err));
            agentxx::agent::AgentTypeSpec dup;
            dup.name = std::string{agentxx::agent::kDefaultAgentType};
            XX_TEST_EXPECT_FALSE(env->ctx->agentTypes->registerType(std::move(dup), &err));
            // 只能按同名 owner 注销: 内置项不能被插件名注销
            XX_TEST_EXPECT_FALSE(
                env->ctx->agentTypes->unregisterType(agentxx::agent::kDefaultAgentType, "p")
            );
            // 插件登记项可按 owner 整批撒销, 不影响内置项
            agentxx::agent::AgentTypeSpec plug;
            plug.name   = "plugin.demo.worker";
            plug.owner  = "demo";
            XX_TEST_EXPECT_TRUE(env->ctx->agentTypes->registerType(std::move(plug), &err));
            XX_TEST_EXPECT_EQ(env->ctx->agentTypes->removeByOwner("demo"), size_t{1});
            XX_TEST_EXPECT_TRUE(env->ctx->agentTypes->find("plugin.demo.worker") == nullptr);
            XX_TEST_EXPECT_TRUE(env->ctx->agentTypes->find(agentxx::agent::kDefaultAgentType) != nullptr);
        }
    }

    // ==================== 参数校验错误 ====================
    // 参数检查失败一律抛异常 (由 ToolcallWrapNode 统一转成工具错误结果),
    // 不再返回编码后的错误 JSON

    {
        auto env = std::make_shared<SubagentToolEnv>();
        env->registerTask("agentxx.alpha", "A");

        // --- A. 空 subagent 名 ---
        {
            bool threw = false;
            try {
                (void)co_await env->tool->execute_async(utilxx_base::Json{
                    {"message", "m"}
                });
            } catch (const std::invalid_argument& e) {
                threw = true;
                XX_TEST_EXPECT_TRUE(
                    std::string_view{e.what()}.find("`subagent` is empty") != std::string::npos
                );
            }
            XX_TEST_EXPECT_TRUE(threw);
        }

        // --- B. 空 message 且无 messages (两者至少其一) ---
        {
            bool threw = false;
            try {
                (void)co_await env->tool->execute_async(utilxx_base::Json{
                    {"subagent", "agentxx.alpha"}
                });
            } catch (const std::invalid_argument& e) {
                threw = true;
                XX_TEST_EXPECT_TRUE(
                    std::string_view{e.what()}.find("`message` is empty") != std::string::npos
                );
            }
            XX_TEST_EXPECT_TRUE(threw);
            // message 非法时不得触发中断 (未产生 interruptArgs)
            XX_TEST_EXPECT_TRUE(env->interruptArgs().empty());
        }

        // --- C. 有 messages 无 message → 合法 (进入中断流程) ---
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"subagent",     "agentxx.alpha"       },
                {"messages",
                 utilxx_base::Json::array({utilxx_base::Json{
                     {"role", "user"},
                     {"content", "hi"},
                 }})                           },
                {"sessionId",    env->sessionId},
                {"tool_call_id", "call_msgs"   },
            };
            bool threwInterrupt = false;
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
                threwInterrupt = true;
            }
            XX_TEST_EXPECT_TRUE(threwInterrupt);
        }

        // --- D. 未知 subagent 名: 错误信息列出可用名 ---
        {
            env->resetInterruptState();
            env->registerTask("agentxx.beta", "B");
            bool threw = false;
            try {
                (void)co_await env->tool->execute_async(utilxx_base::Json{
                    {"subagent", "nope"},
                    {"message",  "m"   },
                });
            } catch (const std::invalid_argument& e) {
                threw = true;
                XX_TEST_EXPECT_TRUE(
                    std::string_view{e.what()}.find("not one of [agentxx.agent_task,agentxx.alpha,agentxx.beta]") != std::string::npos
                );
            }
            XX_TEST_EXPECT_TRUE(threw);
        }

        // --- E. 批量任务中第二个非法 → 整体拒绝, 不派发任何任务 ---
        {
            env->resetInterruptState();
            bool threw = false;
            try {
                (void)co_await env->tool->execute_async(utilxx_base::Json{
                    {"tasks",
                     utilxx_base::Json::array(
                         {utilxx_base::Json{{"subagent", "agentxx.alpha"}, {"message", "ok"}},
                          utilxx_base::Json{{"subagent", "agentxx.ghost"}, {"message", "bad"}}}
                     )},
                });
            } catch (const std::invalid_argument& e) {
                threw = true;
                XX_TEST_EXPECT_TRUE(
                    std::string_view{e.what()}.find("not one of") != std::string::npos
                );
            }
            XX_TEST_EXPECT_TRUE(threw);
            // 校验失败不产生中断参数
            XX_TEST_EXPECT_TRUE(env->interruptArgs().empty());
        }

        // --- E2. 续跑参数校验: 带 session_id 时必须有 message, 且不能带 messages ---
        {
            env->resetInterruptState();
            bool threw = false;
            try {
                (void)co_await env->tool->execute_async(utilxx_base::Json{
                    {"subagent",   "agentxx.alpha"},
                    {"session_id", "sub-1"},
                    {"messages",
                     utilxx_base::Json::array({utilxx_base::Json{
                         {"role", "user"},
                         {"content", "hi"},
                     }})                    },
                });
            } catch (const std::invalid_argument& e) {
                threw = true;
                XX_TEST_EXPECT_TRUE(
                    std::string_view{e.what()}.find("cannot be combined with `session_id`")
                    != std::string::npos
                );
            }
            XX_TEST_EXPECT_TRUE(threw);
            XX_TEST_EXPECT_TRUE(env->interruptArgs().empty());
        }
        {
            env->resetInterruptState();
            bool threw = false;
            try {
                (void)co_await env->tool->execute_async(utilxx_base::Json{
                    {"subagent",   "agentxx.alpha"},
                    {"session_id", "sub-1"},
                });
            } catch (const std::invalid_argument& e) {
                threw = true;
                XX_TEST_EXPECT_TRUE(
                    std::string_view{e.what()}.find("required when `session_id` is given")
                    != std::string::npos
                );
            }
            XX_TEST_EXPECT_TRUE(threw);
            XX_TEST_EXPECT_TRUE(env->interruptArgs().empty());
        }

        // --- F. AgentContext 失效 (weak_ptr 过期) → 抛错而非崩溃 ---
        {
            auto orphanTool = std::make_shared<agentxx::tools::SubAgentManagerTool>(
                "orphan",
                std::weak_ptr<agentxx::agent::AgentContext>{}
            );
            bool threw = false;
            try {
                (void)co_await orphanTool->execute_async(utilxx_base::Json{
                    {"subagent", "agentxx.alpha"},
                    {"message",  "m"    },
                });
            } catch (const std::runtime_error& e) {
                threw = true;
                XX_TEST_EXPECT_TRUE(
                    std::string_view{e.what()}.find("AgentContext not available")
                    != std::string::npos
                );
            }
            XX_TEST_EXPECT_TRUE(threw);
        }

        // --- G. middlewareHandleContext 缺失 → 同样抛错 ---
        {
            auto envNoMctx = std::make_shared<SubagentToolEnv>();
            envNoMctx->ctx->middlewareHandleContext.reset();
            envNoMctx->registerTask("agentxx.alpha", "A");
            bool threw = false;
            try {
                (void)co_await envNoMctx->tool->execute_async(utilxx_base::Json{
                    {"subagent", "agentxx.alpha"},
                    {"message",  "m"    },
                });
            } catch (const std::runtime_error& e) {
                threw = true;
                XX_TEST_EXPECT_TRUE(
                    std::string_view{e.what()}.find("AgentContext not available")
                    != std::string::npos
                );
            }
            XX_TEST_EXPECT_TRUE(threw);
        }
    }

    // ==================== 中断流程: 参数存储与 NodeInterrupt ====================

    {
        auto env = std::make_shared<SubagentToolEnv>();
        env->registerTask("agentxx.worker", "W");

        // 模型侧固定值: 调用会话的 system 提示词 + 继承调用会话的工具 + 开着压缩
        const auto callerPrompt = env->ctx->buildSystemPromptStable(env->sessionId);

        // --- A. 批量任务: 三项固定, message/sessionId/result_id 照旧转发 ---
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"tasks",
                 utilxx_base::Json::array(
                     {utilxx_base::Json{
                          {"subagent", "agentxx.worker"},
                          // 模型传了也忽略: 工具定义里已经没有这三个参数
                          {"system_prompt", "sp-1"},
                          {"message", "task one"},
                          {"session_id", "resume-1"},
                          {"sessionId", "ctx-thread-1"},
                          {"tools", utilxx_base::Json::array({"agentxx_share_store"})},
                          {"enable_summarization", false},
                          {"result_id", "rid-1"},
                      },
                      utilxx_base::Json{
                          {"subagent", "agentxx.worker"},
                          {"message", "task two"},
                      }}
                 )                             },
                {"sessionId",    env->sessionId},
                {"tool_call_id", "call_batch"  },
            };
            bool threwInterrupt = false;
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
                threwInterrupt = true;
            }
            XX_TEST_EXPECT_TRUE(threwInterrupt);

            const auto& stored = env->interruptArgs();
            XX_TEST_EXPECT_EQ(stored.size(), size_t{1});
            const auto& arg = stored[0];
            XX_TEST_EXPECT_EQ(arg.name, std::string{"subagent"});
            XX_TEST_EXPECT_EQ(arg.resultId, std::string{"call_batch"});
            const auto& tasks = arg.arg["tasks"];
            XX_TEST_EXPECT_TRUE(tasks.is_array());
            XX_TEST_EXPECT_EQ(tasks.size(), size_t{2});
            // 任务 1: 系统提示词 / 工具 / 压缩三项按固定值写入, 不看模型传的参数
            XX_TEST_EXPECT_EQ(tasks[0].value("subagent", std::string{}), std::string{"agentxx.worker"});
            XX_TEST_EXPECT_TRUE(!callerPrompt.empty());
            XX_TEST_EXPECT_EQ(tasks[0].value("system_prompt", std::string{}), callerPrompt);
            XX_TEST_EXPECT_EQ(tasks[0].value("message", std::string{}), std::string{"task one"});
            // `sessionId` 是执行层注入的调用会话 id: 模型调用不认它 (同上下文模式
            // 只给内部调用方), 不写入中断参数
            XX_TEST_EXPECT_FALSE(tasks[0].contains("sessionId"));
            // 模型经 `session_id` 续跑子代理会话: 原样转发
            XX_TEST_EXPECT_EQ(
                tasks[0].value("session_id", std::string{}),
                std::string{"resume-1"}
            );
            XX_TEST_EXPECT_TRUE(tasks[0]["tools"].is_array());
            XX_TEST_EXPECT_EQ(tasks[0]["tools"].size(), size_t{1});
            XX_TEST_EXPECT_EQ(tasks[0]["tools"][0].get<std::string>(), std::string{"*"});
            XX_TEST_EXPECT_TRUE(tasks[0]["enable_summarization"].is_boolean());
            XX_TEST_EXPECT_TRUE(tasks[0]["enable_summarization"].get<bool>());
            // 给了系统提示词 → 子代理原样保留 (按调用会话的提示词跑)
            XX_TEST_EXPECT_TRUE(tasks[0].value("keep_provided_system", false));
            XX_TEST_EXPECT_EQ(tasks[0].value("result_id", std::string{}), std::string{"rid-1"});
            // 任务 2: 只给必填字段, 固定值一样写入; 可选字段不写入
            XX_TEST_EXPECT_EQ(tasks[1].value("message", std::string{}), std::string{"task two"});
            XX_TEST_EXPECT_EQ(tasks[1].value("system_prompt", std::string{}), callerPrompt);
            XX_TEST_EXPECT_EQ(tasks[1]["tools"][0].get<std::string>(), std::string{"*"});
            XX_TEST_EXPECT_TRUE(tasks[1]["enable_summarization"].get<bool>());
            XX_TEST_EXPECT_FALSE(tasks[1].contains("sessionId"));
            XX_TEST_EXPECT_FALSE(tasks[1].contains("result_id"));
        }

        // --- B. 单任务模式 (顶层字段): 包装为 1 个 task, resultId 取 tool_call_id ---
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"subagent",      "agentxx.worker"      },
                {"system_prompt", "solo-sp"     },
                {"message",       "solo task"   },
                {"session_id",    "resume-solo" },
                {"sessionId",     env->sessionId},
                {"tool_call_id",  "call_solo"   },
            };
            bool threwInterrupt = false;
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
                threwInterrupt = true;
            }
            XX_TEST_EXPECT_TRUE(threwInterrupt);
            const auto& stored = env->interruptArgs();
            XX_TEST_EXPECT_EQ(stored.size(), size_t{1});
            XX_TEST_EXPECT_EQ(stored[0].name, std::string{"subagent"});
            XX_TEST_EXPECT_EQ(stored[0].resultId, std::string{"call_solo"});
            const auto& tasks = stored[0].arg["tasks"];
            XX_TEST_EXPECT_EQ(tasks.size(), size_t{1});
            XX_TEST_EXPECT_EQ(tasks[0].value("message", std::string{}), std::string{"solo task"});
            // 模型传的 system_prompt 被忽略, 用调用会话的系统提示词
            XX_TEST_EXPECT_EQ(tasks[0].value("system_prompt", std::string{}), callerPrompt);
            // 续跑参数原样转发; 注入的调用会话 id 不写入
            XX_TEST_EXPECT_EQ(tasks[0].value("session_id", std::string{}), std::string{"resume-solo"});
            XX_TEST_EXPECT_FALSE(tasks[0].contains("sessionId"));
        }

        // --- C. 三个内部开关 (keep_provided_system / inherit_request_tools /
        //        disable_tool_execution) 模型侧不认 ---
        // 它们只给代码调用方 (上下文压缩等) 用; 模型传了也按固定策略取值:
        // 系统提示词保留、不继承父会话的请求工具定义、正常执行工具
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"tasks",
                 utilxx_base::Json::array(
                     {utilxx_base::Json{
                          {"subagent", "agentxx.worker"},
                          {"message", "compress"},
                          {"sessionId", env->sessionId},
                          {"keep_provided_system", true},
                          {"inherit_request_tools", true},
                          {"disable_tool_execution", true},
                      },
                      utilxx_base::Json{
                          {"subagent", "agentxx.worker"},
                          {"message", "plain"},
                          {"sessionId", env->sessionId},
                      }}
                 )                             },
                {"sessionId",    env->sessionId},
                {"tool_call_id", "call_switch" },
            };
            bool threwInterrupt = false;
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
                threwInterrupt = true;
            }
            XX_TEST_EXPECT_TRUE(threwInterrupt);

            const auto& stored = env->interruptArgs();
            XX_TEST_EXPECT_EQ(stored.size(), size_t{1});
            const auto& tasks = stored[0].arg["tasks"];
            XX_TEST_EXPECT_EQ(tasks.size(), size_t{2});
            // 两个任务都只有固定的那一项 (保留系统提示词), 另两个开关不写
            for (size_t i = 0; i < tasks.size(); ++i) {
                XX_TEST_EXPECT_TRUE(tasks[i].value("keep_provided_system", false));
                XX_TEST_EXPECT_FALSE(tasks[i].contains("inherit_request_tools"));
                XX_TEST_EXPECT_FALSE(tasks[i].contains("disable_tool_execution"));
            }
            // 读取端 (AgentRunner 派发前) 解析出的开关与中断参数一致
            agentxx::middleware::InterruptHandleArg handleArg;
            handleArg.name = "subagent";
            handleArg.arg  = stored[0].arg;
            auto batch     = agentxx::tools::parseSubagentBatchFromInterrupt(
                handleArg,
                "parent-agent",
                env->sessionId,
                nullptr
            );
            XX_TEST_EXPECT_EQ(batch.tasks.size(), size_t{2});
            XX_TEST_EXPECT_TRUE(batch.tasks[0].keepProvidedSystemMessage);
            XX_TEST_EXPECT_FALSE(batch.tasks[0].inheritRequestTools);
            XX_TEST_EXPECT_FALSE(batch.tasks[0].toolExecutionDisabled);
        }

        // --- D. 代码调用入口 (executeInternalAsync): 三项与三个开关都按参数取值 ---
        // 上下文压缩经总线服务 service.subagent.execute 走这条路: tools=[] /
        // 压缩关 / 保留 system / 继承请求工具定义 / 不执行工具
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"subagent",               "agentxx.worker"                      },
                {"message",                "compress"                    },
                {"sessionId",              env->sessionId                },
                {"system_prompt",          "code-sp"                     },
                {"tools",                  utilxx_base::Json::array()    },
                {"enable_summarization",   false                         },
                {"keep_provided_system",   true                          },
                {"inherit_request_tools",  true                          },
                {"disable_tool_execution", true                          },
            };
            bool threwInterrupt = false;
            try {
                (void)co_await env->tool->executeInternalAsync(args);
            } catch (const neograph::graph::NodeInterrupt&) {
                threwInterrupt = true;
            }
            XX_TEST_EXPECT_TRUE(threwInterrupt);

            const auto& stored = env->interruptArgs();
            XX_TEST_EXPECT_EQ(stored.size(), size_t{1});
            const auto& tasks = stored[0].arg["tasks"];
            XX_TEST_EXPECT_EQ(tasks.size(), size_t{1});
            XX_TEST_EXPECT_EQ(tasks[0].value("system_prompt", std::string{}), std::string{"code-sp"});
            XX_TEST_EXPECT_TRUE(tasks[0]["tools"].is_array());
            XX_TEST_EXPECT_EQ(tasks[0]["tools"].size(), size_t{0});
            XX_TEST_EXPECT_TRUE(tasks[0]["enable_summarization"].is_boolean());
            XX_TEST_EXPECT_FALSE(tasks[0]["enable_summarization"].get<bool>());
            XX_TEST_EXPECT_TRUE(tasks[0].value("keep_provided_system", false));
            XX_TEST_EXPECT_TRUE(tasks[0].value("inherit_request_tools", false));
            XX_TEST_EXPECT_TRUE(tasks[0].value("disable_tool_execution", false));

            agentxx::middleware::InterruptHandleArg handleArg;
            handleArg.name = "subagent";
            handleArg.arg  = stored[0].arg;
            auto batch     = agentxx::tools::parseSubagentBatchFromInterrupt(
                handleArg,
                "parent-agent",
                env->sessionId,
                nullptr
            );
            XX_TEST_EXPECT_EQ(batch.tasks.size(), size_t{1});
            XX_TEST_EXPECT_EQ(batch.tasks[0].systemPrompt, std::string{"code-sp"});
            XX_TEST_EXPECT_TRUE(batch.tasks[0].tools.has_value());
            XX_TEST_EXPECT_EQ(batch.tasks[0].tools->size(), size_t{0});
            XX_TEST_EXPECT_TRUE(batch.tasks[0].enableSummarization.has_value());
            XX_TEST_EXPECT_FALSE(batch.tasks[0].enableSummarization.value_or(true));
            XX_TEST_EXPECT_TRUE(batch.tasks[0].keepProvidedSystemMessage);
            XX_TEST_EXPECT_TRUE(batch.tasks[0].inheritRequestTools);
            XX_TEST_EXPECT_TRUE(batch.tasks[0].toolExecutionDisabled);
        }
    }

    // ==================== resume 结果提取 ====================

    {
        auto env = std::make_shared<SubagentToolEnv>();
        env->registerTask("agentxx.worker", "W");

        // --- A. 单任务 + 自定义 resultId → 返回纯文本 ---
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"subagent",     "agentxx.worker"      },
                {"message",      "m"           },
                {"result_id",    "rid-A"       },
                {"sessionId",    env->sessionId},
                {"tool_call_id", "call_A"      },
            };
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
            }
            // 写入侧按 key 规则写回结果
            env->ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
                env->sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult,
                utilxx_base::Json{
                    {"call_A_rid-A", "single result text"}
            }
            );
            auto r = (co_await env->tool->execute_async(args)).text;
            XX_TEST_EXPECT_EQ(r, std::string{"single result text"});
        }

        // --- B. 多任务 → 按 makeSubagentResumeKey 规则提取并返回 json 数组 (按任务顺序) ---
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"tasks",
                 utilxx_base::Json::array(
                     {utilxx_base::Json{
                          {"subagent", "agentxx.worker"},
                          {"message", "t1"},
                          {"result_id", "r1"}
                      },
                      utilxx_base::Json{
                          {"subagent", "agentxx.worker"},
                          {"message", "t2"},
                          {"result_id", "r2"}
                      }}
                 )                             },
                {"sessionId",    env->sessionId},
                {"tool_call_id", "call_B"      },
            };
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
            }
            env->ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
                env->sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult,
                // 故意乱序写入, 验证读取按任务顺序聚合
                utilxx_base::Json{
                    {"call_B_r2", "second result"},
                    {"call_B_r1", "first result" },
            }
            );
            auto r      = (co_await env->tool->execute_async(args)).text;
            auto parsed = utilxx_base::Json::parse(r);
            XX_TEST_EXPECT_TRUE(parsed.is_array());
            XX_TEST_EXPECT_EQ(parsed.size(), size_t{2});
            XX_TEST_EXPECT_EQ(parsed[0].get<std::string>(), std::string{"first result"});
            XX_TEST_EXPECT_EQ(parsed[1].get<std::string>(), std::string{"second result"});
        }

        // --- C. resultId 全空 (summarization 直接调用路径): 按任务序号生成默认编号 ---
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"subagent",  "agentxx.worker"      },
                {"messages",
                 utilxx_base::Json::array({utilxx_base::Json{
                     {"role", "user"},
                     {"content", "compress me"},
                 }})                        },
                {"sessionId", env->sessionId},
                // 注意: 无 tool_call_id (压缩中间件直接调用)
            };
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
            }
            env->ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
                env->sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult,
                utilxx_base::Json{
                    {"1", "summary text"}
            }
            );
            auto r = (co_await env->tool->execute_async(args)).text;
            XX_TEST_EXPECT_EQ(r, std::string{"summary text"});
        }

        // --- D. 非 string 结果值 (如 {"error":...}): dump 后作为文本返回 ---
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"subagent",     "agentxx.worker"      },
                {"message",      "m"           },
                {"sessionId",    env->sessionId},
                {"tool_call_id", "call_D"      },
            };
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
            }
            env->ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
                env->sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult,
                utilxx_base::Json{
                    {"call_D_1", utilxx_base::Json{{"error", "subagent failed"}}},
            }
            );
            auto r = (co_await env->tool->execute_async(args)).text;
            XX_TEST_EXPECT_EQ(r, std::string{R"({"error":"subagent failed"})"});
        }

        // --- E. 部分 key 缺失: 缺失任务跳过, 剩余单结果降级为纯文本 ---
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"tasks",
                 utilxx_base::Json::array(
                     {utilxx_base::Json{
                          {"subagent", "agentxx.worker"},
                          {"message", "t1"},
                          {"result_id", "r1"}
                      },
                      utilxx_base::Json{
                          {"subagent", "agentxx.worker"},
                          {"message", "t2"},
                          {"result_id", "r2"}
                      }}
                 )                             },
                {"sessionId",    env->sessionId},
                {"tool_call_id", "call_E"      },
            };
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
            }
            // 仅写入 r2 的结果 (r1 缺失, 如主程序超时未应答)
            env->ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
                env->sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult,
                utilxx_base::Json{
                    {"call_E_r2", "only second"}
            }
            );
            auto r = (co_await env->tool->execute_async(args)).text;
            // outputs 只剩 1 个 → 返回纯文本
            XX_TEST_EXPECT_EQ(r, std::string{"only second"});
        }

        // --- F. resultId 为空且按序号未命中: 回退取 map 第一个字符串值 ---
        {
            env->resetInterruptState();
            utilxx_base::Json args{
                {"subagent",  "agentxx.worker"      },
                {"message",   "m"           },
                {"sessionId", env->sessionId},
                // 无 tool_call_id
            };
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
            }
            env->ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
                env->sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult,
                // 序号 key "1" 缺失 (如旧版写入方以其他规则命名), 回退逻辑生效
                utilxx_base::Json{
                    {"legacy_key", "fallback string"}
            }
            );
            auto r = (co_await env->tool->execute_async(args)).text;
            XX_TEST_EXPECT_EQ(r, std::string{"fallback string"});
        }
    }

    // ==================== parseSubagentBatchFromInterrupt 解析 ====================

    {
        // --- A. 统一批量语义: 全字段解析 ---
        {
            // 结构化原样转发消息 (逐层构造, 避免深层内联嵌套初始化)
            utilxx_base::Json passthroughMsg;
            passthroughMsg["role"]    = "system";
            passthroughMsg["content"] = "sys";
            auto passthroughMsgs      = utilxx_base::Json::array({passthroughMsg});

            utilxx_base::Json taskItem{
                {"subagent",             "agentxx.researcher"                                     },
                {"system_prompt",        "be brief"                                       },
                {"message",              "find foo"                                       },
                {"messages",             std::move(passthroughMsgs)                       },
                {"sessionId",            "same-ctx-thread"                                },
                {"session_id",           "resume-ctx-1"                                   },
                {"tools",                utilxx_base::Json::array({"agentxx_share_store"})},
                {"enable_summarization", false                                            },
                {"result_id",            "parse-r1"                                       },
            };

            agentxx::middleware::InterruptHandleArg handleArg;
            handleArg.name     = "subagent";
            handleArg.resultId = "call_parse";
            handleArg.arg      = utilxx_base::Json{
                     {"tasks", utilxx_base::Json::array({std::move(taskItem)})},
            };
            auto batch = agentxx::tools::parseSubagentBatchFromInterrupt(
                handleArg,
                "parent-agent",
                "parent-thread",
                nullptr
            );
            XX_TEST_EXPECT_EQ(batch.parentAgentName, std::string{"parent-agent"});
            XX_TEST_EXPECT_EQ(batch.parentSessionId, std::string{"parent-thread"});
            XX_TEST_EXPECT_EQ(batch.tasks.size(), size_t{1});
            const auto& t = batch.tasks[0];
            XX_TEST_EXPECT_EQ(t.name, std::string{"agentxx.researcher"});
            XX_TEST_EXPECT_EQ(t.systemPrompt, std::string{"be brief"});
            XX_TEST_EXPECT_EQ(t.message, std::string{"find foo"});
            XX_TEST_EXPECT_TRUE(t.messages.has_value());
            if (t.messages.has_value()) {
                XX_TEST_EXPECT_TRUE(t.messages->is_array());
                XX_TEST_EXPECT_EQ(t.messages->size(), size_t{1});
            }
            XX_TEST_EXPECT_EQ(t.sessionId, std::string{"same-ctx-thread"});
            XX_TEST_EXPECT_EQ(t.resumeSessionId, std::string{"resume-ctx-1"});
            XX_TEST_EXPECT_TRUE(t.tools.has_value());
            if (t.tools.has_value()) {
                XX_TEST_EXPECT_EQ(t.tools->size(), size_t{1});
                XX_TEST_EXPECT_EQ(
                    (*t.tools)[0].get<std::string>(),
                    std::string{"agentxx_share_store"}
                );
            }
            XX_TEST_EXPECT_TRUE(t.enableSummarization.has_value());
            XX_TEST_EXPECT_FALSE(t.enableSummarization.value_or(true));
            XX_TEST_EXPECT_EQ(t.resultId, std::string{"parse-r1"});
        }

        // --- B. 多任务批量解析 ---
        {
            agentxx::middleware::InterruptHandleArg handleArg;
            handleArg.name     = "subagent";
            handleArg.resultId = "call_multi";
            handleArg.arg      = utilxx_base::Json{
                     {"tasks",
                      utilxx_base::Json::array(
                     {utilxx_base::Json{{"subagent", "a"}, {"message", "m1"}, {"result_id", "x1"}},
                           utilxx_base::Json{{"subagent", "b"}, {"message", "m2"}, {"result_id", "x2"}},
                           utilxx_base::Json{{"subagent", "c"}, {"message", "m3"}, {"result_id", "x3"}}}
                 )}
            };
            auto batch
                = agentxx::tools::parseSubagentBatchFromInterrupt(handleArg, "p", "t", nullptr);
            XX_TEST_EXPECT_EQ(batch.tasks.size(), size_t{3});
            XX_TEST_EXPECT_EQ(batch.tasks[0].name, std::string{"a"});
            XX_TEST_EXPECT_EQ(batch.tasks[2].resultId, std::string{"x3"});
            // 可选字段缺省: 不设置 (nullopt)
            XX_TEST_EXPECT_FALSE(batch.tasks[0].messages.has_value());
            XX_TEST_EXPECT_FALSE(batch.tasks[0].tools.has_value());
            XX_TEST_EXPECT_FALSE(batch.tasks[0].enableSummarization.has_value());
            XX_TEST_EXPECT_EQ(batch.tasks[0].sessionId, std::string{""});
            XX_TEST_EXPECT_EQ(batch.tasks[0].resumeSessionId, std::string{""});
        }

        // --- C. 旧单发格式兼容: 直接含 subagent 字段 → 包装为 1 个 task,
        //         resultId 回退到 interrupt.resultId ---
        {
            agentxx::middleware::InterruptHandleArg handleArg;
            handleArg.name     = "subagent";
            handleArg.resultId = "call_legacy";
            handleArg.arg      = utilxx_base::Json{
                     {"subagent",             "old-style"},
                     {"system_prompt",        "old-sp"   },
                     {"message",              "old-msg"  },
                     {"session_id",           "old-sub"  },
                     {"enable_summarization", true       },
            };
            auto batch
                = agentxx::tools::parseSubagentBatchFromInterrupt(handleArg, "p", "t", nullptr);
            XX_TEST_EXPECT_EQ(batch.tasks.size(), size_t{1});
            const auto& t = batch.tasks[0];
            XX_TEST_EXPECT_EQ(t.name, std::string{"old-style"});
            XX_TEST_EXPECT_EQ(t.systemPrompt, std::string{"old-sp"});
            XX_TEST_EXPECT_EQ(t.message, std::string{"old-msg"});
            XX_TEST_EXPECT_EQ(t.resumeSessionId, std::string{"old-sub"});
            XX_TEST_EXPECT_TRUE(t.enableSummarization.has_value());
            XX_TEST_EXPECT_TRUE(t.enableSummarization.value_or(false));
            // 旧格式无任务级 result_id → 使用中断级 resultId
            XX_TEST_EXPECT_EQ(t.resultId, std::string{"call_legacy"});
        }

        // --- D. 空参数 (既非批量也非单发): 包装为 1 个全空 task, 不崩溃 ---
        {
            agentxx::middleware::InterruptHandleArg handleArg;
            handleArg.name     = "subagent";
            handleArg.resultId = "";
            handleArg.arg      = utilxx_base::Json::object();
            auto batch
                = agentxx::tools::parseSubagentBatchFromInterrupt(handleArg, "p", "t", nullptr);
            XX_TEST_EXPECT_EQ(batch.tasks.size(), size_t{1});
            XX_TEST_EXPECT_EQ(batch.tasks[0].name, std::string{""});
            XX_TEST_EXPECT_EQ(batch.tasks[0].message, std::string{""});
            XX_TEST_EXPECT_EQ(batch.tasks[0].resultId, std::string{""});
        }
    }

    // ===== 写入-读取两侧的 key 规则往返一致 (build ↔ extract) =====

    {
        // 写入侧 (agent_runner 中断循环) 与读取侧 (execute_async) 共用
        // makeSubagentResumeKey; 此处模拟完整 resume 往返验证规则一致

        // --- A. 正常任务: content 以 json string 写入 → 读取还原纯文本 ---
        {
            agentxx::events::RespSubagentBatch resp;
            resp.results.push_back(agentxx::events::RespSubagentBatchItem{
                .resultId = "res-1",
                .content  = "payload-one",
            });
            resp.results.push_back(agentxx::events::RespSubagentBatchItem{
                .resultId = "", // 无 result_id → 按序号回退 (第 2 个任务)
                .content  = "payload-two",
            });
            utilxx_base::Json resumeValues;
            agentxx::tools::buildSubagentResumeValues(resumeValues, resp, "tc_closed_loop");
            XX_TEST_EXPECT_TRUE(resumeValues.contains("tc_closed_loop_res-1"));
            XX_TEST_EXPECT_TRUE(resumeValues.contains("tc_closed_loop_2"));

            // 读取侧: 相同 toolCallId + 任务 resultId 组合
            auto env = std::make_shared<SubagentToolEnv>();
            env->registerTask("agentxx.w", "w");
            env->resetInterruptState();
            utilxx_base::Json args{
                {"tasks",
                 utilxx_base::Json::array(
                     {utilxx_base::Json{
                          {"subagent", "agentxx.w"},
                          {"message", "m1"},
                          {"result_id", "res-1"}
                      },
                      utilxx_base::Json{{"subagent", "agentxx.w"}, {"message", "m2"}}}
                 )                               },
                {"sessionId",    env->sessionId  },
                {"tool_call_id", "tc_closed_loop"},
            };
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
            }
            env->ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
                env->sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult,
                resumeValues
            );
            auto r      = (co_await env->tool->execute_async(args)).text;
            auto parsed = utilxx_base::Json::parse(r);
            XX_TEST_EXPECT_TRUE(parsed.is_array());
            XX_TEST_EXPECT_EQ(parsed.size(), size_t{2});
            XX_TEST_EXPECT_EQ(parsed[0].get<std::string>(), std::string{"payload-one"});
            XX_TEST_EXPECT_EQ(parsed[1].get<std::string>(), std::string{"payload-two"});
        }

        // --- B. 失败任务: hasError → 写入 {"error": errorMessage}, 读取端原样转发 ---
        {
            agentxx::events::RespSubagentBatch resp;
            resp.results.push_back(agentxx::events::RespSubagentBatchItem{
                .resultId     = "err-task",
                .content      = "",
                .hasError     = true,
                .errorMessage = "depth budget exhausted",
            });
            utilxx_base::Json resumeValues;
            agentxx::tools::buildSubagentResumeValues(resumeValues, resp, "tc_err");
            XX_TEST_EXPECT_TRUE(resumeValues["tc_err_err-task"].is_object());
            XX_TEST_EXPECT_EQ(
                resumeValues["tc_err_err-task"].value("error", std::string{}),
                std::string{"depth budget exhausted"}
            );

            // 读取端把 error 对象 dump 为文本 (交由父 LLM 自行处理错误信息)
            auto env = std::make_shared<SubagentToolEnv>();
            env->registerTask("agentxx.w", "w");
            env->resetInterruptState();
            utilxx_base::Json args{
                {"subagent",     "agentxx.w"           },
                {"message",      "m"           },
                {"result_id",    "err-task"    },
                {"sessionId",    env->sessionId},
                {"tool_call_id", "tc_err"      },
            };
            try {
                (void)co_await env->tool->execute_async(args);
            } catch (const neograph::graph::NodeInterrupt&) {
            }
            env->ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
                env->sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult,
                resumeValues
            );
            auto r = (co_await env->tool->execute_async(args)).text;
            XX_TEST_EXPECT_EQ(r, std::string{R"({"error":"depth budget exhausted"})"});
        }

        // --- C. toolCallId 为空 (无前缀): key 直接为 resultId / 序号 ---
        {
            XX_TEST_EXPECT_EQ(
                agentxx::tools::makeSubagentResumeKey("", "explicit-id", 3),
                std::string{"explicit-id"}
            );
            XX_TEST_EXPECT_EQ(agentxx::tools::makeSubagentResumeKey("", "", 7), std::string{"7"});
            XX_TEST_EXPECT_EQ(
                agentxx::tools::makeSubagentResumeKey("tc", "", 4),
                std::string{"tc_4"}
            );
            XX_TEST_EXPECT_EQ(
                agentxx::tools::makeSubagentResumeKey("tc", "rid", 9),
                std::string{"tc_rid"}
            );
        }

        // --- D. 回归: 包含 "中断"/"取消"/"cancel" 的普通错误不应被误判为取消 ---
        {
            agentxx::events::RespSubagentBatch resp;
            resp.results.push_back(agentxx::events::RespSubagentBatchItem{
                .resultId     = "network-interrupt-task",
                .content      = "",
                .hasError     = true,
                .Canceled    = false,
                .errorMessage = "网络中断: connection reset by peer",
            });
            resp.results.push_back(agentxx::events::RespSubagentBatchItem{
                .resultId     = "cancel-order-task",
                .content      = "",
                .hasError     = true,
                .Canceled    = false,
                .errorMessage = "Failed to cancel remote order: order already finalized",
            });
            resp.results.push_back(agentxx::events::RespSubagentBatchItem{
                .resultId     = "real-Canceled-task",
                .content      = "",
                .hasError     = true,
                .Canceled    = true,
                .errorMessage = "Sub-agent Canceled",
            });

            // 结构化 Canceled 标志断言: 只有真正的取消任务 Canceled==true
            XX_TEST_EXPECT_FALSE(resp.results[0].Canceled);
            XX_TEST_EXPECT_FALSE(resp.results[1].Canceled);
            XX_TEST_EXPECT_TRUE(resp.results[2].Canceled);

            // 前两个普通错误应当能正常写入 resumeValues
            utilxx_base::Json resumeValues;
            agentxx::tools::buildSubagentResumeValues(resumeValues, resp, "tc_p03");
            XX_TEST_EXPECT_EQ(
                resumeValues["tc_p03_network-interrupt-task"].value("error", std::string{}),
                std::string{"网络中断: connection reset by peer"}
            );
            XX_TEST_EXPECT_EQ(
                resumeValues["tc_p03_cancel-order-task"].value("error", std::string{}),
                std::string{"Failed to cancel remote order: order already finalized"}
            );
        }

        // --- E. 子代理会话 id: 正常结果末尾附会话标识行, 错误对象带 sessionId ---
        {
            agentxx::events::RespSubagentBatch resp;
            resp.results.push_back(agentxx::events::RespSubagentBatchItem{
                .resultId  = "",
                .content   = "did the job",
                .sessionId = "subagent_w_1_1",
            });
            resp.results.push_back(agentxx::events::RespSubagentBatchItem{
                .resultId     = "boom",
                .hasError     = true,
                .errorMessage = "model failed",
                .sessionId    = "subagent_w_1_2",
            });
            utilxx_base::Json resumeValues;
            agentxx::tools::buildSubagentResumeValues(resumeValues, resp, "tc_sess");
            // 正常结果: 末尾一行给出会话 id (调用方据此续跑)
            XX_TEST_EXPECT_EQ(
                resumeValues["tc_sess_1"].get<std::string>(),
                std::string{"did the job\n\n[agent session: subagent_w_1_1]"}
            );
            // 失败结果: 错误对象多一个 sessionId 字段
            const auto& err = resumeValues["tc_sess_boom"];
            XX_TEST_EXPECT_TRUE(err.is_object());
            XX_TEST_EXPECT_EQ(err.value("error", std::string{}), std::string{"model failed"});
            XX_TEST_EXPECT_EQ(err.value("sessionId", std::string{}), std::string{"subagent_w_1_2"});
        }
    }

    co_return TestResult{g_sat_passed, g_sat_failed};
}

} // namespace test
} // namespace agentxx
