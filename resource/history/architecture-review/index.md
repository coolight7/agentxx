# 整体架构梳理与重构准备

## 基准

- 日期：2026-12-19
- 提交：`e902511f`
- 难度：S
- 分类：调研

## 目标

- 通读 `agent/lib`、`agent/client`、`agent/plugins`、`agent/ffi` 现有代码，记录模块划分、职责重叠、
  交叉依赖与生命周期问题。
- 找出需要简化、重新分布功能、合并或拆分模块的地方，形成可执行的重构任务规划。
- 本分支的破坏性改动尚未发布，允许不保留旧版本 / 旧插件兼容，据此简化接口与冗余分支。
- 边读边写分析报告，最后统一核对、整理。

## 状态

- 分析与规划已完成（2026-12-19）：分析报告见 [analysis.md](analysis.md)，重构计划见 [plan.md](plan.md)，
  实施记录见 [work.md](work.md)。实施口径已与用户确认，重构尚未开始；本次不改产品代码，按 plan.md
  分批实施。

## 范围

- `agent/lib`（include + src）、`agent/client`、`agent/plugins`、`agent/ffi`、`agent/test`、`agent/schema`
  与构建脚本的模块划分。
- 本次只做分析、规划与报告整理，不改动产品代码。重构按 plan.md 的步骤另行实施。
- 不做：`agent/third_party` 内的上游代码；性能基准实测。

## 关键决策

- 分析报告单独放在 `analysis.md`（history 约定的三文件之外，任务要求）；`plan.md` 记录重构步骤，
  `work.md` 记录阅读与实施的进展。
- 报告按“现状 → 问题 → 建议”组织，每条问题带文件与函数定位或在 analysis.md §1.2 的依赖统计表里
  编号（C/I/E/P/F/T/U/K/N/D/L/B 各组），§12 汇总。
- 受代码量限制，阅读以头文件接口、关键实现、依赖统计与文档为主，巨型实现文件未逐行通读；
  这一点在 analysis.md 开头写明，结论以职责与边界为主。
- 重构顺序定为：先改名/删死代码/拆头文件（S1–S3），再拆核心对象（S4–S6），再修生命周期（S7），
  然后控制面/插件/配置（S8–S10），最后中间件状态/客户端/构建（S11–S13）。每步单独提交并验证。
- 已确认的实施口径（2026-12-19）：
  - 允许修改类名，需要时也可整理代码文件与目录结构。每会话 `SessionRuntime` 保留原名，本地运行壳
    `AgentSessionRuntime` 改名 `LocalHostRuntime`（文件随改 `local_host_runtime.{h,cpp}`）。
  - `AgentHost` 可以拆成独立对象（S4：`AsyncWorkService`、`SessionClaims`、`HostMessaging`）。
  - 可以在 `boundaries` 里加 lib 子目录之间的依赖方向检查（比现有规则更严格）。
  - client 插件管理器不移出 `libagentxx`：FFI 运行时需要由库加载和管理 client 插件，只在库内单独
    放进 `plugin/client/` 子目录，目录上分清两端。

## 结论

- 主要发现：
  - 依赖方向不单向：`event`、`util`、`plugin`、`control` 都反向依赖 `agent`；`event_stream.h` 把通用
    `EventBus` 与 agent 专用的 `EventBridge` 放一起，`AgentContext` 头把节点/中间件/插件/协议/功能埋点
    带进每个包含者；`boundaries` 17 条规则已覆盖 client / 插件 / lib 整体边界与渲染层，但缺 lib
    子目录之间的依赖方向检查，库源也是一个 GLOB 大目标。
  - 六大类职责过载：`AgentHost`（容器 + 共享设施 + 异步任务门面 + 子代理 + 会话占用 + 消息 + 端点 +
    控制面）、`AgentContext`（30+ 公开字段的服务定位器）、`Session`（7 项状态）、每会话
    `SessionRuntime`（输入队列/同步重放/中断/宽限/输入持久化/后台任务刷新，约 2.1k 行实现）、
    `ControlPlane`（命令 + HTTP + 发现 + 鉴权 + 设备 + 深链接 + MCP 桥）、`TUIClientAgentIO`
    （客户端端点 + 界面状态 + 插件 UI + 弹窗/主题/更新）。
  - 名字混淆：每会话 `SessionRuntime` 与本地运行壳 `AgentSessionRuntime`。
  - 重复/回环：控制面在进程内把命令编成 `Wire*` 回环发给本进程 host 并每 100ms 轮询轮次结果；
    FFI ops / 控制面命令 / 插件 `call_command` 三套操作面；两份 MCP 服务端；`AsyncWorkSpec` 与子代理
    字段三处重叠；`graphData` 字符串键 + `std::any`。
  - 生命周期（L-1）：每会话 `SessionRuntime` 的驱动协程挂起时强持有自己，`~SessionRuntime()` 又调
    `stopImpl()` 触碰 channel / 定时器；io_context 先销毁再释放运行时就会访问已销毁的 asio 服务。
    需要修，但应在重构里连同 owner / io_context 存活规则一起改（plan S7），不单加守卫。
  - 生命周期（L-2）：`AgentContext::initNotifier` 注释要求只捕获 client 端点弱引用，但
    `session_runtime.cpp:97` 强捕获 `clientIO`、`ffi_runtime.cpp:468` 裸捕获 `this`，且初始化后未清空；
    一起放入 S7。
  - 按模块读实现时确认的细节：`boundaries` 有 17 条规则（含 client / 插件 / lib 反向依赖），缺的是
    lib 子目录方向检查；`AgentSessionRuntime` 已被 FFI / 插件通道 / 本地模式 / benchmark 共用（只有
    jsonl 自己启一套）；`BaseAgent::init` 已有 `InitStep` 清单（问题是步骤 lambda 全内联在 620 行函数体
    里）；`event/hub.cpp` 三条 agent 头是多余 include；插件实现没有 `plugin_manager.cpp`。详见
    analysis.md §14。
  - 清理面：`SessionServerAgentIO` 旧名注释 29 处 / 18 文件；`TODO/FIXME/HACK/XXX` 77 处；“预留/未实现”
    227 处 / 81 文件；“兼容/旧版本/遗留”措辞 105 处 / 40 文件。
- 重构建议与 13 步计划见 analysis.md §13 与 plan.md §3；确认后的实施口径见上文“关键决策”，风险见
  plan.md §6。
- 遗留事项：本次不实施重构；分析报告里“巨型实现文件未逐行通读”的说明保持有效；重构完成后需同步
  更新 `docs/zh-cn/design/`（index / tui / plugins / ffi / control-plane / ui-layer）与 `AGENTS.md`。
