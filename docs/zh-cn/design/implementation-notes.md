# 实现注意事项

本文件收集"写代码时容易出问题、但设计文档里不好归位"的实现细节。改到相关代码前先看对应小节。

## 1. 协程帧大小

MSVC + 全程序 LTO 下，外层协程帧会把每个被 `co_await` 的内层协程帧尺寸再加一遍，
内层帧本身仍单独分配，MB 级帧沿调用链翻倍。实测 `AgentRunner::run` 的 2.5 MB 帧
≈ 内层引擎两个协程帧加自身，两个帧为 825 KB 与 1.66 MB，而帧里只有前 64 KB 是密集使用的，
扫描脚本见 [benchmark/2026-09-28_c957b504-windows.md](benchmark/2026-09-28_c957b504-windows.md) 第 13 节。

写"重"协程时按需打断内联：

- 自己有源码：加 `AGENTXX_NOINLINE`，定义在 `agent_runner.h`，MSVC 下是 `__declspec(noinline)`；
- 对方不能改，例如第三方库：用**非协程的 noinline 转发函数**包住调用，包装自身没有帧，
  见 `agent_runner.cpp` 的 `engineRunStreamAsync` 等。

## 2. 结构化绑定与 GCC 告警

GCC 16 在 `-O3` 下会把协程里的结构化绑定误报为 `-Wmaybe-uninitialized`，包括
`auto [a, b] = co_await ...` 与 `auto [a, b] = makePair(...)` 这种非 await 的写法；
告警行指向函数末尾，是绑定用的匿名对象。`-O0` 不报，只在优化构建里出现。

这类位置改成具名变量再逐项取值即可消除：

```c++
auto v = co_await ...;      // 或 auto v = makePair(...);
std::get<0>(v);             // v.first / v.second 同理
```

## 3. 协程闭包生命周期

`asio::co_spawn` / `TaskScope::spawn` 一律传**可调用对象**：

```c++
asio::co_spawn(ex, [ctx]() -> asio::awaitable<void> { ... }, asio::detached);  // 对
// asio::co_spawn(ex, [ctx]() -> asio::awaitable<void> { ... }(), ...);        // 错
```

也不要传具名 lambda 产生的 awaitable —— lambda 协程帧只保存闭包指针，不复制闭包，
临时闭包在语句结束即析构，而协程可能到那之后才恢复，detached 后台任务尤其明显：
发起方先返回、任务还在跑。此时访问捕获变量就是 use-after-free。

ASan 实测会报 heap-use-after-free；后台工具执行体这条路径由测试 `async_tools` 的
`test_tool_closure_lifetime` 覆盖，规则同 `task_scope.h` 的 spawn 说明。

## 4. 插件表调用的两种形态

插件代码只写两种形态：

- **asio 异步操作**：`xxxAsync(...)`，kit 侧的 `tableOpAsync` / `sendInputAsync` /
  `openChannelAsync` / `submitAsyncWorkAsync` 都是这一类的包装；
- **回调**：`tableOpCallback(ctx, start, done)`，在同步函数里发起、要结果时用。

同步等待原语与阻塞包装已全部删除，包括 `tableOpSyncWait` / `tableOpBlocking` /
`invoke_capability_blocking` / `call_tool_blocking` 及运行时的 `*Sync` 便捷形态。
插件执行线程上不能等：kit 入口用 `refuseOnPluginThread` 直接返回失败并写明原因。

`tableOpCallback` 的 `user_data` 必须是一块至少 8 字节的真实内存，主程序会对它按指针读
8 字节；内部用带 `magic` 字段的 `Holder` 包住函子。直接 `new Done(...)` 时空函子只有
1 字节，ASan 会报 heap-buffer-overflow。

插件代码一律异步或提交即返回：`finishLater(notify)` + `ctx.spawn(...)` +
`return later.provider()`，表调用逐条 `co_await`；挂载带挂载级状态时返回自己的状态对象，
unmount 会收到它。

## 5. asio 对象与 io_context 的析构顺序

asio 对象必须在它所属的 io_context 之前析构，特别是 `asio::experimental::concurrent_channel`，
即 `ChannelAgentIOTransport` 的两端：channel 析构要走
`service_->destroy(impl_)`，而 `service_` 指向 io_context 的 service 对象，io_context
先死就是访问已释放内存。

Linux 上的现象是收尾偶发卡死，线程停在 channel 的 mutex 上，或 glibc 断言 abort，
断言为 `pthread_mutex_lock.c:94: Assertion 'mutex->__data.__owner == 0' failed`；Windows 上
往往只是静默读到"看似未加锁"的旧内存。做法：

- client 端点不要被比它 io_context 更长寿的对象强持有 —— `AgentContext::initNotifier`
  这类回调里用 `weak_ptr`，`LocalHostRuntime` 与 FFI 运行时注册时都只捕获弱引用，并在
  `finishMain` / `stopInternal` 清空；
- 收尾按"两端传输 → 端点 → io_context"顺序显式释放，不依赖局部变量析构顺序；
- 会话运行时 `SessionRuntime` 的 asio 对象，如 `wakeChannel_`、定时器与中断应答 channel，
  也要在 io_context 之前析构：驱动协程帧强持有运行时，所以 `HostEndpoint::~HostEndpoint()`
  先 `shutdownSessions()` 再 `shutdownSessionsAndDrain()`：io_context 已停时先 `restart()`，
  再反复 `poll_one()`，直到没有运行中的会话驱动循环且没有就绪处理器，最多等 5 秒，
  保证最后一个运行时引用在 io_context 存活时释放；`~SessionRuntime()` 只断言
  `running_ == false`，不再调 `stopImpl()`；
- 产品侧先例：`mode_runners.cpp` 先 `runtime->stop()` 并等驱动循环退出再返回。

## 6. Windows 控制台状态

Windows 控制台状态是**共享的**，不是进程私有的：子进程里任何调用 `SetConsoleOutputCP`
的程序都会改掉父进程所在控制台的代码页，退出后不恢复，例如 `chcp`、批处理与部分原生工具。
代码页一变，TUI 的 UTF-8 输出整屏乱码，列宽假设也随之失效：中文 3 字节按 936 解码约 3 列，
FTXUI 按 2 列排版 → 行宽溢出触发折行 → 相对定位落错行，画面逐帧下移。

两层对策都要保留：

1. 创建子进程时不让它共享控制台：`agentxx_execute_command` 与 MCP client 在 Windows 用
   `CREATE_NO_WINDOW`，即 `boost::process v2` 的 `process_creation_flags<CREATE_NO_WINDOW>`；
2. 输出侧自检 `agentxx-client/util/console_state.h` 的 `ConsoleStateGuard::check()`，
   调用点是 TUI 每帧开头与 CLI 每次输出前：代码页与必需的模式位被改就改回来，TUI 还要写
   `consoleRealignSequence()` 清屏回原点重新对齐。

判据只取"缺了就一定坏"的位，即输出 VT 处理、输入 VT 输入 + 窗口事件，不要管
`ENABLE_LINE_INPUT` / `ENABLE_ECHO_INPUT` / WRAP —— conhost 开 VT 输入后仍保持前两位为 1，
当判据会每帧误报、每帧清屏，启动动画会持续闪烁。

## 7. SSE 连接收尾

LLM 建连与 SSE 保活的既有约束：

- `connect_timeout` 是 **DNS + TCP + TLS 的总预算**，默认 30 秒，必须大于系统自己的 SYN
  超时，Windows 上是 21 秒；设得更短时丢一个 SYN 就会被提前取消，解析出的第二个地址一次也
  试不到。它曾默认为 16 秒，弱网下每次尝试固定死在 16.0 秒；
- SSE 在应用层结束后，即收到 `[DONE]` / `message_stop` / `response.completed`，HTTP 层用后台
  协程读到 chunked 终止块再把连接还回池，缓冲由 `RequestConfig::sseFinishGrace` 控制，默认 1 秒；
  provider 不需要也不应该再调任何"延迟关闭"接口。

收尾有两个硬性约束，否则两边互相干扰：

1. 那段读的计时器回调在操作结束后**不得再关连接** —— 收尾一结束连接就可能已回池并被
   下一条请求借走，晚到的 `close` 让别人拿到本地已关闭的 socket，下一条请求立刻报
   `bad_descriptor`，Windows 文本为 `提供的文件句柄无效` / `[system:10009]`，8~50 ms 后失败、
   0 字节；
2. 收尾没干净读完的连接一律不还池，包括超时与读错。

用例见 `http` 模块的 `test_http_client_sse_tail_timer_after_release`，排查记录见
`resource/history/llm-sse-pool-race/` 与 `resource/history/llm-network-stability/`。

## 8. "卡在 llm 节点很久"怎么查

块间超时 `read_chunk_timeout` 按"这次读有没有收到字节"重置，上游或网关的保活心跳
就能让它永不到期，例如 SSE 注释 `: ping`、Anthropic 的 `{"type":"ping"}`、空 delta 事件。

补的判据是**语义空闲**：`provider_common.h` 的 `StreamOutputWatchdog` 只把解析出的
正文/思考/工具参数分片算进展，上限取 `model.list[].output_idle_timeout`，单位为秒，默认 600，
0 表示关闭；到点由既有的读超时机制关连接 → modelcall 按传输失败重试，错误文本为
`LLM stream idle timeout: ...`；等待期间每 60 s 一条 WARN，单请求最多 8 条。

新增 provider 流式解析时必须在正文/思考/工具参数分片处调
`StreamProgress::noteOutput()`，否则该 provider 只剩心跳时又会被判成"一直在等"。

## 9. 重试与压缩

LLM 请求失败**一律重试**，一轮请求的停止条件只有两个：取消、达到 `llm.max_retry`。
错误分类见 `agentxx/nodes/llm_error.h`，它只决定退避等多久，不参与"值不值得重试"；不要按
400/413 与 `context length` 一类字样推断"上下文超限 → 先压缩再重试"。

重试会重新跑一遍压缩判定：`modelcall` 的重试循环每次都调
`handle->onModelcallRunFunc`，所以"改写上下文"的代码必须让触发依据跟着失效 —— 自动/手动
压缩写完会话后要把 `graphDataKey_LLMTokenUsage` 改写成压缩后的 token 数。不改写就会按
压缩前的旧值判定"仍超 75%"，同一轮内反复压缩。冷却分支命中时只跳过，不要复位
`summarizationLastMsgCount`。

## 10. 测试辅助约定

- 少数模块读源码自检：`config_keys` 扫 `client/src/config_loader*.cpp`，`boundaries` 查
  分层规则。源码根目录经构建期宏 `AGENTXX_TEST_SOURCE_ROOT` 传入，解析见
  `test_framework.h` 的 `sourceRootDir` / `sourceFilePath`；**不能**用 `__FILE__` 推导 ——
  ccache 规范化后的 `CCACHE_BASEDIR` 会把编译器收到的路径改成相对路径，`boundaries` 会静默
  跳过、`config_keys` 扫到 0 个键。
- 堆用量类断言在 ASan 构建下必须用 ASan 自己的分配计数，例如 `ftxui_text` 的渲染树内存上界
  用 `__sanitizer_get_current_allocated_bytes`：ASan 接管分配器后，
  `mallinfo2` / malloc zone / CRT 存活分配都读不到它的内存，读数恒 0。
- debug 下断言不弹框：`agent/test/test.cpp` 的 `main` 已把 `_CRT_WARN/_CRT_ERROR/_CRT_ASSERT`
  的 report mode 改成 `_CRTDBG_MODE_FILE` + `_CRTDBG_FILE_STDERR`。否则自动跑测试会卡在
  模态对话框上，且 MessageBox 会加载输入法 DLL，装了搜狗时它在窗口过程里有
  heap-use-after-free，ASan 抓住直接 abort，真正的断言文本被盖掉。

## 11. 命令输出里的非 UTF-8 文本

命令输出的原始字节可能不是 UTF-8, 来源有两类:

- `agentxx_execute_command` 的包装脚本开头会设 `[Console]::OutputEncoding` 为 UTF8, 但命令
  有语法错误时 PowerShell 在解析阶段就失败, 一行脚本都不执行 —— `ParserError` 由 PowerShell
  自己按**子进程控制台的代码页**写出, 中文 Windows 上是 GBK。
- 原生工具 (`net` / `ipconfig` / `tasklist` / 编译器诊断) 按代码页写原始字节, PowerShell 只是
  原样转发。

处理分三层, 少一层就会有非法字节进到模型请求里:

| 层 | 位置 | 做什么 |
|----|------|--------|
| 工具 | `execute_command_impl.h` 的 `ensureUtf8Output` | 合法 UTF-8 不动 → 带 BOM 的按 BOM 转 → CJK 代码页系统先按系统代码页转 → 字符集判定猜一次 → 非法字节换 U+FFFD |
| 插件适配 | `plugin_manager_adapters.cpp` 的 `mapPluginOpResult` | 插件的 `result` 允许非 UTF-8 字节, 用 `autoConvertToUtf8WithFix` 转换，识别不出时由 `utf8Repair` 替换坏字节 |
| 请求前 | `modelcall.cpp` | 逐条 `utf8Repair` 并打 `Message.content is not utf8 available` 日志，这是最后一道检查 |

两点注意:

- 顺序不能改成"先让字符集判定猜": 命令输出多是"大量 ASCII + 少量本地编码", uchardet 在这种
  样本上经常认错，实测把 GBK 的"中文测试"判成 KOI8-R, 转出一串西里尔字母，按代码页转这种
  样本才是对的。单字节代码页 1252 等是例外 —— 那种转换几乎从不失败, 抢先转会把其它编码的
  文本改成乱码, 所以先让判定猜。
- 混合编码无法完全还原，即 UTF-8 正文里夹着代码页字节: 整段转只能保证结果是合法 UTF-8, 读不准
  的那部分仍是乱码。要读到正确中文, 仍需在命令内切控制台解码, 或写入文件后用显式编码读回。

`autoConvertToUtf8` 的约定: **报成功就是合法 UTF-8**。以前源编码与目标编码都判成 UTF-8 时直接
返回成功、不校验字节, 非法序列会被当成转换成功放行; 现在返回前会再验一遍结果, 判定不出就报失败
并保持文本不变, 由调用方决定丢弃、按代码页重试还是 repair。

系统调用的错误文本是另一类来源，如 `e.what()` / `ec.message()`: Windows 的 `FormatMessage`
按本机代码页给出窄字符串, 中文系统是 GBK。这类文本用 `utilxx_base::autoConvertToUtf8WithFix`
转换，定义在 `string_util.h`: 先按 `autoConvertToUtf8` 自动识别编码转换, 识别不出时用 `utf8Repair`
把坏字节换成 U+FFFD, 返回值一定是合法 UTF-8。
网络错误文本都走这条路径: `http_client.cpp` 的建连阶段、复用上一次地址时的提示与下载错误,
`tcp.cpp` 的收发与监听错误, `net_hub.cpp` 交回调用方的错误与日志 —— 日志和错误文本都不会
再出现乱码。

开销: 常态只有一次线性扫描。debug 构建、8 MB 文本实测:

| 处理 | 耗时 |
|------|------|
| 合法 UTF-8: 一次合法性检查，即现在的快路径 | 123 ms |
| 合法 UTF-8: 改动前的 uchardet + 转换 | 228 ms |
| GBK: 按代码页转 + 校验结果，现在的做法 | 307 ms |
| GBK: 改动前的 uchardet + 转换 | 30.5 s |

合法输出比以前快，省掉了原来每次都要跑的 uchardet；本地编码输出快两个数量级 —— uchardet
在"大量高字节"的样本上很慢。插件结果适配层也只调一次 `autoConvertToUtf8WithFix`，
其中的 `autoConvertToUtf8` 会先判合法性，不再先扫一遍"有没有非 ASCII"。与输出大小
成正比的开销仍是 iconv 转换本身; 30k 字符的截断发生在转换之后, 所以一次输出上百 MB 的
命令会把整段都处理一遍，这是既有行为。

## 12. 上游图片输入只接受少数格式

会话 `sess-a8a6ec72b7a8-28548-fd9be45d-0000` 读了一张 `image/bmp` 图片后, 每轮 LLM 请求都失败:

```
API error (HTTP {"error":{"code":"server_error", ... }})
request failed: [invalid_request_error] Input should be a valid string
```

- 报错与图片毫无关系，来自 pydantic 对某个字符串字段的校验，从日志里查不到附件头上;
- 实测结果如下，opencode 网关的 `POST /responses` 与 `POST /chat/completions` 表现一致:

  | 声明的 MIME | 结果 |
  |---|---|
  | `image/png` / `image/jpeg` / `image/gif` / `image/webp` | 通过 |
  | `image/bmp` / `image/tiff` | HTTP 422 `Input should be a valid string` |
  | bmp 字节 + 声明 `image/png` | 通过，上游按内容解析 |

  即触发条件是**声明的 MIME**, 与像素内容无关;
- 附件是 Base64 Data URL, 留在会话上下文里每轮重发, 所以一个附件就能让该会话此后一次也跑不通。

处理:

| 位置 | 做什么 |
|---|---|
| `attachment_prepare.cpp` 的 `prepareMediaAttachment` | 读本地文件转 Base64; 缺 MIME 时问 `media.detect`; 交给 `media.prepare` 的插件实现决定要不要转换 |
| `toolcall.cpp` / `base_agent.cpp` | 用户附件与工具结果附件都走同一份准备函数, 没投递时把原因写进模型看到的正文 |
| `agentxx_mediaxx` 插件 | `media.prepare` 用 ffmpeg 把 bmp/tiff 转 png、ogg/flac/m4a 转 mp3; 转换结果写会话临时目录，接口表为 `get_session_temp_dir`，库不可用时回没意见 |

现在的策略: 本体不再自己判断格式。没有插件给值时, 附件按扩展名判断的类型与 MIME
原样发送 —— 遇到 bmp/tiff 这类上游不接受的格式, 表现与本节开头一样，整轮被拒。
需要支持更多格式就装 `agentxx_mediaxx`。历史会话里的旧格式附件不再自动修复。

为什么删掉了本体自带的 `bmpToPng`: 它只能解常见 BMP 形态，RLE 与内嵌 JPEG/PNG 都不行，
而 PNG 块长度、CRC 与宽高都是**大端**, 写错时自家单测看不出来，解析器同样写错了，
Pillow 直接报 `Truncated File Read` —— 维护代价归本体, 能力还不如 ffmpeg。
