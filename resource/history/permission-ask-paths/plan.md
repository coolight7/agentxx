# 计划：工具枚举条目的权限询问改为一次一批

## 1. 背景

`permission.mode: ask` 时，对工作目录与白名单之外的目录调用 `agentxx_filesystem_list` /
`glob` / `grep`：工具调用本身的权限判定会询问（参数里的 `path` / `file_patterns`），用户点
"允许"（不勾"记住"）后工具照常执行，但结果里只有工作目录内的条目，其余全部被静默过滤。

原因是声明式权限目标只描述"扫描起点"：工具执行前判定并询问一次参数；工具执行中枚举出实际
条目后再调 `check_paths` 做只读三态查询（`Allow` / `Deny` / `Ask`），`Ask` 按未获批准处理，
不向用户询问。于是"点了允许"只覆盖参数那一条路径的一次调用；只有勾"记住此选择"才按该路径
注册规则（最长前缀覆盖子路径），子条目才会放行。

这次改成：枚举出的条目里需要询问的，**合并成一次权限请求**问用户（一张卡片列出这批条目），
应答覆盖整批；不勾记住时只对本次工具调用的这些条目生效。

## 2. 现状调查

### 2.1 工具调用级权限判定（主程序）

- `agent/lib/src/nodes/toolcall.cpp` `prepareToolInvocation`：经 agent 全局总线发
  `RequestToolPermissionCheck`（`Topic::ToolPermissionCheck`）。
- `agent/lib/src/middlewares/permission.cpp` `PermissionMiddlewareHandle`：
  - `checkToolPermission`（3 个重载）：按工具声明（`ToolPermissionSpec.targetArgs`）从参数解析
    目标（`resolveDeclaredTargets`，数组逐项），逐个 `checkTargetPermission`；
  - `checkTargetPermission`：`decideTarget` 三态 → `Allow` 直接过、`Deny` 拒、`Ask` 走
    `requestPermission`；
  - `requestPermission(toolName, args, index, target, category, askOut)`：
    1. `accessPolicyAnswer`：会话有效授权策略 allow/deny 直接作答；
    2. 功能埋点处理链 `askInterruptChain`（`agentxx.agent.interrupt`，`InterruptRequest`）；
    3. 会话总线 `RequestPermission`（`Topic::Permission`，RR）；`respond` 里按
       `RespPermission.remember` 给该目标注册规则（`setFilesystemPermission`），
       `allowAll` 把根默认授权策略切成 allow。
- `agent/lib/src/agent/io/session_io.cpp`：会话总线的权限服务端，把 `RequestPermission` 转成
  中断询问 `requestInterrupt`（`arg.arg` = `{category, target}`，`arg.ui` =
  `preset::permissionCard(toolName, category, target)`，`interruptNode = "permission"`）。
- `agent/lib/include/agentxx/event/events.h`：`RequestPermission` / `RespPermission` 只有单个
  `std::string target`。

### 2.2 枚举条目的逐项过滤（插件侧）

- `agent/lib/include/agentxx/plugin/api/plugin_api.h` 接口表 `agentxx.agent.permission`
  （`AgentxxPluginPermissionInterface`，v3）：`register_tool_permission` /
  `unregister_tool_permission` / `check_paths`。`check_paths` 入参
  `AgentxxPluginPermissionPathQuery`（scope、session_id、paths），完成时以 JSON 数组交回三态。
- 主程序实现：`agent/lib/src/plugin/plugin_vtable_permission.cpp` `xx_check_paths` →
  `PluginMount::checkPermissionPaths`（`agent/lib/src/plugin/plugin_manager_adapters.cpp`）→
  `PermissionMiddlewareHandle::decidePaths`（只读，`Ask` 不询问）。
- SDK：`agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`
  `checkPathDecisionsAsync` / `filterPathPermissionsAsync`（`Ask` 与 `Deny` 都记为不可访问，
  查询不可用返回空数组，调用方跳过过滤）。
- 插件：`agent/plugins/agentxx_filesystem/agentxx_filesystem.cpp`
  - `runWithPathPermissions`：两段式（第一段用 `PathRecorder` 只记候选路径、不读内容；
    协程里 `filterPathPermissionsAsync` 查权限；第二段带判定结果重跑）；
  - list / glob / grep 三个工具走它；`registerReadPathPermissionAsync` 分别声明
    `path` / `file_patterns` / `file_patterns` 的读权限。

### 2.3 卡片预设与中断 UI

- `agent/lib/include/agentxx/ui_desc/interrupt_presets.h` / `src/ui_desc/interrupt_presets.cpp`
  `preset::permissionCard(toolName, category, target)`：头行三段、`summary.detail = target`、
  目标行 `• {target}`（hint, 缩进 2, 硬折行）、目录目标附 `interrupt.rememberDir` 提示行、
  `remember` / `allowAll` 勾选、`decision` 按钮。只接受单个目标。
- `agent/lib/include/agentxx/feature/points_interrupt.h`：`InterruptRequest` 的权限字段只有
  单个 `target`。
- 客户端渲染走声明式 UI（`ui_components_*` / `overlays_interrupt.cpp`），不需要改动；
  文案固定键在 `agent/client/src/io/tui/tui_i18n.cpp`。

### 2.4 约束

- 插件与主程序之间只走纯 C ABI；接口表只能在表尾追加成员：`VERSION` +1、`MIN_VERSION` 不变、
  `BASELINE_SIZE` 改为 `offsetof(第一个追加成员)`、读取用 `interfaceHas`
  （docs/zh-cn/design/plugins.md §17.4）；`boundaries` 测试冻结成员顺序清单
  （`agent/test/core/test_boundaries.cpp` `kExpected`）。
- 受检模块（verify）只涉及 `PathDecision` 的判定规则，判定入口不变（仍走 `explainTarget`），
  不改状态机、不动 Lean 模型。
- 插件代码不跑在主程序 io 线程，表调用是协程形态（`asyncTableOp` / `tableOpAsync`）；
  需要 `co_await` 的表成员参照 `plugin_vtable_session.cpp` 的 `deferredScopedTableCall`。
- 仓库里有未发布的破坏性重构，旧插件无需兼容：权限表按破坏性改动处理，重置基线与
  最低版本（不保留 v3 兼容，也不做“没有 `ask_paths` 成员就退回”的分支）。

## 3. 方案

按依赖顺序分步做，每步完成后跑对应测试模块。

### 第 1 步：主程序批量询问入口

- `events.h`：`RequestPermission` 追加 `std::vector<std::string> targets`（多个目标合并询问时填写，
  单个目标仍用 `target`，两者互斥：批量时 `target` 为空）。
- `feature/points_interrupt.h` + `src/feature/points_interrupt.cpp`：`InterruptRequest` 追加
  `std::vector<std::string> targets`，JSON 只写非空字段；`fromJson` 读可选的字符串数组。
- `permission.h` / `permission.cpp`：
  - 抽出 `requestPermissionForTargets(toolName, sessionId, scope, category, argumentsJson, targets, askOut)`：
    与现 `requestPermission` 同流程，区别在目标是一批：处理链与总线请求带 `targets`（单目标
    仍只填 `target`）；`remember` 给每个目标各注册一条规则；`allowAll` 同原来；
  - `requestPermission(toolName, args, index, target, category, askOut)` 改为按单元素列表
    委托（签名与行为不变，测试照旧）；
  - 新增公开入口
    `asio::awaitable<std::vector<PathDecision>> askPathPermissions(toolName, sessionId, scope, category, argumentsJson, paths)`：
    逐条规范化并 `decideTarget`；`Allow` / `Deny` 直接给结论；`Ask` 的（去重）合并成一次
    `requestPermissionForTargets`，允许时记 `Allow`、拒绝或问不到人时记 `Deny`（fail-closed）。
- `session_io.cpp`：`arg.arg` 在批量时带 `targets` 数组；卡片按是否有 `targets` 选择多目标重载。
- `preset::permissionCard` 新增多目标重载（`const std::vector<std::string>&`）：
  列出前 `kPermissionCardMaxTargets`（20）个目标行，超出追加 `• … (+N)` 行；`summary.detail`
  单目标为路径、多目标为 `首个目标 (+N)`；有任一目录目标时仍附 `interrupt.rememberDir` 提示行。

### 第 2 步：插件接口表与挂载

- `plugin_api.h`：权限表 v4（`MIN_VERSION` = 4，`BASELINE_SIZE` = `sizeof`），表尾追加
  `ask_paths(host, agent, const AgentxxPluginPermissionAskPathsQuery* query, cb, ud, error_out)`；
  新结构 `AgentxxPluginPermissionAskPathsQuery`（`struct_size`、`scope`、`path_count`、保留、
  `session_id`、`tool_name`、`arguments_json`、`paths`）；`plugin_spec.h` 补
  `SpecBaseline` 特化。
- `plugin_vtable_session.cpp` 的 `deferredScopedTableCall` 搬到 `plugin_vtable_common.h`
  共用；`plugin_vtable_permission.cpp` 实现 `xx_ask_paths`（校验同 `check_paths`，完成时交回
  判定 JSON 数组）。
- `plugin_mount.h` / `plugin_manager_adapters.cpp`：
  `asio::awaitable<int> PluginMount::askPermissionPaths(scope, sessionId, toolName, argumentsJson, paths, outDecisions)`
  → 中间件 `askPathPermissions`。
- `agent_plugin_kit.h`：`askPathPermissionsAsync(...)`，权限表不可用或调用失败时
  返回空数组（调用方按未获批准过滤）。

### 第 3 步：文件系统插件

- `runWithPathPermissions` 增加参数 `toolName` 与 `argumentsJson`（list / glob / grep 分别传
  `kNameList` / `kNameGlob` / `kNameGrep` 与 `args_json`）：
  1. `checkPathDecisionsAsync` 一次查全部候选路径（`PathRecorder` 上限 8192 < 单批上限 16384）；
  2. 查询不可用（长度不符）→ 与原来一样跳过过滤；
  3. 收集 `Ask` 的（去重）→ 一次 `askPathPermissionsAsync`；成功则按应答把整批改成
     `Allow` / `Deny`；失败则保持 `Ask`（按不可访问过滤，fail-closed）；
  4. `makeDecidedPathFilter` 生成判定过滤器跑第二段。

### 第 4 步：文档与测试

- 文档：`docs/zh-cn/design/plugins.md`（接口表行、§8 权限一节、中断处理链字段）、
  `security.md` §2.3、`index.md` 权限中间件一节、`ffi.md` 权限卡片一节；英文对应页同步。
- 测试：
  - `test_interrupt_bus.cpp`：`askPathPermissions` 一次询问覆盖全部 Ask 目标、`remember`
    给每个目标注册规则、`allowAll`、处理链、无 prompter 拒绝；
  - `test_interrupt_ui.cpp`：多目标权限卡片（目标行、上限截断行、目录提示行）；
  - `test_plugins.cpp` 38d-4：`ask_paths` C ABI 与 list 的端到端（ask 模式下一次询问包含
    全部条目，允许后条目出现在结果里）；
  - `test_boundaries.cpp`：成员清单加 `ask_paths`。

## 4. 边界与兼容

- 权限表 v4 按破坏性改动处理：`MIN_VERSION` = `VERSION` = 4，`BASELINE_SIZE` 重置为完整表长；
  v4 之前编译的插件需要重编，主程序未提供权限表或调用失败时批量询问返回空数组，条目按
  未获批准过滤。
- `RequestPermission` / `InterruptRequest` 增加可选的 `targets` 数组（单目标仍用 `target`）。
- 没有会话总线 / 没有应答者时批量询问按拒绝处理，条目被过滤（与改动前一致，不会多给权限）。

## 5. 验证

- 构建：`agent/script/linux_debug_build.sh`（或等价增量构建），`agentxx_test` 跑
  `permission` / `interrupt_bus` / `interrupt_ui` / `plugins` / `filesystem_tools` / `boundaries`。
- 手工：`/home/coolight/program/agentxx/agentxx-config.yaml` 的 `permission.mode: ask` 下，
  list 工作目录外目录应弹两次：参数路径一次、枚举条目（一张卡片）一次；允许后条目出现在结果里。

## 6. 风险

- `deferredScopedTableCall` 搬到公共头后两处编译都要过；不改完成通道语义。
- 一次询问带很多目标时 JSON/卡片变大：卡片展示设上限，请求本身全带；
  `remember` 会给每个目标注册规则，数量大时规则表变大（与逐项批准等价，可接受）。
- 权限判定规则不变，`verify` 受检模块无需改模型。
