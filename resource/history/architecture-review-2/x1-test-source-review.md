# 测试用例源码通读报告（X-1）

本报告补做前一轮分析里 T24 结构级抽看留下的覆盖缺口：`agent/test` 下的测试用例源码（约 16 万行）
逐个文件通读，记录问题、风险与可取做法。逐条发现（按高/中/低/好标注）在附录
[x1-test-source-review-findings.md](x1-test-source-review-findings.md)。

## 1. 范围与方法

- 对象：`agent/test` 下 168 个 `.cpp`、161,316 行（含 5 个夹具实现、2 个测试用 DSO 插件源码、
  4 份负向编译样例，其余为用例文件）；`agent/test/include/agentxx-test/**/*.h`（167 个、4,743 行）
  在 T24 已按结构看过，本轮只补读了 `test.cpp`（注册表与执行逻辑）。
- 做法：分 20 批，按模块文件逐个读。超过 3 千行的大文件分段读（`test_client_plugins.cpp` 8,298 行、
  `test_openai_provider.cpp` 5,942 行、`test_filesystem_tools.cpp` 5,240 行、`test_plugins.cpp` 4,397 行、
  `test_mcp.cpp` 4,225 行、`test_remote_agent.cpp` 4,186 行、`test_tui_scroll.cpp` 3,919 行等）。
  每批写一份笔记，按「高 / 中 / 低 / 好」四档记录，带 `文件:行号`。
- 覆盖核对：用脚本把全部 `.cpp` 文件名和笔记正文比对，没有遗漏（最后一轮补读了 2 个 DSO 测试插件
  与 4 份负向编译样例）。
- 记录口径：四档分别是「会让测试挂死、崩溃、失去验证作用或污染环境」「会让测试变慢、变脆或漏掉
  边界」「文字、重复、命名类的小问题」「做得好、建议保留的做法」。它们不全是必须改的缺陷，
  这份报告把它当作测试代码的待办清单。

## 2. 统计

| 档 | 条数 | 主要分布 |
|---|---|---|
| 高 | 27 | 无超时等待 6 条、失败后继续解引用 7 条、恒真或空转或测副本 7 条、异常与全局状态 6 条、真实时间窗口 1 条 |
| 中 | 287 | 真实时间依赖与固定等待 64、弱断言与自证 48、异常与清理无 RAII 35、全局状态与跨用例污染 16、静默跳过与条件断言 14、直接往 stdout/stderr 打印 13、平台与路径硬编码 13、未判空 8、测试内自写副本 5、常量与采样硬编码 10、夹具与辅助函数重复 4、其它（对 JSON 文本做子串断言、注释过期、诊断段无断言等）56 |
| 低 | 423 | 注释与行号过期、辅助函数重复、计数器不清零、小样本断言、重复前置声明、命名不一致等 |
| 好 | 59 | 入口清零、有界等待、负向用例齐全、注释把取舍写清等 |

中档的分类是按关键词归一类（一条只算一次），只说明大致比例。

## 3. 总体结论

1. 覆盖面确实广：接口表、插件生命周期、事务回滚、跨线程、持久化、协议往返、控制面、FFI、TUI
   渲染都有专门的模块，断言密度也高（`XX_TEST_EXPECT_*` 约两万处）。
2. 主要问题不在「测得少」，而在「失败时的样子」：
   - 多个等待循环没有超时（`while (!done) { sleep; io->run(); }` 之类），被测代码一旦不置完成标志，
     测试进程直接挂住，CI 只能靠外部超时发现；最集中的两处是 `core/test_agent_host.cpp`（23 处调用）
     和 `core/test_async_tools.cpp`（40 余处调用）里各自写的 `pumpIoUntil`。
   - 一批「先断言非空、再解引用」的写法：断言失败不会中止，紧接着访问空 `optional` 或空指针，
     结果是进程崩溃而不是一条 `[FAIL]`。
   - 少数用例实际没验证任何东西：`test_plugin_net.cpp` 的在途取消用例（循环条件写反 + 三条状态
     断言覆盖全部取值）、`test_chatbot_core.cpp:237` 的 `|| true`、`test_interrupt_bus.cpp:377`
     只断言「相对约定与绝对约定相等」、`test_agent.cpp:939` 名为「大历史」却只跑一轮；
     `test_mcp.cpp:85` 与 `test_openai_provider.cpp:1307` 把被测函数抄进测试里只测副本。
   - 真实时间依赖散布很广（中档里有 60 多条与固定等待、真实时钟有关，其中多是很紧的时间窗口），
     机器负载高时会出现
     「单独跑通过、合并跑偶发失败」（本批验证时 `plugin_runtime` 出现过一次 `leaseCount` 为 1
     的失败、随后重跑通过，属于同一类）。
   - 全局状态与清理：多处改写进程级配置/环境变量/模拟器全局量，不带作用域恢复；`test_console_state.cpp`
     甚至改本进程控制台代码页，还原代码只在正常路径执行。
3. 另外发现几处「异常被当成通过」「异常被 asio detached 吞掉导致完成标志永不置位」的写法，属于
   把失败变成静默，建议优先处理。
4. 这些都不是产品代码的缺陷，但会让「测试全绿」的含金量打折；修复集中在测试代码，风险低。

## 4. 高优先级发现（27 条）

### 4.1 没有超时的等待：会挂死整个测试进程（6 条）

- `agent/test/core/test_a2a.cpp:222`：`startServerThread` 用 `while (server.port() == 0 && !server.isStopped()) sleep(5ms)`
  等端口，没有截止时间；绑定失败时所有 A2A 集成用例永久挂住，线程里的异常还会直接 terminate。
- `agent/test/core/test_async_tools.cpp:50`：`pumpIoUntil` 的 `while (!done.load()) { … io->run(); }` 无超时，
  `runOnIo`（61-73）的 40 多处调用全靠它收尾；协程回归为不置 `done` 时进程挂住。
- `agent/test/core/test_event_subagent.cpp:186-198`（同 `:163-182` 的 `buildFixture`）：`runOnIo` 只在
  `co_await fn()` 正常返回后置 `done`；协程内抛异常被 `asio::detached` 吞掉，`done` 永不为真，
  `pumpIoUntil` 死循环。（笔记里这一条被两个批次各记了一次，是同一个原因。）
- `agent/test/plugin/test_plugins.cpp:1821`、`2214`、`2258`、`2304`、`2778`：`while (!cbDone) { co_await sleepMs(2); }`、
  `while (!ares.done)`、`while (!cbStarted.load()) std::this_thread::yield();` 三处等待都没有上限，
  最后一处还是在主 io 线程上忙等。
- `agent/test/core/test_agent_host.cpp:70-79`：`pumpIoUntil` 没有超时，全文 23 处调用；被泵的协程是
  `co_spawn(..., asio::detached)` 且几乎没有 try/catch，`finished = true` 只写在 lambda 末尾 ——
  中间任一 `co_await`（`init()`、`request()` 超时）抛异常，`finished` 永远为假，死循环；
  外层 `run_agent_host_tests` 的 try/catch 捕不到这一层的异常。
- 建议：给 5 个 `pumpIoUntil` / 等待辅助函数统一加总超时（例如 15~30 秒，超时打印当前用例名并返回
  失败），detached 协程外面包 try/catch 记失败并置完成标志；`while (!x)` 改成带 deadline 的
  `waitUntil(pred, timeout)`。

### 4.2 断言失败后继续解引用：崩溃而不是记失败（7 条）

- `agent/test/core/test_event_delivery.cpp:242`（另 `:289-290` 的 `runtime`）：只 `XX_TEST_EXPECT_TRUE(watched.has_value())`
  就紧接 `watched->state`，失败时解引用空 `expected`。
- `agent/test/core/test_event_delivery.cpp:306`（另 `:333-334`）：`inputs.size() == 1` 失败后仍 `inputs.front()`。
- `agent/test/core/test_event_hub.cpp:552`（另 `:947`）、`:673`、`:679`、`:1324`、`:227`、`:290`、`:302`：
  `queryWait(...)->state`、`queryEvent(...)->...` 都没接住 `optional` 或判空。
- `agent/test/core/test_event_subagent.cpp:384`：`hub->queryWait(watched->waitId)->state` 在 `watched` 为空
  或 `queryWait` 返回空时直接解引用。
- `agent/test/core/test_filesystem_tools.cpp:3317`（同 `:3321/3325/3331/3339`）：`find("agentxx_filesystem_glob")->extra[...]`
  未判空，插件注册缺失时崩溃。
- `agent/test/core/test_input_delivery.cpp:307`：`makeFixture` 忽略 `waitFor(runtime() != nullptr)` 的返回值，
  运行时没建出来时不记失败，后续 `fx->runtime()->queueState()`（`:542/566/588/1034`）空指针解引用。
- `agent/test/core/test_interrupt_ui.cpp:293`：`findControl(single, "text")->id` 未判空。
- 建议：加两个辅助：`requireOptional(opt, name)` 与 `requirePtr(ptr, name)`（失败即 `co_return` 或
  抛 `FailFastException` 由模块顶层接住），把「判空 + 提前返回」变成一句调用。

### 4.3 恒真、自证、空转或测副本：用例实际不验证（7 条）

- `agent/test/plugin/test_plugin_net.cpp`（`test_shutdown_cancels_pending`）：`for (int i = 0; i < 20 && state.done; ++i)`
  循环条件写反（`state.done` 初始为 false，循环体一次不执行）；随后的
  `state.status == CANCELED || state.status == OK || state.status == FAILED` 覆盖全部取值，恒真；
  目标地址用了 discard 端口（9），请求大多立刻被拒，取消路径本来也不容易走到。
- `agent/test/core/test_chatbot_core.cpp:237`：`XX_TEST_EXPECT_TRUE((c & 0xC0) != 0x80 || true)`，`|| true`
  让整条断言恒真，循环 100 个字符什么也没验。
- `agent/test/core/test_interrupt_bus.cpp:377`、`:404`：`test_permission_relative_path` 全部只断言
  `relOk == absOk`，从不断言期望值；规则整体失效（两边都放行或都拒绝）时用例照样通过。
- `agent/test/core/test_agent.cpp:939`：`test_agent_large_history` 名叫「大历史」，实际只跑一轮短输入并断言
  `!result.hasError`，长上下文 / 截断 / 压缩路径零覆盖。
- `agent/test/core/test_mcp.cpp:85`：`test_mcp_version_negotiation_unit` 自写一个 `testNegotiate` 副本，
  只测副本，生产代码（`mcp_server.cpp` 协商逻辑）怎么改都不会失败。
- `agent/test/core/test_openai_provider.cpp:1307`（到 1430 附近的 6 个用例）：把 `extractThinkTags` 的解析
  循环整段抄进测试，只测副本；只有 `closed_then_unclosed` / `unclosed_direct` 两个真的调了生产函数。
- `agent/test/core/test_fake_provider.cpp:12`：文件头写「401 不可重试立即结束」，实际 `:257` 断言 401
  也重试（请求数 2）；声称覆盖的「溢出压缩 400 context_length_exceeded」在本文件并不存在。
- 建议：这些改动都不大，建议放进本批之后紧接着的修复单里（见 §8）；其中前 4 条改动量在十几行内。

### 4.4 异常、全局状态、隔离与时序余量（6 条）

- `agent/test/core/test_filesystem_tools.cpp:924`（同 `:1266/1452/2916`）：catch 到任意异常一律
  `g_fs_passed++`，实现崩溃或意外异常被算成通过；应按预期错误文本判定，其余计入失败。
- `agent/test/core/test_event_delivery.cpp:459`（同 `:371/389/510/531`）：直接改全局 `g_da_sim_fail_count = 100`、
  `g_da_sim_delay_ms = 400/600`，等待失败时不回滚，污染后续用例。
- `agent/test/core/test_feature_points.cpp:843`：改写全局 `AgentConfigStatic::devMode`，不保存原值、无 RAII 恢复；
  中途异常被外层单 try 捕获后 `devMode` 永久留下 `true`，后续用例全部跳过。
- `agent/test/core/test_feature_points.cpp:1142`：`co_spawn(..., detached)` 捕获栈上 `&point` 等引用，
  等待方先返回时协程仍存活，恢复后访问已销毁对象。
- `agent/test/plugin/test_client_plugins.cpp`：约 8,300 行全部串在一个 `run_client_plugin_tests()` 协程里，
  没有逐段 try/catch；任一处 `Json::parse`（如 `parse(adapter->lastOverlayPayload())`）或插件加载抛异常，
  后面 30 多段断言全部不执行，报告里只多一条失败。
- `agent/test/core/test_event_subagent.cpp:296`：`acceptCostMs < 250` 相对 300ms 模拟延迟只剩 50ms 余量，
  负载下必抖；语义已由 `:288` 的「值已到达」证明，这里的延迟窗口应拉到 1000ms 以上或只断言「结果未到」。
- 建议：全局量统一走 `RAII` 守卫（如 `ScopedAgentConfigStatic`、`SystemEnvGuard` 已有同类）；大协程按
  段加 try/catch 或拆成函数；时间余量类断言按「等条件 + 上界」改写。

### 4.5 真实时间窗口过紧（1 条）

- `agent/test/client/test_tui_scroll.cpp:669`：滚轮忽略窗口用真实时间（`setWheelIgnoreAfterResume` 设 20ms），
  恢复后还要先跑完整一帧渲染（`:822-823` 的 `f.render()`）才断言滚轮仍被忽略（`:714/753/833-836`）。
  debug 构建下渲染 11 条长消息很容易超过 20ms，随机失败；配合 `:675-676` 的 `sleep_for` 轮询
  （5ms × 200 次，超时只退出循环不断言）更不稳定。
- 建议：把时间源抽成可注入时钟，或给组件加一个「立刻过期」的测试入口，由测试显式推进时间。

## 5. 中优先级发现（287 条，按主题归纳）

1. **真实时间依赖与固定等待（64 条）**：`co_await sleepMs(...)` / `std::this_thread::sleep_for(...)` 后直接断言
   结果；定时器类用例依赖真实时钟。代表：`client/test_tui_input.cpp:296`（`sleep_for(2100ms)` 等 2s 粘贴超时，
   把实现常量写进测试）、`core/test_a2a.cpp:518`（固定 200ms 假定后台任务已进终态，另 `:578/618/675/769/811`）、
   `plugin/test_plugins.cpp:2339`（`ms >= 45 && ms <= 120`）、`plugin/test_plugin_example_chatbot.cpp`
   （`daSimSetDelayMs(1200)` 造忙窗）、`plugin/test_client_plugins.cpp`（30 段定时器精确 tick）、
   `core/test_summarization.cpp` 等。建议统一换成「等条件 + 上界」：`waitUntil(pred, 3s)` 循环轮询，
   超时写一条带上下文的失败。
2. **弱断言与自证（48 条）**：自己赋值再自己断言（`client/test_tui_form.cpp:198`）、与自身做逻辑运算
   （`client/test_mermaid_state.cpp:114`）、几乎恒真的阈值（`client/test_jsonl_runner.cpp:246/307` 的
   `costMs < 60000`、`core/test_agent.cpp:1058` 只断言 `deltaCount > 0`）、`XX_TEST_PASSED++` 直接计数不
   做断言（`core/test_acp.cpp:694-698`）、`if (!x.empty())` 包住断言（`core/test_a2a.cpp:522/582/773/814`）。
   还有「只断言相对关系」的（见 §4.3）。
3. **异常与清理没有 RAII（35 条）**：`core/test_a2a.cpp:244`（`server.stop() + join()` 只在正常路径）、
   `client/test_console_state.cpp:126`（控制台代码页与模式还原写在正常路径）、`client/test_tui_interrupt.cpp:335`
   （`io.run()` 前没 `io.restart()`）、`client/test_tui_tool_header.cpp:599`（`Terminal::SetColorSupport(TrueColor)`
   全文件无恢复）、`plugin/test_plugins.cpp` 的 `std::thread serverThread`（异常时未 join 就析构）、
   手工 `handles.pop_back()` 摘中间件（`test_plugins.cpp:3424/3647`）。
4. **全局状态与跨用例污染（16 条）**：`client/test_config_loader.cpp:1131`（注入 `C:/custom/work` 不还原）、
   `client/test_jsonl_runner.cpp:323`（漏重置 `g_da_sim_tool_calls_remaining`）、多个插件测试的函数级
   `static` 状态（`test_plugins.cpp` 的 `static SlowCtx` / `s_cancelCalled`、`plugin_sdk` 的 5 个全局、
   `plugin_executor`/`plugin_dispatch` 计数器不清零并返回累计值、`test_ffi_c_api.cpp` 的
   `g_ffi_passed/failed` 入口不清零）。
5. **静默跳过与条件断言（14 条）**：条件编译或目录不存在时整段消失、既不 `TEST_SKIP` 也不计数
   （`plugin/test_plugins.cpp:3915/3969/4269`、`test_plugin_host_mount.cpp` 的 `#ifdef AGENTXX_TEST_START_FAIL_PLUGIN_PATH`、
   `test_client_plugins.cpp` 的 `#ifdef AGENTXX_TEST_CLIENT_START_FAIL_PLUGIN_PATH`）；空壳用例
   （`client/test_tui_settings.cpp:1119` 函数体只剩注释）；独立构建早退返回通过（`client/test_ui_snapshot.cpp:265`）。
   这类和 X-9（`TestResult` 增加 skipped、`--skip-allow`）方向一致，应改用 `TEST_SKIP`。
6. **直接往 stdout/stderr 打印（13 条）**：`core/test_cancel.cpp:341` 起多处 `fprintf(stderr, "[cancel-test-dbg] …")`、
   `core/test_http.cpp:902` 起 `std::cout`/`std::cerr`、`test/test_ffi_c_api.cpp:1903/2215` 两处 `std::cout` 打失败详情、
   `plugin/test_screen_capture.cpp` 一处 `std::cerr`、5 个插件测试用 `std::cout << "[INFO] … done"` 收尾
   （example_runtime、example_chatbot、multi_instance、multi_mount、host_mount）。规定是走 `XX_LOG`，
   runner 自己用 stdout 属于正常。
7. **平台与路径硬编码（13 条）**：`core/test_agent.cpp:1018` 固定 `/tmp/agentxx-test-data`（Windows 上不成立）、
   `plugin/test_plugins.cpp:4296` 清单固定写 `entry: libagentxx_math.so`（Windows 是 `.dll`）、
   `plugin/test_plugin_example_chatbot.cpp` / `ggml_runtime` / `codegraph_tools` 用固定临时目录、
   `client/test_tui_settings.cpp:701` 把临时 db 挂到单例不解除。
8. **未判空（8 条）**：`core/test_async_work.cpp:248` 等 15 处 `XX_TEST_EXPECT_EQ` 后直接取结果成员；
   同 §4.2 属于一类，只是后果局限在单条用例里。
9. **测试内自写副本（5 条）**：`client/test_tui_input.cpp:459`（`WireMessageQueueUpdate → TUIPendingInput` 的拷贝循环）、
   `client/test_tui_tool_header.cpp:121`（`makeTestToolRegistry` 手写与真实渲染器同逻辑的替身）、
   `test_toolcall_args.cpp` 的 #53（自写 `isRepeatCheckEnabled` lambda）与 #51/#52（重写被测算法的下标查找）、
   夹具 `fixtures/llm_simulator` 的 SSE 拼装与生产格式各自维护。
10. **常量与采样硬编码（10 条）**：`client/test_tui_stream.cpp:146`（只采样 7 个点，文件头写「任意时刻」）、
    `test_toolcall_args.cpp` 的 `T5 = 5`（自己写死「与默认阈值一致」）、`client/test_banner_art.cpp:348`
    （推进 64 帧而帧数来自 `bannerArtFrames().size()`）。
11. **夹具与辅助函数重复（4 条）**：`findPluginDir` 在 `test_plugins.cpp` / `test_ffi_c_api.cpp` /
    `plugin_multi_*` / `plugin_resources` 各有一份；`makeFixture`、`pumpIoUntil` 在两三个模块各写一套。
12. **其它（56 条）**：对 JSON 文本做子串断言（`core/test_a2a.cpp:944` 匹配 `"\"final\":true"`、
    `plugin_sdk` / `plugin_resources` 的大量 `find("…")`）、诊断段没有任何断言（`client/test_tui_scroll.cpp:2894`
    只有 `f.render()` 与 `fprintf`）、`core/test_acp.cpp:49-55` 的 mock 监听器在局部 `io_context` 里 bind 后马上
    析构（端口随即释放）、`core/test_acp.cpp:817-846` 的 detached SSE 协程不取消不等待等。

## 6. 低优先级（423 条，共性）

- 注释、行号、文件头覆盖说明过期（例如声明覆盖了某个用例，实则没有；`test_fake_provider.cpp:12` 已升为高）。
- 模块计数器不在入口清零（`client/test_banner_art.cpp:31` 起 5 个文件），重复运行时计数翻倍。
- 占位断言（`XX_TEST_EXPECT_TRUE(true)`）、与自身比较（`diffToFinal(finalGrid, finalGrid)`）、
  重复前置声明、临时 yaml 夹具 7 份复制且无 RAII、命名与周围不一致。
- 大量「JSON 文本包含子串」式断言，字段名或格式一改就坏。
- 单个用例同时断言 10 多项，第一处失败后后面的错误信息意义有限。

## 7. 值得保留的做法（59 条）

- 模块入口清零计数、suite 级 try/catch 计一条失败（`core/test_agent_host.cpp:2514`）。
- 直接计进 `TestResult`、不碰全局计数器（`plugin_runtime`、`plugin_sdk`、`plugin_bridge`、`plugin_executor`）。
- 有界等待与显式同步：`plugin_runtime` 的 `drain()` / `drainUntil()` / `waitFutureReady()` 配 `barrier` / `promise`；
  `plugin_resources`、`plugin_point` 用表调用等待而不是时间抓取。
- 非 Windows 模块用 `TEST_SKIP`（`test_text_selection_monitor.cpp`、`test_screen_capture.cpp`）。
- FFI 测试的 `FfiEventRecorder` 在回调里立刻 `agentxx_ffi_free`，把所有权与泄漏交给 ASan 看；
  每条应答校验「恰好一条」、取消幂等、迟到应答丢弃都有专门断言。
- 负向编译样例（`plugin/negative_compile/`）配了正向对照 `positive_control.cpp`，避免「全部失败」的假阳性。
- 回归用例带背景注释（`test_toolcall_args.cpp` 的 #51/#52 写清了旧写法的后果，`test_plugins.cpp`
  的超时收割段写清了为什么必须等回调），后人能看懂为什么这么断言。

## 8. 后续修复清单（建议顺序）

先做 P0（防止挂死与崩溃，也是让 CI 能报出问题）然后是 P1（让断言真的起作用）；P2 属于整洁。

- **P0-1 给等待辅助加超时**：`core/test_async_tools.cpp:50`、`core/test_agent_host.cpp:70`、
  `core/test_event_subagent.cpp:163/186`、`core/test_a2a.cpp:222` 的等待加入 deadline，超时打一条失败；
  `plugin/test_plugins.cpp:1821/2214/2258/2304/2778` 的 `while` 改带超时的 `waitUntil`。
  同时给 detached 协程包 try/catch 并置完成标志。
- **P0-2 修「断言失败后解引用」7 处**（§4.2），可先加 `requireOptional` / `requirePtr` 辅助再逐处替换。
- **P0-3 修 4 个空转用例**：`plugin/test_plugin_net.cpp` 的在途取消、`core/test_chatbot_core.cpp:237`、
  `core/test_interrupt_bus.cpp:377/404`、`core/test_agent.cpp:939`。
- **P0-4 把异常计为通过改掉**：`core/test_filesystem_tools.cpp:924（含 1266/1452/2916）`；
  删掉或改造 `core/test_mcp.cpp:85`、`core/test_openai_provider.cpp:1307` 的副本用例；
  更正 `core/test_fake_provider.cpp:12` 的文件头声明（或补上压缩用例）。
- **P1-1 全局状态与清理**：`test_event_delivery.cpp:459`、`test_feature_points.cpp:843/1142`、
  `test_console_state.cpp:126`、`test_tui_tool_header.cpp:599`、`test_tui_settings.cpp:701`、
  `test_config_loader.cpp:1131` 加 RAII 恢复；`plugin_sdk` / `plugin_bridge` 的全局状态按用例重置。
- **P1-2 大协程隔离**：`test_client_plugins.cpp` 按段包 try/catch 或拆函数；`test_plugins.cpp` 分成
  子函数，避免一处失败让后面 30 段不执行。
- **P1-3 时间依赖**：把 §4.5 与 §5.1 的固定等待改成「等条件 + 上界」；`tui_input.cpp:296` 的 2.1s 用假时钟替代。
- **P1-4 静默跳过改 `TEST_SKIP`**：§5 第 5 类的四处 `#ifdef` / 目录不存在分支，与 X-9 的 `--skip-allow` 对齐。
- **P2-1 清理直接打印**：§5 第 6 类共 13 处。
- **P2-2 合并重复夹具**：`findPluginDir` 一份、`makeFixture` / `pumpIoUntil` 共用、临时目录统一
  `uniqueTempDir()` 工厂。
- **P2-3 注释与计数器**：低优先级里的注释过期、入口清零、占位断言。

与本批其它条目（X-5 夹具全局状态、X-9 跳过统计与白名单）有重叠的部分，建议一起改：夹具改按作用域
创建与销毁之后，§5 第 4 类的一半会消失；`TEST_SKIP` 与 `skipped` 统计到位之后，第 5 类可以直接看到。

## 9. 附录

- 逐条发现（27 高 + 287 中 + 423 低 + 59 好）：
  [x1-test-source-review-findings.md](x1-test-source-review-findings.md)，按通读批次列出，每节开头写该批
  覆盖的文件。
