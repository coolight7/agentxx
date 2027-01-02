# SSE 收尾把已关闭的连接还回池（每轮一次 bad_descriptor + 日志刷屏）

## 基准

- 日期：2026-11-28
- 提交：`b898d587`
- 难度：B
- 分类：bug 修复

## 现象

会话 `sess-18ff8d18d8500-18204-4c227c93-0000`（`opencode-ds-flash`，`openai-responses`）里
TUI 日志连续出现

```
[W] HttpClient SSE finish timeout after 999 ms, closing connection
```

同时**每一轮模型调用**都会多出一次失败（会话库 `usage` 表 `ok=0`）：

```
提供的文件句柄无效。 [system:10009] | stream: recv=0B events=0 idle=8~50ms finish=none tools=0
```

即请求刚发出 8~50 ms 就失败、一个字节都没收到，接着重试才成功；重试次数用尽时用户会在消息
列表里看到一条 `Node 'llm' failed after N attempt(s): 提供的文件句柄无效。...` 的错误提示。

## 根因

`10009` 是 asio 的 `bad_descriptor`（`BOOST_ASIO_SOCKET_ERROR(EBADF)` = `EBADF + 10000`），
含义是"在本地已关闭的 socket 上操作"——不是对端断连（那会是 eof / 10054）。也就是说
**连接池把一条本地已关闭的连接又交了出去**。

链路（`cxx_utilxx` 的 `src/http_client.cpp`）：

1. 应用层在 `[DONE]` / `response.completed` 处返回 true，正文没读完，`finishReading()` 把
   连接、解析器、读缓冲交给后台协程 `drainSseTail` 继续读到 chunked 终止块，最多
   `sseFinishGrace`（默认 1 秒）；请求本身立即返回。
2. 这段读由 `runSseOpWithTimeout` 包着超时：计时器到点就 `stream.lowest_layer().close()`。
3. 计时器回调**可能在读操作完成之后才被调用**：io 线程忙（会话 34 万 token，轮末要序列化/
   落库）时，读完成与计时器到期都会排队，按完成顺序处理——读完成先把连接还回池，之后那个
   到期回调才跑，于是它把**已经在池里、甚至已被下一条请求借走**的连接关掉。
4. 下一条请求拿到这条连接，第一次写就 `bad_descriptor`（10009），而
   `isPoolRetryableError` 只认 eof/10054/10053/broken pipe，于是整个请求失败，由 modelcall
   再花一次重试。

同一处还有两个附带问题：超时之后 `drainSseTail` 仍按 `parser->is_done()` 决定是否还池
（不干净也算可复用）；收尾超时按 `XX_LOGW` 输出，网关不结束正文时每轮刷一条警告。

## 改法

`agent/third_party/cxx_utilxx/src/http_client.cpp`：

- `runSseOpWithTimeout` 增加 `running` 标记：协程退出前先置 false 再 cancel 计时器，回调
  发现 `running == false` 就直接返回，**不再关连接**（单线程事件循环下不存在夹缝：回调要么
  在协程恢复前跑＝正常打断操作，要么什么也不做）。
- `drainSseTail` 改为 `clean && is_done() && keep_alive()` 才还池，超时/读错一律关闭。
- `isPoolRetryableError` 增加 `bad_descriptor`：本地已关闭的连接上请求根本没发出去，换新连接
  重试一次是安全的（与 eof 同级，仍要求"尚未向调用方投递任何数据"）。
- `finish` 阶段的超时日志降到 debug（另外两个阶段仍保持 warning，因为它们会中断请求）。

## 验证

- 新用例 `agent/test/core/test_http.cpp` 的 `test_http_client_sse_tail_timer_after_release`：
  请求在 `[DONE]` 处返回后把 io 线程堵住 1.2 秒（> 收尾宽限），松开时"读完成"先于"计时器
  到期"被处理——正是线上的时序。断言第二次请求仍复用同一条连接（`created` 不增长、`reused`
  增长）。
- 反向确认：临时去掉 `running` 判断后该用例失败（`line 2384: expected 1, got 2`，即被迫新建
  连接），恢复后通过。
- 回归：`http` 394、`network_timeout` 49、`llm_error` 91、`mcp` 404 全部通过（debug 构建）。

## 结论与后续

- 线上的"每轮一次 10009 + 一次额外重试"由上面第 3 步引起，改完后连接池不会再出现本地已关闭
  的连接；即使出现，也会被池级重试悄悄换成新连接。
- 收尾超时（网关不给终止块）仍然会发生，但它只意味着"这条连接不能复用"，日志降到 debug 后
  不再刷屏；`--dump-diagnostics` 的 `## http pool` 里 `created` 是否持续增长可以看出连接有没有
  真的复用上。
- 如果想进一步减少重连，可把 `sseFinishGrace` 调大（收尾在后台跑，不影响请求延迟），代价是
  这条连接会占着该端点的并发名额（`max_concurrent_connections`）直到收尾结束。
