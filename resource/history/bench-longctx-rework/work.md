# 实施记录

## 进度
- [x] 调研现有 benchmark / 旧长上下文 / 相关产品代码，写计划文档
- [ ] 公共驱动与报告字段
- [ ] 进程内三个形态
- [ ] 跨进程三个形态
- [ ] 注册表切换与旧场景清理
- [ ] 构建与快速验证
- [ ] 文档更新

## 第一步：调研与计划
- 读了 `agent/benchmark/*`（benchmark_main / bench_resource / bench_resource_real / bench_resource_util / bench_mem_logical / bench_report / bench_util）与 `docs/zh-cn/design/benchmark.md` 及历史实测。
- 读了产品侧：`agent/lib/src/middlewares/summarization.cpp`、`nodes/modelcall.cpp`、`agent/io/session_endpoint.cpp`、`local_host_runtime.cpp`、`client/main.cpp`（server 模式）、`client/src/mode_runners.cpp`（远程 tui/stdio）、`lib/src/ffi/*`。
- 结论与方案写到 `plan.md`。
