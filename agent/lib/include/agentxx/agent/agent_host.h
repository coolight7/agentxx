#pragma once

#include "agentxx/agent/async_work.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config.h"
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
namespace protocol {
class A2aClient;
} // namespace protocol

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
    /// - true (默认): 本根可用 `agentxx_subagent` 委派, 用量记到本根会话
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

/// AgentHost: 进程级 agent 节点容器
/// - 所有 agent (主 agent、挂载根与子代理) 平等: 统一构造/注册/回收, 经 HostBus 交互
/// - 支持**多个根**: 内置根 (`root`) + 外部挂载根 (如插件自建的"QQ 群助手")
///   各自持有独立 `AgentConfig` (提示词/工具白名单/插件挂载策略), 会话互不影响
/// - 持有共享 ioCtx / threadPool / HostBus (多 agent 共享基础设施, 避免
///   每个 agent 各自创建线程池)
/// - 子代理委派 (service.subagent / service.subagent.batch) 由本容器在各根全局总线
///   上 registerServer: 派生的是独立 agent (不再复用父 AgentContext/subgraph)
/// - 强制子代理嵌套深度与并发预算 (全局共享, 不按根拆分)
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
        std::function<std::shared_ptr<BaseAgent>(std::shared_ptr<AgentConfig>)> agentFactory
            = nullptr;
        /// 插件加载表 (进程一份: 主程序在 [loadPluginsAsync] 里 create/start 各一次)
        std::vector<agentxx::agent::PluginConfig> pluginList{};
        /// 主 agent 上下文 (主程序级配置来源: 总线 / 语言 / 模型 / 工作目录)
        /// - 加载阶段还没有挂载, 但插件 `start` 里的进程级注册 (订阅主程序总线等)
        ///   需要它能作答; 不传时这些注册会被拒 (记警告后继续)
        std::weak_ptr<agentxx::agent::AgentContext> primaryAgent{};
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

    /// 还在跑的异步任务数 (诊断/测试用)
    size_t runningAsyncWork() const;

    /// 进程共享的模型注册表 (所有 AgentNode 共用一份)
    ///
    /// - 容器创建时还是空的, 首个 agent `init` 时从它的 `availableModels` 填; 之后
    ///   每个 agent 只补自己认识、表里还没有的模型 (同名不覆盖: 不丢已缓存的 provider)
    /// - 运行时 `AddModel` / `RemoveModel` 改的是这一份, 所有人设根/子代理都能立即看到
    /// - `agentContext->modelRegistry` 指向的就是它 (未挂容器的独立 BaseAgent 仍自建一份)
    std::shared_ptr<agentxx::agent::ModelProviderRegistry> modelRegistry() const;

    /// 排队中的异步任务数 (`queueKey` 为空 = 全部)
    size_t queuedAsyncWork(std::string_view queueKey = {}) const;

    // =====================================================================
    // 异步任务 (async work): 进程级后台执行单元
    // =====================================================================
    //
    // 一次任务 = 一次后台执行 (`kind` = agent / tool), 提交即可, 结果统一走
    // 事件中心的 `agentxx.agent.async.done`。每队列 (默认按创建者) 一条 FIFO +
    // 额度, **不限制排队条数 / 嵌套深度 / 全局并发**。

    /// 提交一个后台任务 (任何线程; 内部投递到容器 io 线程)
    /// - 只有"未启用"与"参数非法"会被拒; 不会因额度/排队条数被拒
    AsyncWorkSubmitResult
        submitAsyncWork(AsyncWorkSpec spec, std::shared_ptr<AgentContext> creator = nullptr);

    /// 取消单条 (运行中 → 置取消令牌; 排队中 → 直接出队)
    /// - `claimResult` 为真时接管结果: 收尾不再把结果投递给创建者会话 (工具侧取消时用)
    bool cancelAsyncWork(std::string_view asyncId, bool claimResult = false);

    /// 抹掉一条排队中任务的剩余延时, 让它立即进入排队起跑
    /// - 只对排队中 (`queued`) 的条目有效; 运行中/终态/不存在返回 false
    /// - 原本就没延时也返回 true (语义是"让它现在就能跑")
    bool startAsyncWorkNow(std::string_view asyncId);

    /// 调整一条排队中任务的起跑延时 (`delayMs` = 0 即移除延时)
    /// - 只对排队中 (`queued`) 的条目有效; 返回 false 表示不存在或不在排队中
    /// - 排队超时的计时起点跟着延时重算
    bool setAsyncWorkDelay(std::string_view asyncId, int64_t delayMs);

    /// 等一条后台任务进入终态 ([agentxx_async_await] 用)
    /// - 只负责等: 任务到了就返回, 超时/取消也返回; 正文由调用方读任务表
    /// - 等待期间在条目上登记一次等待: 任务收尾时有人接了正文, 本次不再自动投递
    asio::awaitable<AsyncWorkManager::WaitOutcome> waitAsyncWorkResult(
        std::string_view                               asyncId,
        int64_t                                        timeoutMs,
        std::shared_ptr<neograph::graph::CancelToken>  token
    );

    /// 一条后台任务自己的取消令牌 (不属于该会话或任务不存在时为空)
    /// - 在后台任务里执行的工具用它, 使工具只随任务被取消
    std::shared_ptr<neograph::graph::CancelToken>
        asyncWorkCancelToken(std::string_view asyncId, std::string_view creatorSessionId) const;

    /// 按创建者批量取消 (`creator` 为空 = 全部)
    size_t cancelAsyncWorks(const std::shared_ptr<AgentContext>& creator = nullptr);

    /// 按创建者会话批量取消
    size_t cancelAsyncWorksOfSession(std::string_view creatorSessionId);

    /// 按归属标记批量取消 (`owner` 由提交方填, 插件用 `plugin:<实例名>`)
    /// - 插件禁用/卸载时按它回收自己提交的任务 (只置取消令牌, 终态照常记录)
    size_t cancelAsyncWorksOfOwner(std::string_view owner);

    /// 单条任务 JSON (不存在 = 空对象)
    utilxx_base::Json asyncWorkJson(std::string_view asyncId) const;

    /// 任务清单 JSON (`creatorAgentId`/`creatorSessionId` 为空 = 不过滤)
    utilxx_base::Json asyncWorksJson(
        std::string_view creatorAgentId   = {},
        std::string_view creatorSessionId = {},
        bool             includeFinished  = true,
        size_t           limit            = 20
    ) const;

    /// 关停: 取消全部在跑与排队项 (`return` 处理条数)
    size_t shutdownAsyncWorks(std::string_view reason);

    /// 跨 agent 消息 (hostBus agent.message RR)
    /// - 目标 agent 需注册 mailbox 或注册为远程 agent (A2A 桥接);
    ///   否则返回明确的 not-implemented 错误
    asio::awaitable<events::RespHostMessage> sendMessage(events::ReqHostMessage req);

    /// 注册 agent 消息信箱 (扩展点: 持久会话 agent / 远程 A2A 桥接挂接)
    using Mailbox
        = std::function<asio::awaitable<events::RespHostMessage>(const events::ReqHostMessage&)>;
    void setMailbox(std::string_view agentId, Mailbox mailbox);

    /// 注册远程 agent (A2A 桥接): sendMessage 目标不在本地 mailbox 时,
    /// 经 A2A 协议 (SendMessage + GetTask 轮询) 转发并等待终态
    /// - 本地 agent 与远程 agent 在消息面完全同构 (agent.message RR 统一路由)
    void registerRemoteAgent(
        std::string_view                              agentId,
        std::shared_ptr<agentxx::protocol::A2aClient> client
    );

    /// 注销远程 agent
    void unregisterRemoteAgent(std::string_view agentId);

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

    /// 当前运行中的子代理数量 (含后台任务里的 agent; 等价 [runningAsyncWork])
    size_t runningSubagents() const;

    // =====================================================================
    // 会话存储根占用 (同一份磁盘会话只能由一个 agent 写)
    // =====================================================================
    //
    // 会话以 (存储根, sessionId) 定位: 不同存储根可以同名, 同一存储根必须独占
    // (进程内的会话写租约是可重入的, 重复登记不会报错, 只会静默串数据)。因此 agent
    // 开始用某个存储根前先登记, 有冲突就拒绝, 早失败而不是等写库时才发现。

    /// 登记一个 agent 对规范化会话存储根独占
    /// - 路径先规范化 (绝对路径 + 消解符号链接; Windows 统一小写) 再比较;
    /// - agent 没有会话存储 (子代理默认) 或路径为空: 直接通过 (不占用);
    /// - 同一存储根已属于别的 agent: 记 ERROR 并返回 false (调用方应拒绝该 agent)
    bool claimSessionStoreRoot(agentxx::agent::AgentContext& ctx, std::string_view agentId);

    /// 释放某个 agent 的会话存储根占用 (agent 关闭时)
    void releaseSessionStoreRoot(std::string_view agentId);

    /// 已被占用的会话存储根 (规范化路径 -> agentId; 诊断用)
    utilxx_base::Json sessionStoreOwnersJson() const;

    // =====================================================================
    // 会话占用 (同一份磁盘会话只能有一个驱动者)
    // =====================================================================
    //
    // 会话以 (存储根, sessionId) 定位。上面那个登记表按**存储根**独占, 防的是
    // "两个 agent 开同一份目录"; 这里再按 **(存储根, sessionId)** 独占, 防的是
    // "两个通道同时驱动同一个会话" —— 进程内的会话写租约是可重入的, 両者会静默互盖。
    //
    // 占用表挂在进程唯一的 AgentHost 上 (不能按插件实例建): 不同插件实例之间同样要互斥。

    /// 占用一个会话, 成功返回 true
    /// - `owner` 只用于日志/诊断 (写清是哪个调用方占的)
    /// - 同一个 owner 重复占同一会话视为成功 (幂等)
    /// - 任意线程可调用 (内部加锁)
    bool claimSession(std::string_view storeRoot, std::string_view sessionId, std::string_view owner);

    /// 释放一个会话
    /// - 只有占用者本人能释放 (不一致时拒绝并记警告)
    void
        releaseSession(std::string_view storeRoot, std::string_view sessionId, std::string_view owner);

    /// 当前被占用的会话 (规范化 `存储根|sessionId` -> owner; 诊断用)
    utilxx_base::Json sessionOccupancyJson() const;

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

    std::shared_ptr<BaseAgent> createAgentInstance(std::shared_ptr<AgentConfig> config);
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

    /// 注入共享基础设施与插件管理器 (根与子代理共用)
    /// - threadPool / host 引用 / 插件管理器 (进程唯一那一份)
    /// - 插件挂载策略为 None 时不注入管理器
    void injectShared(std::shared_ptr<agentxx::agent::AgentContext> ctx);

    /// 在指定根的全局总线上注册子代理委派服务
    /// - 返回服务句柄 (0 = 注册失败/根的全局总线不存在)
    /// - 闭包捕获该根的上下文: 额度记账/工具继承/HIL 派发都落到那一个根
    size_t registerSubagentService(std::shared_ptr<BaseAgent> rootAgent);

    /// 注销某个根的子代理委派服务 (根卸载/销毁时; 幂等)
    void unregisterSubagentService(std::string_view agentId);

    /// 待异步关闭的 agent (节点已从注册表摘掉, 只剩 agent 对象等插件 stop 收尾)
    struct PendingClose {
        std::shared_ptr<BaseAgent> agent;
        std::string                agentId;
    };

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
    /// - spec 非空时按异步任务的提交快照派生 (基准配置来自快照, 创建者销毁后仍可跑)
    asio::awaitable<events::RespSubagentBatchItem> spawnOneTask(
        const events::SubagentBatchItem&              task,
        std::string_view                              parentSessionId,
        std::shared_ptr<neograph::graph::CancelToken> cancelToken,
        std::shared_ptr<AgentContext>                 parentAgentCtx = nullptr,
        const AsyncWorkSpec*                          spec           = nullptr
    );
    /// 经 A2A 协议向远程 agent 发送消息并等待终态 (轮询 GetTask)
    asio::awaitable<events::RespHostMessage> sendViaA2a(
        std::shared_ptr<agentxx::protocol::A2aClient> client,
        const events::ReqHostMessage&                 req
    );
    std::string nextAgentId();
    void        publishProgress(
               std::string_view agentId,
               std::string_view parentAgentId,
               std::string_view kind,
               std::string_view data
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
    std::map<std::string, Mailbox, std::less<>> mailboxes_;
    /// 远程 agent (A2A 桥接): agentId -> A2A 客户端
    std::map<std::string, std::shared_ptr<agentxx::protocol::A2aClient>, std::less<>> remoteAgents_;
    /// agent id 自增序号 (单线程协作式调度, 无需原子)
    uint64_t agentIdSeq_ = 0;
    /// 挂载根自增序号 (生成 `ext:<owner>:<n>`)
    uint64_t rootSeq_ = 0;
    /// 异步任务管理器 (进程级: 队列/额度/任务表)
    /// - 声明在 roots_ 之前: 成员逆序析构, agent 先释放再关管理器
    std::unique_ptr<AsyncWorkManager> asyncWork_;
    /// 已占用的会话存储根 (规范化路径 -> agentId)
    std::map<std::string, std::string, std::less<>> storeRoots_;
    /// 已占用的会话 (规范化 `存储根|sessionId` -> owner; 跨插件实例, 需锁)
    mutable std::mutex                                  sessionOccupancyMutex_;
    std::map<std::string, std::string, std::less<>> sessionOccupancy_;
    /// 连接端点 (按需创建: 只有对外服务的进程才建)
    std::shared_ptr<HostEndpoint> endpoint_;
    /// 端点配置 (创建端点时用; 之后再改只影响新端点的默认值)
    std::shared_ptr<EndpointConfig> endpointConfig_;
    /// 控制面 (进程一份)
    std::shared_ptr<agentxx::control::ControlPlane> controlPlane_;
};

} // namespace agent
} // namespace agentxx
