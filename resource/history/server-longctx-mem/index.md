# 仅 server 形态 7 档长上下文: 内存构成与可优化点

## 基准

- 日期：2026-12-08
- 提交：`587a5bb7`
- 难度：B
- 分类：基准

## 目标

1. 在现码 (Release + LTO, 系统分配器) 上重跑 `agentxx_benchmark resource_server_longctx`
   的 7 个采样点 (`tok100K,tok200K,20M,100M,200M,1G,2G`)。
2. 拆清楚常驻内存的构成: 代码页 / 堆活对象 / 堆空闲页 / 线程栈 / 数据文件,
   并把"堆活对象"再往下分到具体持有者。
3. 给出可以降低内存的改动点, 每条带实测依据与预估收益。

## 状态

- [x] 现状调查 (代码/文档/历史记录)
- [x] 重建 release 基准程序 (仓库 12-05 之后有改动, 现有 exe 已过期)
- [x] 第一轮: 默认参数 7 档, 取基线数据 (244 轮 / 502.6 s)
- [x] 加堆块直方图探针 (Windows `HeapWalk`) 与堆收缩回收量 (`HeapCompact`)
- [x] 第二轮: 带探针复测, 归属堆活对象; 修正采样期造 DOM 的偏差并做对照
- [x] 定向对照 (文本测量 A/B; 插件与会话库沿 12-05 的数据)
- [x] 写分析结论与优化建议, 更新 `docs/zh-cn/design/benchmark.md` (新增第 23 节)

## 相关历史

- `resource/history/longctx-7pt/`: 7 档采样点与 500K 压缩约定的实现记录
- `resource/history/server-longctx-bench/`: `resource_server_longctx` 模块本身
- `docs/zh-cn/design/benchmark.md` §21、§22: 前两次实测与内存分布
