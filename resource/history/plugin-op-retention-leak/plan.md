# 设计方案：插件操作登记表无界增长

## 1. 现象

- release 版 TUI（5 个插件、200K 上下文、累计 11.8M token）跑约 4 小时后，
  任务管理器“内存”约 140 MB；同一会话早期（100K 上下文）只有 16~30 MB。
- 用户观察：跑完一次 release 编译后从 16 MB 涨到 60 MB+，怀疑是命令工具的输出。

## 2. 现状调查

### 2.1 不是命令工具的输出

- 旧进程（pid 25144）执行一次输出 33 MB 的命令（`full_output:false`）后，
  私有提交 180.4 MB → 180.4 MB，无任何残留。
- 命令工具读管道确实是**无上限全量读**（`agent/plugins/agentxx_execute_command/
  execute_command_impl.h` 的 `runProcPipeline`：`asio::async_read(outpip,
  asio::dynamic_buffer(strout), asio::transfer_all())`，读完才按每路 30k 字符截断），
  但那是“峰值”，不是常驻；另一条待办。
- 会话落盘数据只有 1.4 MB（`session.db`：view 574 KB + llm_context 685 KB + store 105 KB）。

### 2.2 不是碎片

`cdb -pv -p <pid>` + `!heap -s`：只有一个 CRT 堆，
`Reserv 174 MB / Commit 162 MB / Free 5.3 MB` —— 基本都是活对象。

### 2.3 三个尺寸类的块数几乎相等（关键线索）

`!heap -stat -h 0x22c3def0000`（跑满 4 小时后）：

| 块大小 | 块数 | 合计 | 占比 |
| --- | --- | --- | --- |
| 0xd0 (208 B) | 332,737 | 69.0 MB | 45.7% |
| 0x70 (112 B) | 330,626 | 37.0 MB | 24.5% |
| 0x18 (24 B) | 338,072 | 8.1 MB | 5.4% |

三类数量近似 1:1:1，说明“每个东西带三个分配”。

### 2.4 只读内存扫描定位类型（`heapscan`）

release 产物没有 PDB，`!heap -p -a` 又要启动前开 gflags，且 cdb 附加会把 TUI 冻结
（现场已经踩过一次）。改为写一个只读扫描器（`ReadProcessMemory` + `VirtualQueryEx`，
不挂调试器、不暂停进程）：

- 解析模块 `.rdata` 里的 RTTI（COL → TypeDescriptor → `UnDecorateSymbolName`）建立
  “vtable 地址 → 类名”表；
- 扫描进程私有已提交内存，统计有多少个对齐指针指向每个 vtable。

重启后的新进程（pid 15176）结果（约 1 小时后）：

```
_Pair?  10975  std::_Ref_count_obj2<PluginxxOperatorHandle>
        10975  std::_Ref_count_obj2<PluginxxOperationCompletionEndpoint>
        10973  std::_Ref_count<pluginxx::OpCore>
         850   std::_Func_impl_no_alloc<... create@OpCore ...>   (句柄里的 cancelFn)
```

对 `_Ref_count_obj2<PluginxxOperationCompletionEndpoint>` 取样本对象 dump：

- 块步长 128 B（`16 + sizeof(端点)`）；
- `_Uses = 2, _Weaks = 1`（被“登记表”和“句柄”同时持有）；
- 端点内置的 `shared_ptr<OpCore> operation` 为 **空** —— 说明操作已经正常完成，
  `commit()` 已经把环打断，泄漏的是**登记表持有本身**。

对应到块大小：`_Ref_count_obj2<PluginxxOperatorHandle>` ≈ 208 B、
`_Ref_count_obj2<PluginxxOperationCompletionEndpoint>` ≈ 128 B、
`_Ref_count<OpCore>` 24 B —— 与 2.3 的 0xd0/0x70/0x18 对上。

### 2.5 增长速率

同一进程（新起的 pid 15176）：

| 时间窗 | 句柄数增量 | 速率 |
| --- | --- | --- |
| 70 s（命令工具跑 `Start-Sleep`） | +4,279 | ≈ 61/s |
| 90 s（同上） | +3,648 | ≈ 40/s |
| 约 6 min（只有 grep / 读文件） | +183 | ≈ 0.5/s |

→ 频率与“是否有长命令在跑”强相关；正是“跑完一次长编译就涨几十 MB”的由来
（30~40 分钟编译 × 40 次/秒 ≈ 7~10 万次操作 ≈ 30~40 MB）。

### 2.6 根因（代码位置）

`agent/third_party/cxx_pluginxx/include/pluginxx/runtime/op_driver.h` 的
`OpCore::create()`：

```cpp
provider->operatorHandles.push_back(core->handle_);
provider->outstandingOps.push_back(core->handle_);
provider->completionEndpoints.push_back(core->completionEndpoint_);
```

`agent/third_party/cxx_pluginxx/include/pluginxx/runtime/instance_base.h` 里这两个
成员**只追加、从不清理**（`outstandingOps` 会在 `releaseRecords()` 里删掉）。
注释写明意图是给插件手里的裸指针做 tombstone，让迟到的 `cancel` / `done` 安全。
代价是每次操作永久留下约 400 B：

| 对象 | 块大小 |
| --- | --- |
| `PluginxxOperatorHandle` + 控制块 | 208 B |
| 句柄里的 `cancelFn`（`std::function` 实体） | ~48 B |
| `PluginxxOperationCompletionEndpoint` + 控制块 | 128 B |

333,737 × 400 B ≈ 133 MB —— 与实测 140 MB 一致。

## 3. 方案

### 3.1 弱引用登记表取代永久保活

`op_driver.h` 新增 `pluginxx::detail::LivePointerRegistry<T>`：

- `add(const T*, weak_ptr<T>)` 登记；`find(const T*)` 取回（过期即返回空）；
  表项超过 1024 条时清理过期项，大小与“同时在飞的操作数”同级；
- 两个进程级实例（惰性 `new`，永不解构，避免静态析构顺序问题）：
  `operatorHandleRegistry()` / `completionEndpointRegistry()`。

改动点：

| 位置 | 改动 |
| --- | --- |
| `OpCore::create()` | 去掉 3 个 `push_back` 里的 handle/endpoint 两项，保留 `outstandingOps`；创建后登记弱引用 |
| `OpCore::createDetached()` | 创建后登记弱引用（`detachedHandles` 保留） |
| `OpCore::onEndpointDone()` | 先按裸指针查表，查不到 → 记日志后忽略 |
| `cancelPluginOperation()` | 同上；查不到 → 直接返回（原来用 `handle->shared_from_this()`） |
| `PluginInstanceBase` | 删除 `operatorHandles` / `completionEndpoints` 两个向量 |

### 3.2 语义边界

- ABI 文档本来就写明“插件不得在操作终结后继续使用句柄/通知器”，新实现与该约定一致；
- 未终结的操作仍由实例 `outstandingOps` 保活，取消、关闭等待逻辑不变；
- 迟到调用从“访问墓碑对象”变成“查表未命中后忽略”，行为等价、且不会 UAF。

### 3.3 不在本次范围内

- 命令工具的全量读取上限（另开）；
- 为什么长命令期间操作频率是 40~60/s（要加“按 label 计数”的诊断才能定位，
  与本次泄漏无关：泄漏与频率成正比，修完频率再高也不涨内存）。

## 4. 验证

1. debug 全量构建通过（删 `build/windows-debug/cxx_pluginxx_repo-prefix` 重新编译）；
2. 跑插件相关测试模块：`plugin_runtime` / `plugin_executor` / `plugin_host_mount` /
   `plugin_multi_mount` / `plugin_dispatch` / `plugin_example_runtime` / `plugin_sdk`；
3. 手工验证（需要重启 release）：同样操作频率下 `heapscan` 的
   `PluginxxOperatorHandle` 计数不再单调增长，进程私有提交保持平稳；
4. 回归：插件卸载、禁用/启用、迟到 done/cancel 场景不崩（测试模块覆盖）。

## 5. 风险

| 风险 | 说明 | 处理 |
| --- | --- | --- |
| 插件违约持有裸指针 | 操作结束后再用句柄/通知器 | 旧实现也要求“不得再用”；现在查表未命中即忽略，比 UAF 安全 |
| 地址复用 | 极端情况下新对象落在旧指针地址上 | 迟到 done 只会命中“同一地址的新操作”，与旧实现相比概率极低；ABI 层无代次可用 |
| 静态生命周期 | 登记表与实例析构顺序 | 登记表用 `new` 永不析构，只存 `weak_ptr` |
| 构建缓存 | 改的是第三方子工程头文件 | 删除 `cxx_pluginxx_repo-prefix` 让 cmake 重新安装（debug/release 各一次） |
