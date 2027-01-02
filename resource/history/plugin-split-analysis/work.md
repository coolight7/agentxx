# 实施记录

## 进度
- [x] 通读设计文档：`docs/README.md`、`AGENTS.md`、`docs/zh-cn/design/index.md`、`plugins.md`、`events.md`、`control-plane.md`、`roadmap.md`、`agent/lib/AGENTS.md`，2027-01-02
- [x] 清点 `agent/lib` 与 `agent/client` 模块与行数、内置插件清单，2027-01-02
- [x] 逐项核对插件接口表现状与缺口（接口表成员、命令表 `faces` / `safety`、功能埋点清单、广播清单），2027-01-02
- [x] 写报告第 0 ~ 3 节（结论速览、判定标准、平台现状与缺口基线、模块清点），2027-01-02
- [x] 写报告第 4 节（S1 ~ S16 逐个候选），2027-01-02
- [x] 写报告第 5 ~ 7 节（接口 / 能力 / 广播 / 埋点提议、不拆清单、实施顺序），2027-01-02
- [x] 通读报告并核对、整理（编号、数字、用词、前后引用），2027-01-02
- [x] 写 `plan.md`（分步实施方案），2027-01-02
- [x] 按用户决定修订报告、计划与任务卡片（不保留旧兼容、IID 重置、删除两个配置键、默认配置样例、I3 定表回调、广播取舍、能力通用机制），2027-01-02
- [x] 按用户决定补充跨边界载荷结构体设计（report 5.9、plan 2.5 与 0.0），2027-01-02

## 第一步：通读文档与代码

- 文档：`index.md`（概述、工具、中间件、事件系统、架构设计、代码结构）、`plugins.md`（§7 分类、§8 接口表、§9 客户端表与界面约定、§10 资源、§15 生命周期、§19 运行时、§20 广播、§21 命名与功能埋点、§22 网络）、`events.md`（事件中心与插件侧关系）、`control-plane.md`（命令表、六个出口、与端点关系）、`roadmap.md`（实施状态与未来计划，含 PRO-14）。
- 代码核对的关键点：
  - `agent/lib/include/agentxx/plugin/api/plugin_api.h` 的接口表成员清单（业务表 11 张：tools / control / permission / session / model / prompt / resources / graph / type / mount / runtime2）；
  - `plugin_vtable_session.cpp`、`plugin_vtable_prompt.cpp`、`plugin_vtable_tools.cpp` 的实际成员（确认没有写工作目录、没有段落来源、`call_tool` 只查插件工具）；
  - `plugin_manager_capability.cpp` 的 `callToolAsync`（只 `dynamic_pointer_cast<PluginTool>`）；
  - `control/builtin_commands.cpp` 45 条命令的安全级别与 `faces`（`kAllFaces = BuiltinDefault | Ffi | Plugin`，`Local` 命令拒绝插件来源）；
  - `feature/feature.h` 的取值链（插件层 priority 0，核心实现 1000）；`agentxx_point_ids.h`、`agentxx_capability_ids.h`、`agentxx_broadcast_ids.h`；
  - worktree：`tools/git_worktree.cpp`、`tools/worktree.h`、`session_meta.h`、`context.cpp` 的 `getSessionWorkDir` / `setSessionWorkDir`、`permission_group.cpp` 的 `insideWorktree` 分支、`agent_host.cpp` 的子代理工作目录继承、`prompt.cpp` 的 worktree 提示词、`code_agent.cpp` 的注册分支、`agent/lib/CMakeLists.txt` 的 `AGENTXX_ENABLE_BOOST_PROCESS`；
  - 技能 / 记忆：`skill.cpp`（键 `skills`、归属 `core:skills`、order 200）、`memory_file.cpp`（键 `memory`、归属 `core:memory`、order 100、`perSession`）、`prompt_sources.h` 的三条约定、`prompt_source_refresh.cpp`；
  - MCP / A2A / ACP：`protocol/mcp_client.h`、`code_agent.cpp` 的 MCP 加载段、`mcp_server.h` 与 `a2a_server` 只在测试里被实例化、`main.cpp` 的 `runAcpMode`、`host_messaging.cpp` 的 A2A 客户端使用；
  - 控制面：`control/*.cpp` 直接调用 `HostEndpoint` / `AgentEndpoint` / `SessionRuntime` 的方法；
  - 训练、诊断、更新检查：`training.h` / `train.cpp`、`diagnostics.cpp` 的段、`update_check.cpp`。

## 第二步：写报告与自查

- 产出 `report.md`（第 0 ~ 7 节），按"结论速览 → 判定标准 → 平台现状 → 模块清点 → 逐个候选 → 要补的能力 → 不拆清单 → 顺序建议"组织，边读边写。
- 核对与整理时修掉的问题：
  - 第 4 节编号从 4.11 直接跳到 4.14（S14 / S15 / S16 两节的编号写错），改回 4.12 / 4.13；
  - 结论速览里 S5 的"需要补的能力"多写了"会话事件订阅"（那是 S10 的前置），改回；
  - 结论速览的"功能埋点"一栏写了未提议的"工作目录解析"，改为"诊断包插件段"；
  - 客户端接口表数量说明漏了网络表，改为"9 张通用表 + 网络表 + `agentxx.ui` + `agentxx.client.*` 六张"；
  - 4.8 里编造的"MCP 144 个用例"删掉；
  - 5.1 引用了未定义的 I15（局域网发现），补上 I15；随后补 I16（会话资源清单），并按 I15 → I16 排好；
  - I1 说明里补一句"拆分后 worktree 不再用核心绑定字段，改走这条覆写"；
  - 用词检查：`util/` 目录说明那句与 I1 服务那句里各有一个停用词，换成别的说法。
- 用词扫描（只扫描本任务目录，`boundaries` 的用词规则本身跳过 `resource/history`）：按 `docs/zh-cn/design/writing-style.md` 的停用词表逐个匹配四个文件。

  结果：四个文件均无命中。

## 第三步：写 `plan.md`

- 按 `docs/README.md` §3.2 的模板写：背景、现状调查（文件与函数级）、分步方案（第 0 步接口地基 → 第 1 步 worktree / 技能 / 记忆 → 第 2 步网络与工具扩展 → 第 3 步 MCP / A2A → 第 4 步会话三工具 → 第 5 步可选项）、边界与兼容、验证、风险。
- 计划里需要实施前与用户确认的点（写在该节里，未擅自决定）：
  - 拆走 worktree 后 `worktree.enable` 是废弃改由 `plugin.list` 启用，还是保留键；
  - 拆走三个会话工具后 `subagent.enable` 的归属（核心键还是插件参数）；
  - 拆走后这些插件是否默认写进自带配置样例（默认体验是否变化）。

## 第四步：按用户决定修订（2027-01-02）

用户确认了四条前提，并提了三个问题（`agentxx_agent_runtime2` 能否改回 `agentxx_agent_runtime`、读值是否改广播、能力注册是否每类一个接口）。按决定改写三份文件：

- `report.md`：
  - §0 速览：S2 加"资源清单广播"、S5 改为"会话表补最近一轮结果；待处理中断与 agent 类型清单走广播"、S15 版本信息标广播；能力汇总里权限一栏去掉"授权策略读写"（改用 `permission.get_state` 命令 + 广播 B6）；末尾加一轮前提的说明。
  - §2.2 `runtime` 一行标注 IID 本轮改回 `agentxx_agent_runtime`；§2.4 补两行缺口（读 agent 类型清单、读会话资源清单）。
  - §4.2 加"配置键"段（`worktree.enable` 删除涉及的文件与残留键走未知键警告）；§4.3 缺什么改为表回调定稿、I16 改广播 B11；§4.5 待处理中断 / 类型清单改广播、`subagent.enable` 删除涉及的文件。
  - §5 新增 5.0（本轮前提四条）；5.1 标题改为"要补的接口项（I1 ~ I16）"，I1/I2/I3/I5 去掉版本号字样，I3 只留方案 A，I6 只留 `last_turn_result`，I10 / I16 改为广播条目，I14 定为广播方案并写明逐 token 文本不广播。
  - 5.2 改为"本轮不新增应用能力 id"（三项各自的去处）；5.3 给频道编号 B1 ~ B13 并补 types / resources / host.info / language，加两条使用约定（按会话各一份的值、高频频道限频）；5.4 删 `agentxx.agent.prompt.section`；5.5 C4 说明与 B12 同一份内容；5.6 加两条不做；新增 5.7（广播与接口表的取舍：五条判据、保留查询的五类、调整对照表）与 5.8（能力是通用机制：一张 `agentxx.capabilities` 表 + 应用声明 id 清单，不是每能力一个接口）。
  - §7 第 0 步加三件前置；第 2 步去掉 I10；第 4 步引用改广播 B8/B10。
- `plan.md`：新增 1.3（已定前提四条 + 广播取舍四条）；2.1 改为"本轮按重置处理"；2.4 第 6 条改为重置规则、补第 8 条（配置键与 `config_keys`）；第 0 步新增 0.0（IID 改回、四件套重置、§17 补句、删两个配置键、验证）与 0.5 改为广播声明；0.1 ~ 0.3 去掉版本号、0.3 删备选方案；第 1 步配置迁移改为直接删键 + 默认样例加插件、目录清单改订阅 B11；第 2 步去掉 I10；第 4 步前置与配置改写；§4 边界与兼容重写（不保留兼容、旧插件重编、旧配置残留键警告、默认样例写插件）；§6 风险改三条。
- `index.md`：结论补一段本轮修订要点。

## 第五步：按用户决定补充载荷结构体设计（2027-01-02）

用户确认把跨边界的参数与结果从"一段字符串"改成载荷结构体（`PluginxxPayloadView`：`meta` + `data[]`），并给了几条修正。改写：

- `report.md`：
  - §0 末段与 §5.0：本轮前提补第 5 条（载荷统一成结构体，集中一次改完）；§5.0 由"四条"改"五条"。
  - I3：回调改成交回载荷结构体（`data[0]` = 段落文本、`meta` = 段落属性）；I7：`http.chunk` 的块内容放 `data[0]`、`http.end` 的字段放 `meta`。
  - 新增 5.9：现状、结构定义（`PluginxxDataView { name, bytes }`；`PluginxxPayloadView { struct_size, meta, data, data_count }`）、8 条规则、改造点表、实施顺序（第 0 步最前）。
  - §7 第 0 步：前置由三件改四件（加"载荷统一成 `PluginxxPayloadView`"）。
- `plan.md`：
  - 1.2 与 1.3：加入第 5 条决定；引用改 0.1。
  - 新增 2.5（跨边界载荷现状：`abi.h` / `tables.h` / `net.h` / `host_core.h` / `broadcast_registry.h` / `plugin_api.h` / `tool_result_frame.h` / kit 的载荷位置，含 260 处 `PluginxxOperatorCallback` 与 101 处 `PluginxxOperatorNotify` 的规模）。
  - 第 0 步新增 0.0（载荷结构体替换），原 0.0 ~ 0.5 顺延为 0.1 ~ 0.6，并同步所有引用（2.4 第 6 条、第 1 步、第 4 步、§4、§6 风险表）；§6 新增一行风险。
  - 上一轮记录里的 0.0 ~ 0.5 编号已顺延为 0.1 ~ 0.6。
- `index.md`：关键决策补载荷结构体一条，结论补 5.9 与 0.0。

按用户意见定下的取舍（写进了报告 5.9）：名称一律用"载荷结构体"（不用口语化的别名）；`PluginxxPayloadView.meta` 不叫 `info_json`，不限定 JSON、不限大小（"短信息放 meta"只是写接口时的建议）；`data` 项只保留 `name` + `bytes`，**不加 media type 字段**（类型信息放 `meta` 或由接口约定）；全部借用视图；广播不按 `cache` 限制 `data`；落法选统一（不做渐进）；工具结果一起并进来（删 `tool_result_frame.h` 与 `done_text` / `done_frame`）。

## 遗留事项

- 本轮只做分析与规划，没有改产品代码、接口表或文档（`docs/zh-cn/design/` 未改动）。
- 上一轮列的三个"实施前与用户确认"的点已由用户决定：`worktree.enable` 与 `subagent.enable` 都删除；拆走的插件直接写进默认配置样例；I3 采用表回调（方案 A）。
- 实施前仍需核定的细节：新增成员的签名与 `spec_json` 字段；5.3 的 13 条广播的载荷字段（B13 是否要加）；插件名与拆分粒度（`agentxx_skill` 与 `agentxx_memory` 是否合成一个）；C1 ~ C3 客户端表是否随 S15 一起做。
- 载荷结构体各接口的 `meta` 约定（逐表在接口文档里写：哪些字段、是否 JSON）与两个结构体（`PluginxxDataView` / `PluginxxPayloadView`）的最终命名，实施时再与 `abi.h` 的注释风格一起定。
- 5.0 的接口重置会把 `agentxx_agent_session3` / `agentxx_agent_runtime2` 改名，仓内引用已在 5.0 列全；外部插件与脚本要跟着改。
- 报告 3.1 节的行数来自 `agent/lib` 当前工作区（含未提交改动），只用于比较规模，不作为验收数字。
