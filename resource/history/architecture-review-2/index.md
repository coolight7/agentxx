# 整体代码通读与下一轮架构优化分析

## 基准

- 日期：2026-12-21
- 提交：`c14f39c3`
- 难度：S
- 分类：调研

## 目标

- 通读当前最新代码（`agent/lib`、`agent/client`、`agent/plugins`、`agent/benchmark`、`agent/ffi`、
  `agent/test` 与构建脚本），按模块分析可继续重构、优化结构与架构设计的部分。
- 允许破坏性重构，不要求兼容旧版本与旧插件。
- 产出：分模块分析报告（[analysis.md](analysis.md)）与重构计划（[plan.md](plan.md)），
  阅读进度与覆盖度见 [work.md](work.md)。

## 状态

- 已完成（2026-12-21 开始）：全量盘点与机械统计、25 组通读/抽看、分模块问题记录
  （`analysis.md` §2–§25）与下一轮重构计划（`plan.md`）均已写完；覆盖表在 `analysis.md` 末尾。

## 范围

- `agent/lib`（include + src）、`agent/client`、`agent/plugins`、`agent/benchmark`、`agent/ffi`、
  `agent/test`、`agent/schema`、`agent/js`、`agent/script`。另读 `agent/lib/CMakeLists.txt`、
  `agent/test/CMakeLists.txt`、`agent/test/AGENTS.md` 等构建/说明文件。
- 本次只读代码、写分析与计划，不改产品代码。

## 关键决策

- 分析方式：脚本生成结构与依赖统计（覆盖全部文件），25 个模块组按清单通读（报告写到会话
  临时目录 `review/<组>.md`），主代理另读核心头文件与关键实现片段并核对结论。
- 通读深度：T01–T23、T25 逐行通读；T24（测试基础设施与模块）按约定做结构级抽看。
  其中 T07、T22、T23、T25 因并发子代理被占用，由主代理自行逐行通读。
- 问题按组用字母编号（A–X，共 360 条：A-1…A-50、B-1…B-18、C-1…C-13、D-1…D-15、E-1…E-11、
  F-1…F-13、G-1…G-14、H-1…H-14、I-1…I-13、J-1…J-13、K-1…K-14、L-1…L-14、M-1…M-12、
  N-1…N-12、O-1…O-12、P-1…P-14、Q-1…Q-15、R-1…R-15、S-1…S-15、T-1…T-12、U-1…U-13、
  V-1…V-13、W-1…W-14、X-1…X-11）。
- 覆盖缺口如实记录：`agent/test` 的 160 个测试用例 `.cpp`（约 154,197 行）不在任何分组清单内，
  本次只做统计与抽看（X-1），补读安排在 `plan.md` 第 8 批。
- 与上一轮 `architecture-review` 的 S1–S13 不重复：只列该轮完成后仍存在或新暴露的问题。

## 结论

- 覆盖：25 组里 24 组逐行通读、T24 结构级抽看；360 条问题/风险已逐条写入 `analysis.md`
  （高优先级集中在跨线程与生命周期、取消语义、上下文归属、重复实现与巨型函数）。
- 主要集中点：
  - 生命周期与线程：插件回调句柄与加载任务（V-2、V-3、F-1、F-2）、chatbot / 媒体插件的
    跨线程裸指针（P-1、P-2、R-5）、A2A 任务记录与 FFI 管理器无同步（G-3、I-2）、
    benchmark 可 join 线程（U-2）、TUI 回调捕 `this`（M-7）。
  - 运行核心与 IO：`BaseAgent::init` / `runTurnAsync` / `AgentHost::spawnOneTask` 超长
    （A-14、A-34）、取消判定靠错误文案（A-35）、`SessionStore` 七职合一（A-1）、
    自动/手动压缩分叉（C-1）、输入合并丢字段（C-3）、传输满静默丢消息（C-4）。
  - 插件框架与客户端插件管理器：`ClientPluginManager` 七块职责（V-1）、SDK 头重复样板与
    裸 `user_data`（E-6、E-7）、功能埋点归属与 `CancelFn` 未接线（J-1、J-2）、
    插件多实例规则被函数级 static 破坏（T-1、R-12、Q-7）。
  - 协议 / 控制面 / FFI：A2A 与 ACP 线程假设相反（G-1）、`McpClient` 循环引用（G-4）、
    控制面超级权限与派发问题（H-1、H-2）、`ffi_api.cpp` 样板重复（I-8）。
  - 客户端与 TUI：`main()` 约 700 行（L-1）、`renderItemRows` 808 行（N-1）、
    界面主类过重（O-1）、UI 线程同步遍历与 Base64（M-6）。
  - 插件群：computer_use schema 与执行体不匹配（R-1）、`OrtModel::load` 死锁（R-2）、
    路径锁覆盖不全（S-1）、JS 引擎单文件 11462 行（Q-1）、`math_impl.h` 巨型分支（T-4）。
  - 构建 / 测试：构建脚本 11 份重复开关（W-1）、依赖下载无校验（W-3）、`gate` 两端不一致（W-7）、
    `boundaries` 跳过报通过（X-7）、四条接口表规则共用违规列表（X-6）。
- 后续：`plan.md` 按 8 个批次给出实施顺序、验证方式与回滚方式；先修高风险正确性问题，
  再做结构与重复实现整理，最后处理构建脚本与测试设施。遗留事项为 X-1（测试用例源码补读）。
