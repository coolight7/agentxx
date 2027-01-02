#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/attachment_prepare.h"
#include "agentxx/util/neograph_json_bridge.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/agent_runner.h"
#include "agentxx/agent/assembly_snapshot.h"
#include "agentxx/agent/checkpoint_store.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/session_input_sink.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/agent/session_store_hooks.h"
#include "agentxx/agent/stream/event_bridge.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/event/hub.h"
#include "agentxx/feature/registry.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/middlewares/prompt_source_refresh.h"
#include "agentxx/middlewares/subagent_manager.h"
#include "agentxx/middlewares/summarization.h"
#include "agentxx/nodes/graph_conditions.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/protocol/provider_common.h"
#include "agentxx/store/value_store.h"
#include "agentxx/tools/async_emit.h"
#include "agentxx/tools/async_tools.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/invisible_text.h"
#include "agentxx/util/observability.h"
#include "agentxx/agent/share_store_offload.h"
#include "agentxx/util/task_scope.h"
#include "agentxx/util/tool_args_fix.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "neograph/graph/compiler.h"
#include "neograph/graph/validator.h"
#include "neograph/llm/openai_provider.h"
#include "utilxx/async_offload.h"
#include "utilxx/diff_util.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace agentxx {
namespace agent {

namespace fs = std::filesystem;

BaseAgent::BaseAgent(
    std::shared_ptr<agentxx::agent::AgentConfig> in_config,
    std::shared_ptr<asio::io_context>            in_ioCtx,
    std::shared_ptr<agentxx::events::EventBus>   in_bus
) {
    ioCtx = in_ioCtx ? std::move(in_ioCtx) : std::make_shared<asio::io_context>();
    agentContext              = std::make_shared<AgentContext>();
    agentContext->agentConfig = in_config;
    if (in_bus) {
        agentContext->bus = std::move(in_bus);
    }
    assert(nullptr != in_config);
    assert(in_config->model.isValid());

    // 事件总线在构造时就建好: 插件 `start` (插件加载阶段, 早于本 agent 的 init())
    // 会以进程级引用订阅事件 (如 `agentxx.agent.round.start`), 那时上下文里没有
    // 总线, 主程序只能拒绝订阅并记警告 (subscribe rejected: no event source)。
    // 总线只依赖 ioCtx, 这里建好不影响 init 的其余步骤 (见 [initEventBus])
    initEventBus();

    // 会话 SQLite 持久化 (开启时): 消息上下文/展示历史/share store
    // 写入数据库到 {root}/{sessionId}/, 供重启恢复; root 可经配置重定向
    // - 要求 dataDir 非空 (root 由 {dataDir}/sqlite/sessions/ 派生)
    //   或显式指定了 sessionStoreDirectory; 否则不创建持久化实例,
    //   会话仅存内存 (SessionStore/MiddlewareContext 均已判空, 安全)
    // - dataDir 未配置的警告在 init() 中输出 (构造函数可能早于日志
    //   sink 注册, 警告会丢失)
    if (in_config->enableSessionStore) {
        if (!in_config->dataDir.empty() || !in_config->sessionStoreDirectory.empty()) {
            std::string root = in_config->sessionStoreDirectory;
            if (root.empty()) {
                root = agentxx::agent::AgentConfigStatic::getSessionsDir(in_config->dataDir);
            }
            agentContext->sessions->sessionStore = std::make_shared<SessionStore>(std::move(root));
            // 展示历史常驻窗口: 只在有会话库时生效 (内存模式下去掉就真的丢了)
            agentContext->sessions->viewWindowMessages = in_config->sessionViewWindowMessages;
        } else {
            XX_LOGD("Session store disabled: dataDir not set and sessionStoreDirectory empty "
                    "(in-memory only)");
        }
    }
}

namespace {

/// 事件中心: 只在"有人等"时发布内建事件
///
/// `agentxx.protect.event.turn.*` / `.tool.end.*` 每轮、每次工具调用都会产生;
/// 没人等它们时建记录只会白占内存, 因此先问 hub 要不要 (已有记录或有挂起的等待才算要)。
/// - `owner`: 记录来源 (`agentxx.turn` / `tool` / `subagent` / `timer`), 进诊断与 `opt=list`
void publishHubValueIfWanted(
    const std::shared_ptr<AgentContext>& ctx,
    std::string_view                     event,
    std::string_view                     owner,
    utilxx_base::Json                    value
) {
    if (!ctx || !ctx->eventHub || event.empty()) {
        return;
    }
    if (!ctx->eventHub->wants(event)) {
        return;
    }
    std::string err;
    if (!ctx->eventHub->publishValue(event, std::move(value), owner, &err)) {
        XX_LOGW("[event_hub] publish `{}` failed: {}", event, err);
    }
}

/// 轮末补入下一轮: 把残留的 next-step 待注入输入提升为下一轮输入
///
/// next-step 只在 modelcall 开头被取用: 输入若落在"最后一次 modelcall 之后、轮次
/// 结束之前", 它会一直躺在待注入队列里, 直到下一次有人开一轮 —— 而事件触发的场景
/// 里可能永远不会有人开轮 (客户端用 delivery=next-step 发来的输入同理)。
///
/// - 只在有驱动端 (`Session::inputSink`) 时提升: 无驱动端时没人接, 留在原处
/// - 提升后不再写回待注入队列 (避免自己又留在原地)
/// - 来源里有后台任务结果 (`agentxx.protect.event.async.*`) 时连带解除暂停: 这类结果必须
///   进上下文, 而会话可能因为上一轮失败/取消停在暂停态 (那样的队列不会自己继续)
void rolloverLeftoverNextStepInputs(
    const std::shared_ptr<agentxx::agent::Session>& session,
    std::string_view                                sessionId
) {
    if (!session || !session->isIoThread()) {
        return;
    }
    auto sink = session->inputSink.lock();
    if (!sink) {
        return;
    }
    auto inputs = session->takePendingInputs(agentxx::agent::InputDelivery::NextStep);
    if (inputs.empty()) {
        return;
    }
    std::string text;
    bool        hasAsyncResult = false;
    for (const auto& input : inputs) {
        if (!text.empty()) {
            text += "\n\n";
        }
        text += input.text;
        if (agentxx::agent::eventNameOfInputSource(input.source)
                .starts_with(agentxx::events::naming::kProtectAsyncPrefix)) {
            hasAsyncResult = true;
        }
    }
    if (!sink->submitTurnInput(
            text,
            std::string{agentxx::agent::kInputSourceEventPrefix} + "pending-rollover",
            hasAsyncResult
        )) {
        // 提交失败: 原样放回, 内容不丢
        for (auto& input : inputs) {
            session->enqueuePendingInput(std::move(input));
        }
        XX_LOGW(
            "[event_hub] rollover of {} leftover next-step input(s) rejected (session={})",
            inputs.size(),
            sessionId
        );
        return;
    }
    XX_LOGI(
        "[event_hub] rolled {} leftover next-step input(s) into the next turn (session={})",
        inputs.size(),
        sessionId
    );
}

} // namespace

/// 递归检查工具参数 JSON Schema 的合法性 (含 tool prompt 填充后的定义)
/// - 背景: 严格网关 (SCNet / opencode Console Go / Gemini 等) 会校验 tools schema,
///   非法结构 (如 enum 嵌套数组 [[...]]、array 缺 items、联合类型 + items)
///   直接在请求期返回 HTTP 400, 且错误信息含糊 (invalid_prompt / INVALID_ARGUMENT
///   / Provider returned error), 难排查; 故在启动加载工具时即校验, 尽早暴露问题
/// - 检查点:
///   * enum 必须是数组, 且元素必须是标量 (string/number/boolean/null),
///     不能是数组/对象 —— 嵌套容器属于非法 enum schema;
///     (曾出现 utilxx_base::Json{vector} 列表初始化误选 initializer_list
///     构造函数产生 [["x"]] 嵌套数组的案例, 见
///     [subagent.cpp](/agent/lib/src/tools/subagent.cpp))
///   * array 类型必须带 items 字段 (Gemini 缺 items 报 "missing field")
///   * 带 items 时 type 必须为单一字符串 "array":
///     - 联合类型数组 ["string","array"] 不被 Gemini protobuf Schema 支持,
///       且带 items 而 type!=ARRAY 报 "field predicate failed: $type==Type.ARRAY"
///     - 缺 type 或 type 非字符串也视为非法 (JSON Schema 要求 type 为字符串)
///   * 递归进入 properties.* 与 items 检查子 schema
/// - 非对象/非数组节点直接跳过 (宽松), 不阻断工具注册
static void checkToolSchemaValidity(
    const neograph::json& schema,
    std::string_view      toolName,
    std::string_view      path
) {
    if (!schema.is_object()) {
        return;
    }
    if (schema.contains("enum")) {
        const auto& e = schema["enum"];
        if (!e.is_array()) {
            XX_LOGE(
                "Tool `{}` schema `{}`: enum must be an array, got {} (strict gateways "
                "reject with HTTP 400)",
                toolName,
                path,
                e.dump()
            );
            return;
        }
        for (const auto& v : e) {
            if (v.is_array() || v.is_object()) {
                XX_LOGE(
                    "Tool `{}` schema `{}`: enum element must be a scalar "
                    "(string/number/boolean), got nested {}; strict gateways reject with "
                    "HTTP 400",
                    toolName,
                    path,
                    v.dump()
                );
            }
        }
    }
    if (schema.contains("items")) {
        // 带 items 时必须声明单一 "array" 类型 (Gemini 谓词校验 $type==Type.ARRAY)
        const bool typeIsArray = schema.contains("type") && schema["type"].is_string()
                                 && schema["type"].get<std::string>() == "array";
        if (!typeIsArray) {
            XX_LOGE(
                "Tool `{}` schema `{}`: items present but type is not single \"array\" "
                "(got {}); Gemini rejects with HTTP 400 INVALID_ARGUMENT "
                "(\"field predicate failed: $type==Type.ARRAY\")",
                toolName,
                path,
                schema.contains("type") ? schema["type"].dump() : "<missing>"
            );
        }
    } else if (schema.contains("type") && schema["type"].is_string() && schema["type"].get<std::string>() == "array") {
        // array 类型必须带 items (Gemini 缺 items 报 "missing field")
        XX_LOGE(
            "Tool `{}` schema `{}`: type \"array\" must have an \"items\" field; "
            "Gemini rejects with HTTP 400 INVALID_ARGUMENT (\"missing field\")",
            toolName,
            path
        );
    }
    if (schema.contains("properties") && schema["properties"].is_object()) {
        for (const auto& [k, v] : schema["properties"].items()) {
            checkToolSchemaValidity(v, toolName, fmt::format("{}.properties.{}", path, k));
        }
    }
    if (schema.contains("items")) {
        checkToolSchemaValidity(schema["items"], toolName, fmt::format("{}.items", path));
    }
}

/// 启动加载步骤
///
/// 把启动阶段变成可检查的清单, 而不是一串顺序调用:
/// - [name] 步骤名: 日志、失败提示与依赖引用都用它
/// - [after] 前置步骤名 (空 = 无依赖): 清单顺序写错时立即报错
/// - [run] 执行体 (协程; 同步步骤直接 `co_return`)
/// - [rollback] 失败回滚 (可空): 后续步骤失败时按逆序调用, 释放本步骤已建资源
struct InitStep {
    std::string                            name;
    std::string                            after;
    std::function<asio::awaitable<void>()> run;
    std::function<void()>                  rollback;
};

/// 逆序回滚已完成的加载步骤
/// - 回滚自身出错只记日志, 不掩盖最初的失败原因
void rollbackInitSteps(const std::vector<InitStep>& steps, const std::vector<size_t>& done) {
    for (auto it = done.rbegin(); it != done.rend(); ++it) {
        const auto& step = steps[*it];
        if (!step.rollback) {
            continue;
        }
        agentxx::util::catchError<bool>(
            [&]() -> bool {
                step.rollback();
                return true;
            },
            [&](std::string errmsg) -> bool {
                XX_LOGW("init rollback `{}` failed: {}", step.name, errmsg);
                return false;
            }
        );
    }
}

/// 按清单顺序执行加载步骤
/// - 依赖检查: [InitStep::after] 指向的步骤必须已经成功执行
/// - 记录每步耗时 (Debug 日志), 便于定位启动慢的环节
/// - 任一步失败: 逆序回滚已完成步骤, 抛出带步骤名的错误;
///   取消/中断 (控制流) 先回滚再原样重抛, 不改变取消语义
asio::awaitable<void> runInitSteps(const std::vector<InitStep>& steps) {
    std::vector<size_t> done;
    done.reserve(steps.size());
    for (size_t i = 0; i < steps.size(); ++i) {
        const auto& step = steps[i];
        if (!step.after.empty()) {
            const bool satisfied = std::any_of(done.begin(), done.end(), [&](size_t idx) {
                return steps[idx].name == step.after;
            });
            if (!satisfied) {
                throw std::runtime_error{fmt::format(
                    "init plan: step `{}` requires `{}`, which did not complete before it",
                    step.name,
                    step.after
                )};
            }
        }
        const auto  begin = std::chrono::steady_clock::now();
        std::string failure;
        // 回滚 + 记录: 返回 nullopt 表示控制流异常 (取消/中断) 需要原样重抛
        auto onFailed = [&](std::string errmsg, bool controlFlow) -> std::optional<bool> {
            failure = errmsg;
            XX_LOGE("init step `{}` failed: {}", step.name, errmsg);
            rollbackInitSteps(steps, done);
            if (controlFlow) {
                return std::nullopt;
            }
            return std::optional<bool>{false};
        };
        const bool ok = co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                co_await step.run();
                co_return true;
            },
            [&](std::string errmsg) -> asio::awaitable<bool> {
                (void)onFailed(std::move(errmsg), false);
                co_return false;
            },
            [&](std::string& errmsg) -> std::optional<bool> {
                return onFailed(std::move(errmsg), true);
            }
        );
        if (!ok) {
            throw std::runtime_error{fmt::format("init step `{}` failed: {}", step.name, failure)};
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - begin
        )
                            .count();
        XX_LOGD("init step `{}` done in {} ms", step.name, ms);
        done.push_back(i);
    }
    co_return;
}

asio::awaitable<void> BaseAgent::init() {
    // - 依赖关系显式写出 (requires), 清单顺序写错立即报错, 不隐式重排
    // - 任一步骤失败: 逆序回滚已完成步骤, 抛出的错误带步骤名, 便于定位
    // - 全部完成后统一做启动断言 (见 [verifyStartupAssembly])
    std::vector<InitStep>                                    steps;
    std::vector<std::unique_ptr<agentxx::tools::XXToolBase>> tools;
    const auto&                                              config = agentContext->agentConfig;

    steps.push_back(InitStep{
        .name = "config_precheck",
        .run  = [&]() -> asio::awaitable<void> {
            // dataDir 未配置 (为空) 时: 设置/会话/codegraph 等数据均不写入磁盘, 仅存内存
            // - 警告提示用户: 重启后设置与历史会话无法恢复
            // - 会话持久化/CodeGraph 索引在无 dataDir 时自动禁用 (见构造函数/CodeAgent)
            // - 放在 init() 而非构造函数: 构造函数可能早于日志 sink 注册, 警告会丢失
            if (config->dataDir.empty()) {
                XX_LOGW("AgentConfig::dataDir is not set: settings/sessions/codegraph data "
                         "will NOT be persisted to disk (in-memory only)");
            }
            co_return;
        },
    });

    steps.push_back(InitStep{
        .name  = "model_registry",
        .after = "config_precheck",
        .run   = [&]() -> asio::awaitable<void> {
            // 逐步上报启动进度 (客户端 TUI 在"启动中"banner 展示当前正在执行的操作)
            notifyInitProgress("初始化模型注册表 ...");
            initModelRegistry();
            co_return;
        },
        .rollback =
            [this]() {
                agentContext->modelRegistry.reset();
            },
    });

    steps.push_back(InitStep{
        .name  = "event_bus",
        .after = "model_registry",
        .run   = [&]() -> asio::awaitable<void> {
            notifyInitProgress("初始化事件总线 ...");
            initEventBus();
            // 后台任务登记表: 与事件总线同一生命周期 —— 事件发布
            // 与进度通知这类 fire-and-forget 任务登记在此, 关闭时先取消再等待结束
            agentContext->taskScope
                = std::make_shared<agentxx::util::TaskScope>(co_await asio::this_coro::executor);
            // 关键指标: 与总线同一生命周期, 诊断包/快照可读
            agentContext->metrics = std::make_shared<agentxx::util::KeyMetrics>();
            // 会话侧也要记账 (展示历史窗口的分页/淘汰计数要进同一份指标)
            if (agentContext->sessions) {
                agentContext->sessions->metrics = agentContext->metrics;
            }
            co_return;
        },
        .rollback =
            [this]() {
                agentContext->metrics.reset();
                agentContext->taskScope.reset();
                agentContext->bus.reset();
            },
    });

    steps.push_back(InitStep{
        .name  = "feature_registry",
        .after = "event_bus",
        .run   = [&]() -> asio::awaitable<void> {
            // 功能埋点注册表 (点 / 实现 / 调用): 早于中间件加载, 因此中间件可以声明
            // 核心点 (如 agentxx.agent.context.count_tokens); 也早于插件加载, 因此插件
            // 登记实现时点已存在
            // - 开发者模式在启动时读取配置后冻结: 库内热路径只读进程级标记
            //   (与 benchmark 标记同一做法)
            agentxx::agent::AgentConfigStatic::devMode
                = agentContext->agentConfig && agentContext->agentConfig->devMode;
            agentContext->features = std::make_shared<agentxx::feature::Registry>();
            // 插件层入口: 取值时先发一次同名功能埋点 (实现行 = 能力行), 由插件管理器
            // 排序/过滤/合并; 管理器还没建时弱引用取不到, 等于没有插件层
            std::weak_ptr<agentxx::agent::AgentContext> weakCtx = agentContext;
            agentContext->features->setPluginEmitter(
                [weakCtx](std::string_view pointId, std::string_view payloadJson)
                    -> asio::awaitable<agentxx::feature::PluginEmitAnswer> {
                    auto ctx = weakCtx.lock();
                    if (nullptr == ctx || nullptr == ctx->pluginManager) {
                        co_return agentxx::feature::PluginEmitAnswer{};
                    }
                    const std::string agentId
                        = ctx->agentId.empty() ? std::string{"root"} : ctx->agentId;
                    std::string by;
                    auto        value
                        = co_await ctx->pluginManager->emitPoint(agentId, pointId, payloadJson, &by);
                    co_return agentxx::feature::PluginEmitAnswer{
                        std::move(value),
                        std::move(by)
                    };
                }
            );
            // 插件层是否已有实现行: 没有实现行时不必把请求序列化后发过去
            agentContext->features->setPluginImplProbe(
                [weakCtx](std::string_view pointId) -> bool {
                    auto ctx = weakCtx.lock();
                    if (nullptr == ctx || nullptr == ctx->pluginManager) {
                        return false;
                    }
                    auto capabilities = ctx->pluginManager->capabilities();
                    return capabilities != nullptr && capabilities->has(pointId);
                }
            );
            co_return;
        },
        .rollback =
            [this]() {
                agentContext->features.reset();
            },
    });

    steps.push_back(InitStep{
        .name  = "media_points",
        .after = "feature_registry",
        .run   = [&]() -> asio::awaitable<void> {
            // 附件处理的两个点 (media.prepare / media.detect): 早于插件加载, 插件登记
            // 实现行时点已存在; 晚于功能埋点注册表, 因为点要声明在它上面
            if (agentContext->features) {
                agentContext->mediaPoints
                    = agentxx::feature::registerMediaPoints(*agentContext->features);
            }
            co_return;
        },
        .rollback =
            [this]() {
                agentContext->mediaPoints = {};
            },
    });

    steps.push_back(InitStep{
        .name  = "interrupt_point",
        .after = "feature_registry",
        .run   = [&]() -> asio::awaitable<void> {
            // 权限与中断询问的处理链 (agentxx.agent.interrupt): 晚于功能埋点注册表,
            // 早于中间件创建与插件加载 (权限组与插件实现行都依赖它已声明)
            if (agentContext->features) {
                agentContext->interruptPoint
                    = agentxx::feature::registerInterruptPoint(*agentContext->features);
            }
            co_return;
        },
        .rollback =
            [this]() {
                agentContext->interruptPoint = nullptr;
            },
    });

    steps.push_back(InitStep{
        .name  = "middleware_context",
        .after = "feature_registry",
        .run   = [&]() -> asio::awaitable<void> {
            agentContext->middlewareHandleContext
                = std::make_shared<agentxx::middleware::MiddlewareContext>();
            co_return;
        },
        .rollback =
            [this]() {
                agentContext->middlewareHandleContext.reset();
            },
    });

    steps.push_back(InitStep{
        .name  = "value_store",
        .after = "middleware_context",
        .run   = [&]() -> asio::awaitable<void> {
            // 共享存储 (作用域 + 命名空间 + id): 会话作用域写会话库, agent / 主程序
            // 作用域写 `{dataDir}/sqlite/store/`。子代理已继承父级的指针时不动它,
            // 保证两边写的是同一份 id 空间。
            if (!agentContext->store) {
                notifyInitProgress("初始化共享存储 ...");
                // 存储只写会话库; 子代理已在创建时绑定到父会话的存储, 这里不覆盖
                auto sessions = agentContext->sessions ? agentContext->sessions->sessionStore
                                                       : nullptr;
                agentContext->store
                    = std::make_shared<agentxx::store::ValueStore>(std::move(sessions));
            }
            co_return;
        },
        .rollback =
            [this]() {
                agentContext->store.reset();
            },
    });

    steps.push_back(InitStep{
        .name  = "event_hub",
        .after = "middleware_context",
        .run   = [&]() -> asio::awaitable<void> {
            // 事件中心: 建在事件总线之上 (值从 `plugin.` 前缀订阅进来), 晚于
            // middleware_context 创建 —— 投递超长值时要经中间件上下文取会话 share store
            // - 常驻: 没有开关, `agentxx_async_emit` / 后台任务查询依赖它
            initEventHub(co_await asio::this_coro::executor);
            co_return;
        },
        .rollback =
            [this]() {
                if (agentContext->eventHub) {
                    if (agentContext->eventHubOwned) {
                        agentContext->eventHub->closeAll("init-rollback");
                    }
                    agentContext->eventHub.reset();
                    agentContext->eventHubOwned = false;
                }
                agentContext->eventHeadlessTurn = nullptr;
            },
    });

    steps.push_back(InitStep{
        .name  = "plugin_system",
        .after = "event_hub",
        .run   = [&]() -> asio::awaitable<void> {
            // 插件系统加载: 工具注册表 + 插件管理器 (挂在 AgentContext, 供
            // ToolcallWrapNode/ModelCallWrapNode/中间件栈取用)
            // - 在 initMiddleware 之前创建: 插件加载时挂上的功能埋点派发器 push 到
            //   handles 栈, 与既有中间件并存
            // - 配置插件的实际加载在 init 末尾 (engine 构建后, 见下方)
            notifyInitProgress("初始化插件系统 ...");
            agentContext->toolRegistry = std::make_shared<agentxx::plugin::ToolRegistry>();
            // 有主程序注入的管理器 (AgentHost) 时直接用它: 插件只加载一次, 本 agent 只挂载
            if (agentContext->pluginManager) {
                ownsPluginHost_ = false;
            } else {
                // 没有主程序注入的管理器: 自建一份 (它自带插件执行线程与工作池)
                agentContext->pluginManager
                    = std::make_shared<agentxx::plugin::PluginManager>(
                        agentContext,
                        agentContext->agentConfig ? agentContext->agentConfig->pluginThreadPoolWorkers
                                                  : 0
                    );
                // 上下文有自己的池时以它为准 (主程序注入的共享池优先)
                if (agentContext->threadPool) {
                    agentContext->pluginManager->setWorkerThreadPool(agentContext->threadPool);
                }
                ownsPluginHost_ = true;
            }
            // 加载 io executor: 插件 vtable 的跨线程调用 (JS 线程等) 经 post 到 io 线程
            // 执行并同步等待 (init 运行于 io 线程, 此处记录的线程 id 即 io 线程)
            agentContext->pluginManager->setIoExecutor(co_await asio::this_coro::executor);
            co_return;
        },
        .rollback =
            [this]() {
                if (ownsPluginHost_) {
                    agentContext->pluginManager.reset();
                }
                agentContext->toolRegistry.reset();
            },
    });

    steps.push_back(InitStep{
        .name  = "graph_registry",
        .after = "plugin_system",
        .run   = [&]() -> asio::awaitable<void> {
            auto registry = std::make_shared<neograph::graph::GraphRegistry>();
            initRegisterNodes(*registry);
            graphRegistry = std::move(registry);
            // 注入 AgentContext: 插件 graph 接口表经此注册节点类型/读写图定义
            agentContext->graphRegistry = graphRegistry;
            co_return;
        },
        .rollback =
            [this]() {
                agentContext->graphRegistry.reset();
                graphRegistry.reset();
            },
    });

    steps.push_back(InitStep{
        .name  = "middleware",
        .after = "graph_registry",
        .run   = [&]() -> asio::awaitable<void> {
            notifyInitProgress("注册中间件 (权限 / Skill / Memory / 规划) ...");
            co_await initMiddleware();
            co_return;
        },
        .rollback =
            [this]() {
                // 中间件自带的工具由 initTools 收集, 此处只清中间件栈
                if (agentContext->middlewareHandleContext) {
                    agentContext->middlewareHandleContext->handles.clear();
                }
            },
    });

    steps.push_back(InitStep{
        .name  = "tools",
        .after = "middleware",
        .run   = [&]() -> asio::awaitable<void> {
            notifyInitProgress("创建工具集 ...");
            tools = co_await initTools();
            initMiddlewareTools(tools);
            co_return;
        },
        .rollback =
            [&]() {
                tools.clear();
            },
    });

    steps.push_back(InitStep{
        .name  = "tool_whitelist",
        .after = "tools",
        .run   = [&]() -> asio::awaitable<void> {
            // 工具白名单过滤 (子代理"无工具/自定义/继承父工具"场景):
            // - 白名单非空即过滤; 空 = 不过滤 (创建全部工具)
            // - 作用于 initTools + 中间件收集后的完整工具集
            // - 仅按名称过滤; 白名单中不存在的名称自然跳过 (不报错)
            // - 被过滤掉的工具保留一条加载记录 (filtered=true + 原因), 便于回答
            //   "为什么模型看不到这个工具"
            const auto& whitelist = agentContext->agentConfig->toolWhitelist;
            if (!whitelist.empty()) {
                auto removed = std::stable_partition(
                    tools.begin(),
                    tools.end(),
                    [&](const std::unique_ptr<agentxx::tools::XXToolBase>& tool) {
                        return std::find(whitelist.begin(), whitelist.end(), tool->get_name())
                               != whitelist.end();
                    }
                );
                for (auto it = removed; it != tools.end(); ++it) {
                    ToolAssemblyRecord rec;
                    rec.name         = (*it)->get_name();
                    rec.source       = resolveToolSource(*agentContext, rec.name);
                    rec.filtered     = true;
                    rec.filterReason = "not in toolWhitelist";
                    agentContext->toolAssembly.push_back(std::move(rec));
                }
                tools.erase(removed, tools.end());
                XX_LOGD(
                    "Tool whitelist filter: keep {} tools of whitelist {}",
                    tools.size(),
                    whitelist.size()
                );
            }
            // 动态 (插件) 工具同受同一份白名单约束
            // - 插件工具是 mount 时注册进 toolRegistry 的, 本步骤早于插件挂载
            //   (plugin_mount 在 engine_build 之前), 所以只能把白名单交给注册表,
            //   由它在读取侧过滤 (否则挂了插件的 agent 会绕过 tools:[] / 自定义名单)
            if (agentContext->toolRegistry) {
                if (!whitelist.empty()) {
                    agentContext->toolRegistry->setNameFilter(whitelist);
                } else {
                    agentContext->toolRegistry->setNameFilter(std::nullopt);
                }
            }
            co_return;
        },
    });

    steps.push_back(InitStep{
        .name  = "summarization",
        .after = "tool_whitelist",
        .run   = [&]() -> asio::awaitable<void> {
            notifyInitProgress("初始化上下文压缩 ...");
            initSummarizationHandles(tools);
            co_return;
        },
    });

    steps.push_back(InitStep{
        .name  = "tool_definition_check",
        .after = "summarization",
        .run   = [&]() -> asio::awaitable<void> {
            // 检查 tools 的提示词 (tool prompt 经 AgentPrompt::toolPrompt 填充到工具
            // 定义; 启动时校验, 避免请求期才暴露问题导致严格网关 HTTP 400)
            for (const auto& item : tools) {
                const auto& name = item->get_name();
                const auto  def  = item->get_definition();
                assert(def.name == name);

                // - tool prompt 描述 (depict) 为空时, 定义 description 为空,
                //   模型无法理解工具用途; 插件/MCP 工具可无 toolPrompt 条目,
                //   故只检查最终生成的 description, 不检查条目本身是否存在
                if (def.description.empty()) {
                    XX_LOGW(
                        "Tool `{}` definition description is empty (missing/empty toolPrompt "
                          "depict); add an entry to AgentPrompt::toolPrompt",
                        name
                    );
                }

                // - parameters 缺失/null 时回退为空对象 schema (部分严格网关如 SCNet 会因
                // "parameters": null 返回 400 "Format Error")
                assert(def.parameters.is_object());
                // - 递归校验 parameters JSON Schema (enum 扁平标量数组等),
                //   非法 schema 会被严格网关以 HTTP 400 拒绝
                checkToolSchemaValidity(def.parameters, name, "parameters");
            }
            co_return;
        },
    });

    steps.push_back(InitStep{
        .name  = "graph_definition",
        .after = "tool_definition_check",
        .run   = [&]() -> asio::awaitable<void> {
            // 先计算默认执行图定义 (名称 "agentxx.default"), 供插件经 graph 接口表
            // 查看/修改; 插件加载(下方)完成后, 以最终值构建 engine
            agentContext->graphDefinitionJson = initGraphDefinition();
            co_return;
        },
    });

    steps.push_back(InitStep{
        .name  = "plugin_mount",
        .after = "graph_definition",
        .run   = [&]() -> asio::awaitable<void> {
            // 先加载插件 (进程级; 加载失败仅记日志不影响主流程), 再建立挂载:
            // 所有 agent 级注册 (工具/权限/提示词/功能埋点/图/资源/事件) 都在
            // 插件的 mount 回调里发生, 因此必须提前到 engine 构建之前。
            notifyInitProgress("加载插件 ...");
            // 只有自建管理器时才在这里加载 (外部注入时插件已加载好)
            if (ownsPluginHost_ && agentContext->pluginManager
                && !agentContext->agentConfig->plugins.empty()) {
                co_await agentContext->pluginManager->loadConfiguredPlugins(
                    agentContext->agentConfig->plugins
                );
            }
            notifyInitProgress("挂载插件 ...");
            if (agentContext->pluginManager
                && agentContext->agentConfig->pluginMountPolicy != PluginMountPolicy::None) {
                agentContext->pluginMount
                    = co_await agentContext->pluginManager->mountAgentAsync(agentContext);
            }
            co_return;
        },
        .rollback =
            [this]() {
                // 插件在 start/mount 阶段可能已注册资源: 用同步关闭入口撤销
                // (init 期间没有进行中的插件回调, 可安全调用 shutdownAll)
                agentContext->pluginMount.reset();
                if (ownsPluginHost_ && agentContext->pluginManager) {
                    agentContext->pluginManager->shutdownAll();
                }
            },
    });

    steps.push_back(InitStep{
        .name  = "engine_build",
        .after = "plugin_mount",
        .run   = [&]() -> asio::awaitable<void> {
            // 构建执行图: 使用插件可能修改后的最终图定义; 插件修改非法时回退默认图
            notifyInitProgress("构建执行图 ...");
            auto graphDef = agentContext->graphDefinitionJson;
            if (false == graphDef.is_object()) {
                XX_LOGE("Graph definition is not an object, falling back to default graph");
                graphDef = initGraphDefinition();
            }

            /// 构建图节点上下文 (instructions / provider / tools)
            /// - **必须每次重新构造**: NodeContext 会被 move 进 EngineConfig, 图构建失败
            ///   回退默认图时要再构建一份 (复用已被 move 的对象只会得到空 provider/tools,
            ///   表现为回退后 agent 启动成功但首次 modelcall 就失败)
            auto makeNodeContext = [&]() -> neograph::graph::NodeContext {
                neograph::graph::NodeContext ctx{};
                ctx.instructions = config->prompt.systemPrompt;
                ctx.provider     = ModelProviderRegistry::createProvider(config->model);
                ctx.extra_config = neograph::json{
                      {agentxx::nodes::ModelCallWrapNode::defUseModelRegistryKey, true},
                };

                std::vector<neograph::Tool*> toolPtrs;
                toolPtrs.reserve(tools.size());
                for (auto& t : tools) {
                    toolPtrs.push_back(t.get());
                }
                ctx.tools = std::move(toolPtrs);
                return ctx;
            };

            /// 以 [def] 构建执行图 (编译 → 校验 → link)
            /// - 编译/校验/link 都可能抛异常 (插件改坏了图定义): 三者必须都在 try 内,
            ///   否则 parse 抛出的异常会直接逃逸出 init(), agent 连回退机会都没有
            /// - 每次调用都新建 NodeContext/EngineConfig/EngineResources (link 内部 move)
            auto buildEngine
                = [&](const neograph::json& def) -> std::unique_ptr<neograph::graph::GraphEngine> {
                auto topology  = neograph::graph::GraphCompiler::parse(def, *graphRegistry);
                auto validated = neograph::graph::GraphValidator::require_valid(
                    std::move(topology),
                    *graphRegistry
                );

                neograph::graph::EngineConfig engineConfig;
                engineConfig.node_context = makeNodeContext();
                // 仅保留每个 session 最新一个 checkpoint:
                // - engine 恢复 (resume / update_state) 只依赖最新 checkpoint 与其 pending writes
                // - 历史 checkpoint 仅用于 fork / 时间旅行, agentxx 未使用
                // - 避免每轮会话累积 O(super-steps) 的 checkpoint 内存, 无需轮末手动裁剪
                // 会话存储开启时 checkpoint 写进会话库: 重启 / 重新加载后还能接着处理中断;
                // 内存模式仍用内存实现 (进程退出即丢)
                if (agentContext->sessions && agentContext->sessions->sessionStore) {
                    engineConfig.checkpoint_store
                        = std::make_shared<agentxx::agent::SessionCheckpointStore>(
                            agentContext->sessions->sessionStore
                        );
                } else {
                    engineConfig.checkpoint_store
                        = std::make_shared<agentxx::agent::InMemorySingleCheckpointStore>();
                }

                neograph::graph::EngineResources resources;
                resources.registry = graphRegistry;

                return neograph::graph::GraphEngine::link(
                    std::move(validated),
                    std::move(engineConfig),
                    std::move(resources)
                );
            };

            try {
                engine = buildEngine(graphDef);
            } catch (const std::exception& e) {
                // 插件修改的图定义非法 (未通过编译/校验): 回退默认图, 保证 agent 可启动
                XX_LOGE(
                    "Graph build failed (plugin-modified graph likely invalid): {}\n"
                      "Falling back to default graph",
                    e.what()
                );
                agentContext->graphDefinitionJson = initGraphDefinition();
                graphDef                          = agentContext->graphDefinitionJson;
                // 默认图构建失败属实现错误: 异常继续上抛 (不再回退)
                engine = buildEngine(graphDef);
            }
            assert(nullptr != engine);
            co_return;
        },
        .rollback =
            [this]() {
                engine.reset();
                if (agentContext) {
                    // 索引指向的工具随引擎一起释放
                    agentContext->builtinToolIndex.clear();
                    agentContext->engine.reset();
                }
            },
    });

    steps.push_back(InitStep{
        .name  = "bind_tools",
        .after = "engine_build",
        .run   = [&]() -> asio::awaitable<void> {
            // 加载静态工具名集合 (插件工具注册冲突检测用; 覆盖内置/中间件/MCP 工具)
            // - 必须在 own_tools 之前收集: own_tools 会把 tools 元素 move 成空
            //   unique_ptr, 之后遍历将解引用空指针
            if (agentContext->toolRegistry) {
                std::vector<std::string>                               staticNames;
                std::vector<std::pair<std::string, utilxx_base::Json>> staticSchemas;
                staticNames.reserve(tools.size());
                staticSchemas.reserve(tools.size());
                for (auto& tool : tools) {
                    staticNames.push_back(tool->get_name());
                    // 参数 schema 一并登记: 展示侧 (工具展示行的参数文本) 按它把参数修正成
                    // 声明的类型, 与执行前用的是同一份实现 (见 util::autoFixToolArgsTypes)
                    staticSchemas.emplace_back(
                        tool->get_name(),
                        agentxx::util::fromNeographJson(tool->get_definition().parameters)
                    );
                }
                agentContext->toolRegistry->setStaticToolNames(std::move(staticNames));
                agentContext->toolRegistry->setStaticToolSchemas(std::move(staticSchemas));
            }
            // 展示历史里的工具行参数自愈: 加载尾窗/分页读取时按 schema 修正, 让特化渲染器
            // 与实时路径看到同一套参数类型 (无 schema 的工具原样保留)
            if (agentContext->sessions) {
                auto registry                              = agentContext->toolRegistry;
                agentContext->sessions->toolArgsNormalizer = [registry](
                                                                 std::string_view toolName,
                                                                 std::string_view argsJson
                                                             ) -> std::string {
                    if (!registry || argsJson.empty()) {
                        return std::string{argsJson};
                    }
                    utilxx_base::Json parameters;
                    if (!registry->parametersOf(toolName, parameters)) {
                        return std::string{argsJson};
                    }
                    return agentxx::util::autoFixedToolArgsJson(parameters, argsJson);
                };
            }
            // 记录本 agent 加载的工具名列表 (供子代理"全部继承父工具"使用)
            agentContext->toolNames.clear();
            agentContext->toolNames.reserve(tools.size());
            for (auto& tool : tools) {
                agentContext->toolNames.push_back(tool->get_name());
            }
            // 带上动态 (插件) 工具名: `tools:["*"]` 要的是"父 agent 的完整工具集",
            // 只记静态名会让继承名单漏掉全部插件工具 (插件工具不属于 NodeContext.tools)
            if (agentContext->toolRegistry) {
                for (auto& name : agentContext->toolRegistry->names()) {
                    if (std::find(
                            agentContext->toolNames.begin(),
                            agentContext->toolNames.end(),
                            name
                        )
                        == agentContext->toolNames.end()) {
                        agentContext->toolNames.push_back(std::move(name));
                    }
                }
            }

            // 工具加载记录: 名称 + 来源 + 行为开关
            // - 此时 tools 已是白名单过滤后的最终集合 (被过滤的已在过滤步骤记录)
            // - 必须在 own_tools 之前收集: 之后工具对象归图引擎所有
            agentContext->toolAssembly.reserve(agentContext->toolAssembly.size() + tools.size());
            for (auto& tool : tools) {
                ToolAssemblyRecord rec;
                rec.name              = tool->get_name();
                rec.source            = resolveToolSource(*agentContext, rec.name);
                rec.autoSummaryOutput = tool->autoSummaryOutput;
                rec.canDelayLoad      = tool->canDelayLoad;
                rec.repeatCallCheck   = tool->repeatCallCheck;
                rec.supportsParallel  = tool->supportsParallel;
                rec.maxRetry          = tool->maxRetry;
                agentContext->toolAssembly.push_back(std::move(rec));
            }

            auto crudeTools = std::vector<std::unique_ptr<neograph::Tool>>{};
            crudeTools.reserve(tools.size());
            // 内置工具索引 (后台任务 `kind=tool` 按名字取工具): 工具对象接下来归图引擎
            // 所有 (unique_ptr 转移不挪对象地址), 这里只留指针 + 引擎弱引用作有效期凭据
            // (先锁引擎再解引用, 见 [agent::AsyncWorkManager] 的工具任务路径)
            agentContext->builtinToolIndex.clear();
            for (auto& tool : tools) {
                if (!tool->get_name().empty()) {
                    agentContext->builtinToolIndex[tool->get_name()] = tool.get();
                }
                crudeTools.push_back(std::move(tool));
            }
            engine->own_tools(std::move(crudeTools));
            agentContext->engine = engine;
            co_return;
        },
    });

    // 按清单顺序执行加载; 失败时逆序回滚已完成步骤并抛出带步骤名的错误
    co_await runInitSteps(steps);

    // 加载后启动断言: 模型 / 必要节点 / 工具定义 / 插件目录 / 持久化
    // - 配置或依赖有问题在这里立即失败, 而不是等第一轮对话才暴露
    verifyStartupAssembly();

    // 启动加载快照: 记录本次启动实际加载成了什么
    // - 计数摘要走 Info, 完整 JSON 走 Debug (常规启动不打印全部内容, 排查时按需打开)
    // - `agentxx --dump-config` 用同一份实现打印到标准输出
    logAssemblySnapshot(buildRuntimeSnapshot(*agentContext), "startup");

    co_return;
}

void BaseAgent::verifyStartupAssembly() const {
    const auto& config = agentContext->agentConfig;

    // ---- 模型: 至少注册一个模型, 且默认模型可解析 ----
    if (!agentContext->modelRegistry) {
        throw std::runtime_error{"startup check failed: model registry is missing"};
    }
    if (agentContext->modelRegistry->size() == 0) {
        throw std::runtime_error{
            "startup check failed: no model registered (check `model` / `models` in config)"
        };
    }
    if (agentContext->modelRegistry->getDefaultModelName().empty()) {
        throw std::runtime_error{"startup check failed: default model is not resolved"};
    }

    // ---- 必要图节点: 默认 ReAct 图用到的节点类型必须在 per-agent 注册表中 ----
    if (!graphRegistry) {
        throw std::runtime_error{"startup check failed: graph registry is missing"};
    }
    for (const std::string_view type :
         {std::string_view{agentxx::nodes::AgentStartCallWrapNode::defNodeType},
          std::string_view{agentxx::nodes::AgentEndCallWrapNode::defNodeType},
          std::string_view{agentxx::nodes::ModelCallWrapNode::defNodeType},
          std::string_view{agentxx::nodes::ToolcallWrapNode::defNodeType}}) {
        if (!graphRegistry->contains_type(std::string{type})) {
            throw std::runtime_error{
                fmt::format("startup check failed: node type `{}` is not registered", type)
            };
        }
    }

    // ---- 图引擎 ----
    if (!engine) {
        throw std::runtime_error{"startup check failed: graph engine is not built"};
    }

    // ---- 工具: 名字必须有效 (重名由工具注册表在注册时拒绝) ----
    if (agentContext->toolNames.empty()) {
        XX_LOGW("startup check: no tool assembled (assistant can only chat)");
    }
    for (const auto& name : agentContext->toolNames) {
        if (name.empty()) {
            throw std::runtime_error{"startup check failed: tool with empty name"};
        }
    }

    // ---- 插件目录: 配置引用的插件文件缺失只告警不阻断 (可选依赖) ----
    // 禁用条目不参与检查: 它本来就不会加载, 路径存在与否不影响本次启动;
    // 一起检查会让配置里长期留着的禁用项每次启动都报路径不存在, 看起来像加载失败
    for (const auto& plugin : config->plugins) {
        if (!plugin.enabled) {
            continue;
        }
        if (plugin.path.empty()) {
            XX_LOGW("startup check: plugin entry with empty path is ignored");
            continue;
        }
        // 内置插件 (builtin://<name>) 无需外部文件
        if (plugin.path.rfind("builtin://", 0) == 0) {
            continue;
        }
        std::error_code ec;
        if (!fs::exists(utilxx_base::utf8ToPath(plugin.path), ec)) {
            XX_LOGW("startup check: plugin path not found: {} (it will be skipped)", plugin.path);
        }
    }

    // ---- 持久化: 只有配置要求持久化时才校验目录可写 ----
    // 未要求持久化时保留可用的内存模式, 但必须明确记录, 避免"以为存了实际没存"
    const bool persistenceRequested
        = config->enableSessionStore
          && (!config->dataDir.empty() || !config->sessionStoreDirectory.empty());
    if (!persistenceRequested) {
        XX_LOGW(
            "session persistence is OFF ({}): session history/settings stay in memory and are "
            "lost on exit",
            config->enableSessionStore ? "dataDir and sessionStoreDirectory are both empty"
                                       : "enableSessionStore is false"
        );
        return;
    }
    if (!agentContext->sessions || !agentContext->sessions->sessionStore) {
        throw std::runtime_error{
            "startup check failed: session persistence requested but session store is not created"
        };
    }
    const auto      root     = agentContext->sessions->sessionStore->rootDir();
    const auto      rootPath = utilxx_base::utf8ToPath(root);
    std::error_code ec;
    fs::create_directories(rootPath, ec);
    if (ec) {
        throw std::runtime_error{fmt::format(
            "startup check failed: session root `{}` is not usable: {}",
            root,
            ec.message()
        )};
    }
    // 目录存在不代表可写 (只读挂载/权限): 写入探针文件再删除
    const auto probe = rootPath / ".write_probe";
    {
        std::ofstream ofs{probe, std::ios::binary | std::ios::trunc};
        if (!ofs) {
            throw std::runtime_error{
                fmt::format("startup check failed: session root `{}` is not writable", root)
            };
        }
        ofs << "agentxx";
        ofs.flush();
        if (!ofs.good()) {
            throw std::runtime_error{fmt::format(
                "startup check failed: session root `{}` is not writable (probe write failed)",
                root
            )};
        }
    }
    fs::remove(probe, ec);
    XX_LOGI("session persistence enabled: root = {}", root);
}

void BaseAgent::notifyInitProgress(std::string_view step) {
    // 启动进度通知经 AgentContext::initNotifier 转发给客户端端点 (TUI);
    // 未注册回调时为 no-op, 不影响启动流程 (Server/CLI/headless 模式无此显示)
    if (agentContext && agentContext->initNotifier) {
        agentContext->initNotifier(step);
    }
}

void BaseAgent::initModelRegistry() {
    auto config = agentContext->agentConfig;
    // 容器注入的就是进程共享那一份 (所有 AgentNode 共用 provider 实例与模型清单);
    // 没注入 (独立 BaseAgent / 测试嵌入 / FFI 单 agent) 时自己建一份, 行为与以前一致
    auto registry = agentContext->modelRegistry
                        ? agentContext->modelRegistry
                        : std::make_shared<agentxx::agent::ModelProviderRegistry>();
    // 只补表里还没有的: 同名不覆盖 —— 否则每个新 agent 一 init 就会清掉
    // 共享表里已缓存的 provider (registerModel 会清注入/缓存的实例)
    const bool wasEmpty = registry->size() == 0;
    for (const auto& [name, mc] : config->availableModels) {
        if (!registry->hasModel(name)) {
            registry->registerModel(name, mc);
        }
    }
    if (config->availableModels.empty() && !registry->hasModel(config->model.modelName)) {
        registry->registerModel(config->model.modelName, config->model);
    }
    // 默认模型: 只有把表建起来的那一个 agent 说了算 (`registerModel` 首个注册项
    // 会自动成为默认, 所以得在填完之后按配置纠正)
    // - 挑哪一个由 `AgentConfig::defaultModelName()` 决定: init 之前的模型查询
    //   (客户端握手即拉 `WireGetModel`) 也必须给出同一答案
    if (wasEmpty) {
        const auto preferred = config->defaultModelName();
        if (!preferred.empty() && registry->hasModel(preferred)) {
            registry->setDefaultModel(preferred);
        }
    } else if (!config->currentModelName.empty() && !registry->hasModel(config->currentModelName)) {
        // 指定了不存在的模型: 共享表里也没有
        XX_LOGE("configured model does not exist: `{}`", config->currentModelName);
    }
    agentContext->modelRegistry = std::move(registry);
}

void BaseAgent::initEventBus() {
    // 已存在时保持原对象: 插件在 init() 之前已挂上的订阅不能因为换总线而失效
    if (agentContext->bus) {
        return;
    }
    agentContext->bus = std::make_shared<agentxx::events::EventBus>(ioCtx->get_executor());
}

void BaseAgent::initEventHub(asio::any_io_executor executor) {
    // 无驱动端 (嵌入方自己调 runTurnAsync) 时按配置决定是否由事件投递自己开一轮。
    // 回调挂在上下文上: 事件中心不再持有 BaseAgent (弱引用捕获, 不延长寿命)。
    std::weak_ptr<BaseAgent> weakSelf = weak_from_this();
    agentContext->eventHeadlessTurn
        = [weakSelf](std::string sessionId, std::string text, std::string source) {
              auto self = weakSelf.lock();
              if (!self || !self->agentContext || self->agentContext->isShuttingDown()) {
                  return;
              }
              auto executor = self->agentContext->bus ? self->agentContext->bus->executor()
                                                      : self->ioCtx->get_executor();
              asio::co_spawn(
                  executor,
                  [self,
                   sessionId = std::move(sessionId),
                   text      = std::move(text),
                   source    = std::move(source)]() -> asio::awaitable<void> {
                      auto result
                          = co_await self->runTurnAsync(sessionId, text, nullptr, {}, {}, source);
                      XX_LOGD(
                          "[event_hub] headless turn finished: session={} hasError={}",
                          sessionId,
                          result.hasError
                      );
                  },
                  asio::detached
              );
          };

    // 子代理沿用父/根已注入的事件中心: 共用同一张事件表, 只标记借用 (关停/回滚不关它)
    if (agentContext->eventHub) {
        agentContext->eventHubOwned = false;
        XX_LOGD("[event_hub] reusing existing hub (borrowed)");
        return;
    }

    const auto&                       config = agentContext->agentConfig;
    agentxx::events::EventHub::Config hubConfig;
    if (config) {
        hubConfig.waitTimeoutDefault = std::chrono::milliseconds{config->eventWaitTimeoutMs};
        if (!config->eventDelivery.empty()) {
            hubConfig.deliveryDefault = config->eventDelivery;
        }
    }
    auto hub = std::make_shared<agentxx::events::EventHub>(executor, hubConfig);
    hub->attachBus(agentContext->bus);
    // 值事件的通知面: 同名广播频道 (插件订阅它, 事件中心只管记录与投递)
    if (agentContext->pluginManager) {
        hub->attachBroadcasts(agentContext->pluginManager->broadcasts());
    }
    agentContext->eventHub      = std::move(hub);
    agentContext->eventHubOwned = true;
    XX_LOGD(
        "[event_hub] ready: maxEvents={} maxWaits={} delivery={}",
        hubConfig.maxEvents,
        hubConfig.maxWaits,
        hubConfig.deliveryDefault
    );
}

void BaseAgent::initRegisterNodes(neograph::graph::GraphRegistry& registry) {
    // agentxx 图条件 (如 xx_has_tool_calls): 注册到本 agent 的 registry,
    // 并登记到进程级全局表 (自建 registry / 直接 GraphEngine::compile 的场景也能解析)
    agentxx::nodes::registerAgentGraphConditions(registry);
    agentxx::nodes::registerAgentGraphConditionsGlobal();

    // 注意: 必须以 weak_ptr 捕获 agentContext, 防止循环引用
    // (AgentContext → graphRegistry → 节点工厂 lambda → AgentContext):
    // - 自插件 graph 接口表支持后, graphRegistry 同时被 AgentContext 持有
    //   (agentContext->graphRegistry), 若此处强引用捕获, AgentContext 永不释放
    //   (权限中间件/会话等全部泄漏)
    // - 节点构造时 lock 保证 agentContext 存活期内创建安全; 节点自身持 weak_ptr
    std::weak_ptr<AgentContext> ctx = agentContext;
    registry.register_type(
        std::string{agentxx::nodes::AgentStartCallWrapNode::defNodeType},
        [ctx](const std::string& name, const neograph::json&, const neograph::graph::NodeContext&) {
            return std::make_unique<agentxx::nodes::AgentStartCallWrapNode>(name, ctx.lock());
        }
    );
    registry.register_type(
        std::string{agentxx::nodes::AgentEndCallWrapNode::defNodeType},
        [ctx](const std::string& name, const neograph::json&, const neograph::graph::NodeContext&) {
            return std::make_unique<agentxx::nodes::AgentEndCallWrapNode>(name, ctx.lock());
        }
    );
    registry.register_type(
        std::string{agentxx::nodes::ModelCallWrapNode::defNodeType},
        [ctx](
            const std::string&                  name,
            const neograph::json&               nodeConfig,
            const neograph::graph::NodeContext& nodeCtx
        ) {
            // 节点级配置合并: 图定义里该节点的额外键 (type 之外的键) 覆盖引擎级
            // extra_config, 使节点可通过图定义单独配置 (如关闭自动路由 xx_autoRoute,
            // 由自定义路由节点接管)
            auto merged = nodeCtx;
            if (nodeConfig.is_object()) {
                if (!merged.extra_config.is_object()) {
                    merged.extra_config = neograph::json::object();
                }
                for (const auto& [key, value] : nodeConfig.items()) {
                    if (key == "type") {
                        continue;
                    }
                    merged.extra_config[key] = value;
                }
            }
            return std::make_unique<agentxx::nodes::ModelCallWrapNode>(name, merged, ctx.lock());
        }
    );
    registry.register_type(
        std::string{agentxx::nodes::ToolcallWrapNode::defNodeType},
        [ctx](
            const std::string& name,
            const neograph::json&,
            const neograph::graph::NodeContext& nodeCtx
        ) {
            return std::make_unique<agentxx::nodes::ToolcallWrapNode>(name, nodeCtx, ctx.lock());
        }
    );
}

neograph::json BaseAgent::initGraphDefinition() {
    // 与 Agent::run() 的 ReAct 循环等价的 JSON 定义:
    //                 ------- sub_agent_task <--- toolcall/sub_agent_task
    //                 |                            |
    //                 |<---------------------------|
    //                 |                            |
    //                 v                            |
    //  __start__  -> llm ->  xx_has_tool_calls  ->  tools
    //                               |
    //                               v
    //                            __end__
    //
    // 注意: 循环分支由 llm 节点返回的 Command.goto_node 给出 (有 tool_calls →
    // tools, 否则 → agent_end), 不再依赖 "读末尾消息判断 xx_has_tool_calls" 的条件边 ——
    // LLM 上下文由会话持有 (见 context.h Session::messages), 图状态通道不再保存
    // 上下文, 因此也没有可供条件边读取的 messages 通道。

    // clang-format off
    return neograph::json{
        {"name", std::string{kDefaultGraphName}},
        {
            "channels", {
                {
                    agentxx::middleware::MiddlewareContext::channel_savedGraphData,
                    {{"reducer", "overwrite"}},
                },
                {
                    // 上下文影子信息 (只读): 条数 / 版本 / 末尾消息角色与 tool_calls
                    // 摘要。上下文本身不在图状态里 (会话为唯一权威), 这里只提供
                    // 插件图节点可观察的轻量元信息, 载荷与上下文大小无关
                    agentxx::middleware::MiddlewareContext::channel_messagesMeta,
                    {{"reducer", "overwrite"}},
                },
            }, 
        },
        {
            "nodes", {
                {
                    "agent_start",
                    {{
                        "type",
                        agentxx::nodes::AgentStartCallWrapNode::defNodeType,
                    }},
                },
                {
                    "agent_end",
                    {{
                        "type",
                        agentxx::nodes::AgentEndCallWrapNode::defNodeType,
                    }},
                },
                {
                    "tools",
                    {{
                        "type",
                        agentxx::nodes::ToolcallWrapNode::defNodeType,
                    }},
                },
                {
                    "llm",
                    {{
                        "type",
                        agentxx::nodes::ModelCallWrapNode::defNodeType,
                    }},
                },
            }, 
        },
        {
            "edges", neograph::json::array({
                {{"from", "__start__"}, {"to", "agent_start"}},
                {{"from", "agent_start"}, {"to", "llm"}},
                // 静态默认边 (llm 无 Command 时结束本轮); 正常路径由 llm 节点的
                // Command 给出 tools / agent_end
                {{"from", "llm"}, {"to", "agent_end"}},
                {{"from", "tools"}, {"to", "llm"}},
                {{"from", "agent_end"}, {"to", "__end__"}},
            }),
         },
    };
    // clang-format on
}

asio::awaitable<void> BaseAgent::initMiddleware() {
    auto config = agentContext->agentConfig;
    {
        // 运行时提示词来源刷新入口 (必须是第一个 handle)
        // - 本回调 (model call 的 start) 是运行时提示词段落**唯一**的刷新位置:
        //   首次读取 / 压缩完成 / 资源变更 / 显式请求都在这里判断
        // - 没有待刷新标记时只有一次布尔判断, 不产生 I/O; 内容未变时不动段落
        //   (不会制造 system 前缀变化)
        // - 必须早于 modelcall 的 baseRun (重建 system 消息), 否则本请求拿到的
        //   仍是上一次的段落内容
        agentContext->middlewareHandleContext->handles.push_back(
            std::make_shared<agentxx::middleware::PromptSourceRefreshHandle>(agentContext)
        );
    }
    {
        // subagent 委派管理中间件: 独立中间件持有 SubAgentManagerTool,
        // 注册事件总线服务 (service.subagent.execute), 并按配置决定是否
        // 把 `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` 工具注入给模型
        auto subagentMiddleware
            = std::make_shared<agentxx::middleware::SubagentManagerMiddlewareHandle>(agentContext);
        agentContext->middlewareHandleContext->handles.push_back(subagentMiddleware);
    }

    {
        // 上下文压缩 (summarization) 中间件: 由 AgentConfig::enableSummarization 控制
        // - 子代理默认继承父配置; summarization 发起的压缩子代理显式关闭,
        //   避免对原样转发的上下文前缀二次压缩 (破坏 KV/prefix cache 一致性)
        if (config->enableSummarization) {
            auto summarizationMiddleware
                = std::make_shared<agentxx::middleware::SummarizationMiddlewareHandle>(agentContext
                );
            summarizationMiddleware->registerOnBus(agentContext->bus);
            agentContext->middlewareHandleContext->handles.push_back(summarizationMiddleware);
        }
    }

    {
        // 派生 agent 在 init 之前已经拿到创建者的权限组: 规则表、权限模式与
        // 根默认授权策略都是同一份, 白名单/黑名单与权限模式由创建者注册过,
        // 不再按自己的配置重新注册一遍 (派生配置是创建者配置的副本)
        const bool newGroup = agentContext->permissionGroup == nullptr;
        auto       permission
            = std::make_shared<agentxx::middleware::PermissionMiddlewareHandle>(agentContext);
        if (newGroup) {
            // 权限规则注册 (按 yaml 配置 permission 块: mode / whitelist / blacklist,
            // 读写均注册同一套规则):
            // - 白名单: 始终放行 (最长前缀匹配, 支持 * 通配符)
            // - 黑名单: 始终拒绝 (与白名单同路径时后注册覆盖白名单, 优先生效)
            // - 模式默认规则经 noRuleOperator 生效 (未命中任何已注册规则时的
            //   回退处理, 见 PermissionGroupState::noRuleOperator):
            //   ask=工作目录内 ALLOW + 其余 INTERRUPT / all_ask=INTERRUPT /
            //   pass=ALLOW / deny=DENY
            // 注: 不依赖 "/*" 默认规则 — 路由最长前缀回退到深层注册子树 (如白名单
            // 目录) 时不会命中根节点 "/*" 规则, 必须由 noRuleOperator 保证语义
            for (const auto& p : config->permissionAllowPaths) {
                permission->setFilesystemPermission(
                    p,
                    agentxx::middleware::PermissionOperator::ALLOW,
                    agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionWRITE
                );
                permission->setFilesystemPermission(
                    p,
                    agentxx::middleware::PermissionOperator::ALLOW,
                    agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionREAD
                );
            }
            for (const auto& p : config->permissionDenyPaths) {
                permission->addConfigDenyPath(p);
            }
            // 权限模式: 未命中规则时的默认动作与策略模块里的当前模式由权限组按模式设置
            // (ask / all_ask 询问, pass 放行, deny 拒绝)
            permission->applyPermissionMode(config->permissionMode);
        }
        if (config->permissionMode == agentxx::agent::PermissionMode::Ask) {
            // ask 模式: 工作目录内允许, 其他路径询问
            // - 工作目录取 AgentConfig::workDir (yaml work_dir; 未配置回退进程
            //   cwd), 使嵌入多实例/远程 server 场景下权限边界跟随会话配置而非
            //   进程启动目录
            // - 工作目录获取失败 (返回空串) 时不注册默认放行规则, 所有路径
            //   均询问 (出于安全考量: 注册根目录 "/" 会退化为放行所有路径)
            // - 派生 agent 的工作目录跟随创建者会话, 可能与根的配置不同, 所以
            //   共用权限组时也要补上自己这一条 (规则表本来就按根共享)
            const auto workPath = config->resolvedWorkDir();
            if (workPath.empty()) {
                XX_LOGW("PermissionMode::Ask: getCurrentWorkPath failed, "
                        "no default allow rule registered, all paths will be asked");
            } else {
                // 注册工作目录本身: 权限路由最长前缀回退 (prefix_fallback)
                // 使其下任意子路径均命中此规则 (与 "{workPath}/*" 等价且
                // 额外覆盖对工作目录自身的访问, 如列出工作目录)
                permission->setFilesystemPermission(
                    workPath,
                    agentxx::middleware::PermissionOperator::ALLOW,
                    agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionWRITE
                );
                permission->setFilesystemPermission(
                    workPath,
                    agentxx::middleware::PermissionOperator::ALLOW,
                    agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionREAD
                );
            }
        }
        // 工具权限限制由工具来源方声明: 插件在注册工具后经
        // agentxx.agent.permission 接口表声明 (见 PluginManager::registerToolPermission),
        // 本中间件按声明解析目标并执行上面注册的规则; 未声明的工具不参与权限判定
        permission->registerOnBus(agentContext->bus);
        agentContext->middlewareHandleContext->handles.push_back(permission);
    }
    co_return;
}

asio::awaitable<std::vector<std::unique_ptr<agentxx::tools::XXToolBase>>> BaseAgent::initTools() {
    std::vector<std::unique_ptr<agentxx::tools::XXToolBase>> tools{};
    tools.push_back(std::make_unique<agentxx::tools::SessionShareStoreTool>(agentContext));
    // 事件发布工具: 发布值 / 结束事件流 (事件中心常驻, 工具也常驻注册)
    tools.push_back(std::make_unique<agentxx::tools::AsyncEmitTool>(agentContext));
    // 后台任务工具族: 运行 / 查询 / 阻塞等待 / 管理
    // - 只看 `async_work.enable`: 容器 (AgentHost) 可能是 init 之后才挂上来的
    //   (嵌入式用法), 所以不在这里判容器; 工具内部取不到容器时给明确错误
    const bool asyncEnabled
        = agentContext->agentConfig && agentContext->agentConfig->enableAsyncWork;
    if (asyncEnabled) {
        tools.push_back(std::make_unique<agentxx::tools::AsyncRunTool>(agentContext));
        tools.push_back(std::make_unique<agentxx::tools::AsyncQueryTool>(agentContext));
        tools.push_back(std::make_unique<agentxx::tools::AsyncAwaitTool>(agentContext));
        tools.push_back(std::make_unique<agentxx::tools::AsyncManagerTool>(agentContext));
    }
    // agentxx_get_current_datetime 已迁移至 agentxx_system 插件 (同名同行为,
    // 经 PluginManager 注册)
    // agent 会话工具 (`agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query`)
    // 由 SubagentManagerMiddlewareHandle 注入 (initMiddlewareTools 自动收集), 按
    // AgentConfig::enableSubagent 决定是否注入; 不再在此处添加
    co_return tools;
}

void BaseAgent::initMiddlewareTools(std::vector<std::unique_ptr<agentxx::tools::XXToolBase>>& tools
) {
    for (auto& item : agentContext->middlewareHandleContext->handles) {
        if (false == item->toolcalls.empty()) {
            // 记录来源 (工具加载记录用): 中间件贡献的工具在加载期就能确定归属,
            // 之后工具对象被 move 进图引擎, 无法再反查
            for (const auto& tool : item->toolcalls) {
                if (tool) {
                    agentContext->toolSourceHints[tool->get_name()]
                        = fmt::format("middleware:{}", item->name);
                }
            }
            tools.insert(
                tools.end(),
                std::make_move_iterator(item->toolcalls.begin()),
                std::make_move_iterator(item->toolcalls.end())
            );
        }
    }
}

void BaseAgent::initSummarizationHandles(
    const std::vector<std::unique_ptr<agentxx::tools::XXToolBase>>& tools
) {
    for (auto& handle : agentContext->middlewareHandleContext->handles) {
        auto* summarization
            = dynamic_cast<agentxx::middleware::SummarizationMiddlewareHandle*>(handle.get());
        if (nullptr == summarization) {
            continue;
        }
        for (const auto& tool : tools) {
            auto toolHandle = tool->createSummarizationToolHandle();
            if (toolHandle.has_value()) {
                summarization->summarizationToolHandles[tool->get_name()] = toolHandle.value();
            }
        }
        break;
    }
}

void BaseAgent::selectModel(std::string_view sessionId, std::string_view modelName) {
    if (false == modelName.empty() && agentContext->modelRegistry
        && agentContext->modelRegistry->hasModel(modelName)) {
        agentContext->getSession(sessionId)->setModelName(modelName);
    }
}

std::string BaseAgent::getLanguage(std::string_view sessionId) const {
    if (agentContext) {
        return agentContext->getLanguage(sessionId);
    }
    return "en";
}

void BaseAgent::setLanguage(std::string_view language, std::string_view sessionId) {
    if (agentContext) {
        agentContext->setLanguage(language, sessionId);
    }
}

bool BaseAgent::isLanguageExplicit() const {
    return agentContext && agentContext->isLanguageExplicit();
}

void BaseAgent::collectAppendComponentInfo(std::vector<AppendComponentNotification>& notifications
) {
    // MCP 工具
    for (const auto& mcp : agentContext->appendComponentInfo.mcpTools) {
        notifications.push_back(AppendComponentNotification{
            .name         = mcp,
            .errorMessage = "",
            .type         = AppendComponentNotification::Type::Mcp,
            .success      = true,
        });
    }

    // Skill
    for (const auto& skill : agentContext->appendComponentInfo.skills) {
        notifications.push_back(AppendComponentNotification{
            .name         = skill,
            .errorMessage = "",
            .type         = AppendComponentNotification::Type::Skill,
            .success      = true,
        });
    }

    // Memory 文件
    for (const auto& memory : agentContext->appendComponentInfo.memoryFiles) {
        notifications.push_back(AppendComponentNotification{
            .name         = memory,
            .errorMessage = "",
            .type         = AppendComponentNotification::Type::Memory,
            .success      = true,
        });
    }

    // Agent 侧加载的插件 (数量 + 列表; success 反映 enabled 状态)
    if (agentContext->pluginManager && agentContext->pluginMount) {
        for (const auto& plugin :
             agentContext->pluginManager->listForMount(*agentContext->pluginMount)) {
            notifications.push_back(AppendComponentNotification{
                .name         = plugin.name,
                .errorMessage = plugin.enabled ? "" : "disabled",
                .type         = AppendComponentNotification::Type::Plugin,
                .success      = plugin.enabled,
            });
        }
    }

    // 加载失败的组件 (MCP 连接失败 / Skill 目录不存在 / Memory 文件不存在等;
    // 由各加载点在启动阶段写入, success=false + errorMessage)
    // - 保留记录不清空: 客户端可能多次拉取 (重连/重同步), 需保证响应一致
    for (const auto& failed : agentContext->appendComponentInfo.failedComponents) {
        notifications.push_back(failed);
    }
}

std::string BaseAgent::getCurrentModelName(std::string_view sessionId) const {
    return agentContext->getSessionCurrentModelName(sessionId);
}

asio::awaitable<BaseAgent::TurnResult> BaseAgent::runTurnAsync(
    std::string_view           sessionId,
    std::string_view           userInput,
    std::shared_ptr<SessionIO> io, // 会话输出口
    std::string_view           modelName,
    std::vector<MediaAttachment> attachments,
    std::string_view           inputSource
) {
    TurnRequest request;
    request.sessionId   = std::string{sessionId};
    request.inputMode   = TurnRequest::InputMode::UserText;
    request.userInput   = std::string{userInput};
    request.attachments = std::move(attachments);
    request.inputSource = std::string{inputSource};
    request.modelName   = std::string{modelName};
    // 主轮次无 IO 端点的 headless 调用保持原行为: 不写提示行
    // (展示历史的用户行、助手行、工具行照常写入)
    request.writeDisplayTips = io != nullptr;
    request.io               = std::move(io);
    auto outcome             = co_await runSessionTurnAsync(std::move(request));
    co_return outcome.result;
}

namespace {

/// 取会话在图检查点里保存的中断 graphData (没有时返回空 json)
/// - 内存里已有该会话的 graphData 时不算 (那是本进程内的状态, 不走检查点恢复)
/// - 图状态快照按 neograph `GraphState::serialize` 的结构存放: `channels.<名字>.value`
utilxx_base::Json savedInterruptGraphData(
    const std::shared_ptr<agentxx::agent::AgentContext>& agentContext,
    const neograph::graph::GraphEngine*                  enginePtr,
    std::string_view                                     sessionId
) {
    if (!agentContext || !agentContext->middlewareHandleContext || enginePtr == nullptr) {
        return {};
    }
    if (agentContext->middlewareHandleContext->hasSessionGraphData(sessionId)) {
        return {};
    }
    auto state = enginePtr->get_state(std::string{sessionId});
    if (!state.has_value() || !state->is_object() || !state->contains("channels")) {
        return {};
    }
    const auto& channels = state->at("channels");
    const auto  key      = agentxx::middleware::MiddlewareContext::channel_savedGraphData;
    if (!channels.is_object() || !channels.contains(key)) {
        return {};
    }
    const auto& entry = channels.at(key);
    if (!entry.is_object() || !entry.contains("value")) {
        return {};
    }
    auto data = agentxx::util::fromNeographJson(entry.at("value"));
    if (!data.is_object()) {
        return {};
    }
    return data;
}

} // namespace

asio::awaitable<BaseAgent::TurnOutcome> BaseAgent::resumeInterruptedTurnAsync(
    std::string_view           sessionId,
    std::shared_ptr<SessionIO> io
) {
    TurnRequest request;
    request.sessionId = std::string{sessionId};
    request.inputMode = TurnRequest::InputMode::Resume;
    // 主轮次无 IO 端点的 headless 调用保持原行为: 不写提示行
    request.writeDisplayTips = io != nullptr;
    request.io               = std::move(io);
    co_return co_await runSessionTurnAsync(std::move(request));
}

bool BaseAgent::hasInterruptedTurn(std::string_view sessionId) const {
    return savedInterruptGraphData(agentContext, engine.get(), sessionId).is_object();
}

asio::awaitable<BaseAgent::TurnOutcome> BaseAgent::runSessionTurnAsync(TurnRequest request) {
    TurnOutcome outcome;
    const auto& sessionId = request.sessionId;

    auto session = co_await agentContext->getSessionAsync(sessionId);
    if (!session) {
        outcome.result.hasError     = true;
        outcome.result.errorMessage = "session is unavailable";
        co_return outcome;
    }
    session->bindIoThread();
    session->assertIoThread();

    // 本轮统计清零: 轮末的统计提示只报本轮用量与上下文压缩次数
    if (session->contextStats) {
        session->contextStats->turnUsage            = {};
        session->contextStats->turnCompactionCount = 0;
    }

    // 重启恢复中断: 图检查点里存着上次中断时的 graphData 时, 本轮跳过首跑直接进入
    // 中断处理循环 (重新询问还没处理的中断并 resume)
    // - 在轮次开始的各种登记之前判定: 恢复模式没有可恢复的状态时直接返回, 不留下一轮的痕迹
    const auto savedGraphData  = savedInterruptGraphData(agentContext, engine.get(), sessionId);
    const bool resumeInterrupt = savedGraphData.is_object();
    if (resumeInterrupt) {
        agentContext->middlewareHandleContext->setGraphDataFromState(savedGraphData, sessionId);
    }
    if (request.inputMode == TurnRequest::InputMode::Resume && !resumeInterrupt) {
        XX_LOGW(
            "resume turn requested, but session `{}` has no saved interrupt state",
            sessionId
        );
        outcome.result.hasError     = true;
        outcome.result.errorMessage = "no interrupted turn to resume";
        co_return outcome;
    }

    // 受检会话模块（verify::SessionModule）：轮次与步骤由 AgentRunner::run 开与收，
    // 这里只负责出错/取消的轮次作废写入代次

    // 插件轮次边界: 每轮开始先清理上一轮遗留的待移除中间件 (异常路径残留自愈),
    // 再登记本轮进行中 (供 disable 立即/延迟生效判定)
    if (agentContext->pluginMount) {
        agentContext->pluginMount->flushPendingCleanup();
        agentContext->pluginMount->onTurnBegin();
    }

    // 会话总线: 子代理可能已按 HIL 策略在外部设好, 已有就复用
    if (!session->bus) {
        session->bus
            = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
    }
    if (request.io) {
        request.io->registerSessionBus(session->bus);
    }
    // io 为空 = headless (内部路径与子代理): 不推实时增量, 展示历史仍写入会话
    session->io = std::move(request.io);

    auto ioPtr = session->io;

    // 关键指标: 轮次开始 (首 token 延迟的计时起点)
    if (agentContext->metrics) {
        agentContext->metrics->noteTurnStart();
    }

    // 基于 system_clock 记录开始时间，用于后续时长计算
    const auto startTime = std::chrono::system_clock::now();
    // 记录轮次开始时间 (毫秒, Unix 时间戳, 用于显示)
    const auto startTimeMs = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(startTime.time_since_epoch()).count()
    );

    const std::string agentName = agentContext->agentConfig
                                      ? agentContext->agentConfig->agentName
                                      : std::string{"Agentxx"};

    // 内建事件源: turn.start (给"等某一轮开始"的场景; 没人等就不建记录)
    if (request.publishTurnEvents) {
        auto turnStartValue = utilxx_base::Json{
            {"sessionId",   sessionId  },
            {"agentName",   agentName  },
            {"startedAtMs", startTimeMs},
        };
        publishHubValueIfWanted(
            agentContext,
            "agentxx.protect.event.turn.start",
            "agentxx.turn",
            std::move(turnStartValue)
        );
        if (agentContext->bus
            && agentContext->bus->hasListeners<events::EventAgentTurnStart>(
                events::Topic::AgentTurnStart
            )) {
            const std::string turnInput
                = request.inputMode == TurnRequest::InputMode::UserText ? request.userInput
                                                                        : std::string{};
            co_await agentContext->bus->publish(
                events::Topic::AgentTurnStart,
                events::EventAgentTurnStart{
                    .agentName = agentName,
                    .sessionId = sessionId,
                    .userInput = turnInput,
                }
            );
        }
    }
    // 产出增量事件的唯一出口: 经 EventBridge 分配会话级递增 seq 后 ioPtr->publish
    // 发往对端 (server 端点会缓冲并经 transport 转发 client; io 为 nullptr 的
    // headless 场景只写展示历史, 不发实时增量)
    auto eventBridge = std::make_shared<agentxx::events::EventBridge>(
        agentName,
        sessionId,
        agentContext,
        session,
        ioPtr,
        std::move(request.callback)
    );

    // 插入提示消息: 由 agent 线程追加到会话历史 (viewMessages) 并发送
    // InsertMessage WireDelta 通知 UI 追加对应消息。UI 端直接处理完整 ViewMessage,
    // 保证 viewMessages / Sync 恢复 / 持久化与展示内容一致。
    // - 内部路径与子代理 (无 IO 端点) 同样写入展示历史, 供后续查看会话内容
    auto insertMessageTip =
        [&](std::string text,
            ViewMessage::TipLevel level,
            int64_t startMs = 0,
            int64_t durMs = 0,
            std::optional<ViewMessage::TurnStats> turnStats = std::nullopt) {
            if (!request.writeDisplayTips) {
                return;
            }
            auto vm
                = ViewMessage::makeText(ViewMessage::Role::Tip, std::move(text), startMs, durMs);
            vm.tip->tipLevel = level;
            if (turnStats) {
                vm.tip->turnStats = std::move(turnStats);
            }
            vm.collapsed = true;
            vm.id        = session->appendViewMessage(vm);
            // 展示增量由提交后的日志派生：把这一条写出去，写成功才会发 InsertMessage
            session->flushViewMessages();
        };

    selectModel(sessionId, request.modelName);

    if (request.inputMode == TurnRequest::InputMode::UserText) {
        auto processedInput = std::string{request.userInput};
        utilxx_base::autoConvertToUtf8(processedInput);

        // 队列输入单条过长时的压缩 (判定与提示格式与 toolcall 输出压缩共用, 见
        // offloadShareStoreIfOversized): 原文存入会话 share store, LLM 上下文里只保留
        // 开头片段与取回提示 —— 一次粘贴超长内容 (日志/大文件) 不再直接把上下文占满,
        // 模型可用 `agentxx_share_store` 按行取回剩余内容
        // - 只改进入上下文的这份文本: 展示历史与 TurnStart 回显仍是完整原文
        //   (用户看到的是自己发的内容, 不该被悄悄改写)
        // - 阈值 <= 0 表示不压缩
        auto llmInput = processedInput;
        if (agentContext->agentConfig && agentContext->agentConfig->userInputSummaryLimitLength > 0) {
            auto offload = agentxx::util::offloadShareStoreIfOversized(
                agentContext,
                sessionId,
                agentxx::store::StoreNamespace::Input,
                processedInput,
                agentContext->agentConfig->userInputSummaryLimitLength
            );
            if (offload.offloaded) {
                XX_LOGI(
                    "User input offloaded to share store: session={} bytes={} storeRef={}",
                    sessionId,
                    processedInput.size(),
                    offload.ref.text()
                );
                llmInput = std::move(offload.text);
            }
        }

        // 附件按当前模型声明的输入能力投递 (`image_input` / `audio_input` / `video_input`):
        // - 没声明的类型上游通常整轮拒绝 (HTTP 400 "unknown content part" 一类),
        //   用户看到的是“发了附件之后机器人再没回过话”;
        // - 附件会被转成 base64 写进会话上下文, 之后每一轮请求都重发这一大段
        //   (单个视频可达数十 MB), 该会话从此不可用。
        // 因此不投, 只把“收到了什么、为什么没投、去改哪个配置”写进模型看到的那份正文 ——
        // 展示用的 `attachments` 保持完整, 客户端照旧显示附件卡片。
        // 三个开关立即取成值: 后面要跨 co_await 用, 不能留着指向模型注册表的引用
        bool takesImage = false;
        bool takesAudio = false;
        bool takesVideo = false;
        {
            const auto& currentModelCfg = agentContext->getSessionCurrentModelConfig(sessionId);
            takesImage                  = currentModelCfg.imageInput;
            takesAudio                  = currentModelCfg.audioInput;
            takesVideo                  = currentModelCfg.videoInput;
        }
        auto takesMedia = [takesImage, takesAudio, takesVideo](MediaType type) {
            return mediaInputEnabled(type, takesImage, takesAudio, takesVideo);
        };

        // 附件逐项准备后分流: 能直接给上游的进 image/audio/video_urls, 其余的按下表计数
        // - 准备 = 本体读本地文件转 Base64 (免除客户端二次下载上传中转) + 问一次
        //   `agentxx.agent.media.prepare`: 插件要转格式就换掉路径, 没插件就按扩展名原样发
        // - 只接受能直接给上游的形式: Base64 Data URL 或 http(s) 地址。本地路径原样
        //   放进 image_urls 会被上游直接拒 (HTTP 400 "media[0].url must use the http or
        //   https scheme"), 整轮失败
        utilxx_base::Json imgUrls   = utilxx_base::Json::array();
        utilxx_base::Json audioUrls = utilxx_base::Json::array();
        utilxx_base::Json videoUrls = utilxx_base::Json::array();
        if (!request.attachments.empty()) {
            MediaSkipCounts skipped;
            auto*           pool = agentContext->threadPool.get();
            // 跨 co_await 用: 当场取成值, 不留指向模型注册表的引用
            std::string providerKind;
            {
                const auto& modelCfg = agentContext->getSessionCurrentModelConfig(sessionId);
                providerKind         = modelCfg.type;
            }
            MediaPrepareParams params{
                .agentId      = agentContext->agentId,
                .sessionId    = std::string{sessionId},
                .model        = agentContext->getSessionCurrentModelName(sessionId),
                .providerKind = std::move(providerKind),
                .purpose      = "user-input",
            };
            for (auto& att : request.attachments) {
                // 模型未声明该类型: 连文件都不读 (base64 白读一遍也投不上去)
                if (!takesMedia(att.type)) {
                    switch (att.type) {
                        case MediaType::Image:
                            ++skipped.image;
                            break;
                        case MediaType::Audio:
                            ++skipped.audio;
                            break;
                        case MediaType::Video:
                            ++skipped.video;
                            break;
                    }
                    continue;
                }
                auto prepared = co_await prepareMediaAttachment(
                    &agentContext->mediaPoints,
                    params,
                    std::move(att),
                    pool
                );
                att = std::move(prepared.attachment);

                const bool hasDataUrl = !att.dataUrl.empty();
                const bool isRemote
                    = att.pathOrUrl.starts_with("http://") || att.pathOrUrl.starts_with("https://");
                if (!prepared.usable || (!hasDataUrl && !isRemote)) {
                    const std::string name
                        = !att.displayName.empty() ? att.displayName : att.pathOrUrl;
                    const std::string reason = prepared.dropReason.empty()
                                                      ? std::string{"读取失败"}
                                                      : prepared.dropReason;
                    XX_LOGW(
                        "[base_agent] attachment '{}' cannot be sent upstream: {} ({} bytes)",
                        name,
                        reason,
                        att.sizeBytes
                    );
                    ++skipped.dropped;
                    if (skipped.dropReasons.size() < 3) {
                        skipped.dropReasons.push_back(fmt::format("{}: {}", name, reason));
                    }
                    continue;
                }
                const auto& url = hasDataUrl ? att.dataUrl : att.pathOrUrl;
                switch (att.type) {
                    case MediaType::Image:
                        imgUrls.push_back(url);
                        break;
                    case MediaType::Audio:
                        audioUrls.push_back(url);
                        break;
                    case MediaType::Video:
                        videoUrls.push_back(url);
                        break;
                }
            }
            // 跳过原因写进模型看到的那份正文: 它由此知道附件没送到, 不会当成看过了
            if (skipped.total() > 0) {
                const std::string what = describeSkippedMedia(skipped);
                llmInput              += fmt::format("\n[Unsupport media] {}", what);
                XX_LOGW(
                    "[base_agent] session {} has {} media attachment(s) not delivered: {}",
                    sessionId,
                    skipped.total(),
                    what
                );
            }
        }

        auto userMsgJson = utilxx_base::Json{
            {"role",    "user"  },
            {"content", llmInput},
        };
        if (!imgUrls.empty()) {
            userMsgJson["image_urls"] = std::move(imgUrls);
        }
        if (!audioUrls.empty()) {
            userMsgJson["audio_urls"] = std::move(audioUrls);
        }
        if (!videoUrls.empty()) {
            userMsgJson["video_urls"] = std::move(videoUrls);
        }

        // 展示历史 (ViewMessage) 与 LLM 上下文 (原始 json) 分集维护:
        // 历史用于 client 同步/展示, 上下文仅用于调用 LLM API
        // - 附带开始时间戳: 会话列表的 lastActiveMs 依赖此值 (持久化 meta),
        //   无时间戳时列表无法显示活动时间
        auto userViewMsg = ViewMessage::makeText(
            ViewMessage::roleOfInputSource(request.inputSource),
            processedInput,
            startTimeMs
        );
        userViewMsg.attachments = request.attachments;
        // 来源标记 (事件中心投递的事件输入): 角色随之变成 Role::Event (折叠展示),
        // 在 LLM 上下文里它仍是 user 消息 (下方 appendMessages 不变)
        userViewMsg.source   = std::string{request.inputSource};
        const auto userMsgId = session->appendViewMessage(userViewMsg);
        userViewMsg.id       = userMsgId;
        {
            // 用户消息写入会话上下文 (唯一权威): 图状态不再持有 messages 通道,
            // 引擎运行期间节点直接从会话读取上下文
            neograph::ChatMessage userMsg;
            auto                  neoJson = agentxx::util::toNeographJson(userMsgJson);
            neograph::from_json(neoJson, userMsg);
            session->appendMessages({std::move(userMsg)}, false);
        }

        // 用户输入已进入上下文: 立即写入磁盘 (用户输入属"事实", 不能让
        // "用户已看到自己的消息、磁盘上却没有" 的窗口存在)
        session->persistNow("user-input");
    } else if (request.inputMode == TurnRequest::InputMode::Messages) {
        // 消息列表模式 (内部路径与子代理): 展示历史按需追加 user 行, 再替换 LLM 上下文
        // - 同上下文子代理共享父会话 id 且转发整段前缀, 不重复追加父会话的消息
        if (request.appendUserViewMessages) {
            bool appended = false;
            for (const auto& msg : request.messages) {
                if (msg.role != "user" || msg.content.empty()
                    || agentxx::util::isVisuallyBlank(msg.content)) {
                    continue;
                }
                auto vm
                    = ViewMessage::makeText(ViewMessage::Role::User, msg.content, startTimeMs);
                session->appendViewMessage(std::move(vm));
                appended = true;
            }
            if (appended) {
                session->flushViewMessages();
            }
        }
        // 上下文播种: 直接写入会话 (唯一权威), 图状态不再保存 messages 通道
        session->replaceMessages(std::move(request.messages), false);
    }

    // 记录轮次开始: 重置轮级 LLM API 平均生成速度 (token/s) 统计
    eventBridge->handleTurnStart();

    // 用户行的 InsertMessage 在展示历史写入生效时已经发出（见 ViewHistory 的增量回调，
    // 附件只留元数据、dataUrl 不入增量）；紧接着发轮次标记 (turn_start):
    // - 顺序固定为"先整条, 后标记": 插件通道 (PluginChannelAgentIO) 需要从这条行里
    //   取 TURN_START.text / attachments
    eventBridge->emitDelta(WireDelta{
        .startTimeMs = startTimeMs,
        .type        = WireDelta::Type::TurnStart,
    });

    // 取消令牌: 调用方给了就复用 (内部路径与子代理按各自来源传入), 否则本轮新建
    auto cancelToken = request.cancelToken
                           ? request.cancelToken
                           : std::make_shared<neograph::graph::CancelToken>();
    outcome.cancelToken = cancelToken;
    session->setCancelToken(cancelToken);
    // 插件在自己线程上查 `is_canceled` 时读这份快照 (不能同步等 IO)
    if (agentContext && agentContext->sessionCancelSnapshot) {
        agentContext->sessionCancelSnapshot->bind(sessionId, cancelToken);
    }

    // 中断等待超时: 调用方可指定 (子代理沿用父会话 IO 配置), 否则由 AgentRunner
    // 读取会话 IO 端点配置, <=0 不限制

    // llm callback: 由 EventBridge 统一处理 GraphEvent -> 会话增量 WireDelta/历史/总线发布
    auto eventCallback = eventBridge->makeCallback();
    auto cfg           = neograph::graph::RunConfig{
                  .thread_id = std::string{sessionId},
        // 上下文不再经图状态播种: 节点直接读会话 (会话为唯一权威)
                  .input     = neograph::json::object(),
                  .max_steps = 1 << 30,
        // StreamMode 说明:
        // - VALUES (每 super-step `__state__` 完整状态事件) 无人处理: EventBridge
        //   只处理 message_tip / messages, 而上下文已不在图状态里, 去掉后每步
        //   少一次整段状态序列化
                  .stream_mode = neograph::graph::StreamMode::EVENTS | neograph::graph::StreamMode::TOKENS
                       | neograph::graph::StreamMode::UPDATES,
                  .cancel_token = cancelToken,
        // 固定 false, 不随 isFirstMsg 变化:
        // - 引擎 checkpoint 仅进程内存活 (InMemorySingleCheckpointStore),
        //   真重启后无 checkpoint, 该标志无效
        // - 同进程内端点重建 (客户端重连/切换回会话) 时引擎仍有该线程
        //   checkpoint, 若为 true 会先 restore (旧 checkpoint 里的控制通道)
        //   再继续执行, 与当前会话控制数据不一致
        // - 中断恢复走 AgentRunner 的 initialResult/resume_async 路径, 不依赖本标志
                  .resume_if_exists = false,
    };

    co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            // 统一的 "运行 + 中断处理 + 恢复" 循环 (与子代理共用 AgentRunner):
            // - 语义与旧内联循环完全一致 (checkpoint 持久化 / tempMessages 恢复 /
            //   MessageTip / IO 端点 HIL 超时)
            // - 委派经 ctx->bus 请求 service.subagent (主程序 registerServer), 不限制超时
            std::optional<neograph::graph::RunResult> recovered;
            if (resumeInterrupt) {
                // 程序重启恢复中断: 跳过首跑, 从恢复的 graphData 重建中断结果,
                // 直接进入中断处理循环 (重新处理可能未完成的中断并 resume)
                neograph::graph::RunResult r;
                r.interrupted = true;
                r.interrupt_node
                    = agentContext->middlewareHandleContext->getGraphDataItemValue<std::string>(
                        sessionId,
                        agentxx::middleware::MiddlewareContext::graphDataKey_interruptNode
                    );
                r.interrupt_value = agentxx::util::toNeographJson(
                    agentContext->middlewareHandleContext->getGraphDataItemValue<utilxx_base::Json>(
                        sessionId,
                        agentxx::middleware::MiddlewareContext::graphDataKey_interruptValue
                    )
                );
                recovered = std::move(r);
            }

            auto runnerOutcome = co_await AgentRunner{}.run(
                agentContext,
                engine.get(),
                sessionId,
                std::move(cfg),
                cancelToken,
                AgentRunner::Hooks{
                    .eventCallback = eventCallback,
                    .onBeforeResume = nullptr,
                    .onRunResult =
                        [&](neograph::graph::RunResult& result, std::string_view) {
                            if (request.captureFullResult) {
                                outcome.fullResult = result;
                            }
                        },
                    .hilTimeout = request.hilTimeout,
                },
                recovered
            );
            outcome.result.interrupted = runnerOutcome.interrupted;
            outcome.unresolvedInterrupt = runnerOutcome.unresolvedInterrupt;
            outcome.interruptNode       = runnerOutcome.interruptNode;

            co_return true;
        },
        [&](std::string errmsg) -> asio::awaitable<bool> {
            XX_LOGE("Agent Session Response failed: {}", errmsg);
            outcome.result.hasError     = true;
            outcome.result.errorMessage = std::move(errmsg);
            // 错误提示: agent 线程插入会话历史并通知 UI
            insertMessageTip(outcome.result.errorMessage, ViewMessage::TipLevel::Error);
            co_return true;
        },
        [&](std::string& errmsg) -> std::optional<bool> {
            XX_LOGI("Agent Session Canceled: {}", errmsg);
            outcome.result.hasError     = true;
            outcome.result.canceled     = true;
            outcome.result.errorMessage = "Canceled by user";
            // 取消提示: agent 线程插入会话历史并通知 UI
            insertMessageTip("[Cancel Request]", ViewMessage::TipLevel::Info);
            return true;
        },
        // 传入取消令牌: engine 内未被转换的 operation_aborted (asio 取消信号)
        // 按取消语义处理, 确保 TurnResult 报告 "Canceled by user" 而非普通错误
        cancelToken
    );

    if (outcome.result.hasError) {
        // 出现异常/取消时: 上下文以会话为唯一权威, 不随图状态回滚 —— 节点在抛出前
        // 已写入会话的消息 (部分完成的 tool 结果 / 回退提示) 依然保留, 这里只需
        // 把当前上下文写入磁盘 (轮末权威保存), 不再需要从快照写回的恢复逻辑
        XX_LOGD(
            "Turn ended with error; keep session LLM context ({}) as authoritative",
            session->messagesCount()
        );
    }

    engine->update_state(std::string{sessionId}, [&](neograph::graph::GraphState& state) {
        // 中断已经处理完成，清理 graphData
        state.remove(agentxx::middleware::MiddlewareContext::channel_savedGraphData);
    });

    // 计算轮次持续时间
    const auto durationMs
        = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now() - startTime
        )
                                   .count());

    // - 取走过本轮 LLM API 平均生成速度 (token/s), 同时填入 TurnEnd WireDelta 与
    // 轮次统计系统提示
    const double turnTps = eventBridge->takeTurnTps();

    // 轮末收尾: 定稿当前流式段 (取消/出错的半截内容也走这条: 可见则进历史并写入磁盘)
    // - 必须在 persistNow("turn-end") 之前, 保证直播槽不残留到下一轮、
    //   定稿行与上下文一起写入磁盘
    eventBridge->finishTurn();

    // 轮次统计系统提示: 由 agent 线程插入会话历史并发送 WireDelta (原由 UI 端
    // 在 TurnEnd 时自行构造)
    // - 结构化数据写进 tip->turnStats: 模型名、本轮平均速度、本轮 token 用量与
    //   上下文压缩次数; 展示端据此特化渲染 (TUI 折叠显示单行摘要, 展开显示多行)
    // - text 保留基础数值的单行摘要 (模型 · 速度 · 耗时 · 时间), 供不认识 turnStats 的对端显示
    // - 必须在 flushViewMessages 之前插入, 确保提示消息写入磁盘持久化到 SQLite
    ViewMessage::TurnStats turnStats;
    turnStats.modelName = agentContext->getSessionCurrentModelName(sessionId);
    turnStats.tps       = turnTps;
    if (session->contextStats) {
        const auto& usage            = session->contextStats->turnUsage;
        turnStats.promptTokens       = usage.promptTokens;
        turnStats.completionTokens   = usage.completionTokens;
        turnStats.totalTokens        = usage.totalTokens;
        turnStats.cachedPromptTokens = usage.cachedPromptTokens;
        turnStats.compactionCount    = session->contextStats->turnCompactionCount;
    }
    // 先拼摘要再传入: 与 std::move(turnStats) 分开两个语句, 避免同一次调用里
    // 参数求值顺序不确定导致摘要读到已移走的字段
    const std::string turnStatsText
        = viewMessageTurnStatsSummary(turnStats, startTimeMs, durationMs);
    insertMessageTip(
        turnStatsText,
        ViewMessage::TipLevel::Info,
        startTimeMs,
        durationMs,
        std::move(turnStats)
    );

    // 内建事件源: turn.end + 轮末补入下一轮
    // - turn.end: 等"某一轮结束"的场景 (串起多轮 / 主↔子协作)
    // - 轮末补入下一轮: 落在最后一次 modelcall 之后的 next-step 输入提升为下一轮输入,
    //   否则它会一直躺在待注入队列里等人开轮 (见 rolloverLeftoverNextStepInputs)
    if (request.publishTurnEvents) {
        std::string closeReason
            = outcome.result.hasError
                  ? (outcome.result.canceled ? "Canceled" : "failed")
                  : (outcome.result.interrupted ? "interrupted" : "completed");
        auto turnEndValue = utilxx_base::Json{
            {"sessionId",   sessionId                },
            {"hasError",    outcome.result.hasError   },
            {"interrupted", outcome.result.interrupted},
            {"durationMs",  durationMs               },
            {"reason",      std::move(closeReason)   },
        };
        publishHubValueIfWanted(
            agentContext,
            "agentxx.protect.event.turn.end",
            "agentxx.turn",
            std::move(turnEndValue)
        );
        if (agentContext->bus
            && agentContext->bus->hasListeners<events::EventAgentTurnEnd>(
                events::Topic::AgentTurnEnd
            )) {
            co_await agentContext->bus->publish(
                events::Topic::AgentTurnEnd,
                events::EventAgentTurnEnd{
                    .agentName    = agentName,
                    .sessionId    = sessionId,
                    .hasError     = outcome.result.hasError,
                    .errorMessage = outcome.result.errorMessage,
                }
            );
        }
    }
    rolloverLeftoverNextStepInputs(session, sessionId);

    // 持久化 LLM 上下文消息 (每轮结束时整表替换, 供重启恢复会话)
    // - 持久化回调内部捕获异常, 失败仅记日志, 不影响本轮结果
    // - 轮内已由 EventBridge 按消息结算节流写入磁盘 (requestSaveLlmMessages),
    //   此处为权威终态同步; 进程中途被杀最多丢一个节流窗口 (<3s) 的增量
    // 轮次终态: 上下文 + 展示历史立即写入磁盘 (轮次终态属"事实")
    session->persistNow("turn-end");

    eventBridge->emitDelta(WireDelta{
        .startTimeMs = startTimeMs,
        .durationMs  = durationMs,
        .tps         = turnTps,
        .type        = WireDelta::Type::TurnEnd,
    });

    // checkpoint store 采用 InMemorySingleCheckpointStore, save 时自动淘汰
    // 该 session 的历史 checkpoint, 轮末无需额外裁剪

    // 插件轮次结束: 正常路径登记轮次退出 (异常路径下轮开始时自愈)
    if (agentContext->pluginMount) {
        agentContext->pluginMount->onTurnEnd();
    }

    // 关键指标: 轮次终态 (正常/出错/取消/中断) 与总耗时
    if (agentContext->metrics) {
        using agentxx::util::KeyMetrics;
        KeyMetrics::TurnOutcome turnOutcome = KeyMetrics::TurnOutcome::Completed;
        if (outcome.result.hasError) {
            turnOutcome = outcome.result.canceled ? KeyMetrics::TurnOutcome::Canceled
                                                  : KeyMetrics::TurnOutcome::Failed;
        } else if (outcome.result.interrupted) {
            turnOutcome = KeyMetrics::TurnOutcome::Interrupted;
        }
        agentContext->metrics->noteTurnEnd(turnOutcome, durationMs);
    }

    // 受检会话模块: 出错/取消的轮次作废当前写入代次
    // (正常收尾的结束步骤与结束轮次在 AgentRunner::run 里)
    if (outcome.result.hasError) {
        session->sessionModule().cancel();
        syncSessionWriterEpoch(
            (agentContext && agentContext->sessions) ? agentContext->sessions->sessionStore
                                                    : nullptr,
            sessionId,
            *session
        );
    }

    co_return outcome;
}

BaseAgent::~BaseAgent() {
    engine = nullptr;
}

/// 分阶段关闭
///
/// 顺序: ① 停止受理新输入 → ② 取消并等待后台任务结束 → ③ 关闭插件 → ④ 刷盘。
/// - **不等待当前轮次结束**: 轮次是调用方 await 的受控工作, 等待会把退出时间拖到
///   工具执行结束 (人工核定的结论);
/// - ② 只等"短后台任务"(事件发布/进度通知一类), 它们通常已经结束, 实际等待接近 0;
/// - ③ 沿用既有的插件关闭约定 (stop → lease 归零 → destroy/dlclose);
/// - ④ 对每个会话立即写入磁盘 (上下文 + 展示历史), 避免"退出丢最后一批消息"。
/// 总时长受 `timeout` 约束; 任一步失败记日志并继续后续步骤 (关闭要尽量做完)。
asio::awaitable<bool> BaseAgent::shutdownAsync(std::chrono::milliseconds timeout) {
    if (!agentContext) {
        co_return true;
    }
    const auto begin       = std::chrono::steady_clock::now();
    auto       remainingMs = [&]() -> std::chrono::milliseconds {
        const auto used = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begin
        );
        return (used >= timeout) ? std::chrono::milliseconds{0} : (timeout - used);
    };

    // ---- ① 停止受理新输入 (不等待当前轮次) ----
    agentContext->markShuttingDown();
    // 事件中心: 先取消本 agent 上的异步子代理作业 (它们收尾时还要发结果事件),
    // 再关闭事件中心 (关闭后投递一律丢弃并计数)
    // - 事件记录不持久化, 生产者都绑在进程上
    if (auto host = agentContext->host.lock(); host) {
        const auto Canceled = host->asyncWork().cancelByCreator(agentContext);
        if (Canceled > 0) {
            XX_LOGI("shutdown stage 1/4: cancel {} async work(s)", Canceled);
        }
    }
    if (agentContext->eventHub) {
        if (agentContext->eventHubOwned) {
            agentContext->eventHub->closeAll("shutdown");
        } else if (agentContext->sessions) {
            // 借用父/根的事件中心: 只取消本上下文各会话分组的等待
            // (主程序约定 groupKey = session:<sessionId>, 见 EventTarget::groupKey)
            size_t canceled = 0;
            for (const auto& [sessionId, session] : agentContext->sessions->all()) {
                (void)session;
                canceled += agentContext->eventHub->cancelWaitsOfGroup(
                    agentxx::events::sessionGroupKey(sessionId),
                    "shutdown"
                );
            }
            if (canceled > 0) {
                XX_LOGI("shutdown stage 1/4: cancel {} event wait(s) in shared hub", canceled);
            }
        }
    }
    XX_LOGI("shutdown stage 1/4: stop accepting new input");

    // ---- ② 取消并等待后台任务结束 ----
    if (agentContext->taskScope) {
        const size_t pendingBefore = agentContext->taskScope->pending();
        const size_t Canceled      = agentContext->taskScope->cancelAll();
        bool         idle          = true;
        if (pendingBefore > 0) {
            // awaitIdle 用当前协程的 executor 轮询等待 (任务本身跑在 agent io 线程上)
            idle = co_await agentContext->taskScope->awaitIdle(remainingMs());
        }
        XX_LOGI(
            "shutdown stage 2/4: background tasks pending={} Canceled={}{}",
            pendingBefore,
            Canceled,
            idle ? "" : " (some still running after timeout)"
        );
    }

    // ---- ③ 关闭插件 ----
    bool pluginsClosed = true;
    if (agentContext->pluginManager) {
        // stop 事务必须跑在插件管理器注册的 IO executor 上 (init 时绑定), 不能想当然
        // 用 ioCtx: 引擎在调用方 executor 上直跑, 独立自建的 ioCtx 可能从未 run();
        // 投递到那里会让 shutdownAsync 永久挂起。
        // 调用方可能来自任意 executor, 因此这里只借用管理器的 executor 执行事务。
        if (const auto& pluginEx = agentContext->pluginManager->ioExecutor()) {
            pluginsClosed = co_await asio::co_spawn(
                pluginEx,
                agentContext->shutdownPluginsAsync(remainingMs()),
                asio::use_awaitable
            );
        } else {
            pluginsClosed = co_await agentContext->shutdownPluginsAsync(remainingMs());
        }
        XX_LOGI(
            "shutdown stage 3/4: plugins closed={}{}",
            pluginsClosed,
            pluginsClosed ? "" : " (instances keep context/dso, see CloseFailed)"
        );
    }

    // ---- ④ 刷盘: 每个会话立即写入磁盘 (上下文 + 展示历史) ----
    // 会话状态只在 agent io 线程访问: 借插件管理器在 init 时记录的 io executor
    // 执行 (与关闭约定同一线程); 未绑定时用当前 executor (子代理场景由调用方驱动)
    size_t flushed = 0;
    if (agentContext->sessions) {
        auto flushAll = [this]() -> asio::awaitable<size_t> {
            size_t count = 0;
            for (const auto& [sessionId, session] : agentContext->sessions->all()) {
                if (!session) {
                    continue;
                }
                const bool ok = agentxx::util::catchError<bool>(
                    [&]() -> bool {
                        session->persistNow("shutdown");
                        return true;
                    },
                    [&](std::string errmsg) -> bool {
                        XX_LOGW("shutdown: persist session `{}` failed: {}", sessionId, errmsg);
                        return false;
                    }
                );
                if (ok) {
                    count++;
                }
            }
            co_return count;
        };
        if (agentContext->pluginManager && agentContext->pluginManager->ioExecutor()) {
            flushed = co_await asio::co_spawn(
                agentContext->pluginManager->ioExecutor(),
                flushAll(),
                asio::use_awaitable
            );
        } else {
            flushed = co_await flushAll();
        }
    }
    XX_LOGI("shutdown stage 4/4: flushed {} session(s)", flushed);

    co_return pluginsClosed;
}

neograph::graph::GraphEngine* BaseAgent::getEngine() {
    return engine.get();
}

std::shared_ptr<AgentContext> BaseAgent::getContext() {
    return agentContext;
}

std::string BaseAgent::buildSystemPrompt(std::string_view sessionId) const {
    if (!agentContext) {
        return "";
    }
    return agentContext->buildSystemPrompt(sessionId);
}

asio::awaitable<BaseAgent::SimpleRunResult> BaseAgent::runInternalAsync(
    std::string_view                              sessionId,
    std::vector<neograph::ChatMessage>            messages,
    neograph::graph::GraphStreamCallback          callback,
    std::string_view                              modelName,
    bool                                          cleanupAfter,
    std::shared_ptr<neograph::graph::CancelToken> cancelToken
) {
    std::string oss;
    // 统一的 LLM_TOKEN 收集 + 原样转发 callback
    auto wrappedCb = [callback, &oss](const neograph::graph::GraphEvent& ev) {
        if (ev.type == neograph::graph::GraphEvent::Type::LLM_TOKEN) {
            try {
                if (ev.data.is_string()) {
                    oss += ev.data.get<std::string>();
                } else if (ev.data.is_object()) {
                    neograph::ChatStreamChunk ch;
                    neograph::from_json(ev.data, ch);
                    // 生成阶段标记 (见 protocol/provider_common.h): 不是模型输出文本,
                    // 不参与正文累积 (否则工具名等标记会被拼进结果)
                    if (ch.type != neograph::ChatStreamChunk::TYPE_THINKING
                        && !agentxx::protocol::chunk_type::isStatusChunk(ch.type)) {
                        oss += ch.data;
                    }
                }
            } catch (const std::exception& e) {
                XX_LOGW("[agent] stream chunk parse failed: {}", e.what());
            }
        }
        if (callback) {
            callback(ev);
        }
    };

    // 走统一轮次核心: 与会话主轮次、子代理共用 AgentRunner / EventBridge / 会话总线 /
    // 取消登记 / 轮次事件 / 指标; 这里只保留正文收集与清理语义
    TurnRequest request;
    request.sessionId              = std::string{sessionId};
    request.inputMode              = TurnRequest::InputMode::Messages;
    request.messages               = std::move(messages);
    request.appendUserViewMessages = true;
    request.modelName              = std::string{modelName};
    request.callback               = wrappedCb;
    request.cancelToken            = std::move(cancelToken);
    request.captureFullResult      = true;
    auto outcome                   = co_await runSessionTurnAsync(std::move(request));

    if (cleanupAfter) {
        // 单次会话 (训练评估等): 会话与中间件 / 提示词持有的会话数据一并释放
        if (agentContext->middlewareHandleContext) {
            agentContext->middlewareHandleContext->cleanupSession(std::string{sessionId});
        }
        // 提示词段落的会话文本一并释放 (按会话持有的来源文本会随会话累积)
        if (agentContext->promptSources) {
            agentContext->promptSources->dropSession(sessionId);
        }
        if (agentContext->sessions) {
            agentContext->sessions->remove(sessionId);
        }
        // 会话移除: 权限组里的策略覆盖与创建者关系一并清掉
        if (agentContext->permissionGroup) {
            agentContext->permissionGroup->forgetSession(sessionId);
        }
    }

    if (outcome.result.hasError) {
        // 保持原语义: 取消与普通错误都向外抛, 由 A2A / ACP / 训练外层统一处理
        if (outcome.result.canceled) {
            throw neograph::graph::CancelledException(outcome.result.errorMessage);
        }
        throw std::runtime_error{outcome.result.errorMessage};
    }
    if (outcome.unresolvedInterrupt) {
        throw std::runtime_error{fmt::format(
            "run interrupted at node `{}` (interrupt not handled)",
            outcome.interruptNode
        )};
    }
    SimpleRunResult runResult;
    runResult.content = std::move(oss);
    if (outcome.fullResult.has_value()) {
        runResult.fullResult = std::move(*outcome.fullResult);
    }
    co_return runResult;
}

asio::awaitable<std::string> BaseAgent::runOverMsgsTurnAsync(
    std::string_view                                        sessionId,
    const std::vector<neograph::ChatMessage>&               messages,
    std::function<void(const neograph::graph::GraphEvent&)> callback,
    std::string_view                                        modelName,
    std::shared_ptr<neograph::graph::CancelToken>           cancelToken
) {
    neograph::graph::GraphStreamCallback cb;
    if (callback) {
        cb = [callback](const neograph::graph::GraphEvent& e) {
            callback(e);
        };
    }
    auto r = co_await runInternalAsync(
        sessionId,
        std::vector<neograph::ChatMessage>(messages),
        cb,
        modelName,
        false,
        std::move(cancelToken)
    );
    co_return r.content;
}

asio::awaitable<std::string> BaseAgent::runSingleInputAsync(
    std::string_view sessionId,
    std::string_view userInput,
    std::string_view systemPrompt,
    std::string_view modelName
) {
    std::vector<neograph::ChatMessage> messages;
    if (!systemPrompt.empty()) {
        messages.push_back(
            neograph::ChatMessage{.role = "system", .content = std::string{systemPrompt}}
        );
    }
    messages.push_back(neograph::ChatMessage{.role = "user", .content = std::string{userInput}});
    co_return co_await runOverMsgsTurnAsync(sessionId, messages, nullptr, modelName);
}

asio::awaitable<BaseAgent::SimpleRunResult> BaseAgent::runStreamTurnAsync(
    const std::vector<neograph::ChatMessage>& messages,
    std::string_view                          modelName
) {
    // 序号用本 agent 的成员: 同一进程里多个 agent 各自独立编号
    const auto ts        = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto sessionId = fmt::format("subagent_{}_{}", ts, ++runStreamSeq_);
    auto       r         = co_await runInternalAsync(
        sessionId,
        std::vector<neograph::ChatMessage>(messages),
        nullptr,
        modelName,
        true
    );
    co_return r;
}

} // namespace agent
} // namespace agentxx
