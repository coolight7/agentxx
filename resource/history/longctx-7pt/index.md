# 长上下文基准合并成 7 档, 压缩统一在 500K

## 目标
- 把原来分开的两组采样点合一: 活上下文 `100K` / `200K` token (第 19 节的做法) 与累计内容
  `20M` / `100M` / `200M` / `1G` / `2G` (第 20、21 节的做法), 一趟运行采 7 个点。
- 统一约定"活上下文到 500K token 时压缩" (`COMPACT_AT`), 模型上限由它推算 (`× 4/3`)。
- 实测 7 档的 TUI 与仅 server 两种形态, 并分析 server 形态的内存分布。

## 状态
- 已完成 (代码、构建、两个形态各一轮实测、5 个对照实验、文档第 22 节)

## 范围
- `agent/benchmark/bench_resource_real.cpp`: `CtxPoint` / `parseCtxPoints` / `ctxPointName`;
  主循环拆成 token 档与内容档两个分支; `COMPACT_AT` / `MODEL_MAX` / `MAX_POINT_ROUNDS`;
  note 里补采样条件。
- `agent/benchmark/bench_resource.h`、`bench_resource_real.cpp` 顶部注释、`benchmark_main.cpp`
  的模块描述: 五档 → 7 档。
- `docs/zh-cn/design/benchmark.md`: 场景矩阵与默认值说明, 新增第 22 节 (规则、结果、内存分布、
  对照实验、结论), 第 21 节末尾注明旧约定不可逐项对比。

## 关键决策
- 采样点写在同一个列表里, 用 `tok` 前缀区分单位: `tok100K` 是活上下文 token, `20M` 是累计内容
  字节。默认 `tok100K,tok200K,20M,100M,200M,1G,2G`。
- token 档只能逐轮真实对话 (注入展示历史不进 LLM 上下文), 单档轮数上限 `MAX_POINT_ROUNDS`;
  内容档沿用"真实轮次先累积 `REAL_BYTES`, 其余注入展示历史"的做法。
- 名字保持 `ctx100k` / `ctx200k`, 与第 19 节同名, 便于直接对比; 内容档继续带 `b` 后缀。
- 压缩触发点只配 `COMPACT_AT` (默认 500K), 模型上限按 4/3 推算: 中间件按"上限 75%"触发,
  这样配置与代码里的判据对得上, 不用在两个地方各写一个数。
- 默认值变了, 旧章节的复现命令会得到不同结果: 在第 21 节末尾写明要显式设
  `POINTS` 与 `MODEL_MAX=300000` 才能复现旧数值。

## 结论
- 7 档合并跑与前两档单独跑的结果一致: 活上下文完全相同 (102,846 / 206,575), 堆活对象
  7.49 / 11.68 MB 对 7.49 / 11.67 MB, RSS 差 1.5 / 2.6 MB 是页驻留噪声。
- 500K 压缩约定把平台抬高: server 稳态 45.5~51.4 MB、峰值 70.74 MB; TUI 稳态 50.2~52.9 MB、
  峰值 79.44 MB。旧的 300K 约定是 42.5~46.9 MB、峰值 50.79 MB。
- 2 GB 内容、2.14 GB 会话库时, 内存里的内容仍 3.4 MB; server 的 RSS 构成是代码页 19.6 MB
  (40%) + 私有匿名 (CRT 堆驻留页) 29.5 MB (60%), 其中会话数据只占堆活对象的 2.8 MB。
- 对照: 插件约 2.7 MB (100K 档)、会话库约 1.9 MB (100K 档); 20 MB 档关掉会话库后展示窗口
  3027 条全留内存, RSS 反而高 9.1 MB。

## 数据与报告
- 原始报告目录: `resource/benchmark/2026-12-05_2c53093d_windows-longctx-7pt/`
  (被 .gitignore 排除, 与其他报告一致), 含两个主场景的 JSON/MD 与 5 个对照实验的 JSON。
- 详细表与分析: `docs/zh-cn/design/benchmark.md` 第 22 节。
