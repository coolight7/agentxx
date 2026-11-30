# 实施记录：插件操作登记表无界增长

## 进度

- [x] 排除命令工具输出、会话数据、堆碎片
- [x] 用只读内存扫描定位到 `PluginxxOperatorHandle` / `PluginxxOperationCompletionEndpoint`
- [x] 确认操作已正常完成（端点里的 `operation` 为空），泄漏来自实例登记表
- [x] 改框架：弱引用登记表 + 删除两个无界向量
- [x] debug 全量构建（删 `cxx_pluginxx_repo-prefix` 后重编，39 分 22 秒，exit=0）
- [x] 插件相关测试模块（全部通过）
- [x] release 重建并复测（内存不再随操作次数增长）
- [x] 定位高频操作（`scheduler sleep` 10 ms 退避轮询）并决定保留轮询
- [x] 删除调试用的按 label 计数与日志
- [ ] release 再次重建：本次删除改动目前只在 debug 上验证过，需退出 TUI 后重建

## 步骤记录

### 1. 现场取证（旧进程 pid 25144，release，无 PDB）

- `Get-Process`：WorkingSetPrivate 144.5 MB，私有提交 180 → 213 MB（约 1 MB/min，
  只在有活动时增长），句柄 296 个、线程 28。
- `%APPDATA%/agentxx/sqlite/sessions/<sid>/session.db`：view_message 257 行 574 KB、
  llm_context 685 KB、store 105 KB、usage 113 行 → 会话数据不是原因。
- `cdb -pv -p 25144 -y '' -c '!heap -s; !heap -stat -h 0x22c3def0000; q'`：
  单堆、Reserve 174 MB / Commit 162 MB / Free 5.3 MB；0xd0/0x70/0x18 三个尺寸类
  各 33 万块。

问题：cdb 非侵入附加会把进程冻结（现场出现一次“TUI 卡住”，用户重启），
后续不再对运行中的进程用调试器。

### 2. 只读内存扫描器 `heapscan`（临时工具，不在仓库里）

位置：`<临时目录>/heapscan/heapscan.cpp`（`cl` 直接编译，链接 psapi + dbghelp）。

做的事：模块 `.rdata` 里找 RTTI 的 Complete Object Locator → TypeDescriptor →
`UnDecorateSymbolName` 得到类名，建立 vtable→类名表；再用
`VirtualQueryEx` + `ReadProcessMemory` 扫描私有已提交内存，统计指向各 vtable 的
对齐指针数量，可按类名过滤并 dump 样本对象。

结论（新进程 pid 15176，约 1 小时后）：

```
11596  std::_Ref_count_obj2<PluginxxOperationCompletionEndpoint>   块 128 B
10975  std::_Ref_count_obj2<PluginxxOperatorHandle>                块 208 B
10973  std::_Ref_count<pluginxx::OpCore>
```

样本 dump（块起始）：`+0x00` vtable、`+0x08` `_Uses=2/_Weaks=1`，
`+0x60`（端点内 `operation`）全 0 → 操作已完成，端点仍被登记表持有。

### 3. 频率测量

每窗口取两次 `heapscan` 的句柄计数：

| 窗口 | 增量 | 速率 |
| --- | --- | --- |
| 70 s + `Start-Sleep` 命令运行中 | +4,279 | 61/s |
| 90 s + `Start-Sleep` 命令运行中 | +3,648 | 40/s |
| 约 6 min，仅 grep / 读文件 | +183 | 0.5/s |

按 400 B/次换算，40 次/秒 × 30 分钟编译 ≈ 29 MB —— 与用户“编译完从 16 MB 涨到
60 MB+”吻合；4 小时 33 万次 ≈ 133 MB，与“140 MB”吻合。

### 4. 代码改动

| 文件 | 改动 |
| --- | --- |
| `agent/third_party/cxx_pluginxx/include/pluginxx/runtime/op_driver.h` | 新增 `pluginxx::detail::LivePointerRegistry<T>` + 两个进程级登记表；`create()` / `createDetached()` 登记弱引用；`onEndpointDone()` / `cancelPluginOperation()` 改成“先查表、未命中即忽略” |
| `agent/third_party/cxx_pluginxx/include/pluginxx/runtime/instance_base.h` | 删除 `operatorHandles` / `completionEndpoints`（保留 `outstandingOps`），更新说明 |
| `agent/third_party/cxx_pluginxx/include/pluginxx/runtime/runtime.h` | 更新 `detachedHandles` 的注释（不再引用被删除的成员） |

### 5. 遇到的问题

- **release 产物没有 PDB**（`CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded` 且链接未
  `/DEBUG`），`!heap -p -a` 拿不到分配栈；靠 RTTI 扫描绕过，不需要符号。
- **cdb 附加会冻结目标**（非侵入附加失败/未 detach 时线程保持挂起）：不再用它。
- 早先按 RTTI 把 208 B 块判成 `std::basic_ifstream<char>` 是**误判**
  （实测 `sizeof(std::ifstream) == 272`），改用整类直方图后纠正。
- 运行中的 `windows-release-output/agentxx.exe` 被占用，release 链接/复制会失败；
  release 重建需用户先退出 TUI。

### 6. 构建与测试验证（debug）

构建：`Remove-Item -Recurse agent/build/windows-debug/cxx_pluginxx_repo-prefix` →
`cmake --build agent/build/windows-debug --config Debug --parallel 8`
→ exit=0，用时 39 分 22 秒（debug 树原本停在 11/08，这次顺带把整棵重新编了）。
`agentxx_test.exe` 17:05:10、`agentxx.exe` 16:43:57，日志里没有 `error C/LNK/MSB`。

新增测试 `test_operation_registry_bounded`（`agent/test/plugin/test_plugin_executor.cpp`）：

1. 登记后查得到、对象释放后查不到；
2. 5000 次“登记后释放”之后登记表仍在 1024 阈值附近（不会随操作次数增长）；
3. 未知指针的 `cancelPluginOperation` 与 `OpCore::onEndpointDone` 安全忽略（不崩）。

跑过的模块（`--log-level warn`，cwd = `build/windows-debug/exec`）：

| 模块 | 结果 |
| --- | --- |
| plugin_executor / plugin_cleanup / plugin_dispatch / plugin_multi_mount | 936 通过 / 0 失败 |
| plugin_runtime / plugin_host_mount / plugin_multi_instance / plugin_broadcast / plugin_sdk | 1321 通过 / 0 失败 |
| plugin_agent_runtime / plugin_example_runtime / plugin_bridge / plugin_point / plugin_resources | 520 通过 / 0 失败 |

其中 `plugin_executor` 日志出现一次
`Late plugin completion ignored (unknown completion endpoint)` —— 正是“迟到 done”
场景被新实现接住（旧实现打的是 `... after operation cleanup`），行为一致且不碰已释放内存。

### 7. 剩余事项

- release 重建（必须先退出 TUI）：
  `Remove-Item -Recurse -Force agent/build/windows-release/cxx_pluginxx_repo-prefix`
  然后跑 `agent/script/windows_release_build.bat`（当前 release 缓存里 `AGENTXX_ENABLE_MIMALLOC=ON`，
  脚本不带环境变量运行会改回默认 OFF）。
- 建议重启后复测：`heapscan <pid> agent | findstr OperatorHandle` 的计数应随操作结束回落，
  进程私有提交在同样操作频率下保持平稳。
- 命令工具 `runProcPipeline` 的全量读取（`transfer_all`，读完才截断）仍然是待办：
  属于峰值占用，不是本次常驻泄漏。
- “长命令运行期间插件操作 40~60 次/秒”的来源未定位（需要给 `OpCore` 按 label 计数并
  接进诊断输出）；本修复与频率无关，修完频率再高也不涨常驻内存。

### 8. release 复测与高频操作排查（2026-11-30 晚间）

用户重编并重启后，当前进程 pid 29572，加载的是
`build/windows-release/exec/agentxx.exe`（17:41:20）与 `exec/libagentxx.dll`
（17:31:38）。注意 `windows-release-output/` 里的两个文件还是旧的（01:24 / 10:39），
但**没有被使用**。`exec/libagentxx.dll` 已包含新日志
`Late plugin completion ignored (unknown completion endpoint)`，确认修复生效。

连续 120 秒跑长命令：

| 时点 | 私有提交 | 工作集 | CPU 累计 | Handle 块 | OpCore 控制块 |
| --- | --- | --- | --- | --- | --- |
| 起点 | 28.39 MB | 58.1 MB | 23.7 s | 1106 | 267 |
| +60 s | 28.95 MB | 58.7 MB | 25.8 s | 1470 | 267 |
| +120 s | 28.95 MB | 58.7 MB | 27.7 s | 1574 | 267 |

私有提交在第一个 60 秒分配后稳定，OpCore 控制块恒定，**不再随操作次数线性增长**
（修复前同窗口会持续上涨约 1 MB/min）。Handle 块计数仍略增，是释放后未清零的堆块
里残留的 vtable 字节，不再是活对象；真实指标看私有提交与 OpCore 控制块。

为了定位 40~60 次/秒的来源，在框架加了按 label 的计数：

- `PluginRuntime::countOperationLabel(label)`：有限 256 项，只累加，不影响业务；
- 首次到 100 次及之后每 5000 次输出一行
  `[plugin] operation labels: label=次数, ...`；
- `OpCore::create()` / `createDetached()` 都调用它；
- `plugin_executor` 新增 `test_operation_label_stats`（同 label 聚合、摘要正确）。

debug 构建通过；`plugin_executor` 676 项通过，`plugin_runtime`/`dispatch`/`cleanup`
共 1058 项通过。

**对照实验（agent-only CLI）**：另起 debug `agentxx cli`，明确要求用
`agentxx_execute_windows_command` 跑 `Start-Sleep -Seconds 40`。日志只出现：

```text
[plugin] operation labels: scheduler sleep=42, tools.register_tool=12,
prompt.get_tool_prompt=12, permission.register_tool_permission=10,
background task=8, plugin create=5, ...
```

也就是说：**同样的 40 秒长命令，agent 侧没有几十次/秒的操作循环**；TUI 运行中的
40~60 次/秒来自 **client/TUI 侧**，不是 `runProcPipeline`、offload 工作池或协程驱动票
（后者用 `enqueuePluginAction`，本来就不创建 OpCore）。

下一步：用户再重建一次 release 并重启（退出 TUI 后重编），运行长命令后读取日志里的
`[plugin] operation labels:`，即可按 label 直接定位到 client 侧具体入口。

### 9. 下一次 release 复测（pid 1512）

用户在 22:31 重启 release（带 label 计数）。启动时打印：

```text
scheduler sleep=42, tools.register_tool=12, prompt.get_tool_prompt=12,
permission.register_tool_permission=10, background task=8, plugin create=5,
broadcasts.subscribe_broadcast=5, plugin mount=3, prompt.set_prompt=2,
plugins.get_own_info=1
```

即总操作数恰好 100（首次报告阈值）。随后依次跑了：

| 窗口 | 私有提交变化 | CPU 增量 |
| --- | --- | --- |
| 前台长命令 120 s | 24.00 → 24.23 MB | — |
| 前台长命令 240 s | 25.51 → 27.50 MB | 9.16 s |
| 前台长命令 600 s | 26.18 → 26.58 MB | 21.70 s |
| 前台长命令 600 s | 27.50 → 27.55 MB | 17.58 s |
| 后台任务（`async_run` + `Start-Sleep 180`） | 28.92 → 28.93 MB | 4.36 s |

从进程内存搜 `[plugin] operation labels:` 只找到启动那一条（以及文档/对话文本），
**没有再出现累计 5000/5100 次的汇总行**；说明这段时间内新增操作数小于 5000（约
30 分钟、含 26 分钟前台长命令与 3 分钟后台长任务），即实际频率远低于旧进程测到的
40~60 次/秒，私有提交也不再线性增长。

当前结论：旧进程的 40~60 次/秒未能在修复后的 release 复现；长命令稳定在约 3% 单核
CPU、内存持平。若用户屏幕上出现了新的汇总行，按该行 label 继续定位；否则该高频
现象属于旧版本/旧进程环境，不再有可优化的热点。

### 10. 高频操作定位结果（用户提供 TUI 日志）

日志里唯一持续增长的是 `scheduler sleep`，每行增加 5000 次，期间其他 label
几乎不变；对应约 **50 次/秒**（5000 次 / 约 100 秒）。

调用链：

- `OpCore::create` 的调用方之一 `PluginHostCore::sleep`（`host_core.h` 约 1217 行，
  label 就是 `scheduler sleep`）；
- 唯一的高频发起方是插件协程驱动桥
  `PollOneBridge::schedulePumpWait()`（`cxx_pluginxx/include/pluginxx/kit/kit.h`）：
  polled 工具协程没有进展时，按 `kPollIntervalMs = 10` 向主程序申请一次退避计时器，
  实现就是调 `scheduler.sleep`；每次退避都是一个 plugin operation；
- 长命令的子进程/管道等待是 polled root（命令工具体是 asio 协程），所以整个命令
  执行期间每 10~20 ms 就有一次“退避 → 驱动 → 再退避”，实测约 50 次/秒；
- 有进展时立即续票（`PumpDecision::Immediate`），所以不会牺牲输出实时性。

这不是泄漏：修复后每次 sleep 的 OpCore 都会释放（内存平稳），只是约 3% 单核的
定时器/操作开销。可选的优化（需改框架并重建）：

1. 无进展时自适应退避（10 → 20 → 40 → 80 ms，封顶 100 ms），有进展立即续；
2. 给桥接器一个不创建 OpCore 的轻量主程序计时器入口。

### 11. 决定保留轮询，并删除调试用的计数

第一阶段的候选改造是“补 `postToLocal + wake`，让桥在没有人唤醒时不再定时轮询”，
方案已细化到可实施（根分类为 `pumpRoots_` / `roots_`、`postToLocalAndWake`、
`onWorkerAsync` 不登记 pump 根、唤醒通道生命周期保护等）。**讨论后决定不做**：

- 收益只有约 3% 单核，且只在工具运行期间出现，不是内存问题；
- 改造会把“忘写 wake 就交给宿主挂住”的风险转给插件作者，抬高插件开发要求，
  也会收紧将来本地 IO 的兼容空间；
- 保留轮询不妨碍以后在内部换成宿主轻量定时器 / 自适应退避 / reactor 线程，
  想优化时仍是内部实现变更，不动插件接口。

因此按“保留轮询”收尾，并把为排查临时加的调试计数整体删除（避免 release 日志噪声
和每操作一次的计数开销）：

- `cxx_pluginxx/include/pluginxx/runtime/runtime.h`：
  删除 `PluginRuntime::countOperationLabel()`、`operationLabelStatsText()`、
  `kOperationLabelMax` / `kOperationLabelReportEvery` / `operationLabelMutex_` /
  `operationLabels_` / `totalOperations_` / `lastLabelReport_`，以及为它新增的
  `<string_view>` / `<unordered_map>` 包含（`<vector>` 原本就有）；
- `cxx_pluginxx/include/pluginxx/runtime/op_driver.h`：
  删除 `OpCore::create()` 与 `createDetached()` 里的 `countOperationLabel(...)` 调用；
- `agent/test/plugin/test_plugin_executor.cpp`：
  删除 `test_operation_label_stats()` 及其调用，保留修复的回归用例
  `test_operation_registry_bounded()`。

删除后不再有 `[plugin] operation labels:` 这一行日志；高频操作的定位结论与建议
（上面第 10 节）保留在文档里，需要时再加计数即可。

验证：

- debug 顶层构建（`cmake --build agent/build/windows-debug --config Debug --parallel 8`）
  成功，exit=0，`agentxx.exe` / `agentxx_test.exe` 已重新安装；
- `plugin_executor` / `plugin_runtime` / `plugin_dispatch` / `plugin_cleanup` /
  `plugin_host_mount` / `plugin_multi_mount` 共 **passed=1927 failed=0**
  （`plugin_executor` 674，比删除前少 2 项，即 `test_operation_label_stats` 的两条断言）；
- 扫 `build/windows-debug/exec` 下全部 exe/dll（31 个文件），已无 `operation labels` 字符串；
- 修掉测试文件里留下的连续空行后重编 `agentxx_test`，再跑
  `plugin_executor` / `plugin_runtime` / `plugin_dispatch` / `plugin_cleanup`
  共 **passed=1731 failed=0**；
- 插件动态库不必重编：`agent/plugins` 与 `kit/*.h` 都不引用 `PluginRuntime`，删掉的只是
  宿主侧内部字段。
- 运行中的 release（pid 26004，`libagentxx.dll` 11-30 22:24）仍带这条日志，
  需退出 TUI 后重建 release 才生效。




