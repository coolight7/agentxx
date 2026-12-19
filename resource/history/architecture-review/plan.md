# 计划：整体架构梳理与重构准备

## 1. 背景

（现状与问题清单见 [analysis.md](analysis.md)；本节只写为什么做。）

- `agent/lib` 已到 12.3 万行、`agent/client` 3.3 万行，目录按“层”分了名字，但依赖没有形成单向：
  `event`、`util`、`plugin`、`control` 都反向依赖 `agent`（analysis.md §1.2 的 D-1..D-7），
  `AgentContext` 的头文件又把节点、中间件、插件、协议、功能埋点都带进每个包含者。
- 几个核心类是“什么都装”的：`AgentHost`、`AgentContext`、`Session`、`SessionRuntime`（每会话运行时）、
  `ControlPlane`、`TUIClientAgentIO`（analysis.md §2、§3、§7、§10）。近期刚做的 host 级连接改动又给
  `HostEndpoint` / `SessionRuntime` 加了不少职责，这次一起理顺。
- 分支上的破坏性改动（agent-io 协议 v6、host 级连接、控制面上移 host）还没发布，可以借这个窗口
  清理旧名、死代码与只为旧版本保留的兼容分支（`SessionServerAgentIO` 残留 29 处、标记退役的常量、
  227 处“预留/未实现” 等）。
- 目标：按“先拆头文件与搬家、再拆类、最后调模块边界”的顺序重构，让每层只依赖下面一层，
  让大对象变回职责单一的中等对象；重构前先把分析报告与步骤定下来，逐项执行、每步验证。

## 2. 现状调查

完整内容在 [analysis.md](analysis.md)。下面只列重构会碰到的结构性事实：

- 依赖方向：`event/event_stream.h` 同时放通用 `EventBus` 与 agent 专用的 `EventBridge`；
  `event/hub.cpp` 留着三条多余的 agent 头（实际只用到 `conversation_types.h` 的投递词汇）；
  `util/diagnostics.cpp` 依赖 `AgentHost` / `Context` / `SessionStore`；`plugin_manager_vtable.cpp`
  依赖 `control/*`；`control_plane.cpp` / `commands_*.cpp` 依赖 `context.h` / `wire_protocol.h`
  （analysis.md §1.2）。
- 核心对象：`AgentHost`（480 行头 / 2032 行 cpp）有容器、共享设施、插件管理器、异步任务门面、
  子代理派生、会话占用表、跨 agent 消息、端点、控制面；`AgentContext` 30+ 公开字段；
  `Session` 混合展示历史窗口 / 持久化节流 / LLM 上下文 / 直播槽 / 待注入输入 / worktree / 语言 /
  取消令牌 / 模型名；`SessionRuntime`（`host_endpoint.h`）混合输入队列、同步重放、中断、宽限、
  输入持久化、后台任务刷新（analysis.md §2、§3）。
- 名字：每会话运行时 `SessionRuntime` 与本地运行壳 `AgentSessionRuntime` 混淆（C-4）。
- 重复与回环：控制面在进程内把命令编成 `Wire*` 发给本进程 `HostEndpoint`，并每 100ms 轮询轮次结果
  （F-2）；FFI ops、控制面命令、插件 `call_command` 并存（F-4）；两份 MCP 服务端（T-2）；
  `AsyncWorkSpec` 与子代理字段三处重叠（E-3）；`graphData` 字符串键 + `std::any`（N-1）。
- 生命周期：`SessionRuntime` 的驱动协程挂起时通过等待队列强持有自己，`~SessionRuntime()` 又会调
  `stopImpl()` 触碰 asio 对象；如果 io_context 先销毁再释放运行时，就是访问已销毁的 asio 服务
  （analysis.md §2.3，编号 L-1）。端点与容器间已用弱引用和 `HostEndpoint::ioCtx_` 打了补丁，但
  “谁比 io_context 活得久”仍靠注释与约定（I-5）。另外 `AgentContext::initNotifier` 的两处赋值违反
  了注释要求的弱引用约定：`session_runtime.cpp:97` 强捕获 `clientIO`，`ffi_runtime.cpp:468` 裸捕获
  `this`，且初始化后没有清空（analysis.md §14.1，编号 L-2）。
- 边界与构建：`boundaries` 已有 17 条规则（client 依赖、插件 SDK 依赖、lib 不依赖 client、渲染层与
  客户端模型层边界、接口表四件套、用词、平台宏等），但 lib 子目录之间没有依赖方向检查；
  `agent/lib/CMakeLists.txt` 用 `GLOB_RECURSE` 收源，库内部只有一个大目标。

## 3. 方案

分五批，每批单独提交、跑对应测试模块；每批结束后 `boundaries` 必须通过。步骤编号与分析报告
§13.2 一致。

### 批一：改名、删死代码、拆头文件（不改行为）

| 步骤 | 改什么 | 验证 |
|---|---|---|
| S1 命名与死代码 | 本地运行壳 `AgentSessionRuntime` 改名 `LocalHostRuntime`（文件改 `local_host_runtime.{h,cpp}`），每会话 `SessionRuntime` 保留原名；清理 `SessionServerAgentIO` 旧名注释与 `ffi_runtime.h` 死前向声明；删除已退役的 `graphDataKey_messageCheckInfo` 等；逐项处理“预留/未实现”里不再需要的项（清单另列） | 构建 + `boundaries` + 全量 |
| S2 拆协议与事件头 | `event/event_stream.h` 拆为 `event_bus.h`（只放 `EventStream` / `RequestResponseStream` / `TimerEventStream` / `EventBus`）+ `agent/stream/event_bridge.{h,cpp}`（`EventBridge`）；删除 `event/hub.cpp` 里多余的三条 agent include，把 `InputDelivery` / `kInputSourceEventPrefix` 移到公共类型头；`agent_io_transport.h` 拆为 `wire_messages.h`（纯 Wire 结构）+ `transport.h`（`AgentIOTransportBase`）；wire 编解码不再 include `config.h`（模型配置 <-> Wire 的转换移到使用侧） | 构建 + `wire_schema` + 全量 |
| S3 剥底层的反向依赖 | `util/diagnostics.cpp` 移到 `agent/diagnostics`（或 `host/`）；`util/share_store_offload.*` 移到 `core/`；`media_attachment.h` 移到公共类型模块（如 `base/`）；`interrupt_ui.h` / `interrupt_presets.h` 移到公共界面描述模块（只依赖 base）；`util/settings_db.cpp` 与 `config_static.h` 的依赖整理 | 构建 + 全量 |

### 批二：拆核心对象（行为不变，调用点随改）

| 步骤 | 改什么 | 验证 |
|---|---|---|
| S4 拆 `AgentHost` | 拆出 `AsyncWorkService`（持有 `AsyncWorkManager`，删掉 `AgentHost` 上十余个转发方法）；`SessionClaims`（两张占用表与锁）；`HostMessaging`（mailbox + A2A 桥接）；`AgentHost` 只留根/节点/挂载/子代理派生/共享设施组装与端点、控制面的挂点 | `agent_host`、`async_work`、`remote_agent`、`ffi_c_api` |
| S5 拆 `Session` | 拆 `ViewHistory`（窗口 + 淘汰 + 持久化队列与 hooks）、`LlmContext`（messages + 消息 id + JSON 缓存 + 节流写入）、`SessionMeta`（语言 / 模型名 / worktree / 取消令牌 / deltaSeq）；`Session` 变薄或由 `SessionsManager` 组合以上成员 | `session_persistence`、`session_sync`、`session_admin`、`wire_schema`、全量 |
| S6 拆每会话运行时 | 拆 `SessionRuntime` 为：`SessionInbox`（消息队列 + collect 窗口 + 待注入输入）、`DeltaReplayBuffer` + `SyncBuilder`（重放与同步载荷）、`InterruptBroker`（pending / 超时 / 压缩应答）、`GraceTimer`、`InputLedger`（输入记录持久化）；`HostEndpoint` / `AgentEndpoint` 与它经接口交互，减少 `friend` | `input_delivery`、`session_sync`、`session_admin`、`remote_agent`、`cancel` |

### 批三：生命周期收尾（对应 L-1、L-2、I-5）

| 步骤 | 改什么 | 验证 |
|---|---|---|
| S7 会话运行时与 io_context 的存活关系 | `SessionRuntime` 由 owner（`AgentEndpoint`）显式持有；驱动协程挂起时不强持有运行时（协程帧只拿弱引用，运行时在局部强引用里跑一轮，等待前释放；channel / 定时器由 owner 的驱动器对象持有）**或** owner 析构前 `stop()` 全部会话后 `ioCtx_->restart(); ioCtx_->poll();` 直到无残留处理器；`~SessionRuntime` 不再调 `stopImpl()`；同时修 L-2：`session_runtime.cpp:97` 的 `initNotifier` 强捕获 `clientIO`、`ffi_runtime.cpp:468` 的裸捕获 `this` 改弱引用并在关闭时清空；把“asio 对象先于 io_context 析构”写成注释与断言，并记入 `docs/zh-cn/design/implementation-notes.md` §5 | ASan 下循环跑 `input_delivery`、`jsonl_mode` 各 8 次 + 全量 |

### 批四：控制面、插件、配置

| 步骤 | 改什么 | 验证 |
|---|---|---|
| S8 控制面分拆与去回环 | 把 `ControlPlane` 拆为：命令实现（纯业务，直接调用 host / 会话服务接口，不再把命令编成 `Wire*` 发给本进程）、HTTP 路由与 SSE、鉴权与令牌、发现（mDNS）、设备存储、深链接、URI scheme、MCP 桥；`waitTurnResult` 的 100ms 轮询改成事件/等待票据；远程客户端仍走 Wire 协议 | `command_tools`、`remote_agent`、`control_*`、`ffi_c_api`、`jsonl_runner` |
| S9 插件模块整理 | `client_plugin_*` 与界面描述层运行时在库内归到 `plugin/client/` 子目录（保留在 `libagentxx`：FFI 运行时需要由库加载和管理 client 插件），目录上分清两端；`plugin_channel_agent_io.*` 移到 `agent/io/`；`plugin_manager_vtable.cpp` 按接口表拆成多个文件；去掉 `plugin → control` 头文件依赖（插件命令注册改经宿主端口/回调）；`PluginMount::Entry` 按注册类别拆子结构；审查 `agent_plugin_kit.h` / `client_plugin_kit.h` 的体量与拆分可行性 | `plugins`、`client_plugins`、`plugin_runtime`、`boundaries` |
| S10 配置与数据模型拆分 | `AgentConfig` 拆为 `AgentSettings`（可序列化）与 `SubagentOverrides`（瞬时字段）；`ModelConfig` 拆为连接配置 / 请求选项 / 能力位（或明确分组）；`AsyncWorkSpec` 与 `events::SubagentBatchItem` 合并为一份子代理任务参数；`AsyncWorkEntry` 拆展示视图与内部条目 | `config_loader`、`ffi`、`agent_host`、`async_tools`、`agent`、全量 |

### 批五：中间件状态、客户端与构建

| 步骤 | 改什么 | 验证 |
|---|---|---|
| S11 中间件状态与节点 | `MiddlewareContext::graphData` 的字符串键 + `std::any` 改为类型化槽（per-session 状态类或 typed key），清掉已退役的键；`WrapHandleBaseNode` 与中间件链的依赖抽出来，减少节点对插件/协议头的依赖 | `summarization`、`permission`、`agent`、`cancel`、全量 |
| S12 客户端 | `TUIClientAgentIO` 拆为“客户端端点 / 请求应答”与“界面状态与动作分发”，插件 UI 适配独立；`overlays` / `ui_components` 按功能拆分；`config_loader.cpp` 按 yaml 段拆分；客户端只 include 库的公开类型头 | `tui_widget`、`tui_settings`、`tui_scroll`、`jsonl_runner`、`config_loader`、`stdio` |
| S13 构建约束 | 在现有规则 1–3（只覆盖 client / 插件 / lib 整体边界）之上，给 `boundaries` 加 lib 子目录依赖方向检查（禁用 include 方向列表），避免重构后反弹；按子目录拆 OBJECT 目标、把 `file(GLOB_RECURSE)` 改成显式源列表，视需要一起做 | `boundaries`、全量 |

### 3.1 步骤依赖与默认顺序

```
S1 → S2 → S3 → S4 → S5 → S6 → S7 → S8 → S9 → S10 → S11 → S12 → S13
```

- S1/S2/S3 是纯搬家，先做，后面的拆类在干净的依赖上做。
- S6 与 S7 有交集（都在改 `SessionRuntime` 的持有方式），建议先做 S7 的存活关系改造再拆 S6，
  或一次改完（拆完后 owner 已经明确，生命周期更简单）。实施时按实际情况调整。
- S8 依赖 S2 的协议拆分与 S4 的 host 服务对象；S9 依赖 S4（宿主端口）与 S10（插件配置字段）的
  接口约定。
- S10 会改对外配置键与 FFI 入参结构，需要同步 `config-keys.md`、`ffi.md` 与 Dart 绑定说明。

## 4. 边界与兼容

- 允许破坏性改动：旧版本配置文件 / 旧插件二进制 / 旧线协议字段不需要兼容；重构中遇到只为旧版
  保留的分支可以直接删（但要在提交信息里写明）。
- 对外接口改动要同步：
  - 插件接口表（19 张 agent / 17 张 client）：增删成员或改签名时四件套与 `boundaries` 校验保持一致
    （IID / `struct_size` / `VERSION`+`MIN_VERSION` / `BASELINE_SIZE`），并更新 `docs/zh-cn/design/plugins.md`。
  - FFI 33 个导出符号：`ffi_api.h` + `ffi_symbols.map` + 同名 op 一起改，并同步 `ffi.md`、
    `agent/ffi/dart/ffigen.yaml` 与示例。
  - 配置键：`config-keys.md` 由扫描生成，改动后跑 `agentxx_test config_keys`。
  - 线协议：`AGENTXX_UPDATE_WIRE_SCHEMA=1 agentxx_test wire_schema` 重新生成
    `agent/schema/wire-schema.json` 与 `wire-protocol-fields.md`；`kVersion` 相应递增（当前 6）。
  - 生成物：`agentxx_ui_kit.g.h` / `agentxx_ui_blocks.g.h` 与 kit 文档由 `agent/schema/` 生成，不手改。
- 文档同步规则：改中文 `docs/zh-cn/design/` 后检查 `docs/en/design/` 对应章节；`AGENTS.md` 里
  接口表数量、硬性规则如与代码冲突要一并修正。

## 5. 验证

- 每个步骤：`--quick lib` / `--quick test` / `--quick client` 构建，对应测试模块 + `boundaries`；
  每一步提交前跑 `agentxx_test boundaries` 与 `git diff --check`，文件保持 UTF-8 无 BOM + LF。
- 每批结束：跑全量 `agentxx_test --log-level warn`（当前基线 `Total: passed=45448 failed=0`，新增测试会更多）。
- 生命周期（S7）：ASan 下 `input_delivery` / `jsonl_mode` 各循环 8 次（当前基线均 0 失败）。
- 对外改动（S2/S8/S9/S10）：跑 `wire_schema`、`ffi_c_api`、`config_keys`、`plugins`、`client_plugins`、
  `control_*`、并核对 `docs/zh-cn/design/` 与英文对应章节。
- 文档与用词：`boundaries` 规则 15（停用词检查）通过；新改的注释与文档按
  `docs/zh-cn/design/writing-style.md` 写。

## 6. 风险与已确认决策

- 风险：
  - 拆类时容易把“隐式约定”（谁在 io 线程调、谁拥有谁、谁负责清空）搬漏；每步拆完先在测试与
    Debug 断言里确认线程与生命周期，再往下拆。
  - `AgentContext` 公开字段被插件接口表、节点、中间件、客户端、控制面同时读写，一次性封装成
    访问器改动面很大；建议先拆文件/加分组，再逐步用访问器替换热点字段。
  - S8（控制面去回环）会改变控制面与 host 的交互方式，需保证 HTTP/MCP/深链接/插件命令/FFI 六个出口
    行为一致；先补现有命令测试再改实现。
  - S9 拆 `plugin_manager_vtable.cpp` 时容易改错表成员顺序（`boundaries` 校验四件套，提交前必跑）。
  - S10 改配置模型会影响 `config_loader`、FFI 配置 JSON、测试快照，需要分批迁移。
  - S12 改 TUI 结构改动面大，优先只把连接/端点与界面状态分开，其它大文件拆分视时间安排。
- 回滚：每一步单独提交，出问题按提交回滚该步，回滚后重跑该模块测试与全量。
- 已确认决策（2026-12-19）：
  1. 允许改类名，需要时也可以整理代码文件与目录结构：本地运行壳 `AgentSessionRuntime` 改名
     `LocalHostRuntime`（文件改 `local_host_runtime.{h,cpp}`），每会话 `SessionRuntime` 保留原名。
  2. `AgentHost` 拆成独立对象（S4：`AsyncWorkService`、`SessionClaims`、`HostMessaging`）。
  3. `boundaries` 可以加 lib 子目录依赖方向检查；按目录拆分编译目标视需要一起做（S13）。
  4. client 插件管理器不移出 `libagentxx`（FFI 调用时由库加载和管理 client 插件），库内归到
     `plugin/client/` 子目录（S9）。
  5. 按 S1 → S13 的默认顺序从批一开始实施。
