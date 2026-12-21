# 2026-09 实测: 一轮内存/体积优化 (commit 未记录)

> 原 [benchmark.md](../benchmark.md) 第 8 节; 节号沿用原文档编号, 场景、采集指标与数据标注规范见主文档。

## 8. 一轮内存/体积优化实测 (2026-09, commit 未记录)

> 本节是 2026-09 那一轮优化**当时的记录** (数值来自当时的构建, 优化前后同环境对比);
> 当时未记录 commit, 只作量级参考。依赖库重写后的重新实测见 [第 5、11 节](2026-09-26_88fee6e0-linux-windows.md)
> (2026-09-26 / 88fee6e0)。保留本节是为了说明改动的对应关系与体积收益。

优化项 (代码位置见 `docs/zh-cn/design/index.md` "内存占用与分配器调整"):

| 项 | 内容 |
|---|---|
| 链接期 ICF | `-Wl,--icf=all` (仅 mold/gold/lld; 顶层 `AGENTXX_ENABLE_ICF`, 默认 ON) |
| 符号裁剪 | 发布脚本 `strip` (与链接期无关, 产物已在 `exec/` 裁剪) |
| 分配器调整 | glibc `M_ARENA_MAX=1` + 轮末 `malloc_trim(0)`; Windows `_heapmin` |
| 持久化队列 | `PendingViewOp` 只存消息下标, 不再深拷贝消息 (会话库开启时生效) |
| 重连重放缓冲 | 条数上限之外增加 4 MB 估算字节上限 (`deltaBufferBytesCap`) —— **未保留在代码里**, 现在只有条数上限 (见 roadmap PRO-13 与 [第 23.7 节](../benchmark.md)) |

产物体积 (Release, x86_64, 已 strip):

| 产物 | 优化前 | 优化后 | 变化 |
|---|---|---|---|
| `agentxx` | 33.24 MB (未 strip) / 23.17 MB (strip) | 22.42 MB | -32.5% / -3.2% |
| `libagentxx.so` | 22.18 MB (未 strip) / 16.91 MB (strip) | 16.46 MB | -25.8% / -2.7% |
| `agentxx_benchmark` | 38.83 MB (未 strip) | 26.88 MB | -30.8% |

> 未 strip 的产物是构建方式差异 (直接 `cmake --build` 后未跑脚本的 strip 步骤), 
> 正常发布流程产物均已裁剪; ICF 在已 strip 产物上的净收益为 3.2% (cli) / 2.7% (.so)。

资源基准 (聚合 `resource`, 与优化前报告 `/tmp/base_A.json` 同环境对比; Δ 为 RSS):

| 场景 | 采样点 | 优化前 RSS | 优化后 RSS | ΔRSS | ΔVmSize |
|---|---|---|---|---|---|
| cli (同进程) | startup | 27.50 | 24.95 | **-2.55** | 611 → 290 MB |
| cli (同进程) | ctx200k | 32.15 | 29.53 | **-2.62** | 611 → 290 MB |
| tui (同进程) | ctx200k | 32.49 | 29.63 | **-2.86** | 539 → 282 MB |
| ffi (动态库调用) | ctx200k | 41.94 | 37.30 | **-4.64** | 1285 → 387 MB |
| real_tui (真实 TUI) | ctx200k | 33.38 | 30.38 | **-3.00** | 611 → 290 MB |
| split_cli (真实 server) | ctx200k | 35.49 | 33.79 | **-1.70** | 391 → 133 MB |
| split_tui (真实 server) | ctx200k | 36.07 | 33.78 | **-2.29** | 391 → 134 MB |
| split_tui (真实 client) | ctx200k | 19.32 | 17.84 | **-1.48** | 387 → 86 MB |
| server_only | 235 轮 / 200K | 35.68 | 33.65 | **-2.03** | 390 → 134 MB |
| real_tui_child (server) | ctxScaled2 | 36.21 | 33.46 | **-2.75** | 391 → 133 MB |
| plugin_attrib | 未加载任何插件 | 12.12 | 10.50 | **-1.62** | 153 → 89 MB |
| plugin_attrib | 5 插件全载 | 20.38 | 18.62 | **-1.76** | - |

CPU 与耗时 (同场景 user+sys / wall, 单位秒): 服务端场景 user 时间下降 5%~15%
(3.70→3.30 / 3.84→3.27 / 3.45→3.23), wall 时间持平或略降 (6.3→6.1 / 6.4→6.0),
即本轮优化未引入 CPU 代价。VmSize 的大幅下降来自 arena 数量减少 (未固定
mmap/trim 阈值, 后者实测会增加 15% 场景耗时)。

优化后复测的稳定性: 同一产物连续两次聚合运行, ΔRSS 均在 ±0.4 MB 内
(模块级差异表为空), 与[第 5 节](2026-09-26_88fee6e0-linux-windows.md)记录的稳定性一致。

### 后续可优化方向

1. **会话消息双份存储**: `llmMessages` (LLM 上下文) 与展示历史各持正文; 展示侧已窗口化
   (`session.view_window_messages`, 默认 400 条, 更早的回库读), 这份副本不再随会话历史
   线性增长; 200K token 历史里“两份正文”的额外开销 (约 1.9 MB) 现在主要在 LLM 侧
2. **`msgIndex_` 与 `WireDelta` 的 id/文本副本**: 每条消息的 id 在展示历史与 `msgIndex_`
   中各存一份 (现在只在窗口内, 量级已被窗口上限约束)
3. **插件静态依赖**: 每个插件各带一份 fmt/simdjson/正则/curl; 5 个常用插件合计
   ~8 MB RSS, codegraph 单独 ~6 MB (tree-sitter 语法表 + 后台预索引)
4. **线程栈**: 默认 8 MB 线程栈使 VmSize 仍有百 MB 级冗余 (RSS 影响很小)

> 展示历史窗口化 (2026-11-08, `session.view_window_messages` 默认 400) 的收益目前**量不到**:
> `agent/benchmark` 的资源场景都 `enableSessionStore = false`, 没库就不淘汰 → 展示侧仍是全量。
> 同机 release 实测 (`resource_real_tui`, 2026-11-08): startup RSS 22.79 MB / 私脏 7.70 MB,
> ctx100k 27.38 MB (view 354 条 / 524 KB), ctx200k 30.79 MB (view 708 条 / 1051 KB),
> 帧 0.19~0.21 ms; 开库 + 窗口 400 时 ctx200k 的展示侧会落在 400 条 / 600 KB 量级 ——
> 要给出差值需新增一个“开库 + N 条历史 + 重启加载”的场景。
