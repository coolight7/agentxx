# 计划: mimalloc 内存代价复测 (TUI 长上下文 5 档)

## 1. 背景

- `AGENTXX_ENABLE_MIMALLOC` 默认 OFF 的依据是 §10 / §12 的两批数据 (2026-09 Windows cli 与
  Linux 真实 server): mimalloc 默认参数下 100K 上下文专用工作集 31.8~47.6 MB (系统分配器
  8.2~8.5)、提交 224 MB (系统 21~24), 即"2~4 倍常驻 / 5~6 倍提交"。
- 那批数据是**无插件 + 单 mock 模型 + cli 逐轮输入**的形态; §20 的 TUI 5 档是现在的主场景
  (TUI 界面线程 + 5 插件 + 会话库 + 展示历史注入), 尚未做过分配器对照。
- 需要回答: 当前代码下打开 mimalloc 多花多少内存; §10.4 的"调参能压住提交量"是否仍成立、
  代价 (吞吐/CPU) 是什么; 默认值与使用建议是否需要更新。

## 2. 现状调查

- 接入实现: `agent/cmake/agentxx_mimalloc.cmake` 的 `agentxx_mimalloc_attach(target)`, 只作用于
  最终程序 (`agentxx` / `agentxx_test` / `agentxx_benchmark`); STATIC 与 SHARED 两种链接方式,
  Windows 上 SHARED 需要 `mimalloc.dll` + `mimalloc-redirect.dll` 与 exe 同目录。
- 顶层依赖: `agent/CMakeLists.txt` 的 `mimalloc_repo` ExternalProject (3.5.3), 且
  `agentxx_{client,test,benchmark}_repo` 都 `DEPENDS mimalloc_repo`。
- 运行确认: `agent/client/main.cpp` 在 `AGENTXX_ENABLE_MIMALLOC_D` 下打印
  `[Allocator] mimalloc <ver>` (调用 `mi_version()`), 同时保证 DLL 不被按需导入优化掉。
- 基准场景: `agent/benchmark/bench_resource_real.cpp` 的 `benchResourceTuiLongCtx`, 默认参数就是
  §20 的 5 档 (`AGENTXX_TUI_CTX_POINTS=20M,100M,200M,1G,2G`); 报告字段含 RSS / 私有提交 /
  峰值 / `HeapSummary` / 模块分解 / 每区间 CPU 与 wall。
- 代码里的堆归还: `tuneProcessAllocator()` / `releaseFreeHeapPages()` 走 `_heapmin` /
  `malloc_trim`; **没有** `mi_collect` 调用点 (即 mimalloc 侧只在 purge 线程到期时归还)。

## 3. 方案

1. 记录当前 release 构建状态 (`AGENTXX_ENABLE_MIMALLOC=OFF`, 11-30 01:40 产物) 与机器负载。
2. 用现成 OFF 产物跑 **1 次完整 5 档** 作为"今天同机对照", 与昨天 §20.7 的 A/B 比对区间。
3. 用 `AGENTXX_ENABLE_MIMALLOC=ON` + `AGENTXX_MIMALLOC_LINK=SHARED` 重新 configure/build
   (`agent/script/windows_release_build.bat`, 依赖已就绪, `AGENTXX_SKIP_AUTO_DEPS=1`)。
4. 校验分配器真的接管: `dumpbin /dependents` 看 `mimalloc.dll`; `agentxx --dump-config` 看
   `[Allocator] mimalloc 3.5.3`; benchmark 运行期间看进程模块表。
5. 跑 **2 次完整 5 档** (A/B)。
6. 跑调参列: 两项同时开 **1 次完整 5 档**; 另各单开一项跑 20 MB 档 (区分作用环节);
   再补调参 20 MB / 2 GB 单点 (最早期快速判断)。
7. 对比维度: RSS / 私有提交 / 峰值 / 私有匿名分解 / `HeapSummary` / 每区间 CPU / 帧耗时 /
   注入耗时 (调参是否拖慢写入)。
8. 产出: 数据目录 README + `benchmark.md` §20.9 + 本任务三件套。

## 4. 边界与不做的事

- 不切换默认值: 结论若仍是"OFF 更省", 只补文档与操作建议。
- 不做 STATIC 变体 (Windows `/MD` 下静态覆盖不生效, 上游按 `_DLL` 判定); 不在 Windows 上验证
  `mi_collect` 轮末调用的收益 (需要改代码 + 重编, 属于后续任务)。
- 不改基准场景参数, 保证与 §20.7 可比。
- 不改 `agent/third_party/` 内代码。

## 5. 验证与判定

- 对照有效性: 今天 OFF 对照的 5 档 RSS 应落在昨天 A/B 区间 (±4 MB 以内), 否则先排查机器状态。
- 分配器生效: 导入表含 `mimalloc.dll`; 运行时模块表含 `mimalloc.dll` 与 `mimalloc-redirect.dll`;
  `HeapSummary` 的 `堆在用` 从 13.6 MB 掉到 1 MB 以下 (分配已不在 CRT 堆)。
- 数据一致性: 三个配置的"内存里的内容"都是 3.6 MB、"活上下文"87K~96K token, 说明场景一致,
  差异只来自分配器。

## 6. 风险

- 单次运行 8~9 min、2 GB 档需要 ~2.2 GB 临时磁盘; 磁盘不足会让注入阶段失败 (本次 C/D 盘各剩 ~85 GB)。
- 机器负载 (VS Code/cpptools) 会造成 ±2~4 MB 波动: 每配置至少 1~2 次运行, 关键差异按区间判断。
- 调参项的吞吐代价需要与"同注入量"的区间比较: 单点 2 GB 运行会把 2 GB 一次性注入, 不能直接与
  5 档运行里的 1 GB 区间比; 因此补跑调参完整 5 档作为主数据。
