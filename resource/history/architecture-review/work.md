# 实施记录：整体架构梳理

## 进度

- [x] 建立目录与文件骨架（2026-12-19）
- [x] 通读并记录：全局模块地图与构建目标（analysis.md §1）
- [x] 通读并记录：核心 agent 与上下文（analysis.md §2）
- [x] 通读并记录：会话 IO 与协议（analysis.md §3）
- [x] 通读并记录：图节点、中间件、功能埋点与提示词源（analysis.md §4）
- [x] 通读并记录：事件中心与后台任务（analysis.md §5）
- [x] 通读并记录：插件系统（lib 侧）（analysis.md §6）
- [x] 通读并记录：控制面与 FFI（analysis.md §7）
- [x] 通读并记录：协议（Provider / MCP / A2A / ACP）（analysis.md §8）
- [x] 通读并记录：工具与 util / store（analysis.md §9）
- [x] 通读并记录：客户端（TUI / CLI / stdio / jsonl / 训练）（analysis.md §10）
- [x] 通读并记录：插件实现与测试 / 构建（analysis.md §11）
- [x] 汇总问题清单、重构步骤，核对并整理分析报告（analysis.md §12–§14、plan.md）
- [ ] 按 plan.md 分批实施重构（本轮不做；等确认选项后另建任务或续做）

## 2026-12-19 第一轮：骨架与全局地图

- 新建 `index.md`、`plan.md`、`work.md`、`analysis.md`（报告单独一份，边读边补）。
- 统计代码规模（不含 build/third_party）：`agent/lib` 123,169 行（`agent` 34,160、`plugin` 34,119、
  `protocol` 11,347、`control` 9,408、`middlewares` 6,701、`ffi` 5,927、`event` 4,917、`nodes` 4,680、
  `tools` 4,023、`util` 3,581、`feature` 2,978、其它约 1.3k），`agent/client` 33,224 行（`io/tui`
  24,939），`agent/test` 143,577 行，`agent/benchmark` 10,636 行；插件 26 个 `agentxx_*` + 8 个示例。
- 用 `#include "agentxx/..."` 统计子目录之间的依赖，发现 `event` / `util` / `plugin` / `control`
  都有反向依赖 `agent` 的边（analysis.md §1.2 表 D-1..D-7），记下具体文件与包含行。
- 读 `docs/zh-cn/design/index.md` 架构与数据流部分，确认当前设计自述与目录一致。

## 2026-12-19 第二轮：核心对象、IO、其他区域与报告初稿

- 核心：读 `agent_host.h`、`base_agent.h`、`context.h`、`session_runtime.h`、`config.h`、`async_work.h`、
  `agent_runner.h`、`host_endpoint.h`、`control_plane.h`、`middleware.h`、`event_stream.h`、
  `plugin_manager.h` / `plugin_mount.h` 的关键声明，扫 `base_agent.cpp` / `agent_host.cpp` /
  `session_runtime.cpp` / `host_endpoint.cpp` / `hub.cpp` / `ffi_ops.cpp` 的函数表。
- 逐节写入 analysis.md §2–§11：问题带编号（C/I/E/P/F/T/U/K/N 各组）和文件、函数、行号定位；
  §12 汇总，§13 给出目标目录草案与 13 步重构建议，§14 列出要同步的文档。
- 回答“`~SessionRuntime` 的问题是否需要修”：写入 analysis.md §2.3（编号 L-1），结论是结构上需要修，
  但应放在重构里连同会话运行时 owner 与 io_context 存活规则一起改（plan S7），不单加守卫。
- 目前未改任何产品代码。

## 遗留事项

- 待用户确认 plan.md §6 的选项（改名、`AgentHost` 拆分粒度、是否拆库目标、是否移出 client 插件管理器、
  从哪批开始）后，按 plan.md 分批实施；实施时同步更新对应设计文档与生成物。
- 报告未逐行通读巨型实现文件（TUI 渲染、各插件实现、`openai_provider.cpp` 等），后续改到这些区域时
  在对应步骤里补读，必要时补进 analysis.md。
