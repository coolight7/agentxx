#pragma once

#include "agentxx/agent/async_work_service.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/host_messaging.h"
#include "agentxx/agent/pending_interrupt.h"
#include "agentxx/agent/session_claims.h"
#include "agentxx/event/event_host.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/store/value_store.h"
#include "asio/awaitable.hpp"
#include "asio/io_context.hpp"
#include "pluginxx/runtime/plugin_thread.h"
#include "utilxx_base/json.h"
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx::events {
class EventBus;
} // namespace agentxx::events

namespace agentxx {
namespace control {
class ControlPlane;
} // namespace control

namespace agent {

class HostEndpoint;
struct EndpointConfig;

/// 一个已挂到容器上的根 (内置根或外部挂载根)
///
/// 与 `AgentNode` 的区别: `AgentNode` 是容器里的登记项 (含子代理), 本结构是
/// "这个根是怎么进来的"的记账 —— 归属者、是否内置根、子代理服务句柄, 用于
/// 按归属批量卸载与诊断。
struct MountedRoot {
    /// 根的 agentId (与 `AgentRegistry` 里的节点 id 相同)
    std::string agentId;
    /// 归属者 (插件名 / 主程序为空)
    std::string owner;
    /// 是否内置根 (进程自己那一个)
    bool primary = false;
    /// 本根全局总线上的子代理委派服务句柄 (卸载时注销)
    size_t subagentServerId = 0;
    /// 本根全局总线上的 agent 会话服务句柄 (run / cancel / query; 卸载时注销)
    size_t agentServiceRunId = 0;
    size_t agentServiceCancelId = 0;
    size_t agentServiceQueryId = 0;
    /// 根 agent
    std::shared_ptr<BaseAgent> agent;
};

/// 挂载一个根的参数
///
/// "根的配置"是 `AgentConfig` 级别的内容 (提示词/工具白名单/插件挂载策略),
/// 都在 agent 自己的上下文里 —— 本结构只管"怎么挂进容器"。
struct MountSpec {
    /// 根的 agentId
    /// - 空 = 生成 `ext:<owner>:<n>` (内置根固定用 `root`)
    std::string agentId;
    /// 归属者 (插件名; 按归属批量卸载); 空 = 主程序
    std::string owner;
    /// 是否内置根 (`attachRoot` 路径为 true)
    bool primary = false;
    /// 是否在本根总线上注册子代理委派服务
    /// - true (默认): 本根可用 `agentxx_agent_run` 建立 agent 会话, 用量记到本根会话
    /// - false: 本根不参与子代理委派 (预算仍然共享)
    bool registerSubagentService = true;
};

/// agent 节点容器中一个 agent 节点 (主 agent 与子 agent 完全平等)
/// - 每个节点持有独立的 BaseAgent 实例 (独立 AgentContext / engine /
///   SessionStore / 中间件栈), 节点间互不共享可变状态
/// - 生命周期归 AgentHost 所有: spawn 结束 / 取消 / 超时后由 agent 节点容器回收
struct AgentNode {
    /// agent 节点容器内全局唯一 id
    std::string agentId;
    /// agent 名称 (子代理为 spawn 模板名, 根为 agentName)
    std::string name;
    /// 父节点 id (空 = 根 agent)
    std::string parentAgentId;
    /// 本节点运行的任务 session id
    /// - 子代理 / 后台任务: 就是它跑的那一个会话 (后台任务 = `asyncId`)
    /// - 根: 为空 (根可驱动多个会话, 没有唯一的"任务会话")
    std::string sessionId;
    /// 嵌套深度 (根 = 0; 仅作展示, 节点容器不再限制嵌套深度)
    size_t depth = 0;
    /// 独立 agent 实例
    std::shared_ptr<BaseAgent> agent;
};

/// agent 节点容器内 agent 节点注册表
/// - 仅在 agent 节点容器 io 线程访问 (单线程无锁); 跨线程访问需 post 到 agent 节点容器 executor
class AgentRegistry {
public:

    std::shared_ptr<AgentNode> get(std::string_view agentId) const;
    bool                       contains(std::string_view agentId) const;
    void                       insert(std::shared_ptr<AgentNode> node);
    void                       remove(std::string_view agentId);
    size_t                     size() const;

    /// 列出以 parentAgentId 为父的全部节点
    std::vector<std::shared_ptr<AgentNode>> childrenOf(std::string_view parentAgentId) const;

    void clear();

private:

    std::map<std::string, std::shared_ptr<AgentNode>, std::less<>> nodes_;
};

/// agent 会话记录 (容器内一个持久的 agent 会话, 由 agentxx_agent_run 等工具建立)
///
/// - 一轮跑完后 agent 留在登记里, 同一 `agentSessionId` 的调用直接复用它
/// - 空闲超时或超过 LRU 上限时回收 (销毁 agent, 释放会话占用)
/// - 仅容器 io 线程访问
struct AgentSessionRecord {
    /// 会话 id (agentxx_agent_run 的 agentSessionId)
    std::string agentSessionId;
    /// 派生 agent 的节点 id (AgentRegistry 里的那条)
    std::string agentId;
    /// agent 模板名 (agent_type)
    std::string agentType;
    /// 创建者 agent 节点 id (父销毁级联用)
    std::string creatorAgentId;
    /// 创建者会话 id (会话存储与用量记账用)
    std::string creatorSessionId;
    std::shared_ptr<BaseAgent> agent;
    std::shared_ptr<Session>   session;
    /// 是否有一轮在跑 (含等待中断应答)
    bool running = false;
    /// 当前轮的取消令牌 (空闲时为空)
    std::shared_ptr<neograph::graph::CancelToken> cancelToken;
    /// 子代理会话存储根 (空 = 只在内存)
    std::string storeRoot;
    /// 最近的取消请求是否已作用于当前轮 (避免重复取消)
    bool cancelRequested = false;
    /// 收到恢复中断轮次的请求 (重启恢复出来的待处理中断被应答; 驱动循环空闲时处理)
    bool resumeRequested = false;
    /// 最近使用序号 (LRU 汰换看它)
    uint64_t useSeq = 0;
    /// 最近一次活动时刻 (空闲计时起点)
    std::chrono::steady_clock::time_point lastActive{};
    /// 最近一轮的结束原因 (与 Session::lastOutcome 一致)
    SessionTurnOutcome lastOutcome = SessionTurnOutcome::None;
    /// 最近一轮的错误说明 (成功时为空)
    std::string lastError;
    /// 最近一轮的助手回复正文 (没有时为空)
    std::string lastReplyText;
    /// 登记在 Session::inputSink 上的输入入口 (保持对象存活)
    std::shared_ptr<SessionInputSink> sink;

    /// 等轮次跑完的调用 (驱动循环退出时逐个唤醒)
    using Waiter = asio::experimental::concurrent_channel<void(utilxx_base::AsioErrorCode, int)>;
    std::vector<std::shared_ptr<Waiter>> waiters;
};

/// AgentHost: 进程级 agent 节点容器
/// - 所有 agent (主 agent、挂载根与子代理) 平等: 统一构造/注册/回收, 经 HostBus 交互
/// - 支持**多个根**: 内置根 (`root`) + 外部挂载根 (如插件自建的"QQ 群助手")
///   各自持有独立 `AgentConfig` (提示词/工具白名单/插件挂载策略), 会话互不影响
/// - 持有共享 ioCtx / threadPool / HostBus (多 agent 共享基础设施, 避免
///   每个 agent 各自创建线程池)
/// - 子代理委派 (service.subagent / service.subagent.batch) 由本容器在各根全局总线
///   上 registerServer: 派生的是独立 agent (不再复用父 AgentContext/subgraph)
/// - 生命周期: spawn 结束/取消后立即回收 AgentNode (Session/中间件状态
///   随 AgentContext 析构整体释放, 无按 thread 累积泄漏)
class AgentHost : public std::enable_shared_from_this<AgentHost> {
public:

    struct Config {
        /// agent 节点容器 io_context (空 = 自建, 调用方负责 run)
        std::shared_ptr<asio::io_context> ioCtx = nullptr;
        /// 插件工作池线程数 (`plugin.thread_pool_workers`, 0 = 默认 3)
        /// - 一个端只有一个池: 插件阻塞工作、dlopen/dlclose、工具 offload、会话加载
        ///   都共用它 (池归插件管理器所有)
        size_t pluginWorkerThreads = 0;
        /// 进程内根数上限 (含内置根; 超出时 [mountRoot] 返回空)
        size_t maxRoots = 8;
        /// agent 构造工厂 (默认 CodeAgent; 可注入自定义 BaseAgent 子类)
        /// - 参数: 配置 / 容器 io_context / 建在它上面的事件总线 (根与子代理都在
        ///   构造时就带上, 不事后替换)
        std::function<std::shared_ptr<BaseAgent>(
            std::shared_ptr<AgentConfig>,
            std::shared_ptr<asio::io_context>,
            std::shared_ptr<agentxx::events::EventBus>
        )>
            agentFactory = nullptr;
        /// 插件加载表 (进程一份: 主程序在 [loadPluginsAsync] 里 create/start 各一次)
        std::vector<agentxx::agent::PluginConfig> pluginList{};
        /// 主 agent 上下文 (主程序级配置来源: 总线 / 语言 / 模型 / 工作目录)
        /// - 加载阶段还没有挂载, 但插件 `start` 里的进程级注册 (订阅主程序总线等)
        ///   需要它能作答; 不传时这些注册会被拒 (记警告后继续)
        std::weak_ptr<agentxx::agent::AgentContext> primaryAgent{};
        /// agent 会话空闲多久后回收 (过期且不在跑时销毁; <= 0 表示不按空闲回收)
        std::chrono::milliseconds agentSessionIdleTimeout = std::chrono::minutes{5};
        /// 进程内保留的 agent 会话上限 (LRU; 0 表示不限)
        size_t maxAgentSessions = 5;
    };

    /// 创建 agent 节点容器 (须经 shared_ptr 持有: 总线 handler 以 weak_ptr 捕获)
    static std::shared_ptr<AgentHost> create(Config cfg);

    ~AgentHost();

    std::shared_ptr<asio::io_context>          ioCtx();
    std::shared_ptr<agentxx::events::EventBus> hostBus();
    /// 共享工作池 (= 插件管理器的那一个; 供工具 offload / 会话加载等借用)
    std::shared_ptr<asio::thread_pool>         threadPool();
    AgentRegistry&                             registry();

    /// 本容器的插件管理器 (构造即建, 不再等插件加载)
    /// - 各 agent 在 `init` 前把它放进 `AgentContext::pluginManager`, 由 agent 自己
    ///   `mountAgentAsync` 挂载 (见 `BaseAgent::init` 的 `plugin_mount` 步骤)
    std::shared_ptr<agentxx::plugin::PluginManager> pluginHost() const;

    /// 后台任务服务 (提交 / 取消 / 查询; 进程一份)
    AsyncWorkService&       asyncWork();
    const AsyncWorkService& asyncWork() const;

    /// 会话存储占用登记 (存储根独占与会话独占; 进程一份)
    SessionClaims&       sessionClaims();
    const SessionClaims& sessionClaims() const;

    /// 跨 agent 消息路由 (本地 mailbox / 远程 A2A 桥接; 进程一份)
    HostMessaging&       messaging();
    const HostMessaging& messaging() const;

    /// 待处理中断表 (进程一份: 所有会话的中断询问都登记在这里)
    PendingInterruptCenter&       interrupts();
    const PendingInterruptCenter& interrupts() const;

    // =====================================================================
    // agent 会话服务 (agentxx_agent_run / agentxx_agent_cancel / agentxx_agent_query)
    // =====================================================================

    /// 驱动一个 agent 会话: 新建或在既有会话上跑一条 user 消息
    /// - 目标空闲时进队列开轮; 目标正在跑或等待中断时以 next-step 待注入输入送达
    /// - 返回时目标已回到空闲或等待中断 (本轮跑完), 结果取最近一轮的回复或错误
    asio::awaitable<events::RespAgentRun> runAgentSession(
        events::ReqAgentRun           req,
        std::shared_ptr<AgentContext> callerCtx
    );

    /// 取消 agent 会话正在跑的轮次 (只取消当前轮, 队列置暂停; 空闲时报告没有在运行)
    events::RespAgentCancel cancelAgentSession(const events::ReqAgentCancel& req);

    /// 查询 agent 会话 (状态 / 待处理中断 / 最近一轮结果; 不加载冷会话)
    events::RespAgentQuery queryAgentSession(
        const events::ReqAgentQuery&  req,
        std::shared_ptr<AgentContext> callerCtx
    );

    /// 进程内登记的 agent 会话数 (诊断/测试)
    size_t agentSessionCount() const {
        return agentSessions_.size();
    }

    /// 按空闲超时与 LRU 上限回收 agent 会话 (返回销毁个数)
    size_t sweepAgentSessions();

    /// agent 会话是否忙 (有一轮在跑或队列非空; SessionInputSink 查询用)
    bool agentSessionTurnActive(std::string_view agentSessionId) const;

    /// 往 agent 会话队列里提交一条输入并启动驱动循环 (SessionInputSink 用)
    bool submitAgentSessionInput(
        std::string_view agentSessionId,
        std::string_view text,
        std::string_view source,
        bool             unpausePaused
    );

    /// 重启恢复出来的待处理中断被应答: 让 agent 会话从检查点续跑一轮 (SessionInputSink 用)
    bool resumeAgentSessionInterrupt(std::string_view agentSessionId);

    /// 把一条推送消息发给所有已连接客户端 (没有端点时忽略)
    void broadcastToClients(WireMessage msg);

    /// 加载插件加载表 (拓扑排序 + 依赖 + 内置/外置 + create + start)
    /// - 必须在 agent `init` 之前完成: 插件只加载一次, 各 agent 只挂载
    /// - 重复调用无副作用; 列表为空时直接返回
    asio::awaitable<void> loadPluginsAsync();

    /// 注册内置根 agent (主 agent)
    ///
    /// 等价于 `mountRoot(agent, {.agentId="root", .primary=true})`; 已有内置根时
    /// 只记警告并返回。
    void attachRoot(std::shared_ptr<BaseAgent> rootAgent);

    /// 把一个根挂到容器上, 返回它的 agentId (失败返回空)
    ///
    /// 步骤:
    /// 1. 预算检查 (`maxRoots`) 与 id 重复检查 (重复 id 拒绝, 不覆盖现有节点);
    /// 2. 登记会话存储根 (`(存储根) 已被别的 agent 占用 → 拒绝`);
    /// 3. 注入共享基础设施: threadPool / host / 插件管理器;
    ///    **插件管理器一律用容器这一份** (根不能自带一份, 否则又跑一份实例);
    /// 4. 登记节点 (`depth=0`, `parentAgentId` 为空);
    /// 5. 按 [MountSpec::registerSubagentService] 在根的全局总线上注册子代理委派。
    ///
    /// 注: 本函数只做"挂进容器", 不调用 `agent->init()` —— 调用方负责先 init
    /// (插件自建的根在挂载前就已 init 完成)。
    std::string mountRoot(std::shared_ptr<BaseAgent> agent, MountSpec spec);

    /// 按本容器的工厂建一个 agent 实例 (插件挂根用)
    /// - 与子代理同一套工厂: 默认 CodeAgent, 可通过 [Config::agentFactory] 换实现
    /// - 只建对象, 不 init、不挂载: 调用方负责 `co_await agent->init()` 再 [mountRoot]
    std::shared_ptr<BaseAgent> createAgent(std::shared_ptr<AgentConfig> config);

    /// 按 agentId 卸载一个根
    /// - 调用方看到的结果**立即**生效: 注销子代理服务、从根表摘掉、释放会话存储根
    ///   占用 (之后 `rootCount()` / `findRoot()` / 挂根预算都不再算它);
    /// - 真正的销毁 (等插件 `stop`/会话写入磁盘) 是协程, 投递到容器 io 线程执行 ——
    ///   插件在自己的 `stop` 里卸根时, 实例还挂在该根的挂载上 (实例没进入 Closed,
    ///   插件 `unmount` 回调还能正常跑), 同步销毁会留下"实例已关但挂载记录还在";
    /// - 内置根 (`primary=true`) 与不存在的 id 都返回 false (内置根不随插件卸载);
    /// - 插件禁用/卸载时用 [unmountRootsByOwner] 批量卸载
    bool unmountRoot(std::string_view agentId);

    /// 按归属者批量卸载根, 返回卸载个数 (内置根与其它归属者的根不动)
    size_t unmountRootsByOwner(std::string_view owner);

    /// 按 agentId 找一个根 (不存在或不是根时返回空)
    std::shared_ptr<BaseAgent> findRoot(std::string_view agentId) const;

    /// 全部根的快照 (含内置根; 按挂载顺序)
    std::vector<MountedRoot> roots() const;

    /// 批量派生子代理并等待全部完成 (结果顺序与输入一致; 任意 agent 可调用)
    /// - 单个任务 (SubagentBatchItem) 派生一个独立 agent:
    ///   独立 AgentContext / engine / SessionStore
    /// - HIL (权限/中断) 冒泡: 子代理会话继承父会话的 io 与总线
    ///   (parentAgentCtx 指定父 agent 上下文, 从该上下文的 SessionStore 查找
    ///   父会话; 为空回退根 agent —— 根派生子代理 / agent 节点容器外部调用的默认路径)
    /// - 取消令牌原样转发: 父取消级联中止子代理
    /// - 同上下文模式 (messages 或 sessionId 非空):
    ///   - messages: 结构化消息原样转发作为子代理初始上下文 (可含 system,
    ///     优先于 message 文本)
    ///   - sessionId: 子代理运行在指定 thread (而非独立 subagent 线程),
    ///     并强制使用该 thread 父会话的当前模型 (忽略 subagentModel);
    ///     两者配合保证"相同上下文前缀 + 相同 threadid + 相同模型",
    ///     以命中 provider KV/prefix cache (如上下文压缩场景)
    /// - tools (可选, 子代理工具策略): 缺省 = 默认全部工具;
    ///   `[]` = 无工具; `["*"]` = 全部继承父 agent 工具 (解析为父工具名白名单);
    ///   `["name", ...]` = 自定义白名单
    /// - enableSummarization (可选): 子代理上下文压缩中间件开关;
    ///   缺省继承 config (父拷贝); 压缩发起的子代理必须显式 false
    asio::awaitable<events::RespSubagentBatch> spawnBatch(
        const events::ReqSubagentBatch& req,
        std::shared_ptr<AgentContext>   parentAgentCtx = nullptr
    );

    /// 进程共享的模型注册表 (所有 AgentNode 共用一份)
    ///
    /// - 容器创建时还是空的, 首个 agent `init` 时从它的 `availableModels` 填; 之后
    ///   每个 agent 只补自己认识、表里还没有的模型 (同名不覆盖: 不丢已缓存的 provider)
    /// - 运行时 `AddModel` / `RemoveModel` 改的是这一份, 所有人设根/子代理都能立即看到
    /// - `agentContext->modelRegistry` 指向的就是它 (未挂容器的独立 BaseAgent 仍自建一份)
    std::shared_ptr<agentxx::agent::ModelProviderRegistry> modelRegistry() const;

    /// 移除 agent 节点 (递归移除其全部子节点), 释放独立 AgentContext
    ///
    /// 已删除同步版本: 同步销毁无法等 agent 的插件 `stop` 事务收尾, 会在实例仍挂
    /// 在该 agent 的挂载上时就把 agent 打掉 (日志里的"仍有实例未拆挂载"、
    /// `provider is closing` 都出自这条路径)。需要销毁节点的地方一律用
    /// [destroyAgentAsync], 插件卸载根用 [unmountRoot] (它内部投递异步销毁)。

    /// 等待 agent 所属 IO executor 完成插件关闭后再移除节点。
    /// - 先递归子节点再自身, 子节点关闭完成后父节点才释放 (回调看不到已销毁的父上下文);
    /// - 插件 `unmount` 回调、中间件移除、会话写入磁盘都在 `agent->shutdownAsync` 里完成;
    /// - `return`: false = 插件 stop 事务未在 `timeout` 内完成 (节点保留, 可重试)。
    asio::awaitable<bool> destroyAgentAsync(
        std::string_view          agentId,
        std::chrono::milliseconds timeout = std::chrono::seconds{30}
    );

    /// 根数上限 (诊断与预算判定用; 含内置根)
    size_t maxRoots() const {
        return cfg_.maxRoots;
    }

    /// 根 agent (内置根; 未注册为空)
    std::shared_ptr<BaseAgent> rootAgent() const;

    /// 内置根 id (固定 `root`: 未挂载时客户端默认也指向它)
    std::string primaryAgentId() const {
        return "root";
    }

    // =====================================================================
    // 连接端点与控制面 (host 级)
    // =====================================================================

    /// 连接端点 (每个 host 一个; 首次访问时按当前配置创建)
    /// - 所有对外连接 (WS / 进程内通道 / 插件通道 / 控制面) 都接到它上面
    std::shared_ptr<HostEndpoint> endpoint();

    /// 端点配置 (创建端点前设置: 连接级与会话运行时的默认值)
    void setEndpointConfig(EndpointConfig cfg);

    /// 控制面 (进程一份; 由启动方创建后挂上)
    void setControlPlane(std::shared_ptr<agentxx::control::ControlPlane> plane);
    std::shared_ptr<agentxx::control::ControlPlane> controlPlane() const;


    /// 当前根数 (含内置根; 诊断用)
    size_t rootCount() const {
        return roots_.size();
    }

private:

    explicit AgentHost(Config cfg);

    std::shared_ptr<BaseAgent> createAgentInstance(
        std::shared_ptr<AgentConfig>               config,
        std::shared_ptr<asio::io_context>          ioCtx = nullptr,
        std::shared_ptr<agentxx::events::EventBus> bus   = nullptr
    );
    /// 从父配置派生子代理配置
    ///
    /// - 缺省 (`inherit` 全关) = 轻量子代理: 不重复建连 MCP / 不挂插件 /
    ///   不注入父级 Skill/Memory/RAG, 一次性运行不持久化; 与旧行为逐字一致
    /// - `inherit` 打开哪一项, 就把父配置里的对应资源原样带过来 (插件还会带上
    ///   挂载策略/名单/排除/挂载参数), 使子代理拥有与父 agent 一致的资源与工具
    /// - `plugins` 加载表始终清空: 子代理只使用进程共享的插件管理器, 不自己加载
    ///
    /// - `args`:
    ///     - [parentConfig] 父配置 (发起委派那个 agent 的配置)
    ///     - [inherit]      要继承的资源类别 (见 [SubagentInherit])
    std::shared_ptr<AgentConfig> makeSubagentConfig(
        std::shared_ptr<AgentConfig> parentConfig,
        const SubagentInherit&       inherit = SubagentInherit::none()
    ) const;

    /// 待异步关闭的 agent: 节点已从注册表摘掉, 只剩 agent 对象等插件 stop 收尾
    struct PendingClose {
        std::shared_ptr<BaseAgent> agent;
        std::string                agentId;
    };

    /// 注入共享基础设施与插件管理器 (根与子代理共用)
    /// - threadPool / host 引用 / 插件管理器 (进程唯一那一份)
    /// - 插件挂载策略为 None 时不注入管理器
    void injectShared(std::shared_ptr<agentxx::agent::AgentContext> ctx);

    /// 在指定 agent 的总线上注册 agent 会话服务 (run / cancel / query)
    /// - `idsOut` 非空时写回三个服务句柄 (根卸载时注销用)
    /// - 返回注册成功的服务个数
    size_t registerAgentService(
        const std::shared_ptr<AgentContext>& agentCtx,
        size_t*                              runId    = nullptr,
        size_t*                              cancelId = nullptr,
        size_t*                              queryId  = nullptr
    );

    /// 注销根上注册的 agent 会话服务 (幂等)
    void unregisterAgentService(
        const std::shared_ptr<AgentContext>& agentCtx,
        size_t&                              runId,
        size_t&                              cancelId,
        size_t&                              queryId
    );

    /// 注册会话总线上的中断与权限应答 (经待处理中断表等用户回答)
    void registerAgentSessionInterruptResponders(
        const std::shared_ptr<Session>& session,
        const std::string&              agentId,
        const std::string&              sessionId,
        const std::string&              agentType
    );

    /// 统一会话创建的结果 (派生 agent + 会话对象)
    struct CreatedAgentSession {
        std::shared_ptr<BaseAgent> agent;
        std::shared_ptr<Session>   session;
        /// 派生节点 id (AgentRegistry 里的那条)
        std::string agentId;
        /// 会话 id
        std::string agentSessionId;
        /// 目标 agent 模板名
        std::string agentType;
        /// 会话存储根 (空 = 只在内存)
        std::string storeRoot;
        /// 同上下文模式 (会话 id 是父会话 id)
        bool sameContext = false;
        /// 可寻址的会话 (接受外部输入: 建会话运行时并登记)
        bool addressable = false;
        /// 一次性子代理的 HIL 是否冒泡到父会话总线 (父会话不在时按拒绝)
        bool hilBubbled = false;
    };

    /// 统一会话创建 (所有入口共用这一份: 模型工具 / 代码 / 插件 / 一次性子代理)
    /// - `req`: 创建与运行请求 (字段决定派生配置 / 工具策略 / 存储 / 会话总线)
    /// - `agentType`: 目标 agent 模板名 (非空)
    /// - `requestedSessionId`: 指定的会话 id (空 = 生成)
    /// - `callerCtx`: 创建者上下文 (空 = 用根上下文; 配置仍可用 `baseConfig`)
    /// - `callerSessionId`: 创建者会话 id (用量记账 / 共享存储 / 工作目录继承)
    /// - `baseConfig`: 显式基准配置 (后台任务快照; 空 = callerCtx 的配置)
    /// - `creatorAgentIdHint`: 节点登记的创建者节点 id (空 = callerCtx->agentId)
    /// - `interruptPolicy`: 一次性子代理的权限/中断策略 (可寻址会话不看它)
    /// - `error`: 失败原因
    /// - 参数按值接收: 协程挂起后调用方传的临时量已被销毁, 引用会悬空
    asio::awaitable<std::shared_ptr<CreatedAgentSession>> createAgentSessionFromRequest(
        events::ReqAgentRun           req,
        std::string                   agentType,
        std::string                   requestedSessionId,
        std::shared_ptr<AgentContext> callerCtx,
        std::string                   callerSessionId,
        std::shared_ptr<AgentConfig>  baseConfig,
        std::string                   creatorAgentIdHint,
        AsyncInterruptPolicy          interruptPolicy,
        std::string&                  error
    );

    /// 新建一个 agent 会话记录 (派生 agent + 会话 + 服务登记); 失败返回空并写 error
    asio::awaitable<std::shared_ptr<AgentSessionRecord>> createAgentSession(
        std::string                   agentType,
        std::string                   requestedSessionId,
        std::shared_ptr<AgentContext> callerCtx,
        std::string                   callerSessionId,
        std::string&                  error
    );

    /// 从会话库加载一个已有的 agent 会话 (已回收或重启后的冷会话)
    asio::awaitable<std::shared_ptr<AgentSessionRecord>> loadAgentSession(
        std::string                   agentSessionId,
        std::string                   agentType,
        std::shared_ptr<AgentContext> callerCtx,
        std::string                   callerSessionId,
        std::string&                  error
    );

    /// 找已登记的 agent 会话 (不存在返回空)
    std::shared_ptr<AgentSessionRecord> findAgentSession(std::string_view agentSessionId) const;

    /// 启动 (或确保) 某个 agent 会话的驱动循环
    void ensureAgentSessionDriver(const std::shared_ptr<AgentSessionRecord>& rec);

    /// 驱动循环: 反复从会话队列取一条消息跑一轮, 队列空或暂停时退出
    asio::awaitable<void> driveAgentSession(std::shared_ptr<AgentSessionRecord> rec);

    /// 唤醒等这次轮次跑完的调用
    /// - `reason`: 0 = 本轮结束 (读记录), 1 = 会话已回收 (调用方报错)
    void wakeAgentSessionWaiters(const std::shared_ptr<AgentSessionRecord>& rec, int reason = 0);

    /// 按记录当前状态组装一次 run 应答 (结果取最近一轮的回复或错误)
    events::RespAgentRun agentRunResponseOf(const std::shared_ptr<AgentSessionRecord>& rec) const;

    /// 销毁一个 agent 会话 (先摘掉登记, 再关闭 agent 节点)
    asio::awaitable<void> destroyAgentSession(std::string_view agentSessionId);

    /// 把一条记录从登记表摘掉 (同步): 清 inputSink、失效中断、唤醒等待者
    std::shared_ptr<AgentSessionRecord> detachAgentSessionRecord(std::string_view agentSessionId);

    /// 异步销毁一条已摘掉的记录 (关闭它的 agent 节点)
    void scheduleAgentSessionCollapse(std::shared_ptr<AgentSessionRecord> rec);

    /// 把将被关闭节点名下的 agent 会话一并摘掉 (父销毁级联)
    /// - `removed` 里是已摘下的节点; 找到它们创建的 agent 会话后加入 `pending`
    void detachAgentSessionsOf(std::vector<PendingClose>& pending);

    /// 启动空闲回收定时器 (已有 agent 会话且未启动时)
    void ensureAgentSessionSweepTimer();

    /// 取出会话库里最近一条助手回复正文 (没有时为空)
    static std::string lastAssistantTextOf(const std::shared_ptr<Session>& session);

    /// 在指定根的全局总线上注册子代理委派服务
    /// - 返回服务句柄 (0 = 注册失败/根的全局总线不存在)
    /// - 闭包捕获该根的上下文: 额度记账/工具继承/HIL 派发都落到那一个根
    size_t registerSubagentService(std::shared_ptr<BaseAgent> rootAgent);

    /// 注销某个根的子代理委派服务 (根卸载/销毁时; 幂等)
    void unregisterSubagentService(std::string_view agentId);

    /// 待异步关闭的 agent (节点已从注册表摘掉, 只剩 agent 对象等插件 stop 收尾)

    /// 摘下 agentId 及其子树节点 (先子后父), 返回待关闭列表
    /// - 节点立即从注册表消失 (调用方 unmountRoot 返回后 registry/findRoot 都查不到),
    ///   agent 对象由返回的列表保活
    std::vector<PendingClose> detachNodeForClose(std::string_view agentId);

    /// 把"异步关闭待关闭列表"投递到容器 io 线程执行
    /// - 用于不能等协程的入口 (插件在自己的 `stop` 里卸根);
    /// - 任务自己持容器强引用: 插件 stop / 会话写入磁盘走完才释放节点。
    void scheduleShutdownAsync(std::vector<PendingClose> pending);

    /// 派生单个子代理并等待其完成 (spawnBatch 内部按任务逐个调用)
    /// - 独立 agent 构造, 运行边界 RAII 回收
    /// - 派生时在该子代理全局总线上 registerServer service.subagent (agent 节点容器应答,
    ///   与 attachRoot 对称): 子代理作用域内再遇 subagent 委派中断,
    ///   经本总线请求递归处理, 与根委派完全同路径 (扁平化)
    /// - HIL 类中断 (权限询问等) 经子代理会话总线冒泡到父 IO:
    ///   parentAgentCtx 指定父 agent 上下文 (从该上下文的 SessionStore
    ///   查找父会话), 嵌套时是上一级子代理而非根
    /// - task 为子代理任务参数 (与后台任务提交共用 [SubagentTask])
    /// - spec 非空时按异步任务的提交快照派生 (基准配置来自快照, 创建者销毁后仍可跑)
    asio::awaitable<events::RespSubagentBatchItem> spawnOneTask(
        const SubagentTask&                           task,
        std::string_view                              parentSessionId,
        std::shared_ptr<neograph::graph::CancelToken> cancelToken,
        std::shared_ptr<AgentContext>                 parentAgentCtx = nullptr,
        const AsyncWorkSpec*                          spec           = nullptr
    );
    std::string nextAgentId();
    /// 容器主根 (内置根) 的 agentId; 没有主根时为空
    std::string primaryRootAgentId() const;
    void        publishProgress(
               std::string_view agentId,
               std::string_view parentAgentId,
               std::string_view kind,
               std::string_view data
           );
    /// 向主程序总线发布 agent 运行结束事件 (`agent.done`)
    void        publishDone(
               std::string_view agentId,
               std::string_view parentAgentId,
               bool             hasError,
               std::string_view errorMessage
           );

    /// 按 agentId 找已挂载的根 (内部使用; 不加锁)
    MountedRoot* findMountedRoot(std::string_view agentId);

    /// 异步任务管理器需要直调派生入口 (private spawnOneTask / makeSubagentConfig)
    friend class AsyncWorkManager;

    Config                                      cfg_;
    std::shared_ptr<asio::io_context>           ioCtx_;
    std::shared_ptr<agentxx::events::EventBus>  hostBus_;
    AgentRegistry                               registry_;
    /// 进程共享的模型注册表 (所有 AgentNode 一份: provider 实例与模型清单共用)
    /// - 首个 agent `init` 时从自己的 `availableModels` 填进来, 之后的 agent 只
    ///   补自己才认识的那些; 容器与 agent 同一条 io 线程, 不需要锁
    std::shared_ptr<agentxx::agent::ModelProviderRegistry> modelRegistry_;
    /// 插件管理器 (进程一份; **构造即建**, 并自带插件执行线程与工作池)
    /// - 声明在 roots_ 之前: 成员逆序析构, 这样 agent 先释放 (拆挂载) 再关管理器
    std::shared_ptr<agentxx::plugin::PluginManager> pluginHost_;
    /// 配置里的插件是否已加载过 ([loadPluginsAsync] 的本幂标志)
    bool pluginsLoaded_ = false;
    /// 已挂载的根 (含内置根; 按挂载顺序)
    std::vector<MountedRoot> roots_;
    /// 内置根 (便于频繁读取不搜表)
    std::shared_ptr<BaseAgent> rootAgent_;
    /// 跨 agent 消息路由 (本地 mailbox / 远程 A2A 桥接)
    HostMessaging messaging_;
    /// agent id 自增序号 (单线程协作式调度, 无需原子)
    uint64_t agentIdSeq_ = 0;
    /// 挂载根自增序号 (生成 `ext:<owner>:<n>`)
    uint64_t rootSeq_ = 0;
    /// 后台任务服务 (进程一份: 持有 AsyncWorkManager 的队列/额度/任务表)
    std::unique_ptr<AsyncWorkService> asyncWork_;
    /// 待处理中断表 (进程一份)
    std::unique_ptr<PendingInterruptCenter> interrupts_;
    /// 会话存储占用登记 (存储根独占与会话独占; 跨插件实例, 会话表需锁)
    SessionClaims sessionClaims_;
    /// 连接端点 (按需创建: 只有对外服务的进程才建)
    std::shared_ptr<HostEndpoint> endpoint_;
    /// 端点配置 (创建端点时用; 之后再改只影响新端点的默认值)
    std::shared_ptr<EndpointConfig> endpointConfig_;
    /// 控制面 (进程一份)
    std::shared_ptr<agentxx::control::ControlPlane> controlPlane_;
    /// 已登记的 agent 会话 (按 agentSessionId 索引; 仅 io 线程访问)
    std::map<std::string, std::shared_ptr<AgentSessionRecord>, std::less<>> agentSessions_;
    /// agent 会话使用序号 (LRU 汰换用)
    uint64_t agentSessionUseSeq_ = 0;
    /// agent 会话空闲回收定时器
    std::shared_ptr<asio::steady_timer> agentSessionSweepTimer_;
};

} // namespace agent
} // namespace agentxx
