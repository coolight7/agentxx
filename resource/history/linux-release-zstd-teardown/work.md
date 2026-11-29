# 实施记录

## 进度

- [x] curl 的 zstd 依赖改为本仓 submodule (v1.5.7) + ExternalProject, 三平台 `CURL_ZSTD=ON`
- [x] 显式关闭 `CURL_BROTLI` / `CURL_USE_NGHTTP2`, 去掉 macOS 的 zstd 关闭分支
- [x] Windows Release 全量构建 + 产物依赖检查
- [x] Linux Release 构建 + curl 特性检查
- [x] 定位并修复 TUI 基准收尾死锁
- [x] 修复后 40 次 real_tui / 2 次 longctx 验证
- [ ] 两棵树同步 (Windows 提交推送 → Linux pull)

## 1. zstd 自带 (三平台显式启用)

改动:

- `.gitmodules` + `agent/third_party/zstd/` (submodule `https://github.com/facebook/zstd`, v1.5.7)
- `agent/CMakeLists.txt`:
  - 新增 `zstd_repo` ExternalProject (`SOURCE_SUBDIR build/cmake`; 只出静态库
    `ZSTD_BUILD_STATIC=ON` / `ZSTD_BUILD_SHARED=OFF`, 关 programs/contrib/tests/legacy/multithread,
    `CMAKE_INSTALL_LIBDIR=lib`)
  - `curl_repo` `DEPENDS zlib_repo zstd_repo`; 显式 `CURL_ZSTD=ON`、`CURL_BROTLI=OFF`、
    `CURL_USE_NGHTTP2=OFF`、`CURL_USE_PKGCONFIG=OFF`、`CURL_USE_CMAKECONFIG=ON`
  - 公共参数新增 `ZSTD_USE_STATIC_LIBS=ON`、`CURL_USE_PKGCONFIG=OFF`、`CURL_USE_CMAKECONFIG=ON`,
    以及 `-Dzstd_DIR:PATH=${AGENTXX_INSTALL_DIR}lib/cmake/zstd` (覆盖已有构建缓存)
  - 删除 macOS/iOS 专有的 `_AGENTXX_CURL_EXTRA_ARGS` (`CURL_ZSTD=OFF`), 现在三平台一致

验证 (Windows Release): 全量构建通过; 各子工程日志为
`Found Zstd (via CMake Config): …agentxx-project-install/lib/cmake/zstd/zstdConfig.cmake (found version "1.5.7")`;
`dumpbin /dependents agentxx.exe` 只有系统 DLL + MSVC 运行时, 无 zstd DLL。

验证 (Linux Release, WSL2): 见第 3 节; curl 特性含 `zstd`、无 HTTP/2。

遇到的坑:

- 早前为绕开 Windows 上 curl 找不到静态 zstd, 曾在构建目录手搭过 `{build}/zstd-prefix`; 那个目录
  会被 `find_package` 检索到并写进构建缓存, **删掉目录后必须一并清掉嵌套构建缓存**
  (`{build}/agentxx_{lib,client,test,benchmark}_repo-prefix`), 否则 client 的链接行里还留着
  `zstd-prefix/lib/libzstd.a` 这个已不存在的路径 (`No rule to make target`)。
- Linux + conda: `find_package(zstd CONFIG)` 会先命中 `/root/miniconda3/...` (1.5.6), 于是
  `zstd_DIR` 必须显式钉到项目安装前缀。放在 `CMAKE_ARGS` 而不是只放 `CMAKE_CACHE_ARGS`, 是为了让
  已有缓存也被覆盖 (代价: 不调用 find_package(zstd) 的子工程会打印一条"未使用的变量"警告)。

## 2. TUI 基准收尾死锁

现象: `resource_real_tui` / `resource_tui_longctx` 收尾偶发卡死 (控制台已打完采样表与阶段表,
报告文件不写出); 另有一次 `pthread_mutex_lock.c:94: Assertion 'mutex->__data.__owner == 0' failed`
直接 abort。

定位过程:

1. `exec/agentxx_benchmark` 被 strip 过, 抓到的栈全是 `??`; 换成内层构建目录里未 strip 的同名产物后
   重新抓栈。
2. 用 `gdb -p` 抓卡死现场, 主线程栈为
   `benchResourceRealTui` → `~BaseAgent` → `~AgentContext` → 析构 `initNotifier` 的 std::function
   → `~TUIClientAgentIO` → `~ChannelAgentIOTransport` → `_Sp_counted_ptr_inplace<basic_concurrent_channel<…>>::_M_dispose`
   → `__lll_lock_wait` (futex)。
3. 读该 futex 地址上的 `pthread_mutex_t`: `__lock=2`, `__owner` 是一段 ASCII (`"planning"`),
   周围是 `client.tool` / `filesystem` 等 TUI 字符串 —— 说明这块内存已经不是 channel 对象,
   即 channel 在所属 io_context 的 service 销毁之后才析构 (访问已释放内存)。
4. 回读生命周期: `benchResourceRealTui` 里 `clientCtx` 是函数局部变量 (声明早于 `agent`),
   而 `AgentContext::initNotifier` 的回调捕获了 TUI 的 `shared_ptr` —— agent 最后析构时 TUI 才释放,
   此时 `clientCtx` 早已销毁。`mode_runners.cpp` 里产品侧早有同类注释与修复 (先 `runtime->stop()`
   并等驱动循环退出, 避免服务端点在 agent io_context 析构时才销毁), 基准这里漏了。

修复:

- `benchResourceRealTui` / `benchResourceTuiLongCtx` / `benchResourceCli`: `initNotifier` 改捕
  `std::weak_ptr`, 回调里 `lock()` 后再上报 (端点已销毁就跳过)。
- 两个 TUI 场景: 两个 io 线程 join 之后, 显式 `tui.reset(); pluginMgr.reset(); countingClient.reset();
  countingServer.reset(); serverIO.reset();` —— 让两端 transport 与端点在两个 io_context 析构前释放,
  不再依赖局部变量析构顺序 (longctx 里 `agent.reset()` 是显式提前调用的, 必须在这之前释放)。

## 3. 验证

Linux Release 构建 (WSL2 Ubuntu 22.04 / GCC 16.1.0 / 12 核):

- `cmake --build build/linux-release --config Release --parallel 10` 通过;
  `Found Zstd (via CMake Config): …/agentxx-project-install/lib/cmake/zstd/zstdConfig.cmake (found version "1.5.7")`
- `CURL_SUPPORTED_FEATURES` 含 `zstd`, 无 HTTP/2; `ldd exec/agentxx` 不含 zstd

收尾死锁: 修复前两次 hunt 分别在 run 9 / run 31 卡死 (另有 1 次 mutex 断言 abort); 修复后:

- `resource_real_tui` × 40 (`MALLOC_PERTURB_=85`, 让残留的 use-after-free 立刻表现为卡死): 全部正常收尾
- `resource_tui_longctx` × 2: 全部正常收尾

注: `MALLOC_PERTURB_` 会让堆内存被写满填充值, 本次 longctx 的 RSS 因此比 README 记录的高约 1.8 MB,
README 的数值仍按未加该变量的运行结果 (修复不影响采样点)。

## 4. 遗留

- macOS / Android 上 zstd 自建未实测 (改动只是新增一个标准 CMake 子工程, 并去掉 macOS 原先的
  "关闭 zstd" 分支; 需要时在对应平台跑一次 release 构建确认)。
