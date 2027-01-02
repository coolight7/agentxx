# mimalloc 在 TUI 长上下文 5 档场景下的内存代价复测 (2026-11-30)

## 基准

- 日期：2026-11-30
- 提交：`edb4b440`
- 难度：C
- 分类：基准

- 状态: 已完成 (构建 + 实测 + 报告 + 文档)
- 主题: 用 §20 的 `resource_tui_longctx` 场景 (真实 TUI + 5 插件 + 会话库, 累计内容
  20M/100M/200M/1G/2G) 复测 `AGENTXX_ENABLE_MIMALLOC` 开关的内存代价, 并量化
  `MIMALLOC_PURGE_DELAY` / `MIMALLOC_PAGE_COMMIT_ON_DEMAND` 两个调参项的效果与代价
- 基线: `docs/zh-cn/design/benchmark.md` §20.7 (2026-11-29 / `24144189`, 系统分配器)
- 结论: [docs/zh-cn/design/benchmark.md §20.9](/docs/zh-cn/design/benchmark.md)
- 数据: [resource/benchmark/2026-11-30_edb4b440_windows-tui-longctx-mimalloc](/resource/benchmark/2026-11-30_edb4b440_windows-tui-longctx-mimalloc/README.md)
- 计划/记录: [plan.md](plan.md) · [work.md](work.md)

## 关键决策

1. **同一构建目录只切开关**: 与 §10 的做法一致, 系统分配器列用切换前的产物, mimalloc 列重新
   configure/build, 其余参数 (Release + LTO、HYPERSCAN、ICF、5 插件) 完全一致。
2. **先跑一次"今天同机"的系统分配器对照再重编**: 昨天 §20.7 的数据是另一个提交、隔了一天;
   先把现有 OFF 产物跑一遍 (1 次 5 档), 确认与昨天 A/B 同区间, 再拿它当对照, 避免把机器状态
   差异算成分配器差异。
3. **Windows 用 SHARED**: MSVC + `/MD` 下静态覆盖不生效 (上游按 `_DLL` 判定), 必须
   `AGENTXX_MIMALLOC_LINK=SHARED`; 产物目录多 `mimalloc.dll` 与 `mimalloc-redirect.dll`。
4. **调参用运行期环境变量测**, 不重编: `MIMALLOC_PURGE_DELAY=0` /
   `MIMALLOC_PAGE_COMMIT_ON_DEMAND=1`, 并额外单开各一项, 分清哪个选项压 RSS、哪个压提交量。
5. 不改默认值 (`AGENTXX_ENABLE_MIMALLOC=OFF`); 本节只补数据与操作建议。

## 结论摘要

1. mimalloc 默认参数: 5 档 RSS **+22.0~31.4 MB** (48~58 → 78~82)、私有提交
   **+139.5~152.3 MB (×4.4~6.2)**、峰值 **+31.0~33.0 MB**; 差额全部是分配器的私有匿名页
   (20 MB 档 23.89 → 55.11 MB), 代码页与插件 DLL 不变。
2. 调参后 (两项都开): RSS 57.8~59.5、提交 42.4~44.1、峰值 70.13 —— 2 GB 档只比系统分配器
   高 1.5 MB, 20 MB 档仍高 9.9 MB; 峰值差距 11~13 MB 压不掉 (压缩轮先到峰值再归还)。
3. 两个选项分工明确: `PURGE_DELAY=0` 管"释放的页何时还系统"(RSS/峰值),
   `PAGE_COMMIT_ON_DEMAND=1` 管"提交粒度"(私有提交); 单开任一项只解决一半。
4. CPU 在本场景噪声内 (2 GB 档 −4~5%, 其余 ±5%), 因为 90% 以上是会话库写入的 `sys` 时间;
   注入耗时不变 (0.16 s/MB), 帧耗时不变 (0.17~0.21 ms)。
5. 默认保持 OFF; 要开就同时设两个环境变量, 并考虑轮末 `mi_collect(true)` (代码里没有调用点)。
