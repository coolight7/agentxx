# Linux Release 收尾: zstd 自建 + TUI 基准收尾死锁

## 基准

- 日期：2026-11-30
- 提交：`cd670a3b`
- 难度：B
- 分类：bug 修复

## 目标

1. curl 的 zstd 解码能力改为**本仓自带**的 zstd (submodule, 固定 v1.5.7), 三平台都显式
   `CURL_ZSTD=ON`, 并显式关闭 `CURL_BROTLI` 与 `CURL_USE_NGHTTP2` —— 产物仍然只依赖系统库。
2. 修掉 Linux 上 `resource_real_tui` / `resource_tui_longctx` **收尾偶发死锁/abort**。
3. Linux Release 构建与基准跑通, Windows / Linux 两棵树同步。

## 范围

- 构建: `agent/CMakeLists.txt`, `.gitmodules`, `agent/third_party/zstd/` (新 submodule)
- 基准: `agent/benchmark/bench_resource_real.cpp` (real_tui / longctx 收尾顺序与回调持有),
  `agent/benchmark/bench_resource.cpp` (CLI 场景同样的回调持有问题)
- 文档: `docs/zh-cn/design/benchmark.md` §20.8, `AGENTS.md` (第三方库清单 + asio 生命周期规则),
  `agent/lib/include/agentxx/agent/context.h` (`initNotifier` 注释)
- 不含: 业务功能改动; `resource/benchmark/` 下的报告目录被 .gitignore 忽略, 不进提交

## 状态

已完成 (2026-11-30)。

## 关键决策

- **zstd 走 submodule + 静态库**: curl 的 `CURL_ZSTD=AUTO` 会探测构建机上的 zstd 并把裸库名写进
  导出的 `CURL::libcurl` 接口 —— 编出的产物依赖构建机, 缺库机器配置直接失败。改为自带一份
  `zstd_repo` (ExternalProject, 只出静态库), 最终静态链入, 不新增运行时依赖。
- **用 CMake config 包找 zstd, 不用 pkg-config**: pkg-config 把依赖当裸库名传 (`-lzstd`),
  MSVC 下静态库叫 `zstd_static.lib` 会链接失败; 且会命中构建机上的同名库。
- **`zstd_DIR` 写进 `CMAKE_ARGS` 钉死**: Linux + conda 环境实测 `find_package(zstd CONFIG)`
  先命中 `/root/miniconda3/lib/cmake/zstd` (1.5.6), 嵌套构建记录的库路径变成宿主机路径。
- **收尾死锁按"asio 对象生命周期"修**: `concurrent_channel` 析构要访问所属 io_context 的
  service, io_context 先死就是访问已释放内存。基准里两个原因叠加 —— `initNotifier` 的回调
  强持有 client 端点 (让它活到 agent 析构), 以及收尾依赖局部变量析构顺序。改为弱引用 +
  显式按"两端传输 → 端点 → io_context"释放。

## 结论

- Linux Release (GCC 16.1.0) 全量构建通过; curl 特性含 `zstd`、不含 HTTP/2;
  `exec/agentxx` 的 `ldd` 里没有 zstd (静态链入)。
- 收尾死锁修复后: `resource_real_tui` 连跑 40 次 (带 `MALLOC_PERTURB_=85`) 无卡死/abort,
  `resource_tui_longctx` 连跑 2 次正常收尾。修复前的两次 hunt 分别在 run 9 / run 31 卡死,
  另有 1 次 `pthread_mutex_lock: Assertion 'mutex->__data.__owner == 0' failed` abort。
- 细节与验证记录见 [work.md](work.md)。
