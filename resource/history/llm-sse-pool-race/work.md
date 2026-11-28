# 实施记录

## 进度

- [x] 定位：会话库 `usage` 表的 `ok=0` 行 + `bad_descriptor` 语义确认（Windows `10009`）
- [x] 改 `cxx_utilxx/src/http_client.cpp`（三处）
- [x] 加回归用例并反向验证（去掉保护时失败）
- [x] 编译 debug + 跑 `http` / `network_timeout` / `llm_error` / `mcp`
- [x] 文档：`docs/zh-cn/design/index.md` 弱网段、`AGENTS.md` 常见问题段

## 每步改了什么 / 怎么验证

### 1. 定位

- 查 `{data_dir}/sqlite/sessions/<id>/session.db` 的 `usage` 表：该会话每轮都是
  `ok=1`（成功）→ `ok=0`（`10009`，`recv=0B`，`idle=8~50ms`）→ `ok=1`，说明失败发生在
  请求刚发出、还没收到响应头的时刻；同样的失败只出现在 `deepseek-v4.1-flash`
  （`opencode.ai/zen/go/v1`，`openai-responses`）这一路。
- 用 Python 直连同一端点观察 tail 时序：`response.completed` 与 chunked 终止块通常同一批
  到达，所以"等 1 秒"本身不是常态；线上的 999 ms 说明本次读在 io 线程排队期间就到期了。
- 确认 `10009` = `asio::error::bad_descriptor`（`error.hpp` 里
  `bad_descriptor = BOOST_ASIO_SOCKET_ERROR(EBADF)`，Windows 下 `EBADF + 10000`），
  排除"对端断连"（10054）与"非 socket"（10038）。

### 2. `runSseOpWithTimeout`

- 新增 `std::make_shared<std::atomic<bool>>(true)` 的 `running`，由 RAII 在协程退出时
  **先置 false 再 `timer.cancel()`**；回调里先判 `running`，为 false 直接返回。
- `finish` 阶段的超时改成 `XX_LOGD`，其他阶段保持 `XX_LOGW`。
- 保留 `timedOut` 与"op 正常完成但计时器已关连接"时抛超时的逻辑（调用方据此不还池）。

### 3. `drainSseTail`

- 加 `clean` 标记，只有 `clean && parser->is_done() && keep_alive()` 才 `release(true)`。

### 4. `isPoolRetryableError`

- 增加 `ec == asio::error::bad_descriptor`，注释写明"本地已关闭的 socket，请求没发出去"。

### 5. 回归用例 `test_http_client_sse_tail_timer_after_release`

- `SseTestServer` 用现成的 `DelayedTail` 模式（`tailDelay = 100ms`），收尾宽限保持默认 1 秒。
- 请求返回后 `std::this_thread::sleep_for(1200ms)` 堵住 io 线程；松开后用一个 200 ms 的
  小定时器把排队的事件跑完。断言：`idle == 1`、第二次请求 `created` 仍为 1、`reused >= 1`。
- 反向确认：临时把回调里的 `running` 判断改成恒假 → 该用例在 `line 2384` 失败
  （`expected 1, got 2`），恢复后通过。

### 6. 验证结果

| 模块 | 结果 |
|---|---|
| `http` | passed=394 failed=0（含新用例） |
| `network_timeout` | passed=49 failed=0 |
| `llm_error` | passed=91 failed=0 |
| `mcp` | passed=404 failed=0 |

构建：`cmake --build agent/build/windows-debug --config Debug`（debug，ASan/UBSan 默认开启）。

## 注意

- 改 `agent/third_party/cxx_utilxx` 的源文件后，若用拷贝方式恢复旧文件，mtime 可能比 `.obj`
  还旧，MSBuild 会**跳过重编**（本次踩过：改回去了但测试仍失败）。恢复后确认 mtime 比构建
  产物新，或直接 `cmake --build` 前 touch 一下。
- 插件/主程序不需要跟着改：`RequestConfig` 与对外接口都没变。
