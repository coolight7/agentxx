# 测试用例源码通读：逐条发现（附录）

本文件是 `x1-test-source-review.md` 的附录，按通读批次汇集每一批的笔记条目（按高/中/低/好四档标注）。
每节小标题是笔记批次名，正文第一行的“覆盖文件”列出该批读完的源码文件。

## batch_1

覆盖文件: 14 个 / 8746 行

（全部行均已分块逐行通读；行号以 `agent/test/` 为根）

## 发现

- [中] `client/test_banner_art.cpp:348`（同 `:393`）— 推进动画写死 `advance(comp, 64)`（65 帧），而帧数实际来自 `bannerArtFrames().size()`，用例只断言了 `>= 8`（`:239`）。帧序列一加长或单帧步长一变，这两处就与行为无关地失败；建议改为按 `bannerArtFrames().size()` 计算推进次数。
- [低] `client/test_banner_art.cpp:310` — `diffToFinal(finalGrid, finalGrid)` 与自身比较恒为 0（逐格与自己比），是自证断言；建议改成断言 `diffToFinal(gridOf(frames[0]), finalGrid) > 0` 之类的非平凡量。
- [低] `client/test_banner_art.cpp:417` — `XX_TEST_EXPECT_TRUE(true);` 占位断言，恒真；建议删除（同仓 `test_tui_scroll.cpp:1992`、`test_tui_stream.cpp:135` 等处同样问题）。
- [低] `client/test_banner_art.cpp:31` — 模块计数器 `g_banner_art_passed/failed` 不在 `testBannerArt()` 入口清零（`test_config_loader.cpp:2640` 等处有清零）；同进程重复跑本模块时计数会翻倍。同类：`test_ftxui_text.cpp:45`、`test_console_state.cpp:30`、`test_markdown_block.cpp:31`、`test_markdown_flow.cpp:33`。建议统一在入口清零。
- [中] `client/test_config_loader.cpp:1131`、`:1123` — `test_builtin_work_dir_inject` 注入 `C:/custom/work` 后不恢复也不清除；`test_builtin_work_dir_default` 直接置空而不保存原值。`setBuiltinEnvVar` 是进程级全局，会污染同进程后续模块（任何展开 `${AGENTXX_WORK_DIR}` 的用例），模块内部也形成顺序依赖。建议照 `SystemEnvGuard` 加一个内置变量的 RAII 守卫，并在出口还原原值。
- [低] `client/test_config_loader.cpp:880`、`:996` — 与 `test_plugins_missing_path_skipped:503` 重复：`test_plugins_empty_by_default` 与 `:503` 后半段断言完全相同（未配置 `plugin` 段 → 空列表），`test_plugin_missing_path_skipped` 与 `:503` 前半段相同（缺 path 跳过）。建议各保留一处。
- [低] `client/test_config_loader.cpp:1300` — `void test_plugins_config_path_parse();` 是重复前置声明（函数已在 `:1061` 定义），`:1294-1300` 整块声明列表像废弃残留；建议清理。
- [低] `client/test_config_loader.cpp:117` — 写临时 yaml + 事后删除的夹具在 `:117`、`:137`、`:249`、`:410`、`:1004`、`:1078`、`:1367` 复制了 7 份，且都不带 RAII：`loadLayeredConfig` 抛异常时临时文件残留。建议抽一个 `TempYamlFile` RAII 夹具复用。
- [低] `client/test_config_loader.cpp:1869`、`:1897` — 两个用例直接落到真实用户数据目录（`AgentConfigStatic::systemDataDir()`，固定路径、不受测试控制）：机器上若有真实 `agentxx-config.yaml`/`.env`，合并结果会掺入真实条目并可能产生解析告警，断言只能放宽成"包含 overlay 条目"。建议用 `baseConfigPathOverride` 注入受控 base 目录，或明确记录该依赖。
- [低] `client/test_config_loader.cpp:1181`、`:1247` — 两个"变量未定义"用例把断言写成三分支（删除 / 空串 / "变量意外存在"），最后一支的期望值取自现场环境，只验证了"和环境一致"，`保留 ${VAR} 原样` 这条行为在脏环境下其实没被测到。建议先用 RAII 明确置空/删除，再断言唯一一条。
- [低] `client/test_config_loader.cpp:306` — `test_permission_lists_env_expand` 只断言了 whitelist 的占位符保留，同一份输入里的 blacklist（`:315`）没有任何断言。建议补 blacklist 断言。
- [低] `client/test_config_loader.cpp:535` — `test_plugins_sides_list` 只覆盖单层解析；同模块其余列表段都补了分层 `overwrite` 用例，但分层合并后 `sides` 字段是否保留/被覆盖无用例（漏了这条会让分层覆盖掉端过滤配置的缺陷溜过）。建议补一条 layered `sides` 用例。
- [中] `client/test_console_state.cpp:126` — 直接把本进程控制台代码页改成 936 并改控制台模式，还原代码在 `:203-208` 是顺序执行而非 RAII：中途若有异常/提前返回，用户终端会停在 CP936 与被改过的模式；936 窗口期内的日志也会按错误代码页写出。建议用 RAII guard 负责还原。
- [低] `client/test_console_state.cpp:106`（`:159`、`:174` 同）— 跳过分支只打 `XX_LOGI`，按 AGENTS.md 推荐的 `--log-level warn` 跑测试时这条跳过不可见，无控制台环境下整个模块以 0 断言"通过"。建议用 warn 级或框架的 SKIP 标记。
- [低] `client/test_ftxui_text.cpp:133` — 堆增量断言依赖进程内其它线程与分配器行为：`*after < *before` 时按 0 记，若窗口内有并发释放，`:337` 的 `XX_TEST_EXPECT_GE(*allocated, kCount * kSize)` 会误判失败；`:380` 的 `md.size() * 60` 是经验阈值（注释自述实测约 ×37），markdown 主题/解析改动会连带假失败。建议下界断言改成只在独占窗口测量（或去掉），阈值附实测值打印。
- [中] `client/test_jsonl_runner.cpp:323` — `testJsonlRunnerAttachesAgentHost` 手写模拟器全局量，漏了 `g_da_sim_tool_calls_remaining = -1`（`makeCodeAgent:160` 里有），因此该用例的正确性依赖前面用例留下的全局状态；`g_da_sim_*` 本身就是跨用例共享全局。建议复用 `makeCodeAgent` 或加统一 `resetDaSim()`。
- [中] `client/test_jsonl_runner.cpp:246`、`:307` — "不挂住"的判据是 `costMs < 60000` / `< 30000`，几乎恒真；同时用例没有超时看门狗，`runJsonlStdio` 真挂住时整个测试进程会一直卡住而不是报失败。建议收紧上界（数百毫秒量级），并用后台任务 + `runTimeoutMs`（或 `std::async` + `wait_for`）兜住真正的挂死。
- [低] `client/test_jsonl_runner.cpp:342` — `onWrite` 观察点在写入线程（io 线程）上读 `agent->agentContext->host`（`:345`），与 agent 线程并发访问同一 weak_ptr 成员，无同步。建议观察点只记录原子标志，运行结束后再查询。
- [低] `client/test_markdown_block.cpp:162`（`:207` 同）— 断言直接用实现的内边距假设算出 `KCol = W - 2`（`:156`）再比对库函数 `wrap_line_by_width` 的结果，实现常量一改就要人工同步；且它测的是库函数而不是 `renderMarkdown` 的输出。建议由 `renderHeight` 的实测行数推导期望值。
- [低] `client/test_markdown_flow.cpp:129` — "同宽度重复布局稳定（折行缓存）"只调了两次 `el->SetBox()`（`:129-130`）再读 `wrappedWidth()`；`SetBox` 不触发布局，这条断言恒真，"不重新折行"没被验证。建议改为不同宽高交替 `ComputeRequirement` 并断言第二次同宽度不改变结果（或暴露折行计数）。
- [低] `client/test_markdown_flow.cpp:524` — `setElementBudget(3, 1024 * 1024)` 的字节预算远大于测试文本，实际只验证了块数预算，字节预算分支无覆盖。建议把字节预算设成会被超出的值并断言同样触发释放。
- [中] `client/test_mermaid_state.cpp:114` — `hasLabel = hasLabel && n.label == "standalone label";` 把 `hasLabel` 与自身做与运算：遍历顺序决定结果，且永远不可能把 false 变成 true，standalone label 节点实际上没有被校验。建议改成独立断言（命中该节点时 `XX_TEST_EXPECT_EQ(n.label, ...)`）。
- [低] `client/test_mermaid_state.cpp:184`、`:242`、`:280`、`:355` — 用单字符 `"v"` / `">"` 判断箭头存在与不存在：任何含字母 v 的标签都会让 `contains(out, "v")` 成立，`!contains(out, "v")` 同理脆弱。建议断言实际连接符号组合（如 `│`+箭头行）或按行结构判断。
- [低] `client/test_mermaid_state.cpp:248` 与 `:317` — `test_render_skip_edge_legend` 与 `test_render_self_loop_and_backward_in_legend` 的后半段是同一份图、同一条断言（跨层边 → 图例 `A --> C`）。建议合并去重。
- [中] `client/test_mermaid_state.cpp:363`（析构 `:412`）— `TerminalSizeFix` 把进程 stdout 句柄（POSIX 下是 fd 1）重定向到 NUL / `/dev/null` 并覆盖 `Terminal::SetFallbackSize`，期间本模块及同进程其它线程的 stdout 输出全部丢失；析构把 fallback 硬编码恢复成 `{80,24}` 而非保存的原值，别的模块设过的尺寸会被改掉（`test_tui_context_overlay.cpp:193` 就设了 `{200,60}`）。建议保存/恢复原 fallback 值，重定向范围缩到 `Terminal::Size()` 调用附近。
- [中] `client/test_training_mode.cpp:69` — `findProjectRoot()` 的兜底就是当前目录，因此"发现分支"返回的必然是一个存在的目录，`:70-73` 的 `is_directory` 断言恒真，发现逻辑坏掉也会通过。建议断言具体根（能找到 `agent`/`CMakeLists.txt` 等）并单独覆盖"从可执行文件位置向上找"的路径。
- [低] `client/test_thread_id.cpp:72` — `parts[4].size() == 4` 依赖同进程自增序号不超过 0xFFFF：本模块一次就生成 2.6 万个 id（`:78`、`:90`），别处再生成约 3.9 万个就会溢出并假失败（产品侧同样存在 4 位序号被截断/失真的风险）。建议改成"非空且为 hex"，或显式测一次序号回绕行为。
- [中] `client/test_tui_context_overlay.cpp:193` — `ftxui::Terminal::SetFallbackSize({200, 60})` 是进程级全局，函数结尾只还原了语言（`:678`），fallback 尺寸从未还原；后续模块里任何依赖 `Terminal::Size()` 的渲染断言都受它影响。建议保存原值并在末尾/RAII 还原。
- [中] `client/test_tui_context_overlay.cpp:342` — 场景 7 滚动后唯一的断言是 `headerBoxes().size() == 4`，与"是否真的滚动"无关（注释 `:341` 也写着"滚动偏移已下移或保持"），滚轮完全失效也会通过。建议断言滚动偏移变化或"滚动前可见的首行已移出视口"。
- [低] `client/test_tui_context_overlay.cpp:214` — `screen.find("helpful assistant") == npos || screen.find("...") != npos` 的后半句几乎恒真（其它消息的预览里也有 `...`），等于没有断言。建议只保留"折叠态不出现完整 content"一条。
- [低] `client/test_tui_context_overlay.cpp:611` — 场景编号错乱：顺序为 1..7、9、10、11、12、13，最后才是"场景 8"（AboutOverlay）。建议按序号重排或去掉编号。
- [低] `client/test_tui_context_overlay.cpp:213`、`:359` — 断言写死了"首帧按最小预览列宽 8 列截断"的产物 `"You a..."` / `"You a"`，实现一改预览最小列宽就要改测试。建议断言"折叠头出现内容前缀且不含完整正文"。
- [中] `client/test_tui_form.cpp:198` — `form.focusedId = "name"; XX_TEST_EXPECT_EQ(form.focusedId, "name");` 是自证断言：自己赋值再自己读，注释 `:197` 宣称的"点击控件即聚焦"完全没测到。建议改成调用 `handleFormControlHit(items, form, "name", 0)` 后断言 `focusedId`。
- [中] `client/test_tui_form.cpp:546` — `g_probeDoc = doc.c_str();` 把 `const std::string&` 参数内部的指针存进可变全局，稍后由插件回调 `probeDocGenerate` 解引用；调用方一旦传临时对象就是悬垂指针，且全局让用例互相影响。建议改为拷贝进 `static std::string`，或用 `user_data` 传地址。
- [低] `client/test_tui_form.cpp:485`、`:504` — `io.restart(); io.poll();` 假定动作派发在 `OnEvent` 返回时就已就绪且一次 poll 即可跑完，派发路径再多 post 一跳就会偶发失败（且无重试/超时）。建议改成 `io.run_for(std::chrono::seconds(1))` 这类有界等待。
- [低] `client/test_tui_form.cpp:7` — 头注释说 overlay 接入点的动作通道包含 `commitOnPick` 控件的 id，但两个 overlay 用例（`:484`、`:503`）只点了 `__submit` / `__cancel`，`commitOnPick` 的动作路径没有覆盖。建议补一条带 `commitOnPick` 控件的 overlay 用例。
- [中] `client/test_tui_input.cpp:296` — `test_paste_timeout_recovery` 用真实 `sleep_for(2100ms)` 等内置 2s 粘贴超时：既固定拖慢测试 2.1s，又把实现里的超时常量写进测试，机器卡顿或被抢占时容易失真。建议注入可替换时钟（或暴露超时参数）后用假时间推进。
- [中] `client/test_tui_input.cpp:459` — `test_tui_state_message_queue_sync` 在测试里自己写了一段 `WireMessageQueueUpdate → TUIPendingInput` 的拷贝循环（`:482-492`），再断言自己刚写进去的值（`:495-501`）；`agent_tui.cpp` 里真正的映射代码一行都没执行，映射写错也会通过。建议直接驱动真实的 `WireMessageQueueUpdate` 处理入口再断言状态。
- [低] `client/test_tui_input.cpp:673` — 文件头注释仍写"不支持当前模型的媒体文件（如仅图像输入时的音频）不可选中"，与用例第 6 步（`:764` 起，`song.mp3` 可选）相反，属过期注释。建议更新注释并说明"客户端不再按模型能力拦截"。
- [低] `client/test_tui_input.cpp:535`、`:540` — 把 spinner 的 80ms 帧间隔与 90ms/20ms 步长写进测试，与实现常量耦合，间隔一改就假失败。建议从组件取帧间隔，或只断言"推进后帧号变大"而不钉死具体帧。
- [低] `client/test_tui_input.cpp:686`、`:793` — 文件选择器用例的临时目录名只带时间戳（`:680-684`，同 tick 内两次调用可能同名）、`XX_TEST_EXPECT_FALSE(ec)` 之后不检查也继续用，清理只在函数末尾。建议加 `remove_all` 的 RAII guard，并在创建失败时提前返回。
- [中] `client/test_tui_interrupt.cpp:335` — `recvForm` 里 `io.run()` 前没有 `io.restart()`：首次 `run()` 返回（无工作）后 io_context 停在 stopped，后续用例的 `run()` 会立刻返回，`async_send` 的完成 handler 不再被执行（注释说的"排空完成 handler"只在第一次成立），handler 捕获的对象会一直积到 io 析构。建议每次 `io.restart(); io.poll();`。
- [中] `client/test_tui_interrupt.cpp:1320`、`:1330` — 标注为"校验提示行存在时"的子用例往数值控件里敲 `f.type("abc")`，而数值控件会过滤字母（同文件 `:830` 的注释即写明"数值框过滤字母"），因此不会产生校验提示，`interruptEstimate == renderedRows` 恒真，注释声明的场景未被覆盖。建议改用 `"1.2.3"`（同 `:833`），并先断言 `tip` 非空再比对估算。
- [低] `client/test_tui_interrupt.cpp:908` — `auto number = ...; (void)number;` 是死代码，同一块里 `f` / `ch` 也未被使用（`:899-912`）。建议删除。
- [低] `client/test_tui_interrupt.cpp:543` — 断言 `interruptEstimate(miNoWrap, 40) == 2` 写死了"头行 + 1 行"的版面结果，头行文案或折行改动会连带失败。建议只比较"估算 == 实测渲染行数"。

## batch_2

覆盖文件: 6 个 / 9478 行
## 发现
- [高] `agent/test/client/test_tui_scroll.cpp:669` — 滚轮忽略窗口用真实时间：setWheelIgnoreAfterResume 设 20ms，恢复后还要先跑完整一帧渲染（:822-823 的 f.render()）才断言滚轮仍被忽略（:714、:753、:833-836）。debug 构建下渲染 11 条长消息很容易超过 20ms，这几条断言会随机失败；配合 `:675-676` 的 sleep_for 轮询（5ms × 200 次，最多阻塞 1 秒，超时只退出循环不断言）更不稳定。建议把时间源抽成可注入时钟（或给组件加"立刻过期"的测试入口），由测试显式推进时间；保留轮询时把超时本身写成断言。
- [中] `agent/test/client/test_tui_scroll.cpp:74` — 夹具 pushRow / prependRow / setStream（:88、:105）用函数级 `static uint64_t seq`，整个进程共用一个只增不减的计数器，用例之间、模块之间都不复位，消息 id 的具体取值依赖执行顺序，失败时难以复现；若将来模块并行执行，这里还会是数据竞争点。建议把序号放进 ScrollFixture（或按用例传入前缀），不要用函数内静态量。
- [中] `agent/test/client/test_tui_scroll.cpp:2894` — "场景 15a (诊断)" 整块只有 `f.render()` 和 `fprintf`，没有任何 XX_TEST_EXPECT_*，既不会失败也不验证什么，却每周都跑一遍并把整屏文本打到 stderr。建议删掉，或把它并入场景 15 的折叠头断言里。
- [中] `agent/test/client/test_tui_settings.cpp:1119` — `test_tui_sync_follows_server_session_id()` 函数体只剩一句注释（"v6 ... 删掉该用例"），仍在 `:2677` 被调用，贡献 0 条断言，名字却留在模块清单里，容易让人误以为该行为仍有覆盖。建议删除该函数与调用，若要保留意图就写成跳过并写明原因。
- [中] `agent/test/client/test_tui_settings.cpp:701` — 用例把临时 db 挂到 TUISettings 单例（`settings.attachDb(db)`）后从不解除，注释（:774-777）也承认 Windows 上删不掉。之后同进程所有 settings 变更（例如后续用例的 setLanguage）都会往这个临时库写盘，且依赖磁盘，属于跨用例的共享状态。建议为单例增加 detachDb，或在用例结束时恢复成无 db 的状态，并断言确实已解除。
- [中] `agent/test/client/test_tui_stream.cpp:250` — `inc.stableBlockCount() >= 0` 对 size_t 恒真，是无效断言；同一区块 `:255-259` 构造了 el 却没有任何断言，只用 `XX_TEST_EXPECT_TRUE(true)` 占位，"稳定块数随文档增长且最后一个块是增长块"这个覆盖点实际没验证。`XX_TEST_EXPECT_TRUE(true)` 在 :178、:325 也是同样的填充。建议改断言具体数值（如 append("one\n\n") 后 stableBlockCount()==1、末尾块进 frontier），去掉填充式断言。
- [中] `agent/test/client/test_tui_stream.cpp:146` — 前缀一致性只采样 1/3/10/25/50/75/100 共 7 个点，而文件头（:8-9）声称覆盖"逐字节 feed 过程中任意时刻"。最长文档上千字节，采样点之间可能有上千字节没比过。建议对小文档逐字节比较、大文档固定步长（如每 8 字节）比较，或先断言采样点覆盖率达到文档长度比例。
- [低] `agent/test/client/test_tui_scroll.cpp:2265` — 残留大量诊断代码：`[DBG8c]`（:2265-2274）、`[DBG10]`（:2515）、`[DBG11]`（:2679-2684）、`[DBG12]`（:2741-2748）、`[DBG15]`（:3000-3007）、`[DBG16]`（:3135-3140）、`[DBG17]`（:3200）、`[DBG17b]`（:3235）直接 fprintf 整屏文本；场景 12 里同一条断言写了两遍（:2739 与 :2750）。建议清理调试输出，保留一条结构化失败信息（含 totalHeight 等关键量）即可。
- [低] `agent/test/client/test_tui_scroll.cpp:923` — testEventSourceBadge / testEventOffloadPreview（:1088）/ testUserMessageCollapse（:1134）/ testUserMessageAttachments（:1215）/ testRoleSharedAttachmentSection（:1296）/ testUserMessageFoldOnReceive（:1410）在 namespace agentxx::test 里是外部链接，其余测试函数都是 `static`；同名函数一旦在别的测试 TU 出现就会链接冲突。建议统一加 static（或放进匿名命名空间）。
- [低] `agent/test/client/test_tui_scroll.cpp:2295` — 场景 9 的注释写"System 消息支持折叠"，:2369 写"场景 9b: System 消息折叠态"，而夹具实际构造的是 `TUIMessage::Role::Tip`（:2301、:2375）。建议把注释改成 Tip 消息，避免后续按注释去 Role::System 里找行为。
- [低] `agent/test/client/test_tui_scroll.cpp:298` — 高视口夹具把内部预算常量写成魔法数字（注释 maxItems=64，:303 `height = 150`，:3206-3208 又按"可见 0..74"取下标）。预算一改，这些用例会悄悄变成验证另一件事。建议从组件暴露的常量或方法读取可见条数/预算，而不是按 64 反推高度与下标。
- [低] `agent/test/client/test_tui_settings.cpp:323` — `languageCode() == "zh-cn" || languageCode() == "en"` 对 Auto 模式恒真，无法发现自动识别结果错误（例如宿主语言是中文却回退成英文）。建议先设定确定的系统语言，再断言具体值。
- [低] `agent/test/client/test_tui_settings.cpp:1410` — showUpdateCheckResult 的有更新分支只断言"toast 未变"（:1418），注释说打开弹窗的行为由 UpdateNoticeOverlay 用例覆盖，但那些用例只测弹窗自身渲染，没有任何用例验证"有新版本时确实请求打开弹窗"。建议注入一个 modal/回调替身并断言它被请求打开。
- [低] `agent/test/client/test_tui_model.cpp:207` — 期望值 `200 - 160 - margin` 是把实现公式在用例里重写一遍，实现改规则时期望值会跟着一起"改对"。建议写成具体数字（如 160 条场景：200 条保留 160+margin，清理 40-margin 条），让规则变化必须由人确认。
- [低] `agent/test/client/test_tui_lazy_view.cpp:414` — 20 行视口只断言"至少渲染 2 条"（`XX_TEST_EXPECT_GE(visible, size_t{2})`），即使视口只剩两行内容也能过，检测不出大面积留白。建议按视口行数与每条高度算出期望条数并断言区间。
- [低] `agent/test/client/test_tui_lazy_view.cpp:552` — 多处把内部实现常量写死：`buildCalls == builds`、`cachedItemCount() == 120`（:619）、`quickCalls >= f.count`（:728）、`buildCalls <= kHeight + 16`。这些阈值和预取带/缓存预算绑死，预算调整后测试会全红，但未必是真回归。建议在用例里集中定义阈值并注明来源，或断言不变量（不增、被删条目已释放）而不是精确数字。
- [低] `agent/test/client/test_tui_scroll.cpp:904` — 语言切换要测试代码手工调 `invalidateCache()`（注释写"与 agent_tui 的 onLanguageChange 一致"），真实路径上若忘了清缓存没有任何用例会失败。建议覆盖 agent_tui 的语言切换入口（或让组件自己监听语言变化），避免把必要步骤留在测试里。
- [低] `agent/test/client/test_tui_stream.cpp:949` — 夹具把 `toolResult` 写成 `"[Error: path does not exist]"`，与项目约定（工具结果成败看 ToolResult::status，text 不写 `[Error: ...]`，由执行层排版）相反，等于把一个不该出现的文本形态当正常输入固化下来。建议改成普通文本，错误只通过 status 表达。
- [低] `agent/test/client/test_tui_stream.cpp:1218` — 先 `streamRow("local_tip_1", ...)` 再把 `stale.id` 改成 `"local_tip_99"`，构造时传的 id 毫无作用，属于改残留。建议直接传最终 id。
- [低] `agent/test/client/test_tui_stream.cpp:275` — 注释写明"参考式 [text][ref] 链接在流式期间可能显示为字面量，属已知限制"，但没有任何用例记录这一现象，后续修复或恶化都无从判断。建议补一条把当前行为固定下来的用例（或改成 TODO 断言）。
- [低] `agent/test/client/test_tui_settings.cpp:833` — 同一类测试替身重复实现 4 份：MockTestTransport（:833）、TestableTuiClientIO（:941）、FoldTUIClientIO（test_tui_scroll.cpp:1395）、TestTUIClientIO（test_tui_stream.cpp:331），都是暴露 onDelta/onSync 的子类。建议抽到 agent/test/fixtures 共用，新增回调时不必四处同步。
- [低] `agent/test/client/test_tui_sidebar.cpp:319` — 注释写"再直接添加 info 动态 tab"，代码加的却是 id 为 "dyn" 的 tab（:320）。建议改注释，避免按注释去找 "info" 动态标签的行为。

## batch_3

覆盖文件: 10 个 / 9584 行
## 发现
- [高] `agent/test/core/test_a2a.cpp:222` — `startServerThread` 用 `while (server.port() == 0 && !server.isStopped()) sleep(5ms)` 无超时忙等；`server.start()` 若绑定失败/提前返回，所有集成测试会永久挂死（且线程里异常会直接 terminate）；建议加截止时间并返回启动失败，或改用 promise/future 把启动结果传回。
- [中] `agent/test/core/test_a2a.cpp:244`（各测试结尾 481-482、546-547 等） — `A2aServer`/`std::thread` 只有正常收尾才 `server.stop() + join()`；任一 `co_await` 抛异常即带着 joinable thread 析构触发 `std::terminate`，且 8 个集成测试重复同一套样板。建议用 RAII 夹具/scope guard 统一停止并 join。
- [中] `agent/test/core/test_a2a.cpp:518`（另 578、618、675、769、811） — 固定 `steady_timer(200ms)` 假定后台任务已进入终态，再断言 cancel 失败/终态/过滤计数；机器繁忙时任务仍 WORKING 即假失败。建议像 run_and_cancel 那样做带截止时间的轮询或等完成通知。
- [中] `agent/test/core/test_a2a.cpp:514` — 无 BaseAgent 用例允许 `WORKING || SUBMITTED`，且失败原因只在 `if state == FAILED` 时检查（530-533），任务永远卡在 WORKING 也能通过；无法发现“任务不落终态”的缺陷。建议有界轮询后断言终态为 FAILED 并校验 message。
- [中] `agent/test/core/test_a2a.cpp:522,582,773,814` — 断言块包在 `if (!taskId.empty())` 里，sendMessage 未解析出 taskId 时整段跳过（仅断言 sendResult 有值）；应像 511 行一样直接断言 `taskId` 非空并去掉条件包裹。
- [中] `agent/test/core/test_a2a.cpp:944` — SSE 完成条件按原始文本 `"\"final\":true"` 匹配，依赖 JSON 字段顺序/序列化格式，无害的序列化改动即破坏用例；建议按 `event/data` 解析 JSON 事件后判 final。
- [中] `agent/test/core/test_a2a.cpp:965-1018` — 取消用例依赖真实时钟（300ms 等待、`stopMs < 2000` 断言）且 `daSimSetDelayMs(5000)` 只在正常尾部复位（1005 行附近是 acp 对应写法）；中途失败会污染后续用例，负载高时 stopMs 断言易抖动。建议 RAII 复位模拟器状态，轮询任务状态并用更稳健边界。
- [中] `agent/test/core/test_acp.cpp:1017-1020` — `run_acp_tests` 注释称“HTTP 相关测试已停用：协程 / io_context 线程与测试框架的全局 ioCtx 存在交互问题”，但紧接着仍 `co_await test_acp_server_integration(); co_await test_acp_server_http_errors();`；注释与代码矛盾，且说明这里可能有已知不稳定因素未处理。建议更新注释或真正跳过并写明原因。
- [中] `agent/test/core/test_acp.cpp:694-698` — `for (...) { XX_TEST_PASSED++; // 只要拿到响应就算通过 }` 是不带任何断言的通过计数；协议版本协商（1/2/缺省）结果完全未校验，注释说“应返回 result（带 sessionId 或 error）”也未落实。建议逐条断言 result/sessionId 或错误码。
- [中] `agent/test/core/test_acp.cpp:49-55` — `startMockTcpListener` 在局部 `io_context` 里 bind 端口 0，返回端口后 acceptor 即析构，端口随即释放/无可监听；注释“只需要存在，让配置里的 URL 能连通”与事实不符，端口还可能被系统复用。建议夹具持有真实 listener 直至测试结束，或明确不需要监听并改名/改注释。
- [中] `agent/test/core/test_acp.cpp:817-846` — SSE 协程 `co_spawn(..., asio::detached)` 不 await 也不取消；若结束标记未出现，协程带着 `SseCapture` 跨用例继续读至 readChunkTimeout，可能影响后续用例。建议保存句柄/用取消信号并在作用域结束时取消并等待结束。
- [中] `agent/test/core/test_acp.cpp:939-1004` — prompt 协程同样 detached，`PromptOutcome` 可能在测试返回后被写；`daSimSetDelayMs(5000)` 仅正常路径 1005 复位；`waitMs < 3000`（988）是真实时钟断言。建议结构化等待/取消，RAII 复位模拟器状态，放宽或改用确定性等待。
- [低] `agent/test/core/test_acp.cpp:398-409` — 会话 cwd 用例把 `getSessionWorkDir` 与 `std::filesystem::current_path().generic_string()` 比较，结论依赖进程 cwd 与路径格式；`/tmp` 在 Windows 映射也依赖实现 helper。建议注入独立临时目录做期望值并只比较注入值。
- [低] `agent/test/core/test_acp.cpp:532-535,556-559` — `test_acp_server_http_errors` 只断言 `resp`/`j` 有值，不校验状态码、id 回显、result 或错误码，任何 JSON 错误响应都通过。建议断言 HTTP 200、id/result 或预期 error。
- [低] `agent/test/core/test_acp.cpp:623,649` — `stdio_more` 只断言响应条数（“两次 initialize 都成功，或至少返回一个应答”自相矛盾；数字 jsonrpc 只数 1 条），错误响应同样能过。建议断言每条应答的 result/error 内容。
- [低] `agent/test/core/test_acp.cpp:446-454` — stdio 错误用例注释称 jsonrpc 3.0 的 ping“返回 method-not-found”，代码只对两条应答检查 `contains("error")`，未验证错误码/方法路由行为。建议断言 `-32700`/`-32600` 等实际错误码并同步注释（注释也暗示服务器先路由方法后校验 jsonrpc 版本）。
- [中] `agent/test/client/test_ui_snapshot.cpp:265-271` — 独立构建（`AGENTXX_UI_SNAPSHOT_DIR` 为空）时 `checkUiSnapshot` 早退返回 `ok=true`，此处缺少 `!uiSnapshotDir().empty()` 守卫（273 行第二个探针有），导致“无基线失败路径”两条断言在 render-only 构建下必失败。建议补上同样的空目录判断。
- [低] `agent/test/client/test_ui_snapshot.cpp:273-278` — 不一致探针依赖仓库里存在 `markdown_basic` 基线；若该基线缺失，`broken.diff` 是“baseline missing”不含 `line `，探针因错误原因失败。建议用独立临时基线或分开断言。
- [中] `agent/test/client/test_tui_tool_header.cpp:599` — `ToolHeaderFixture` 构造里强制 `Terminal::SetColorSupport(TrueColor)`，全文件无恢复；进程级终端能力永久被改写，后续模块的颜色降级断言变成顺序依赖。建议保存旧值并用 RAII 恢复（同 `test_tui_theme` 的 `ScopedTrueColor`）。
- [中] `agent/test/client/test_tui_tool_header.cpp:121`（另 923、1836 及 `planning` 镜像段） — `makeTestToolRegistry` 手写了一份与真实插件渲染器同逻辑的替身（read/glob/grep/edit 摘要与 planning 渲染器明确写着“镜像”），测试只验证这份副本；真实插件渲染逻辑漂移时用例仍通过。建议注册真实插件渲染器或把摘要逻辑抽成共享函数供测试/插件共用。
- [低] `agent/test/client/test_tui_tool_header.cpp:5-7` — 头注释工具名已过期：`read_text_file` / `write_file` / `edit_text_file` / `web_fetch_url` / `web_fetch_url_markdown`，实际用例使用 `agentxx_filesystem_*` / `agentxx_web_fetch*`（正文 926-950 也仍用旧名注释）。建议统一成实际工具名。
- [低] `agent/test/client/test_tui_tool_header.cpp:570,629` — `pushRow` 内函数级 `static uint64_t seq` 为所有夹具共享的全局可变状态（不重置/非线程安全），且每条工具消息固定 `toolCallId = "call_1"`（生产每次调用唯一），可能掩盖按 callId 去重/索引的缺陷。建议计数放夹具成员，并为每次调用生成唯一 callId。
- [低] `agent/test/client/test_tui_tool_header.cpp:1153,1565` — 颜色断言直接匹配 ANSI 子串 `102;204;255` / `255;85;85`，依赖真实色彩序列被强制 TrueColor 后的编码细节，FTXUI 序列化或调色改动即碎；建议用 `Screen::CellAt().foreground_color` 或主题 token 断言。
- [低] `agent/test/client/test_tui_tool_header.cpp:1332-1337,1356-1361` — pending 内容用例依赖固定 8 次 `plainRender + drainIo` 循环“碰巧就绪”，若异步渲染需要更多轮（宽度重查询等）会假失败。建议改成带截止时间的 until 循环并在超时时输出状态。
- [中] `agent/test/client/test_tui_ui_items.cpp:527-529` — Spinner 帧变化的断言靠 `sleep_for(150ms)` 真实时钟；帧间隔变大或系统繁忙/定时器粒度不同即 `firstFrame != secondFrame` 失败，且白等 150ms。建议注入/推进可控时钟或提供帧计数接口做确定性断言。
- [低] `agent/test/client/test_tui_ui_items.cpp:602-603,855` — `text.size() > 0` 与 `layoutLines >= 1` 恒真（`renderToText` 必返回 w*h 字符、布局至少 1 行），“极窄宽度不崩”“趋势图分桶”实际没验证内容；建议断言具体可见文本或裁剪后的行数。
- [中] `agent/test/client/test_tui_widget.cpp:1364` — `testTuiWidget` 把全局 `TUISettings` 语言硬设 ZhCn 且不保存/恢复（同文件内层用例均保存恢复）；后续依赖默认语言的模块变成顺序相关。建议保存原值并在退出时恢复。
- [低] `agent/test/client/test_tui_widget.cpp:737-764` — 文件级 `g_probeDoc` 保存调用方 `doc.c_str()` 裸指针，生成回调之后再读；一旦回调异步/延后或文档析构即悬空，且所有管理器共享。建议经 user_data/实例上下文把文档传给回调。
- [低] `agent/test/client/test_tui_widget.cpp:627,643` — `ctx.frameState->uiContent = makeStatusSnapshot(...)` 直接改共享快照，绕过 `sharedState.mutate` 的状态更新/版本路径，也把夹具状态留给后续小节；真实更新链路坏了本用例仍可能过。建议用 `mutate + refreshRenderContext`。
- [中] `agent/test/client/test_update_check.cpp:44-56` — `runCheckSync` 无超时地 `io.run()`；`checkLatestRelease` 若遗留定时器/重试等异步工作，测试线程永久挂起。建议加超时定时器取消工作并断言正常结束。
- [低] `agent/test/client/test_update_check.cpp:187` — 失败路径依赖固定端口 1 不可达；某些环境防火墙/服务会阻塞或误命中，导致慢或误判。建议临时 bind 端口 0 取端口后关闭，或使用受控的本地测试端点并配短超时。
- [低] `agent/test/client/test_update_check.cpp:159-182` — 临时目录清理 `remove_all(root, ec)` 忽略错误、无异常守卫；且 `SettingsDb fresh(dbPath)` 在第一个 `db` 仍打开时二次打开同一 DB（Windows 可能锁冲突）。建议 RAII 临时目录、先关闭再重开或使用独立 DB 文件。
- [低] `agent/test/client/test_update_check.cpp:149-156` — 直接改全局 `TUISettings::instance()`（若已 `attachDb` 还会写用户数据库），仅正常路径恢复；建议保存/恢复用 RAII 或测试隔离配置。
- [低] `agent/test/client/test_tui_surface.cpp:326-329,1198-1199` — 全局 `Terminal::SetColorSupport` 与 `TUISettings` 语言在函数首尾手动保存/恢复，中间大量 JSON 解析可能抛异常，异常时恢复不执行并污染后续模块。建议用 RAII。
- [低] `agent/test/client/test_tui_surface.cpp:171-193` — `checkCornerCells` 接收 `line` 却 `(void)line` 丢弃，内部 `XX_TEST_EXPECT_EQ` 失败只报 helper 185 行，调用方传入的 `__LINE__` 无助于定位具体用例。建议把位置输出到失败消息或在 helper 内封装带上下文的失败报告。
- [低] `agent/test/client/test_tui_theme.cpp:184-197` — `testDimWithoutColorSupport` 手动保存/恢复 `Terminal::ColorSupport`（其他用例用 `ScopedTrueColor`），异常时无法恢复且写法不一致。建议统一用 RAII 守卫。
- [低] `agent/test/client/test_ui_capabilities.cpp:54` — 用 `8.0 / caps.cell.width + 0.5` 在测试里重写 `colsOf` 的公式做比较，不能锁定预期列数（宽度/取整同时变化仍通过）。建议断言具体 cell 宽度下的固定列数。
- [低] `agent/test/client/test_ui_capabilities.cpp:56-58` — 注释称“声明了支持的组件/控件必须真的能画（多声明会画出诊断行）”，实际只检查名称列表包含，未渲染 `ListViewBase`/`ListView`/`password` 验证无诊断输出。建议补一次渲染适配断言或修正注释。

## batch_4a1

覆盖文件: 1 个 / 1856 行
## 发现
- [高] `agent/test/core/test_agent.cpp:939` — `test_agent_large_history` 名为"大历史"却未构造任何历史：只跑一轮短输入 "Final question"，且仅断言 `!result.hasError`，实际是单轮冒烟用例的重复，长上下文/截断/压缩相关路径零覆盖；建议在会话里预置大量历史消息（或先跑多轮/大正文）后断言请求体规模、上下文处理结果与无错误，否则删除或改名以免误导。
- [中] `agent/test/core/test_agent.cpp:1018` — 持久化门控用例使用固定路径 `/tmp/agentxx-test-data` 与 `/tmp/agentxx-test-sessions`（:1023），Windows 上解析为当前盘符根下目录，且不清理残留；并发运行会共享同一 sqlite 目录而互相干扰，也无法校验注释宣称的 `{dataDir}/sqlite/sessions/` 实际落点；建议用 `std::filesystem::temp_directory_path()/唯一后缀` 并在用例结束时删除，同时断言 SessionStore 的实际目录路径。
- [中] `agent/test/core/test_agent.cpp:792` — LLM 重试用例真实等待退避：401 用例注明"真实等待 2~4 秒"（:792），`:1286` 又等待 3 秒；退避常量/抖动调整后测试耗时与超时风险随之变化，属于依赖真实时间的慢用例；建议把退避时长做成可注入/可缩放配置（测试中设为 0 或几毫秒），并断言重试次数而非靠真实 sleep。
- [中] `agent/test/core/test_agent.cpp:794` — 直接改写进程级共享的 `g_da_sim_*` 全局量（`request_count/fail_count/fail_status/fail_body/response_content`，:794-838、:1289-1319、:1363-1373、:1771-1773），无 RAII 作用域保护；中途异常或断言失败会留下 `fail_count=100`、`fail_status=401` 等状态污染后续模块，且不少用例依赖前一个用例留下的 `tool_calls` 默认值；建议加按用例作用域的保存/恢复夹具（守卫对象），或在 teardown 统一复位全部模拟器全局量。
- [中] `agent/test/core/test_agent.cpp:303` — 权限检查请求使用 `std::chrono::milliseconds{0}`，按 event_bus.h 定义 0 表示无限等待；若权限中间件回归为不回包，该用例会把整个测试进程挂死而不是失败；建议给有限超时（如 5 秒）并在超时时明确断言。
- [中] `agent/test/core/test_agent.cpp:222` — `XX_TEST_EXPECT_EQ(pluginCount, pluginManager->list().size())` 在无插件配置时是 0==0 的自证断言，未验证通知类型/名称/结构，注释宣称的 MCP/Skill/Memory 同级收集也未检查；建议加载或注入至少一个插件，断言通知里包含对应插件名与类型。
- [中] `agent/test/core/test_agent.cpp:552` — 多个用例（:552、:1184、:1304、:1373）让模型返回不存在的工具名 `agentxx_filesystem_list`：CodeAgent 自身只注册 `GitWorktreeTool`，本测试也未加载文件系统插件，因此实际走的是"未知工具"错误路径；`test_agent_tool_calls` 只检查 assistant 带 tool_calls，从未断言工具结果消息及其失败状态，测试名与真实覆盖不符；建议注册一个测试用假工具或挂载插件并断言 ToolResult 状态/内容。
- [中] `agent/test/core/test_agent.cpp:1058` — 注释写"应产出 TurnStart delta"，断言只有 `io->deltaCount > 0`，任意类型 delta 都能通过；建议按 `WireDelta::Type` 与顺序断言确实出现 TurnStart（以及对应消息内容）。
- [中] `agent/test/core/test_agent.cpp:526` — `test_agent_conversation_turn` 只断言 `hasError==false` 与 `interrupted==false`，回复为空、内容错误都能通过；同类 `test_agent_single_input:505`、`test_agent_nonstream:990` 只做 `find("test response")`/`find("Non-stream")` 子串匹配，可能匹配错误文本；建议断言精确期望文本、会话消息条数与角色序列。
- [中] `agent/test/core/test_agent.cpp:152` — `PermissionTestIO` 固定回 `decision=true`、`remember=false`（:152-153），权限询问只覆盖"允许"一条分支；用户拒绝、`remember=true`（记住/加入白名单）、询问取消等路径均未覆盖；建议参数化应答结果并验证拒绝后工具不执行、remember 后不再询问。
- [中] `agent/test/core/test_agent.cpp:1163` — `test_agent_session_activity_streaming` 与 `_toolcall`（:1199）只在轮次结束后断言 `activity == Idle`，从未验证流式/工具执行期间进入 Busy/ToolCall 等中间状态，活动状态永不变化的实现也能通过；建议在模拟延迟（`g_da_sim_delay_ms`）下于轮次中采样状态，或通过事件/回调断言状态迁移。
- [中] `agent/test/core/test_agent.cpp:529` — 本模块没有任何取消/中断/超时用例：`result.interrupted` 只被断言为 false（:529、:933、:1391），`TestAgentIO::handleInterrupt` 也是空桩；取消令牌、轮次取消、工具取消与超时路径在这个核心模块无覆盖；建议用模拟器延迟配合取消令牌，断言 interrupted 与消息/资源收尾。
- [低] `agent/test/core/test_agent.cpp:1230` — 断言宏不中止执行，`sA->bus`/`sB->bus`（:1230-1237）、`session->bus`（:1053、:1263）在 `session==nullptr` 时会空指针崩溃而非干净失败；`msgs.back()`（:1334、:1417）前只检查 `is_array()` 未检查非空，空数组时是未定义行为；建议先判空再访问（或用断言后提前 return）。
- [低] `agent/test/core/test_agent.cpp:370` — 权限卡片描述文本硬编码 `fmt::format("• {}", path)`，提示消息断言 `"t/s"`、`"·"`（:1096-1098）也绑定具体文案，且 `durationMs > 0` 依赖毫秒计时精度；建议断言语义字段（目标路径、模型名、耗时非负/有值）而非整段展示文案。
- [低] `agent/test/core/test_agent.cpp:761` — `registerAgentGraphConditionsGlobal()` 修改进程级全局条件注册表且无清理/隔离，测试顺序或重复注册可能影响其他模块；建议确认幂等性并在用例后恢复，或改为仅用自建 registry 验证（如第 (5) 段）。
- [低] `agent/test/core/test_agent.cpp:634` — 注释"(1) 空状态: 没有上下文 -> false"与代码矛盾：该块写入 `last_assistant_tool_calls: 2` 并断言返回 `"true"`（:647-650）；注释已过期，容易误导读者，建议改写为"影子通道计数 > 0 -> true"。
- [低] `agent/test/core/test_agent.cpp:283` — 注释称"每次构造新 CodeAgent 前重建"，实际 bus/io 在 `agent.init()` 之后、各块内部创建并直接覆盖 `session->bus`（:325、:385、:408、:431），注释与顺序不符且留下空行；建议修正注释并把 bus/io 构造整理成每块统一夹具。
- [低] `agent/test/core/test_agent.cpp:1616` — 系统提示词用例大量按英文标题原文匹配（:1616、:1635 等），并硬编码字典序前缀 `"core-behavior,core-runtime,core-workdir,"`（:1645）；提示词措辞调整或新增内置段即失败，即使行为正确；建议断言内置段 key/存在性等语义，不锁定正文措辞与完整排序字符串。
- [低] `agent/test/core/test_agent.cpp:1336` — 直接断言 assistant 消息内容含 `"[Exception aborted]"` 等上下文标记字面量，测试与标记文案强耦合；同时把该标记写入 LLM 上下文（assistant 消息）是否为预期行为需确认；建议在测试侧引用共享常量，并在文档/用例中说明该消息会随上下文发送给模型。
- [低] `agent/test/core/test_agent.cpp:1383` — 通过直接 `push_back` 到内部 `middlewareHandleContext->handles`（init 之后）注入抛异常中间件，绕过正常插件/注册生命周期与钩子顺序约定，属于白盒耦合，后续中间件重构易碎；建议通过正式测试注册入口或中间件注册接口注入。
- [低] `agent/test/core/test_agent.cpp:505` — `test_agent_single_input` 仅断言结果含子串 `"test response"`，未校验会话消息（用户/assistant 各一条）、模型请求体（systemPrompt 是否送达）等关键行为，属于弱断言；建议补充会话消息与 `g_da_sim_last_request` 断言。
- [低] `agent/test/core/test_agent.cpp:183` — `test_agent_init` 仅断言 `engine`/`agentContext` 非空与插件通知计数，属于只证"能初始化"的冒烟断言，未验证 init 后的关键状态（图可用、内置中间件、prompt 注册等）；建议至少验证默认图可运行和内置段/中间件已注册。

## batch_4b

覆盖文件: 4 个 / 5394 行（test_aho_corasick.cpp 250、test_anthropic_provider.cpp 2757、test_assembly_snapshot.cpp 401、test_async_tools.cpp 1986）

## 发现

- [高] `agent/test/core/test_async_tools.cpp:50` — `pumpIoUntil` 的循环 `while (!done.load()) { ... io->run(); }` 没有任何超时或看门狗，`runOnIo`(61-73) 的全部 40 多次调用都靠它收尾；被测协程一旦回归为不置 `done`，整个 `agentxx_test` 进程会永久挂住（`test.cpp` 的模块执行没有超时保护），CI 只能靠外部超时暴露问题；建议给 `pumpIoUntil` 加 deadline（如 15~30 秒），超时打印当前用例名并让 `runOnIo` 返回 false，让回归变成一条失败断言而不是挂死。
- [中] `agent/test/core/test_anthropic_provider.cpp:404` — `MockAnthropicServer` 没有析构函数，`thread`(408) 声明在 `server` 之后（按成员逆序先析构 `thread`），只在模块末尾 2750-2751 才 `stop()+join()`；任一集成用例里未被 try 包住的 `co_await` 抛出时，模块函数带着异常退出，`mock` 析构时 `thread` 仍 joinable → `std::terminate`，整个测试进程直接终止而不是报一条模块失败；建议给 `MockAnthropicServer` 加析构函数（stop + join）或用 RAII 守卫。
- [中] `agent/test/core/test_anthropic_provider.cpp:409` — `mode`(409)、`sseChunks`(411-412)、`customResponse`(413)、`responseDelay`(419)、`lastRequestBody`(410)、`lastRequestHeaders`(411) 都是普通成员，测试协程线程（共享 ioCtx）与 mock HttpServer 的 io 线程并发读写；handler 还用 `[mock = mock.get()](506)` 裸指针捕获(579 处 `customResponse.reset()`)。这是形式上的数据竞争（TSan 会报），也可能出现"配置读到一半被改"的偶发失败；建议这些字段加 mutex 或改成只在发请求前设置、handler 只读，并把捕获改为持有 owner 的弱引用。
- [中] `agent/test/core/test_anthropic_provider.cpp:610` — 服务就绪探测最多 100×20ms 的 `sleep_for` 轮询，循环走完不记任何失败就返回 mock（并且 `sock.connect` 后立刻 `close`，给 mock 留一个不读数据的空连接）；服务起不来时后面 20 多个集成用例各自失败在连接错误/超时上，根因被掩盖；建议探测失败时置本模块失败计数并返回 nullptr 走 `run_anthropic_provider_tests` 的早退分支，同时把端口就绪改成 `port()` 轮询 + 明确的 ready 标志。
- [中] `agent/test/core/test_anthropic_provider.cpp:86` — `test_anthropic_config_defaults` 名为"默认值"，实际只断言 `create != nullptr` 与 `get_name() == "anthropic"`，与 `test_anthropic_factory_and_name`(67-83) 完全重复，没检查任何默认值（弱/自证断言，且用例名与内容不符）；建议断言真实默认值（`connectTimeoutSeconds`/`readChunkTimeoutSeconds`/`sendThinking == false`/`cacheControl == false`/`baseUrl` 为空）或直接删掉该用例。
- [中] `agent/test/core/test_anthropic_provider.cpp:2014` — `test_anthropic_read_timeout_streaming` 的 `catch (const std::exception&){}`(2049) 吞掉异常且不留标志，用例只断言 `accumulated == "Par"`(2063) 与 `1500 <= elapsed < 8000`(2064-2065)，没有断言"确实抛了读超时错误"以及错误类型/文案；实现若改成"截断后正常返回"，只要耗时仍在窗口内就可能通过；建议记录 `threw` 与 `e.what()` 并断言，同时断言 2 秒超时点附近的耗时上界收紧。
- [中] `agent/test/core/test_anthropic_provider.cpp:1857` — 真实流式增量用例断言 `spread >= 100` ms（服务端每片 80ms，`AnthropicDelayedStreamServer::delay`），并把回调时间分布当契约；`ctx.run()` 在加载高（ASan、并行构建、CI 抢占）时相邻分片被合并读取，`spread` 会掉到 100 以下成为偶发失败；建议改为与分片数挂钩的确定性判定（回调次数 == 正文分片数、第 k 次回调前已收到第 k 片），或把下界降到远超抖动的值并只在显著变慢时才判定。
- [中] `agent/test/core/test_anthropic_provider.cpp:1979` — `test_anthropic_connect_timeout` 连接 `http://192.0.2.1:12345`(1981, TEST-NET-1) 验证 2 秒连接超时：结果依赖宿主路由与防火墙行为（有路由的环境可能立刻 ICMP 拒绝并快速抛出，用例通过但验的是"连接失败"而不是"超时"；无路由环境才真的等超时）；建议改用本机可造的超时点（如 `AnthropicStallServer` 的 `NeverReadBody` 模式，目前无人使用，见 1875），并同时断言错误文本里含超时语义。
- [中] `agent/test/core/test_aho_corasick.cpp:43` — 这一族用例（43-46、57-61、79-82、89-91、98-100、117-119、175-181、193-195、208-215）在 `XX_TEST_EXPECT_EQ(m.size(), N)` 之后直接下标 `m[0]`/`m[1]`/`m[2]`，断言失败不中断执行，实现一旦回归返回空结果就是越界读（debug/ASan 直接崩在测试里）而不是一条清晰的失败断言；`test_ac_case_sensitive:117-119` 甚至完全没有先断言 size；建议统一改成 `if (m.size() >= N)` 守卫后再取下标，或让 `ranges()` 返回整个区间数组后用 `XX_TEST_EXPECT_EQ(actual, expected)` 整体比较。
- [中] `agent/test/core/test_async_tools.cpp:929` — `test_query` 用 900ms 的慢任务当"仍在运行"的样本，从 `waitUntil(fastId == done)`(958-960) 到第二个 `runOnIo` 里断言 `listRunning` 含 `slowId`、`detail` 含 `state=running`(1011) 之间只要耗时超过 900ms（慢机器、ASan、并行构建）就会偶发失败；建议把慢任务抬到数秒级，或先轮询到 `state == running` 再取列表/详情断言。
- [中] `agent/test/core/test_async_tools.cpp:1471` — `test_task_timeouts_and_marker` 为验证列表 `*` 标记提交了一条 `delayMs: 600000`（10 分钟）的延时任务，用例结束既不 `cancel` 也不等完成，夹具析构时它仍挂在任务表和 `steady_timer` 上；同类还有 `test_await`(1120-1128) 取消的 1500ms 任务、`test_manager_cancel`(1290-1300) 的 3000ms 慢任务，都靠析构收场；建议用例末尾显式取消，或在 `AtFixture::~AtFixture`(324) 统一取消本会话遗留任务，避免以后加"析构期仍有任务"断言/泄漏检查时误报。
- [中] `agent/test/core/test_anthropic_provider.cpp:2632` — `test_anthropic_non_streaming_cancel` 把 `mock.responseDelay` 设为 2000ms 后在结尾 2666 复位，中间没有 RAII 守卫：任何提前 `co_return`/未捕获异常都会让 2 秒延迟泄漏到后面所有用例，静默拖慢并掩盖时序断言；建议用作用域守卫恢复该字段。
- [低] `agent/test/core/test_aho_corasick.cpp:146` — `callbackCount` 实际被赋成"最后一次回调里的匹配数"(148)，没统计回调次数；实现若改成两次回调各 1 条，断言仍得 2，区分不出"一次回调 2 条"与"两次回调各 1 条"（弱断言）；建议同时统计调用次数并断言 1 次/2 条，并校验回调收到的区间。
- [低] `agent/test/core/test_aho_corasick.cpp:106` — `test_ac_ignore_case` 只测"小写模式 + 混合大小写文本"，没测大写模式对小写文本、也没覆盖 `contains`/`removeAll` 路径的大小写行为；`test_ac_case_sensitive`(115-119) 只取了 `m[0]`，没断言大写的 `ABC` 未被命中；此外空模式串、重复模式、UTF-8 不完整字节等边界均无用例；建议补一条大写模式与空模式串（或明确禁止空模式）的用例。
- [低] `agent/test/core/test_anthropic_provider.cpp:2140` — `test_anthropic_send_timeout_calculation` 在 provider 模块里单测 `utilxx::HttpClient::calcTimeoutBySize`，且同一组 30 / 65536*30 / *31 常量已在 `test_http.cpp:79`、`test_network_timeout.cpp:441`、`test_openai_provider.cpp:3165` 各测一遍（重复夹具）；建议只保留一处（`test_http`），此处删除。
- [低] `agent/test/core/test_anthropic_provider.cpp:1875` — `AnthropicStallServer::Mode::NeverReadBody`(1882,1934-1937) 定义了 120 秒的"只收不发"分支，但全文件没有任何用例用它，属于死代码且"发送侧超时"实际没测到；建议补一条写超时用例或删除该模式。
- [低] `agent/test/core/test_anthropic_provider.cpp:474` — `startAnthropicMockServer` 预置的默认 `sseChunks`(474-500) 与 `test_streaming_completion` 里重新赋值的那份(1206-1238)内容几乎相同（仅 message id 不同），默认值从未被任何用例直接用到；另有 882/1052/1263/1333/1401/1465/1515/1566/1613/2587 共十处各自抄一段 SSE 原始字符串；建议抽出 `makeTextStreamChunks` 一类的夹具构造函数。
- [低] `agent/test/core/test_anthropic_provider.cpp:950` — `test_rate_limit_error` / `test_server_error`(980) 在 `caught` 分支手动 `XX_TEST_PASSED++`(954,984) 再叠加 `XX_TEST_EXPECT_*`，计数语义混乱（一处成功记 2 次 pass）；`catch (...) {}`(950,980) 把非预期异常类型静默吞掉，只报"expected RateLimitError"，看不到真实异常；建议改成 `XX_TEST_EXPECT_TRUE(caught)` 并在 `catch (...)` 里记录失败文本。
- [低] `agent/test/core/test_anthropic_provider.cpp:1604` — 断言 `errMsg.find("truncated")` 直接依赖错误文案里的英文单词（979 的 `find("500")` 同样依赖文案细节），文案重写或本地化即碎；建议断言错误类型，或把关键词收敛成一处常量并允许多候选。
- [低] `agent/test/core/test_anthropic_provider.cpp:2716` — `std::cout << "Mock Anthropic server on port "...` 与文件头 `#include <iostream>`(22) 违反 `AGENTS.md` §1.3（日志用 `XX_LOG`，不用 `std::cout`/`std::cerr`）；测试模块里其他输出都走 `TEST_INFO`/`TEST_FAIL`，建议统一成框架日志宏。
- [低] `agent/test/core/test_assembly_snapshot.cpp:325` — 功能埋点数量 7 写死在三处（325 `count == 7`、327 `points.size() == 7`、344 渲染串 `hookPoints[7] devMode=no:`），加一个埋点要同时改三行且把渲染格式当契约；建议从实现侧常量取值（或直接断言 `points` 里期望的名字集合），渲染断言只看前缀 `hookPoints[`。
- [低] `agent/test/core/test_assembly_snapshot.cpp:251` — `middlewares.size() >= 2`(251) 与 `graph.nodes >= 4`(320) 这类下界断言对回归不敏感（删掉一层中间件或一个图节点仍通过）；中间件已经在逐个查名字，建议节点也改成断言名字集合/数量相等。
- [低] `agent/test/core/test_assembly_snapshot.cpp:58` — `makeRichConfig` 用 `/tmp/agentxx-data`、`/tmp/agentxx-work` 等(58-60、81-82、93-95、107) 当固定路径样本；在 Windows 上不是合法绝对路径（当前只做字符串比较所以无害，但容易被后来人当真实路径复用去写盘）；建议用跨平台占位路径或 `std::filesystem::temp_directory_path()` 拼出来且明确不落盘。
- [低] `agent/test/core/test_assembly_snapshot.cpp:142` — 只断言 `api_key_set == true` 且密钥不出现在渲染文本里，没有反向用例（`apiKey` 为空时 `api_key_set == false`），`extra_config` 也只查了键名个数(151)，没断言值 `0.2` 不泄露（与 143-144 的"值不外泄"意图不对称）；建议补空 key 用例和值不出现断言。
- [低] `agent/test/core/test_async_tools.cpp:334` — 夹具把 `g_da_sim_*`(335-340) 当全局状态重置，且顺序是先用 `startDaSimServer()`（它自己会写一遍 `g_da_sim_response_content`，见 `fixtures/llm_simulator.cpp:142`）再覆盖；这些全局量被多个模块共用，一旦模块并行或同进程残留就会互相串值；建议先设全局再起服务，或改用 `daSimSetResponseContent` 等封装接口写入。
- [低] `agent/test/core/test_async_tools.cpp:1553` — 两个不同用例都编号 `/// 15.`（1553 与 1659），且编号从 8 直接跳到 15（9~14 缺失），编号已失效；建议改用用例名注释或重排编号。
- [低] `agent/test/core/test_async_tools.cpp:1957` — `run_async_tools_tests` 返回全局 `g_at_passed/g_at_failed` 但在入口没有清零（`testAhoCorasick:226-227`、`run_anthropic_provider_tests:2671-2672` 都清零，`run_assembly_snapshot_tests` 用前后差值），重复执行本模块会累加计数；建议入口清零或统一改成前后差值。
- [低] `agent/test/core/test_async_tools.cpp:414` — 每个用例开头只写 `XX_TEST_EXPECT_TRUE(buildFixture(fx));` 不等成功就继续用 `fx->ctx()`（415 起），夹具失败时后续解引用空 `agent`/`toolRegistry` 会崩而不是给出"夹具失败"的清晰结果；建议改成 `if (!buildFixture(fx)) { co_return; }`。
- [低] `agent/test/core/test_async_tools.cpp:659` — `test_start_errors` 的文案断言过松：`contains(texts[0], "tool")`、`contains(texts[2], "itself")`、`contains(texts[4], "subagent")` 几乎任何报错都能通过；建议断言具体短语（如 `agentxx_async_run`、参数名 `args`、`subagent` 缺参的字段名）或断言异常类型。
- [低] `agent/test/core/test_async_tools.cpp:889` — 墙钟与格式化文本断言：`earlyElapsedMs < 2000`(889) 在慢机器上偶发，`contains(timeoutText, "waited=0s")`(1129) 把耗时渲染结果当契约（改成更细粒度或改文案即碎）；建议只断言 `waited=` 前缀存在、耗时断言放宽并注明只是防止挂到超时的量级检查。

## batch_5

覆盖文件: 9 个 / 9009 行
## 发现
- [高] `agent/test/core/test_chatbot_core.cpp:237` — 自证断言：`XX_TEST_EXPECT_TRUE((static_cast<unsigned char>(c) & 0xC0) != 0x80 || true)` 里的 `|| true` 让整条断言恒为真，循环跑 100 个字符看不出任何问题（注释写"结构上无非法半字节: 见下断言"，但下面没有对应断言）；建议删掉这段循环，或改成真的检查（例如对每段调用合法的 UTF-8 校验 / `utf8CodePointCount(part) == 期望值`）。
- [中] `agent/test/core/test_async_work.cpp:298` — 弱断言：`if (auto ctx = fx->ctx(); ctx && ctx->metrics)` 把 4 条指标断言（submitted/finished/failed/queuedPeak）全包住，`metrics` 为空时整段静默跳过，等于这条用例对埋点"永远通过"；建议先 `XX_TEST_EXPECT_TRUE(ctx && ctx->metrics != nullptr)` 再无条件下断言。
- [中] `agent/test/core/test_async_work.cpp:503` — 弱断言：`if (!agentId.empty())` 包住"节点 sessionId / parentAgentId"两条关键断言，取不到 agentId 时静默跳过；建议改成 `XX_TEST_EXPECT_FALSE(agentId.empty());` 后无条件断言。
- [中] `agent/test/core/test_async_work.cpp:248`（同类调用点 313/367/404/446/482/524/572/619/692/731/909/977/1014/1116/1174）— `XX_TEST_EXPECT_TRUE(buildFixture(fx, …))` 失败后不返回，紧接着解引用空的 `fx->host` / `fx->ctx()`，夹具建不起来时是崩溃（整个测试进程挂掉）而不是一条失败；建议失败即 `co_return`，或在 buildFixture 内保证失败时不留空指针并加守卫。
- [中] `agent/test/core/test_async_work.cpp:429` — 脆弱用例：`cancelByCreator` 断言 `canceled == 200`，前提是取消发起时第 1 条任务还没在 `g_da_sim_delay_ms = 300` 的窗口内跑完；机器忙时第 1 条先完成会得到 199 导致偶发失败；建议把窗口拉大到秒级，或改成断言"校验排队数清零 + 已终态条目数"。
- [中] `agent/test/core/test_async_work.cpp:295` — 弱断言：FIFO 用 `if (start >= prevStart) ++ordered;` 判定，时间戳相等（同一毫秒）也算通过，且没有校验 `listJson` 返回顺序与提交顺序一致；建议改成严格递增 + 比对 asyncId 顺序，或直接断言 4 条 `startedAtMs` 单调不减并至少两两不等。
- [中] `agent/test/core/test_async_work.cpp:1082` — 断言与注释不符：注释写"提交×2 + 起跑×1 + 取消×1 + 终态×1 = 5 次 (至少 4 次)"，断言却是 `>= 4`，少一次通知也能过；建议按注释精确断言 5，或把预期值定义成常量与注释一致。
- [中] `agent/test/core/test_cancel.cpp:341`（另有 349/351/467/472/477/480）— 遗留调试输出：`std::fprintf(stderr, "[cancel-test-dbg] …")` / `"[cancel-slow-dbg]"`，违反项目"继续使用 XX_LOG，不要用 std::cout / std::cerr"的约定，且每次跑测试都在 stderr 上留下与断言无关的噪声；建议删除或改用 XX_LOG 的 debug 级。
- [中] `agent/test/core/test_cancel.cpp:734` — 结构问题：`run_cancel_tests` 用一个大 `try/catch` 包住全部 8 个用例，任一用例抛异常后剩余用例全部不再执行，只记 1 个失败，覆盖静默丢失（例如 `test_agent_cancel_toolcall` 抛异常后 `test_cancel_queue_paused_backlog_resume` 从未运行）；建议逐用例 try/catch 记录失败后继续。
- [中] `agent/test/core/test_boundaries.cpp:1522` — 下限校验失效：`minScanned = percent * eligible / 100`，当 `eligible == 0`（扫描目录改名 / 收集逻辑失效 / repoRoot 算错）时 `minScanned` 也是 0，`scanned < minScanned` 恒假 → 用词规则静默全通过，与紧邻注释"防止目录改名/收集逻辑失效造成假通过"相反；建议 `eligible == 0` 时直接记一条违规。
- [中] `agent/test/core/test_chatbot_core.cpp:81` 与 `agent/test/core/test_chatbot_task.cpp:66` — `runAwaitable` 里 `return std::move(*out);` 未检查 `out.has_value()`；只要被测协程有一次真挂起（假实现改成真异步、或协程内异常导致 co_spawn 抛出），取值就是未定义行为、直接崩在测试辅助里；建议 `if (!out.has_value()) { XX_TEST_EXPECT_TRUE(false); return T{}; }`。
- [中] `agent/test/core/test_chatbot_media_io.cpp:541` — 守卫恒假：`if (mock.baseUrl().empty())` 永远不成立（`baseUrl()` 恒为 `"http://127.0.0.1:" + port_`），形同虚设；`mock.start()` 失败时 `port_` 仍是 0，测试带着 `http://127.0.0.1:0` 继续跑，报出来的是难懂的连接错误，且这条提前 return 也永远不会触发（顺带泄漏临时目录）；建议改成 `if (mock.port() == 0)` 并可返回前 `fs::remove_all(dir)`。
- [中] `agent/test/core/test_chatbot_core.cpp:1107`（同类 1115/1128/1141/1154/1170/1183/1199/1215/1232/1248）— `testConfigValidationFailures` 里 10 余处 `parseConfig(...)` 返回值未检查：如果解析本身就失败，`validateConfig` 必然返回 false，`contains(err.where, …)` 这类断言会被"假失败"蒙对；建议每个用例先 `XX_TEST_EXPECT_TRUE(parseConfig(...))` 再断言校验错误。
- [低] `agent/test/core/test_boundaries.cpp:1713` — 过期注释：`// 文档里两侧数量各有一处明确数值: "20 张 agent" 与 "9 张 client"`，实际常量是 19 / 17（下面 needle 也是用常量拼的），读的人会以为文档核对的是 20/9；建议改成按 `agentCount` / `clientCount` 的口径描述。
- [低] `agent/test/core/test_boundaries.cpp:1854` — 规则实现风险：`checkPluginTableCallShape` 用 `text.find(name)` 扫整份文件，注释或字符串里提到旧函数名（例如"以前用 `tableOpBlocking(`"）也会被判违规，与同文件 `checkPlatformMacros`（只查 `#if` 行）的做法不一致；同表 `invoke_capability_blocking` 缺尾随 `(` 与其余条目写法不统一；建议跳过注释行并统一条目写法。
- [低] `agent/test/core/test_boundaries.cpp:1682` — 口径说明容易误读：注释写"10 张通用表 + 7 张 client 业务表"，而规则 8 的统计口径是 9 张通用 + `agentxx.net` + 6 张 `agentxx.client.*` + 单独的 `agentxx.ui`；建议与 `checkInterfaceTableNames` 的 groups / 注释保持一致。
- [低] `agent/test/core/test_async_work.cpp:1001` — 悬空注释：`// 启动用的会话 id 就是 asyncId (不另造)` 后面没有任何断言，"会话 id = asyncId" 这条在 `test_creator_gone_still_runs` 里其实没验证；建议补一条断言或删掉注释。
- [低] `agent/test/core/test_async_work.cpp:1059` — 死代码：算了 `makeWireContextStats(ctx, fx->sessionId, *session->contextStats)` 又 `(void)stats;` 丢掉，只留一行注释；建议删除。
- [低] `agent/test/core/test_async_work.cpp:784`（配合 791）— `auto run = [&](std::function<void()> fn) {…}; (void)run;` 定义了从不使用的 lambda，掩盖了"原本想统一跑协程"的意图；建议删除。
- [低] `agent/test/core/test_async_work.cpp:309/689/728/778/904/1113/1171` — 用例编号重复："2b" 与 2/3 混排、两个"9."（`kind=tool` 取消 / 固定应答器）、两个"10."（中断策略 / 会话写盘）再加 10b、10c；失败日志按编号查找会对错用例，建议按 run 列表顺序重排。
- [低] `agent/test/core/test_cancel.cpp:455` — 过期注释："先执行 slow (2s 执行中)"，而 `CancelSlowTool` 的定时器是 `std::chrono::seconds(5)`（约 345 行）；建议同步。
- [低] `agent/test/core/test_cancel.cpp:252` — 共享全局状态未恢复：`g_da_sim_response_content = "Should never arrive"` / `g_da_sim_delay_ms = 5000` 等 sim 全局只在用例末尾清了一部分（response_content 没还原），用例中途失败就会把脏值留给后续用例；建议用 RAII 快照恢复。
- [低] `agent/test/core/test_cancel.cpp:664` 与 `agent/test/core/test_chatbot_media_io.cpp:716` — 固定地址依赖：两处把 `http://127.0.0.1:1` 当作"连不上"的端点，依赖该端口被立即拒绝；在装了代理或有过滤的环境下可能变成等超时，把 5s 预算吃光；建议改用本地临时监听后关闭的端口，或让模拟服务返回错误。
- [低] `agent/test/core/test_chatbot_media_io.cpp:509` — 函数级 `static char handleToken = 0;`：所有 `TestNet` 实例返回同一个"句柄"，因此无法验证取消路径，也违反项目"实例状态只放实例堆块、禁止可变函数级 static"的写法约定；建议把它放进 `TestNet` 成员。
- [低] `agent/test/core/test_chatbot_media_io.cpp:168` — 端口就绪靠 300 次 × 10ms 的 `sleep_for` 轮询，启动失败要白等 3 秒且失败原因不明确；建议改为条件变量 / promise 通知。
- [低] `agent/test/core/test_chatbot_qq.cpp:318` — 同一个 `InboundEvent out` 连续喂两条事件（群 AT → 私聊），只断言了 `senderId` / `senderMentionId`，没有断言上一条的 `chatId` / `replyRef` / `attachments` / `mentionOthers` 是否被清空（第 325 行等处也复用 `out`）；若实现漏清字段这里看不出来，建议换新变量或补残留断言。
- [低] `agent/test/core/test_checkpoint_store.cpp:130`（连同 131）— `store.load_latest("tA")->id` 直接解引用 `optional`，取不到就崩而不是给出断言失败；建议先 `XX_TEST_EXPECT_TRUE(latest.has_value())` 再取值。
- [低] `agent/test/core/test_checkpoint_store.cpp` — 覆盖缺口：`delete_thread` 对未知 thread、`list(thread, limit > 1)`、`put_writes` / `get_writes` 指向不存在的 thread 或 checkpoint、以及并发读写（内存存储若被多线程访问）都没有用例；建议补上。
- [低] `agent/test/core/test_chatbot_task.cpp:288`（另 342 行）— `manager.recordOf("async-7")->queueAhead` / `manager.recordOf("async-10")->state` 未判空，而同文件其它地方（如 190 行附近）都做了 `record != nullptr` 判断；记录丢失时会崩而不是失败，建议统一判空。
- [低] `agent/test/core/test_chatbot_core.cpp:920` — 格式瑕疵：`void testDedupe() {    DedupeRing ring(3);` 把函数体和第一条语句挤在一行；建议拆行。
- [低] `agent/test/core/test_chatbot_core.cpp:1312`（及 1344 的 remove 配对）— 直接改进程级 `ApplicationEnv`，中途断言失败会把 `AGENTXX_CHATBOT_TEST_NAME` / `AGENTXX_CHATBOT_TEST_SECRET` 留在环境里污染后续用例；建议用 RAII 守卫保证 remove。
- [低] `agent/test/core/test_chatbot_media.cpp` — 覆盖缺口：只覆盖了"分片清单比文件大"（3×10MB 配 25MB / 128B），没有"文件比清单容量大"（例如 35MB 配 3×10MB）时是截断还是报错，也没有 `parts` 数量多于需要时的裁剪断言；建议在 `qqPlanUploadParts` 这层补两条。
- [低] `agent/test/core/test_boundaries.cpp`（testBoundaries 入口）与 `agent/test/core/test_async_work.cpp:1218` 附近 — 模块计数器 `g_bd_*` / `g_aw_*` 未在入口归零（`test_chatbot_core` / `test_chatbot_task` / `test_checkpoint_store` 都归零了），同一进程重复调用会把计数累加；建议入口统一 `= 0`。

## batch_6

覆盖文件: 13 个 / 9714 行
## 发现
- [中] `agent/test/core/test_command_tools.cpp:567` — `test_linux_timeout_kills_descendants` 整个函数体被注释掉，仍被 `run_command_tools_tests` 注册执行，恒过且零断言（Linux/macOS 原生路径的子孙进程清理回归实际没有覆盖，其他 WSL 跳过注释还引用它）；建议恢复该用例实现，不支持时用 TEST_SKIP/TEST_INFO 明确跳过，不要保留恒过空壳。
- [中] `agent/test/core/test_command_tools.cpp:249` — 空命令异常信息不匹配时只 `TEST_FAIL <<` 而没有 `g_cmd_failed++`，随后仍因 `threw` 为真记一次 pass（Windows 版 :357 同样），错误信息回归会被记为通过；建议不匹配时计入失败并避免同时计 pass。
- [中] `agent/test/core/test_command_tools.cpp:1537` — 另外 :1611、:1548、:1637、:1394 的 `while (reg.activeCount()==0)` / `while (!done)` 轮询无超时，子进程启动或注册失败时测试永久挂死而不是失败；建议改为带截止时间的轮询，超时记录失败并退出。
- [低] `agent/test/core/test_command_tools.cpp:286` — `ls /tmp`（以及 :320 的 `whoami`）只断言输出非空，命令报错文本也能通过；建议断言 `[ExitCode]\n0` 及预期条目。
- [低] `agent/test/core/test_command_tools.cpp:1029` — `expectedPreset` 固定要求 `utf-8 1 ...`，但上方 `utf8ModeSupported` 为 false（Python < 3.7）时 `utf8_mode` 输出不是 1，同一用例前后条件矛盾；建议按 `utf8ModeSupported` 生成期望值。
- [低] `agent/test/core/test_command_tools.cpp:1060` — 在 `$env:TEMP` 写固定文件 `agentxx_cp_probe.txt` 后不删除，残留用户临时目录；建议用唯一文件名并在用例结束清理。
- [低] `agent/test/core/test_command_tools.cpp:631` — 另 :682、:750 使用共享临时目录固定名 `agentxx_test_cmd_pwd` / `agentxx_test_cmd_wd` / `agentxx_test_exec_cwd` 且开头 `remove_all`，多进程并行运行会互删目录；建议加进程号/时间戳后缀并保证失败分支也清理。
- [低] `agent/test/core/test_command_tools.cpp:1406` — 两条并发 `sleep 1` 命令总耗时断言 `< 1800` ms，只有 800ms 余量，负载高或进程启动慢时会误判；建议放宽阈值或先测单条基线再比较。
- [低] `agent/test/core/test_concurrency.cpp:143` — 注册 101 个模型后只断言 `reg.size() >= 1`（下限过松），且 `cfg` 取到后仅 `(void)cfg` 是死代码；建议断言 `size() == 101` 并校验读出的配置内容。
- [中] `agent/test/core/test_config_keys.cpp:1479` — 另 :1491 读不到源码文件时只输出 TEST_FAIL，不增加 `g_ck_failed`；而 config_map 扫描数本身已超过 30 下限，缺文件甚至三个 loader 文件全缺时模块仍可能判定通过；建议计入失败并显式标记扫描不完整。
- [低] `agent/test/core/test_config_map.cpp:127` — 两种格式只比较 a/b 字段相等，且 apiKey/modelName 先被清空，两边解析器同时丢字段也会通过；:141 的 sslVerify 只查 `has_value()` 不查值；建议直接断言具体值（`k-1` / `claude` / `false`）。
- [低] `agent/test/core/test_config_map.cpp:370` — 前面 size 断言失败不中止，随后 `headers.at("A")` / `at("B")` 会抛 `std::out_of_range` 而不是给出断言失败；建议先确认存在或改用 find/安全取值。
- [中] `agent/test/core/test_config_validation.cpp:47` — `makeTempDir` 返回 `.string()`（Windows 本地代码页），而 :268 / :332 又把 `blockedRoot` / `root` 交给按 UTF-8 解释的 `utf8ToPath`；临时路径含中文（中文用户名）时创建阻塞文件与清理会指向错误路径，导致误报失败或残留目录；建议全程使用 `pathToUtf8Generic` 或直接传 `fs::path`。
- [中] `agent/test/core/test_control_commands.cpp:79` — `makeTempDir` 返回 `.string()`，随后作为 `cfg->dataDir` / `planeCfg.dataDir` 及配置路径使用（协议约定为 UTF-8 字符串），非 ASCII 临时路径下路径会错；建议改用 `utilxx_base::pathToUtf8Generic(dir)`。
- [中] `agent/test/core/test_control_commands.cpp:391` — 队列/取消用例依赖假 provider 固定 3000ms 延迟，期间要在 agent io 线程上串行跑多条控制命令；机器较慢时第一轮在第二条发送前已结束，`ack` 变成 `started` 而非 `queued` 造成偶发失败；建议改为可控阻塞（provider 等待门闩/信号）替代固定延迟。
- [低] `agent/test/core/test_control_commands.cpp:471` — `afterClear.data["items"].size()` 使用非 const `operator[]`，字段缺失时会插入 null，`size()==0` 同样通过；建议先断言 `contains("items") && is_array()` 再检查数量。
- [低] `agent/test/core/test_control_commands.cpp:1522` — 另 :1537-1540、:1557-1558、:1582-1585 在非致命 size 断言之后直接下标访问 `list[0..2]` / `targets[0..1]`，数量回归会越界崩溃或读垃圾；建议用 `if (size() >= n)` 保护后再访问。
- [低] `agent/test/core/test_control_commands.cpp:114` — `dropFixture` 重试 20×50ms 删除失败后静默忽略 `ec`，数据目录泄漏且测试仍通过；建议记录失败并做兜底清理。
- [低] `agent/test/core/test_control_commands.cpp:1884` — `run_control_command_tests` 入口未重置 `g_cc_passed` / `g_cc_failed`，也未取差值，模块被重复调用时计数会累加；建议入口归零或返回差值。
- [低] `agent/test/core/test_control_commands.cpp:890` — `new NestedReplyKeep` 在 detached 协程里 `delete`，协程被取消或未完成时既泄漏又可能向已销毁对象回调；建议用 `shared_ptr` 管理或确保结束前等待协程完成。
- [低] `agent/test/core/test_control_identity.cpp:200` — `registry->start(identity)` 写入默认运行时目录（环境变量或共享系统临时目录）而非本用例的 `TempRegistryDir`，测试期间向真实注册目录暴露假身份，失败中断会残留文件；建议测试内把 `AGENTXX_RUNTIME_DIR` 指向隔离目录并在用例结束恢复。
- [低] `agent/test/core/test_control_info.cpp:6` — 文件头声称覆盖“`commands` 主题的行数与命令表一致”，但正文 :238-242 只检查两个命令名出现，未校验条数/行数，注释与覆盖不符；建议补数量断言或修正注释。
- [中] `agent/test/core/test_control_uri.cpp:81` — 全文多处（如 :113、:139、:159、:178、:185）在 `XX_TEST_EXPECT_HAS_VALUE(link)` 不中止执行的情况下直接 `link->...`，解析回归返回 nullopt 时会对空 optional 解引用，测试崩溃而非失败；建议统一加 `if (!link) return/continue` 保护或封装取值助手。
- [低] `agent/test/core/test_control_uri.cpp:163` — `attachments` 迭代器只断言 `!= end` 后仍直接 `attachments->is_array()` / `size()`，缺失时解引用 end 迭代器是未定义行为；建议放进 `if (attachments != end)` 分支内。
- [低] `agent/test/core/test_datetime_tool.cpp:88` — 时间格式用例只做正则计数 `>=2` 和 `timestamp > 0`，无法发现值错误（如日期 `9999-99-99`、常量时间戳 1）；建议校验日期/时间字段范围、与当前时间（允许秒级误差）一致，并检查时间戳与当前时间差在阈值内。
- [低] `agent/test/core/test_datetime_tool.cpp:156` — `run_datetime_tool_tests` 入口未把 `g_dt_passed` / `g_dt_failed` 归零（其他模块会重置或取差值），重复调用会累积计数；建议入口归零或返回差值。
- [中] `agent/test/core/test_diff_util.cpp:100` — 另 :101、:108、:109、:116 在非致命 count 断言之后直接 `d2[0]` / `d2[1]` / `d3[0]` / `d3[1]` / `d1[0]` 下标访问，返回行数不足时会越界崩溃；建议先用 `if (size() == n)` 保护或使用 at/先断言 size。
- [低] `agent/test/core/test_diff_util.cpp:61` — `test_computeLineDiff_lineNumbers` 只在遍历到 Delete/Add 行时断言，若 diff 全为 Context 或为空则零断言直接通过；建议先断言 Delete/Add 数量各为 1 再检查行号。
- [中] `agent/test/core/test_event_bridge.cpp:1364` — `XX_TEST_EXPECT_TRUE(bridge->takeTurnTps() >= 0.0)` 对任何非 NaN 结果恒真，注释声称验证生成阶段标记不计入 tps，实际即使计入也会通过；建议断言精确值（未开始轮次应为 0.0）或按真实 token 数校验。
- [低] `agent/test/core/test_event_bridge.cpp:1003` — 直接解引用 `optional` 成员 `io->deltas[4].message->tool->toolName`，未像同文件 :359 那样先判断 `message->tool`，回归时会 UB/崩溃；建议加 `if (message->tool)` 保护。
- [低] `agent/test/core/test_event_bridge.cpp:1590` — 前面 :1589 的 `size() == 2` 断言失败不中止，下一行直接 `f.session->viewWindow()[0]`，行数不符会越界；建议放进 size 判断分支或改用 at。
- [低] `agent/test/core/test_event_bridge.cpp:144` — 另 :159、:240 用固定 10ms 定时器等待 fire-and-forget 异步发布完成，负载高时协程可能未在 10ms 内运行导致偶发失败；建议改为轮询等待条件并设置超时。
- [低] `agent/test/core/test_event_bridge.cpp:931` — 另 :998、:1034、:1119 睡眠固定 50/60ms 后断言 `durationMs >= 40/50`（仅 10ms 余量），实际墙钟抖动会误判；建议加大睡眠/余量，或注入可控时钟只验证有耗时记录。
## 已读未发现问题
- core/test_control_mcp.cpp

## batch_small

覆盖文件: 1 个 / 230 行

## 发现
- [中] `agent/test/core/test_diff_util.cpp:176` — `test_computeLineDiff_large_input_degrades` 构造的 old/new 是 5000 行互不相同、无任何公共行的文本，正常 LCS（diff_util.h:86-101）与降级分支（diff_util.h:54-65）都会输出 N 删除 + N 新增 + 0 上下文，所以规模保护被删掉或被绕过时该用例依然通过，无法证明走了降级分支。建议让 old/new 共享一段前缀（如前 100 行相同），断言 Context == 0（正常 LCS 会给出 > 0 上下文），并断言所有 Delete 行都在 Add 行之前。
- [中] `agent/test/core/test_diff_util.cpp:59` — `test_computeLineDiff_lineNumbers` 只在 `if (Delete)` / `else if (Add)` 分支内断言，未先断言 Delete、Add 各出现 1 次；实现若退化为全 Context，循环一次不执行，用例空过。另外全文件没有任何地方断言 Context 行的 `oldLineNo` / `newLineNo`（该字段只在 64/65/68/69/98/108/109 的 Delete/Add 行被检查）。建议补 `countType(Delete)==1`、`countType(Add)==1`，并断言上下文行号（oldLineNo 1 与 3、newLineNo 1 与 3）。
- [低] `agent/test/core/test_diff_util.cpp:74` — `test_makeUnifiedDiff` 与 `:170` 的 `test_makeUnifiedDiff_full` 用完全相同的参数 `makeUnifiedDiff("a\nb", "a\nx\nb", "f.txt")`，属重复夹具；前者的 4 条 `find` 子串断言是后者整串相等断言的弱子集，且 `find("--- a/f.txt")` 不校验行首、`find("\n+x")` 会匹配 `\n+xyz`。建议删掉 74 的弱用例，把 `_full` 省下的位置用于覆盖它没测的输入：纯删除、空 old、空 new、多处变更。
- [低] `agent/test/core/test_diff_util.cpp:129` — `test_computeLineDiff_crlf` 的循环用 `l.text == "a\r" || l.text == "b\r"` 的 OR 断言，两条上下文都等于 `"a\r"`（或都等于 `"b\r"`）也能通过；并且只断言 Context 行，没断言修改行的文本和"删除在前、新增在后"的顺序。建议按顺序断言 `diff[0].text == "a\r"`、`diff[1].text == "b\r"`，并断言 Delete 行为 `"c"`、Add 行为 `"X"`。另可补一条 CRLF 与 LF 文本互比的用例，记录现实现（diff_util.h:27-39 只按 `\n` 切分）会把整篇判为不同。
- [低] `agent/test/core/test_diff_util.cpp:161` — `test_computeLineDiff_line_order` 注释说"先匹配到哪个公共行取决于回溯顺序，因此只断言数量"，但 diff_util.h:92 的回溯选择是确定的（`dp[i][j-1] >= dp[i-1][j]` 平局时先取 Add），输出可预测；只断言数量发现不了行号错乱（Context 与 Add/Delete 的 oldLineNo/newLineNo 冲突）。建议断言完整序列：Delete "a"(old 1)、Context "b"(old 2, new 1)、Add "a"(new 2)。
- [低] `agent/test/core/test_diff_util.cpp:192` — `test_computeLineDiff_moderate_input_normal` 的 old/new 完全相同，与 `:31` 的 identical 用例重复，只证明"相同文本全为 Context"，不能证明走了 LCS 正常路径（与注释"能识别公共行"不符）。建议改为含变更的输入，如 100 行中改 1 行，断言 Context 99 / Delete 1 / Add 1。
- [低] `agent/test/core/test_diff_util.cpp:86` — 覆盖缺口：公开辅助函数 `splitDiffLines` 没有直接用例；仅含 `"\n"` 的文本、连续末尾换行（`"a\n\n"` 与 `"a\n"`）、多处不相邻变更（Delete + Add + Context + Delete + Add）都未覆盖（`:137`、`:145` 只测了单一变更）。建议在 empty / trailing_newline 用例里补这些输入。
- [低] `agent/test/core/test_diff_util.cpp:170` — `makeUnifiedDiff` 的 hunk 头固定写 `@@ -1,{} +1,{} @@`（diff_util.h:116），old 为空时输出 `@@ -1,0 +1,N @@`，标准 unified diff 应为 `-0,0`，也没有 `\ No newline at end of file` 处理；测试从不传空 old/空 new，这两处行为未被覆盖，若下游用 patch/git apply 消费会失败。建议补空 old、空 new 的用例并明确期望格式（或修正实现）。
- [低] `agent/test/core/test_diff_util.cpp:31` — 16 个 `test_*` 函数都定义在全局命名空间，`using namespace utilxx;` 也在全局作用域（`:15`），而同目录模块（如 test_aho_corasick.cpp:14-22）把用例放进 `namespace agentxx::test`、辅助函数放匿名命名空间；全局函数名在同一测试可执行文件内有重名冲突风险，using 指令也会污染整个翻译单元。建议把用例移入 `namespace agentxx::test`，辅助函数保留在匿名命名空间。

## batch_test

- [中] `agent/test/core/test_event_hub_tools.cpp:288` — 注释说验证"框架事件段内置源始终可发布"，但目标 `shared` 的 publishMask 已在前几行断言为 Any，任何来源都能发，段规则没被真正测到；建议改向 mask 为 None 的 `agentxx.agent.event.mine` 用 `core:turn` 发布。
- [中] `agent/test/core/test_event_hub_tools.cpp:229` — `queryEvent(...)` 返回 optional 却直接 `->state` 解引用（251、283 行同样）；事件缺失时是空指针崩溃而非断言失败；建议先存局部 optional 判空或用 XX_TEST_EXPECT_HAS_VALUE。
- [中] `agent/test/core/test_event_hub_tools.cpp:199` — `contains(delivered, waitId)` 在 watch 失败（waitId 为空）时恒真，192 行的断言失败后仍继续跑并误通过；200 行 `contains(delivered, "none")` 也只配到泛化子串；建议 waitId 为空直接返回，断言 `waitId + " none"`。
- [中] `agent/test/core/test_event_hub_tools.cpp:333` — 失败用例的消息断言过弱：`"event"`、`"end"`（347）、`"public_publish"`（384）只匹配参数名，几乎任意报错都命中；335 行 badName 只查 `[threw] ` 不查文案；建议按实现断言 "is required"、"Give `value`"、"must be a boolean"、"is invalid"。
- [中] `agent/test/core/test_event_hub_tools.cpp:88` — execTool 把所有 std::exception 转成 `[threw] ...` 文本，失败用例只查前缀，任何意外异常（如 "event hub is not initialised"）都会被当作预期错误通过；建议错误用例断言具体错误片段。
- [中] `agent/test/core/test_event_hub_tools.cpp:406` — 尾块恒真：hub 是刚 `make_shared` 的（不可能为空），新建 hub 的 `eventCount()==0` 也必然成立；且 fixture 是手动 `ctx->eventHub = fx->hub`，并未验证注释说的"事件中心常驻"；建议删除或改为验证 AgentContext 默认就带 eventHub。
- [中] `agent/test/core/test_event_hub_tools.cpp:203` — 测试 3 标题写"还剩几个等待"，但只覆盖 remainingWaits==0，`still attached` 分支与多等待投递（`delivered to N waiter(s)`）从未执行；建议加一个 mode "each" 的等待再发布一次。
- [中] `agent/test/core/test_event_hub_tools.cpp:207` — 覆盖缺口：没有"新事件 + value + end 一次调用"（建流并立刻收尾）的用例；318 行只测了有权收尾，缺"未放开 model 时工具收尾被拒"的用例。
- [中] `agent/test/core/test_event_hub_tools.cpp:43` — ToolFakeSink 的 `busy` 恒为 false、`texts` 从未断言，delivery=none 是否真的没往会话投递没有校验；建议断言 `fx->sink->texts.empty()`。
- [低] `agent/test/core/test_event_hub_tools.cpp:236` — "重复收尾是空操作"只查文案 `already closed`，未断言状态仍为 Ended、published 仍为 1、summary 未被改写；建议补 queryEvent 断言。
- [低] `agent/test/core/test_event_hub_tools.cpp:248` — `both` 实际走的是"给已结束的流再发值会重开、再 end"路径（publishValueEx 重开），注释未说明也未断言中间状态；建议写明并断言重开或拆成两个用例。
- [低] `agent/test/core/test_event_hub_tools.cpp:126` — 注释列的废弃参数只有 6 个，循环里还检查了 `mode`、`watch`，注释过期；建议补齐或改写。
- [低] `agent/test/core/test_event_hub_tools.cpp:125` — `params["required"][0].get<std::string>()` 与 135 行的 `.get<std::string>()` 未判下标/类型，schema 变化会抛 json 异常中断整个模块；建议用 XX_TEST_EXPECT_EQ 比对 Json 值或先检查 size/is_string。
- [低] `agent/test/core/test_event_hub_tools.cpp:106` — watchInHub 把 groupKey 硬编码为 `session:s1`，与 fixture 的 sessionId 仅靠巧合一致；建议把 sessionId 作为参数传入；另 264/294 行 `pluginErr`/`defineErr` 跨调用复用且不清空，易读到旧错误。

## chunk_a

- [高] `agent/test/core/test_event_delivery.cpp:242` — `watchFor` 只 `XX_TEST_EXPECT_TRUE(watched.has_value())` 后立刻 `watched->state`（289-290 对 `runtime` 同样），断言失败不会中止，随后解引用空 expected/空指针直接崩溃而非计入失败；应先判空并提前返回
- [高] `agent/test/core/test_event_delivery.cpp:306` — `inputs.size()==1` 断言失败后仍调用 `inputs.front()`（333-334 `injects.front()` 同样），空 vector 上 UB/崩溃；改为长度断言后加 `if` 保护或提前返回
- [高] `agent/test/core/test_event_delivery.cpp:459` — 直接改全局 `g_da_sim_fail_count=100`、`g_da_sim_delay_ms=400/600`（371、389、510、531），等待失败时不回滚，污染后续用例与并行测试；用带析构还原的 RAII 守卫
- [中] `agent/test/core/test_event_delivery.cpp:278` — 投递计数断言包在 `if (metrics)` 里且用 `>= 1`，metrics 为空或计数只涨一次也能过，形同可选断言；应直接断言 `metrics` 非空并比对精确增量
- [中] `agent/test/core/test_event_delivery.cpp:272` — 注释写“端点队列里的来源标记”，实际断言的是 `pendingInputCount()==0`，过期注释误导读者；补上真正的来源字段断言或改注释
- [中] `agent/test/core/test_event_delivery.cpp:358` — `(void)session->takePendingInputs(...)` 丢弃返回值，未校验无驱动端时入队的文本内容；300 的 `stats().deferred >= 1` 也未用前后差值；应断言队列条目正文并用增量比较
- [中] `agent/test/core/test_event_delivery.cpp:544` — `run_event_delivery_tests` 没有 try/catch（与 stream 模块不一致），任一用例抛异常会跳过后继全部用例并中止整个模块；建议逐用例捕获并继续
- [中] `agent/test/core/test_event_delivery.cpp:371` — 依赖 `g_da_sim_delay_ms=400/600` 的真实延迟窗口（510-531 同）来判断“请求已发出”，慢机器或调度抖动会错过窗口造成假失败/漏测；改用模拟器侧可控同步点（gate）而非时间窗
- [中] `agent/test/core/test_event_delivery.cpp:314` — 注释称“inject 在轮次进行中不改写上下文”，但只检查待注入队列，未断言 `session->messages()` 未增加/未变，覆盖缺口；补断言上下文消息列表保持不变
- [中] `agent/test/core/test_event_stream.cpp:142` — 真实时钟上界 `elapsed < 2000` 在机器负载高时误报失败，下界 180ms 也偏弱（超时 200ms 前 20ms 触发也能过）；只保留下界或放宽上界
- [中] `agent/test/core/test_event_stream.cpp:194` — 定时器测试固定 `sleep 200ms` 等 50ms 触发，慢机上可能未触发导致偶发失败；改为带超时的条件轮询（waitUntil）
- [中] `agent/test/core/test_event_stream.cpp:171` — server 异常用例只断言 `!resp.has_value()`，与超时返回 nullopt 无法区分，异常导致 5s 超时也会“通过”；应断言错误文本包含 handler 失败且耗时短
- [中] `agent/test/core/test_event_stream.cpp:277` — 单一 catch 包住整组用例且只抓 `std::exception`：任一用例抛异常会跳过其余全部用例（覆盖丢失），非 std 异常（如取消类）直接逃逸终止模块；逐用例捕获
- [高] `agent/test/core/test_event_hub.cpp:552` — `auto wait = fx->watch(spec); XX_TEST_EXPECT_TRUE(wait->state ...)` 根本没查 `has_value()`（947 同）；673/679/1324 `queryWait(...)->state` 以及 227、290、302 `queryEvent` 后 `rec->` 也未判空，失败即解引用空 expected/空指针崩溃；改为先判空再断言
- [中] `agent/test/core/test_event_hub.cpp:1076` — 注释宣称“没人等也没声明过的插件主题不当值事件”，但用例从未发布未声明的插件主题并断言未建记录，行为未被覆盖；补一条未声明主题发布后 `queryEvent` 为空、`eventCount` 不变的断言
- [中] `agent/test/core/test_event_hub.cpp:915` — `co_await sleepMs(30)` 后调 `hub.sweepExpired()` 且忽略返回值，ttl 已删后该等待只剩耗时，无实质断言；删掉等待并校验返回值/记录仍在
- [中] `agent/test/core/test_event_hub.cpp:1338` — 用 1ms 超时 + `sleepMs(20)` + `sweepExpired()` 依赖墙钟，高负载或时钟粒度下 20ms 内未过期就断言 `eventWaitTimeouts()==1` 失败；应显式传入/推进过期时间或循环等待超时状态
- [低] `agent/test/core/test_event_hub.cpp:361` — `contains(text, "wait: w-")` 只匹配前缀而非本次 `wait->waitId`，等待 id 格式变化或投递了别的等待也能过；应对照具体 waitId

## chunk_b

- [高] `agent/test/core/test_event_subagent.cpp:186` — runOnIo / buildFixture 内协程抛异常时 done 永不置位，pumpIoUntil 死循环挂住整个测试进程；且 :243 等处没有在 buildFixture 失败后提前返回，后续 fx->hub()/fx->agent 空指针直接崩溃而不是断言失败；建议协程内 try/catch 置 done 并记错误，建夹具失败时直接 co_return。
- [中] `agent/test/core/test_event_subagent.cpp:296` — acceptCostMs < 250 配合 g_da_sim_delay_ms = 300 只有 50ms 余量，机器繁忙即偶发失败；建议去掉耗时断言或放宽阈值，只保留"受理时结果尚未到达"(valueArrived) 的判断。
- [中] `agent/test/core/test_event_subagent.cpp:293` — 请求失败时 acceptedValue 是 null JSON，.get<bool>() 抛异常崩溃；:302/:308 对 ledger / entryJson 结果也未判存在；建议先 if (accepted) 再取值。
- [中] `agent/test/core/test_event_subagent.cpp:384` — hub->queryWait(watched->waitId)->state 直接解引用 optional，且 watched 未判 has_value（同文件 :702 有判断），watch 失败会崩溃而非断言失败；建议按 :700 的写法先判存在。
- [中] `agent/test/core/test_event_subagent.cpp:592` — canceled || hasError 太弱，任何失败都能通过，验证不了取消路径；建议断言 canceled == true。
- [中] `agent/test/core/test_event_subagent.cpp:639` — g_da_sim_response_script 是全局量，startDaSimServer() 与 sim.stop() 都不重置它（其他 g_da_sim_* 都重置），清理只写在 :733，中途异常就漏给后续模块；建议在 buildFixture 开头清零。
- [中] `agent/test/core/test_event_subagent.cpp:673` — 只在 80ms 延迟窗口内轮询节点表检查子代理共用 hub，且循环会把 childSharesHub/childBorrowed 覆盖成最后一个子节点的值，子代理先结束则保持 false 而误报失败；建议匹配到一次就记录并停止轮询，或从 asyncWork 取该任务上下文。
- [中] `agent/test/core/test_event_subagent.cpp:375` — 用例 2 与用例 4(:478) 等到 sink 收到输入就结束，未等异步任务收尾（用例 7 特意等了），~SubagentFixture 在任务仍在跑时停 sim、销毁 io/host，可能崩溃或丢事件；建议照 :720 等 state 进入 done/failed/canceled。
- [中] `agent/test/core/test_fake_provider.cpp:13` — 文件头注释列出"溢出压缩: 400 + context_length_exceeded 触发一次压缩后重试成功"，但文件里没有该用例（小节编号从 3 跳到 5），context_length_exceeded 路径实际未覆盖；建议补用例或删掉这行。
- [中] `agent/test/core/test_fake_provider.cpp:243` — 3a 用例真实等待 2~4 秒退避（基数 2s + 0~2s 抖动），没有可注入时钟也不对退避时长做断言，:280 的 cost >= 900 也靠墙钟；建议让退避基数/抖动可配置或注入假时钟。
- [中] `agent/test/core/test_fake_provider.cpp:297` — cancelWatcherWhenTokenReady 用固定 5ms 轮询并固定再睡 200ms 才取消，token 一直不出现时空转 5 秒；:336 只断言 hasError，不检查失败是否来自取消；建议由 provider 给出"已进入等待"信号后再取消，并断言错误类型。
- [中] `agent/test/core/test_fake_provider.cpp:149` — makeTempDir 用 steadyNowMs() 作目录名（同毫秒会撞名），目录只在 :405 removeTempDir，中途抛异常即泄漏，removeTempDir 重试 20 次后静默放弃；:389 直接解引用 metrics 未判空；建议用 RAII 目录守卫并判空。
- [低] `agent/test/core/test_fake_provider.cpp:175` — 注释写"思考片段单独成段"，但只断言正文里没有思考文字，从未断言思考片段真的收到（消息里的 reasoning 内容或用量的 reasoningTokens），provider 丢掉思考片段也能通过；建议补上。
- [中] `agent/test/core/test_events.cpp:36` — test_events_structs_defaultconstruct 把字段赋成字面量再断言等于同一字面量（恒真），既没测默认构造的初值，:58 的 ReqPermission r 赋值后也从未断言（死代码）；建议先断言默认值（空串/默认枚举）再赋值，或删掉 r。
- [中] `agent/test/core/test_feature_points.cpp:475` — 注释称"call 前后值缓存条数与产出方不变（核心用例）"，实际只比较 cacheSize()，没查产出方 by；:462/:466 的 LRU 断言也只查条数不查淘汰了哪个身份；建议断言 call 条目的 by 不变、淘汰后 A 不在 B 在。
- [中] `agent/test/core/test_feature_points.cpp:517` — 并发去重只断言 calls == 1，若两次 ask 顺序执行（第一次写缓存、第二次命中缓存）同样通过，不能证明 in-flight 去重；建议断言两次结果都拿到且总耗时 < 2×60ms，或让第二次 fromCache 为 false。
- [中] `agent/test/core/test_feature_points.cpp:806` — 用例直接改全局 AgentConfigStatic::devMode，只在 :857 恢复；套件 catch 分支只记失败继续跑，中途抛异常后 devMode 一直是 true，会影响后续模块（test_assembly_snapshot 断言 devMode=no）；建议用 RAII 作用域守卫。
- [中] `agent/test/core/test_feature_points.cpp:1188` — identity 用例只变 tool.id / 附件 / reasoning，从不改消息正文与 model，身份串漏掉正文或模型也能通过；建议补"只改 content""只改 model"两个断言。

## chunk_b1

- [高] `agent/test/core/test_event_subagent.cpp:384` — `hub->queryWait(watched->waitId)->state` 在 :347 断言失败（watched 为空）或 queryWait 返回 nullopt 时直接解引用，崩溃而非失败；建议先判 `watched.has_value()` 并接住 `queryWait` 的 optional 再断言
- [高] `agent/test/core/test_event_subagent.cpp:186-198` — `runOnIo`（及 :163-182 `buildFixture`）只在 `co_await fn()` 正常返回后置 `done`，若协程内抛异常，asio::detached 吞掉异常、`done` 永不为真，`pumpIoUntil` 死循环卡死测试；建议在包装协程里 try/catch 记录失败并置 `done`，或给 `pumpIoUntil` 加超时
- [高] `agent/test/core/test_event_subagent.cpp:296` — `acceptCostMs < 250` 相对 300ms 模拟延迟只有 50ms 余量，负载下必抖；实际语义已由 :288 `valueArrived` 证明，建议延迟调到 1000ms 以上或只断言结果未到
- [中] `agent/test/core/test_event_subagent.cpp:468` — `sink->count() >= 1 || pending() >= 1` 重复 :458 waitUntil 已断言过的同一条件（恒真），且 pending 分支不检查事件名/正文；建议在 pending 分支断言待注入输入含 `[Event] agentxx.agent.async.done`
- [中] `agent/test/core/test_event_subagent.cpp:439` — `contains(g_da_sim_last_request.dump(), "agentxx_subagent")` 恒真：历史消息里回放了第一条请求的 tool_call 参数，无法证明工具真执行；建议断言第二请求里存在 role=tool 且含 `Async started,` 的消息
- [中] `agent/test/core/test_event_subagent.cpp:592` — `canceled || hasError` 用或放松了断言，取消被错报成普通错误也能过；标题要求 `{Canceled:true}`，建议断言 `canceled` 为真（并核对 state）
- [中] `agent/test/core/test_event_subagent.cpp:144-150` — `buildFixture` 只重置部分 `g_da_sim_*`，`g_da_sim_response_script`/`fail_status`/`fail_body`/`reasoning_content`/`tool_calls` 靠用例尾部（:473、:733）自行恢复，任何提前失败/超时路径都会把全局状态漏给后续用例；建议在 buildFixture 统一重置或加 RAII 守卫
- [中] `agent/test/core/test_event_subagent.cpp:680-687` — 子代理共享 hub 的检查放在轮询循环里，用 80ms 延迟窗口从节点表抓取，节点未注册或已消失时 `childSharesHub`/`childBorrowed` 保持 false 造成假失败，且多个节点时后者覆盖前者；建议加长延迟、匹配到即 break 并记录节点数量
- [低] `agent/test/core/test_event_subagent.cpp:689` — 直接遍历 `fx->sink->texts` 绕过 FakeSink 的 `mu`，与 `submitTurnInput` 的加锁写入不一致；建议新增带锁快照/查找接口
- [低] `agent/test/core/test_event_subagent.cpp:484-489`（及 :516-534）— 协程恒 `co_return true`，忽略 `r.has_value()`，请求失败只表现为后面 `results.size()==0` 的费解断言；建议 `co_return r.has_value()` 并在失败时记录错误信息
- [高] `agent/test/core/test_fake_provider.cpp:12` — 文件头覆盖说明过期：写“401 不可重试立即结束”但 :257 实际断言 401 也重试（请求数 2），且声称覆盖“溢出压缩 400 context_length_exceeded”但本文件并无该用例；建议更正注释并补压缩用例或删除声明
- [中] `agent/test/core/test_fake_provider.cpp:297-337` — `cancelWatcherWhenTokenReady` 以 detached 启动且不等待：poll 最多 1000×5ms 后再固定等 200ms 才取消，该协程存活到用例之外并持有 agent（用例结束后仍访问 sessions），且 200ms 计入 `cost < 2000` 阈值易抖；建议按请求开始信号触发取消并 co_await 观察者结束
- [中] `agent/test/core/test_fake_provider.cpp:336` — `result.hasError` 过弱，任何模型/网络错误都能通过，未验证错误语义是取消；建议断言取消类错误文案/错误码，并断言取消发生在 5s 延迟走完之前
- [中] `agent/test/core/test_fake_provider.cpp:149-152` — 临时目录名只用 `steadyNowMs()`，同毫秒/并行跑会冲突；:405 的清理只在用例尾调用，失败或异常时目录泄漏，:155-166 重试 20 次后静默放弃不报错；建议加 pid/计数器唯一化并用作用域守卫清理且最终失败可见
- [低] `agent/test/core/test_fake_provider.cpp:280` — `cost >= 900` 依赖真实墙钟与 1s retry-after，机器繁忙时误差进入断言；同时 :247 说明 401 重试真实等待 2~4 秒拖慢测试，建议改用可注入时钟验证退避

## chunk_b2

- [高] `agent/test/core/test_feature_points.cpp:843` — 直接改写全局 `AgentConfigStatic::devMode` 且未保存原值/无 RAII 恢复；中途任意异常被外层单 try 捕获后会永久留下 `true` 并跳过后续全部用例，污染后续模块；建议用作用域守卫保存原值并在退出时恢复。
- [高] `agent/test/core/test_feature_points.cpp:1142` — `co_spawn(..., detached)` 捕获栈上 `&point` 等引用，测试失败/等待方未唤醒时函数已返回而协程仍存活（或永久挂起），之后恢复会访问已销毁对象，导致崩溃而非断言失败；建议改用共享状态并显式等待协程收尾。
- [中] `agent/test/core/test_feature_points.cpp:1163` — 用 `sleepMs(30)` 假设发起方已进实现、等待方已挂到 in-flight，慢机上等待方晚到会被 `reset` 后另起计算导致抖动，之后 200×1ms 轮询也依赖时钟；建议用实现入口/等待方显式信号同步。
- [中] `agent/test/core/test_feature_points.cpp:1005` — `countTokensForUtf8Str` 本身就是转发 `tokenEstimator->estimateText`，与下一行 `estimator()->estimateText` 恒等比较，未验证同步路径与功能埋点路径一致；建议改为经点 `ask` 的纯文本请求对比。
- [中] `agent/test/core/test_feature_points.cpp:242` — 注释写“priority 5000 -> 上限 1000”，实际代码是 `999999 -> 100000`（过期注释）；文件头声称覆盖上下限但只测了上限，未测下限；建议改注释并补 `kPriorityMin` 越界用例。
- [中] `agent/test/core/test_feature_points.cpp:774` — 注释称测“点声明与实现自报取较小非 0 值”，但 `opts4.implTimeoutMs=0`，实际只覆盖实现自报超时，未覆盖两值都设置时取较小者，也无耗时断言；建议补点值更小/实现值更小两组并检查耗时。
- [中] `agent/test/core/test_feature_points.cpp:745` — 调用方超时只断言 `error` 与 `message` 文本，不检查实际耗时；即使拖到 5 秒实现结束才返回 `timeout after 50ms` 也能通过，未验证“到点”；建议记录耗时并断言远小于 5 秒。
- [中] `agent/test/core/test_feature_points.cpp:473` — 注释称验证“call 前后值缓存条数与产出方不变（核心用例）”，实际只断言 `cacheSize`；未校验已有缓存 `by` 不变及 `call` 仍能命中缓存（只读缓存路径）；建议对 A 调 `call` 断言 `fromCache`/`by` 并复查 `ask` 仍命中。
- [中] `agent/test/core/test_events.cpp:36` — `test_events_structs_defaultconstruct` 全是“赋值后再断言赋值结果”（如 `e.agentName=="a"`），不触达产品逻辑，也未测名实所指的默认值；`r.category`/`r.target` 与 `ReqSubagentBatch` 字段赋值后从未断言（死代码）；建议改为断言默认值/序列化转换或事件流行为，删除无断言字段。
- [低] `agent/test/core/test_events.cpp:19` — topic 仅断言 `!empty()`，两个常量重复或写错也能通过，且大量公开 topic（如 `AgentRoundStart`、`CrossAgent` 等）未覆盖；建议断言精确字符串或至少校验唯一性与命名规范。
- [中] `agent/test/core/test_feature_points.cpp:1064` — 依赖 `sleepMs(20)` 后计数仍为 1 证明“不重复通知”，无法发现 20ms 后才发生的重复通知，也未等待被取消实现的收尾协程结束；建议在实现内设完成信号，确认取消→收尾完成后断言计数为 1。
- [低] `agent/test/core/test_feature_points.cpp:725` — 用真实时钟断言 `ms < 1000`（超时 60ms）在重载 CI 上可能抖动误报，且没有下限约束；建议放宽上限或使用可控时钟，至少确保测试能区分“未等到 5 秒实现返回”。
- [低] `agent/test/core/test_feature_points.cpp:465` — `(void)co_await point.ask(PingRequest{"C"})` 丢弃结果，只查 `cacheSize()==2`；若本次 ask 失败也会通过，且未验证淘汰的确实是 LRU 的 A（B/C 保留）；建议断言结果 ok/值并校验保留与淘汰的身份。
- [低] `agent/test/core/test_feature_points.cpp:503` — `CacheMode::None` 的两次 `ask` 结果被 `(void)` 丢弃，只检查 `cacheSize()==0`；实现返回错误同样通过，未证明确实算出了值；建议断言两次结果均 `ok()`、值为 1 且 `by` 正确。
- [低] `agent/test/core/test_feature_points.cpp:1188` — 身份串测试只覆盖 tool.id/多媒体/thinking，未覆盖同样影响估算的 role/content/tool.name/tool.arguments/model/kind，也没有 `countThinking=false` 时 reasoning 变化不应影响身份的负向用例；建议补齐。

## chunk_c1

- [高] `agent/test/core/test_filesystem_tools.cpp:3317` — `find("agentxx_filesystem_glob")->extra[...]`（3317/3321/3325/3331/3339 同）未判空，插件注册缺失时直接空指针解引用崩溃，而不是断言失败；建议先保存指针并 `XX_TEST_EXPECT_TRUE(ptr != nullptr)` 后再访问。
- [高] `agent/test/core/test_filesystem_tools.cpp:924` — catch 到任意异常一律 `g_fs_passed++`（924-925、1266-1267、1452-1453、2916-2917 多处），意外异常/实现崩溃被计为通过；建议按预期错误文本判定或计入失败。
- [中] `agent/test/core/test_filesystem_tools.cpp:2099` — `test_glob_find_files` 用 `||` 连接 test1.txt/test2.txt，命中一个即通过；应改为 `&&` 并同时校验结果不含 `[Error`。
- [中] `agent/test/core/test_filesystem_tools.cpp:1431` — `test_edit_text_file_no_match` 只要求结果含 "error"（任意错误均可通过），且复用前序用例生成的 edit_test.txt，单独运行或文件丢失时假通过；应自建文件并断言 "No match" 语义。
- [中] `agent/test/core/test_filesystem_tools.cpp:412` — limit 用例判据 `lineCount <= 1`（412、856 同）对空输出或一行错误信息也通过；应断言恰有 1 条有效条目且无 `[Error`。
- [中] `agent/test/core/test_filesystem_tools.cpp:1122` — `test_read_text_file_limit` 判据 `lineCount <= 3` 可被错误文本假通过；且 offset_test.txt 由 `test_read_text_file_offset`（1066）创建，1109/1134 依赖执行顺序，宜在各自用例内建文件。
- [中] `agent/test/core/test_filesystem_tools.cpp:2386` — `test_grep_case_sensitive_default` 仅断言结果不含 "test2.txt"，任何报错/空结果都会通过；应断言返回 "No match" 类错误文本且无 `[Error` 误判之外的其它失败。
- [中] `agent/test/core/test_filesystem_tools.cpp:2502` — `test_glob_case_sensitive` 仅断言结果不含 "test1.txt"，报错或空结果同样通过；应断言 "no match" 提示。
- [中] `agent/test/core/test_filesystem_tools.cpp:2614` — `test_grep_mem_stress` 读取 RSS 后只在 TEST_INFO 打印（2677），从不做断言，且 `/proc/self/status` 在 Windows 恒返回 -1，用例永远通过；stressDir 也未清理，应在断言 RSS 增量或删除无效的泄漏检查并清理目录。
- [中] `agent/test/core/test_filesystem_tools.cpp:1243` — `test_write_file_no_overwrite_existing` 未校验 test1.txt 原有内容保持不变（后续多个用例依赖它），且 catch 计通过；应读回文件断言仍是原内容。
- [中] `agent/test/core/test_filesystem_tools.cpp:3276` — 插件未找到/`loadPluginAsync` 失败分支（3276、3297）执行 `g_fs_passed++`，跳过被计为通过；应使用 TEST_SKIP 且不增加通过数（3297 还在断言失败后重复计通过）。
- [中] `agent/test/core/test_filesystem_tools.cpp:3298` — 只校验 7 个工具注册且注释写"七工具全部注册"，但插件同时注册 move/copy/remove，接线层覆盖缺失；应在清单补充这三个工具并同步注释。
- [中] `agent/test/core/test_filesystem_tools.cpp:4000` — 自旋等待用固定 5ms×20 / 2ms×2000（4000、4009、4064），负载高时误报失败；且超时后 co_spawn 协程仍按引用访问已销毁栈变量（secondAcquired/resA/doneA 等），有 use-after-free 风险；应改为事件/条件等待并延长/await 协程收尾。
- [中] `agent/test/core/test_filesystem_tools.cpp:629` — tilde 测试在真实用户主目录创建固定名 agentxx_list_tilde_probe.txt（640），会覆盖用户已有同名文件，工具抛异常时文件泄漏；应使用唯一名并在作用域守卫中删除。
- [低] `agent/test/core/test_filesystem_tools.cpp:30` — `g_fs_passed`/`g_fs_failed` 为文件级可变全局且 `run_filesystem_tools_tests`（5078）开头不归零，重复调用会累计计数；应在入口重置。
- [低] `agent/test/core/test_filesystem_tools.cpp:458` — `test_list_file_info_fields` 用 `find("20")` 验证时间列，过弱（大小/路径中的 "20" 也可命中）；应校验时间列格式（如日期样式）。
- [低] `agent/test/core/test_filesystem_tools.cpp:4934` — `test_tool_result_metadata_payload` 及三个 read_media 用例在 XX_TEST_EXPECT 后无条件 `g_fs_passed++`（4934/4990/5046/5070），断言失败仍记一条通过，计数失真；应删除或仅在断言宏内计数。
- [低] `agent/test/core/test_filesystem_tools.cpp:1066` — `test_read_text_file_offset` 与 `offset_and_limit`（1134）都用 offset=0，非零 offset 跳过行未在正文测试覆盖（仅 CRLF/中文用例间接覆盖）；应补 offset>0 断言。

## chunk_c2

- [中] `agent/test/core/test_http.cpp:383` — 注释称“默认应为 true, 即开启证书校验”，断言却是 `XX_TEST_EXPECT_FALSE(original)`，互相矛盾，无法判断是默认值有安全问题还是注释过期；核对实现默认值后修正断言或注释。
- [中] `agent/test/core/test_http.cpp:902` — 直接用 `std::cout` 打印 URL，且 1797/1808/1824/1874 行多处用 `std::cout`/`std::cerr` 输出跳过与还原失败信息，违反日志规则并干扰 TUI；改用 `XX_LOG` 或删除常规输出。
- [中] `agent/test/core/test_http.cpp:1873` — 跳过条件与注释意图相反：当等待超过 7s 但错误不是 "DNS resolve timeout"（正是 DNS 超时路径失效的真 bug）时被当成环境问题跳过并直接 return（还跳过第 2 段取消用例）；应只对环境不满足跳过，其余计入失败。
- [中] `agent/test/core/test_http.cpp:1898` — detached 协程按引用捕获 `cfg/host/finished/sig` 等局部量，取消若 3s 内未收尾函数返回后协程仍访问悬空引用（UAF）；用 shared_ptr 持有状态并在返回前等待收尾。
- [中] `agent/test/core/test_http.cpp:2147` — `while (ok.load() < 5)` 无超时，请求卡住或失败到不了 5 时测试线程永久挂死；加截止时间并在超时后判失败。
- [中] `agent/test/core/test_http.cpp:2297` — `elapsed < 300` 对比服务端 400ms 延迟，负载/调度抖动即误报；改为相对 tailDelay 的阈值或直接按池状态断言。
- [中] `agent/test/core/test_http.cpp:2447` — 在测试 io 线程里阻塞 `sleep_for(1200ms)` 并依赖“读完成先于 1000ms 定时器”的到达顺序复现竞态，负载下顺序会翻转且阻塞整个 executor；用可控时序（门控/注入时钟）代替真实时间依赖。
- [中] `agent/test/core/test_http.cpp:1049` — 通配路由只断言 body 含 "wildcard"，返回路由模板 `/wildcard/*` 也能过；1080 行也只查 "q=hello" 而非完整 target；改为精确断言 `matched:/wildcard/foo/bar` 与 `/search?q=hello`。
- [低] `agent/test/core/test_http.cpp:405` — `test_http_client()` 是只 `co_return;` 的空桩仍被 2773 行调用，906 行起还有大段注释掉的旧测试；删除死代码或补回真实用例。
- [低] `agent/test/core/test_http.cpp:114` — "Connection reset by peer"/"End of file"/"connect timed out"（114、115、119 行）与 100/102/106 行完全重复，注释声称测大小写不敏感却没有大小写变体；换成真正的大小写样本并删重复。
- [低] `agent/test/core/test_http.cpp:1360` — `interim.find("100")` 任意子串命中即算通过（端口、长度里的 100），不能证明收到 `HTTP/1.1 100 Continue`；断言完整状态行与前缀。
- [低] `agent/test/core/test_http.cpp:2508` — 把全局 DNS 缓存 TTL 硬编码恢复为 60s 而非进入前取值，默认值或前序用例不同会破坏全局状态；进入前保存原值并保证结尾恢复清零。
- [低] `agent/test/core/test_http.cpp:2633` — 未检查 `latestVersion` 长度就索引 `[0][1][2]`，解析出短版本号为越界 UB（崩溃而非断言失败）；先断言 `size() >= 3`。
- [低] `agent/test/core/test_http.cpp:866` — 多处用例用裸 `std::thread` 启动 server，`co_await` 抛异常会跳过 `server.stop()/join()`，joinable 线程析构触发 `std::terminate`；用 RAII 守卫统一收尾。
- [中] `agent/test/core/test_http_recorder.cpp:253` — 直接改写模拟器全局 `g_da_sim_*`（253–257、340–344、451–455 三处重复）且从不恢复默认值，跨用例/模块可能被污染；用保存恢复的 RAII 或每用例独立配置。
- [中] `agent/test/core/test_http_recorder.cpp:277` — `co_await provider->invoke(...)` 无 try/catch 与清理守卫，异常直接跳出协程，`recorder->stop()/sim->stop()` 被跳过、330 行临时目录不删且整个模块后续用例不再运行；加作用域清理与失败断言捕获。
- [低] `agent/test/core/test_http_recorder.cpp:353` — 夹具写 `expected.requestBytes = 20`，实际 body `{"model":"other"}` 为 16 字节却回放成功，说明播放器不校验 requestBytes，错误值掩盖了这条校验缺口；改成真实长度并补字节数不符应拒绝的用例。
- [低] `agent/test/core/test_graph_data.cpp:193` — `.value("tasks", 0)` 在恢复值为 null 或非对象时抛 nlohmann type_error 终止进程，与本文件用 `stringAt` 避免抛异常的约定相反；先检查 `is_object()` 再取值。

## chunk_d1

- [高] `agent/test/core/test_input_delivery.cpp:307` — makeFixture 忽略 `waitFor(runtime()!=nullptr)` 的返回值，运行时建不出来时不会记失败，后续 `fx->runtime()->queueState()/queueSizeForTest()`（542、566、588、1034 行）直接空指针崩溃而非断言失败；建议把该 waitFor 结果交给 XX_TEST_EXPECT_TRUE 并在失败时直接 co_return。
- [中] `agent/test/core/test_input_delivery.cpp:505` — ⑤ 在 `spin(30ms)` 后发第二条输入并断言 Queued，但此时模拟器延迟为 0，本地轮次可能在 30ms 内跑完 → 拿到 Started 而偶发失败（时间依赖）；建议先设 `g_da_sim_delay_ms` 或等运行态（队列 running/活动轮次）成立再发。
- [低] `agent/test/core/test_input_delivery.cpp:599` — `XX_TEST_EXPECT_TRUE(true)` 是恒真断言，只抬高通过计数、分支本身不校验任何条件；建议改为无条件的 `XX_TEST_EXPECT_EQ(stateText, "idle")`（诊断信息作为实际值前缀即可）。
- [中] `agent/test/core/test_input_delivery.cpp:659` — `spin(120ms)` 后断言 `turnResults == 0` 的负向时间窗判定：若错误地起了轮次但完成时间超过 120ms 也会通过（漏报）；建议改为等待明确的正向信号或检查 agent/队列的非空闲状态。
- [中] `agent/test/core/test_input_delivery.cpp:736` — collect 合并的受理状态接受 `Started || Queued`，无法发现状态机回归，且未校验三段文本的合并顺序；建议断言确定的 Queued 状态，并断言 `part one\npart two\npart three` 的顺序。
- [中] `agent/test/core/test_input_delivery.cpp:750` — FakeHost 的 `queueNotified` 只累加从不被断言，`replyUserInput` 也丢弃 status/delivery/reqId/itemId 只统计次数（806 行），错误状态也能通过；建议记录这些形参并断言应答内容与 `notifyQueueChanged` 调用。
- [中] `agent/test/core/test_input_delivery.cpp:893` — 注释称"重复写入同 id 覆盖 (幂等)"，但重新 `addSessionInput(sessionId, rec)` 后只断言总条数为 1，未断言 status 是否被覆盖回 Admitted / admittedSeq 等字段，覆盖语义未验证；建议补状态与关键字段断言。
- [中] `agent/test/core/test_input_delivery.cpp:999` — `if (ack && !ack->itemId.empty())` 在 itemId 为空时静默跳过 WireRemoveQueueItem，该用例要测的"删除队列项"分支可能根本没执行却仍通过；建议 itemId 为空直接断言失败。
- [低] `agent/test/core/test_input_delivery.cpp:114` — `ClientRecorder::errorCount()` 与 `errors` 向量没有任何测试调用/断言，服务端下发的 WireError 永远不会让用例失败；建议清理死代码或在每个用例末尾断言 `errorCount()==0`。
- [低] `agent/test/core/test_input_delivery.cpp:1371` — 收尾只还原 `g_da_sim_delay_ms`/`g_da_sim_tool_calls_remaining`，残留 `g_da_sim_tool_calls`、`g_da_sim_response_content` 等全局值（1277、262 行设置），与"避免影响后续模块"的注释不符；且 `g_id_passed/g_id_failed` 未在 run_input_delivery_tests 开头清零（与 interrupt_bus 的 1522 行不一致），重复调用会累计计数。
- [低] `agent/test/core/test_input_delivery.cpp:331` — `removeTempRoot` 用 `std::this_thread::sleep_for(50ms)` 最多阻塞 2 秒（阻塞的是测试/agent io 线程），超时后静默返回、遗留临时目录且不记失败；建议用不阻塞的推进方式或把清理失败报出来。
- [高] `agent/test/core/test_interrupt_bus.cpp:377` — `test_permission_relative_path` 全部只断言 `relOk == absOk`（377、404 行），从不断言期望值；若规则整体失效（两边都放行或都拒绝）用例照样通过，注释里 "../outside.txt 命中 /* INTERRUPT 无 prompter 时拒绝" 也未被验证；建议补每步的 true/false 期望断言。
- [中] `agent/test/core/test_interrupt_bus.cpp:768` — 该用例与 881、983 行的用例共用写死的临时目录名（`agentxx_perm_remember`/`agentxx_perm_subdeny`/`agentxx_wt_iso`），并行运行的测试进程会互相删目录，且断言失败/异常提前退出时不会清理；建议用唯一目录名并配 RAII 清理。
- [中] `agent/test/core/test_interrupt_bus.cpp:1280` — `uiForm.blocks[2]`、`blocks.back()`（1283 行）无长度检查，预设模板布局一变就会越界崩溃而不是断言失败；建议先断言 blocks 尺寸，或改用查找/守卫访问。
- [低] `agent/test/core/test_interrupt_bus.cpp:1061` — `if (form.contains("values") && form["values"].is_object())` 把 `is_object` 合进守卫，values 非对象时内部断言全部跳过且不记失败，随后 `get<std::string>()` 还可能抛异常直接崩溃；建议单独断言 `is_object` 再做取值。
- [低] `agent/test/core/test_interrupt_bus.cpp:238` — 注释"修复 #4"带任务/问题编号（违反注释规范），且文件顶部 `#include <iostream>`（18 行）与 389 行 `std::error_code ec` 均未使用，属死代码；建议删掉编号和未用声明。

## chunk_d2

- [高] `agent/test/core/test_interrupt_ui.cpp:293` — `findControl(single, "text")->id` 未判空，块缺失时是空指针解引用崩溃而不是断言失败；先存指针并断言非空，再取 `->id`。
- [中] `agent/test/core/test_interrupt_ui.cpp:93` — 用 EXPECT_EQ 校验过 `back.blocks.size()` 后，第 96–101、124 行直接下标 `[0]`/`[4]`/`back()`；fromJson 一旦少返回块就变成越界读崩溃，改用 `at()` 或逐个判空。
- [中] `agent/test/core/test_interrupt_ui.cpp:369` — `EXPECT_FALSE(x.is_boolean() && x.get<bool>())` 在 defaultValue 变成 null/字符串时同样通过，近似恒真；应断言 `is_boolean()` 为真，再加一条 `EXPECT_EQ(get<bool>(), false)`。
- [中] `agent/test/core/test_interrupt_ui.cpp:981` — `rows[0][0]`（981、1080）、`nodes[0].children[0]`（1066）、`columns[0]`（1079）只判了外层 optional，内层下标未校验长度，空表/空树时越界崩溃；先断言内层 `size()` 再取值。
- [中] `agent/test/core/test_interrupt_ui.cpp:198` — 异常输入只覆盖了整份非对象 JSON；`blocks` 里混入非对象元素、`version` 不等于 1、`InterruptHandleArg` 缺 `arg` 或类型错（904 行起）都没有用例，插件传来脏数据时的降级行为没有保护。
- [中] `agent/test/core/test_json_view.cpp:45` — 只测了纯 ASCII 无转义字符串；`\u4e2d`、代理对、`\"`/`\\n` 解码以及尾部多余内容（`"1 2"`、`"{}{}"`）都没测，SSE 路径上的转义回归发现不了。
- [中] `agent/test/core/test_json.cpp:146` — 复制/移动只验证 `mv == o`、`a3 == a`，没检查被移走对象的状态，也没有 `x = x` 自赋值、`x = std::move(x)` 自移动；这两条正是容器实现最容易漏的分支。
- [中] `agent/test/core/test_json_reflection.cpp:59` — 断言的是编译开关 `UTILXX_HAS_CPP26_REFLECTION == 0` 而非行为：开启反射后必然失败，注释里"本用例无需改动"也不成立；删掉这条，或改成与开关无关的往返断言。
- [低] `agent/test/core/test_invisible_text.cpp:66` — 单码点用例取样集与 `isVisuallyBlank` 用例里的字符集对不上（0xAD、0x200C、0x2060、0x2028、0x2800 未逐点验证），两个函数判据漂移发现不了；按字符串用例出现过的字符补齐单点断言。
- [低] `agent/test/core/test_json.cpp:4` — `<cmath>` 从未使用（死包含），而第 400/404/414/415 行用到的 `std::numeric_limits` 又没有直接 `#include <limits>`，只靠传递包含才编过；删 `<cmath>` 补 `<limits>`。
- [低] `agent/test/core/test_json.cpp:521` — `EXPECT_TRUE(j.value("n", 0.0) == 7.0)` 用布尔断言表达相等，失败时看不到实际值；改用 `XX_TEST_EXPECT_EQ`。
- [低] `agent/test/core/test_json_view.cpp:61` — 注释写"零堆分配语义"，实际只比对了字符串内容，没有任何分配断言，容易让人误以为已覆盖；改成"切片内容与输入一致"或补真正的分配计数检查。
- [低] `agent/test/core/test_json_view.cpp:103` — `EXPECT_TRUE(...get_int64() == 10)`（104 行同样）失败不打印实际值；改用 `XX_TEST_EXPECT_EQ`。
- [低] `agent/test/core/test_json_reflection.cpp:80` — `(void)reflectFromJson<EmptyCfg>(empty)` 丢掉返回值且无断言（死断言）；同时缺嵌套字段、数组字段与类型不符（如 `"port":"abc"`）的降级用例。
- [低] `agent/test/core/test_interrupt_ui.cpp:699` — 注释里带任务编号 `A7`（838 行同样），按 writing-style 注释不写任务/优先级标记，过期后成为无意义标签；删编号只留行为描述。
- [低] `agent/test/core/test_interrupt_ui.cpp:505` — 注释声称 "true"/"yes"/"y"/"1" 与非 0 数值都为 true，实际只测了 "yes"、"1"、2、"no"；"y"、负数、0 未测，注释的容错规则无从校验。

## self_9

覆盖文件: core/test_jsonl_mode.cpp, core/test_llm_error.cpp, core/test_local_host_runtime.cpp, core/test_log_modules.cpp, core/test_math_tools.cpp

- [中] `agent/test/core/test_jsonl_mode.cpp:510` — 看到非法行的 WireError 后立刻断言 `stats().linesRead == 6`，传输线程可能还没读后面两行（空行、第二条输入），偶发失败；建议把该断言放进 waitFor（等 linesRead 到 6 或等两条 TurnResult 后再断言）。
- [中] `agent/test/core/test_jsonl_mode.cpp:437` — 直接改 `g_da_sim_delay_ms = 400`，靠 400ms 真实时间窗口断言第二条输入是 `Queued`；机器忙时第一轮可能先结束导致偶发失败（`startDaSimServer()` 会在下个用例开始时重置模拟器全局，跨用例污染风险低，主要是时间依赖）；建议改成等待可观察条件（如第一轮进入运行状态）而非固定延时。
- [中] `agent/test/core/test_math_tools.cpp:536` — 错误文案不匹配时只 `TEST_FAIL << ...`，但 `threw` 仍为 true，随后 `g_math_passed++` 且 `g_math_failed` 不增；`TestResult` 报告成功（TEST_FAIL 也不计数），等于断言失效；建议把文案匹配并入 `threw` 条件，不匹配时 `g_math_failed++`。
- [中] `agent/test/core/test_math_tools.cpp:680` — 找不到 `agentxx_math` 插件时只打 `TEST_INFO` 就跳过动态加载用例，插件缺失/加载失败都不会让测试失败；建议区分"确实未构建插件"（SKIP）与加载失败（FAIL）。
- [低] `agent/test/core/test_jsonl_mode.cpp:461` — `!c.messages.empty()` 断言后直接 `c.messages.front()`，空时崩溃而非断言失败；建议先判断再取值。
- [低] `agent/test/core/test_jsonl_mode.cpp:61` — `MemoryLines::takeOutput()` 返回整份 output 的拷贝且不清空，waitFor 每 10ms 轮询都复制全部输出，输出大时 O(n²)；建议按游标只取新增行。
- [低] `agent/test/core/test_jsonl_mode.cpp:266` — 断言 `line.find("\"type\":\"hello\"")`，依赖 JSON 紧凑格式；建议解码后断言消息类型。
- [低] `agent/test/core/test_jsonl_mode.cpp:531`（run_jsonl_mode_tests）— 入口没清零 `g_jl_passed/g_jl_failed`（其它模块都清零），同进程重复执行会累加；只影响重复跑。
- [低] `agent/test/core/test_llm_error.cpp:163` — `kind == Timeout || kind == Unknown` 的析取断言过松（两处），分类回归到其中一个也看不出；建议固定唯一期望值。
- [低] `agent/test/core/test_llm_error.cpp:248` — `second >= first` 只验证不退避为负增长，不能验证指数增长（抖动范围下几乎恒真）；建议对同 seed 断言明确的上下界。
- [低] `agent/test/core/test_llm_error.cpp` — 覆盖缺口：空串/纯空白文本分类、`retry-after` 为 0/负数/非数字均无用例。
- [低] `agent/test/core/test_local_host_runtime.cpp:258` — 用中文错误文案子串 `"附件条数"` 作断言，文案一改就失败；建议断言数量条件或错误码。
- [低] `agent/test/core/test_local_host_runtime.cpp:325` — `create(agent, nullptr, noEx)` 创建的 runtime 从未 start/stop 就析构，若它注册资源会留痕；建议显式 stop 或用局部作用域检查。
- [低] `agent/test/core/test_local_host_runtime.cpp` — 覆盖缺口：`parseUserInputJson` 未测 text 非字符串、attachments 元素缺字段、sizeBytes 恰等于上限的边界；模块入口未清 `g_srt_*` 计数器。
- [低] `agent/test/core/test_local_host_runtime.cpp:560` 附近 — 两个用例用 10 秒 deadline + 15ms 轮询跨线程读会话等答复，超时只说断言不等没有诊断信息；建议超时打印会话与 provider 状态。
- [低] `agent/test/core/test_log_modules.cpp:184` — 末尾无条件 `disableLogCapture()`，不恢复进入测试前的捕获状态（若此前已开启会一起关掉）；建议保存原状态再恢复。
- [低] `agent/test/core/test_log_modules.cpp:117` — 依赖 `recentLogLines()` 的 128 条上限，进程里其它线程写的日志可能挤掉断言目标行；建议用独立捕获 sink 或确认单线程。
- [低] `agent/test/core/test_log_modules.cpp` — 覆盖缺口：`applyLogModuleLevelSpec` 未测 `key = level`（等号两侧空格）与非法项后合法项混排时 invalid 列表完整内容。
- [低] `agent/test/core/test_math_tools.cpp:633` — `agentContext.lock()` 失败直接 `co_return`，用例静默通过而不报错；建议失败时记一次失败。

## self_10

覆盖文件: core/test_mcp.cpp, core/test_media_prepare.cpp, core/test_memgrowth.cpp, core/test_message_supplement.cpp, core/test_misc_fixes.cpp, core/test_network_timeout.cpp, core/test_observability.cpp

## test_mcp.cpp
- [高] `agent/test/core/test_mcp.cpp:85` — `test_mcp_version_negotiation_unit` 自己写了一个 `testNegotiate` 副本并只测这个副本，生产代码（`mcp_server.cpp` 的协商逻辑）怎么改测试都不会失败；建议删掉该用例，改由 `test_mcp_server_version_negotiation` 那类走 `server.runStdio()` 的用例覆盖，或把生产函数导出后直接测试。
- [中] `agent/test/core/test_mcp.cpp:625` 等 20 余处 — 每个 stdio 用例都手工 `std::cin.rdbuf(in.rdbuf())` / `std::cout.rdbuf(out.rdbuf())` 再改回，没有 RAII；`runStdio()` 抛异常或中途返回时标准流永远停在被替换的 stringstream 上，后面整个测试进程的 stdout 全丢。建议写一个守卫对象恢复 streambuf。
- [中] `agent/test/core/test_mcp.cpp:1003` — `test_mcp_server_lenient_parsing` 注释写“5 次请求都应成功”，断言却是 `contains("result") || contains("error")`，服务器把宽松请求判成错误也能通过；建议断言 result 存在（或明确每条的期望码）。
- [中] `agent/test/core/test_mcp.cpp:319` 等 ~15 处 — 启动服务端后重复 `for (i<100) sleep(10ms)` 等 port，再用阻塞 socket `for (i<100) sleep(20ms)` 等可连；第二个循环结束后不检查是否真的连上，失败时后续请求只会报难懂的连接错误。建议抽公共等待函数并在超时后 `TEST_FAIL` + 返回。
- [中] `agent/test/core/test_mcp.cpp:4149` — `run_mcp_tests` 用 `std::cout << " [mcp] ..."` 打进度，违反项目“不用 std::cout、用 XX_LOG”的约定，且不走 `--log-level` 过滤；入口也没有清零 `g_mcp_passed/g_mcp_failed`。建议改用 `TEST_INFO` 并清零计数。
- [中] `agent/test/core/test_mcp.cpp:685` — `test_mcp_server_2025_features` 第三段想验证“旧协议不下发 2025 字段”，实际注释承认“带上也无害”，断言只查工具名，协议版本门控等于没测；建议断言旧版本响应中不含 title/_meta 等新字段，或删掉该段的错误注释。
- [低] `agent/test/core/test_mcp.cpp:2318` — 注释写“读取应快速失败或返回空流，两者皆可”，断言却只接受 `failed == true`；空流会被判失败，与注释矛盾；建议按注释放宽或改正注释。
- [低] `agent/test/core/test_mcp.cpp:2724` 附近 — 多处直接 `responses[0]["result"][...]` 取字段（无 contains 判断），响应结构一变就抛 json 异常把测试进程带崩；建议先断言 contains 再取值。
- [低] `agent/test/core/test_mcp.cpp`（`test_mcp_client_http` 的 callTool 不存在工具段）— `hasDirectError || hasIsError` 析取断言过松；建议固定一种协议形态后精确断言。
- [低] `agent/test/core/test_mcp.cpp`（`test_mcp_client_stdio_subprocess` / `stdio_destructor`）— `g_testExecutablePath` 为空时只打 TEST_INFO 就返回，stdio 子进程覆盖静默消失；建议记 SKIP 或明确失败。
- [低] `agent/test/core/test_mcp.cpp`（客户端测超时段）— 慢工具在服务端 `std::this_thread::sleep_for(1500ms)` 阻塞唯一的 io 线程，300ms 超时依赖真实时间；负载高时可能不稳定；建议用可控的延迟/信号。

## test_network_timeout.cpp
- [中] `agent/test/core/test_network_timeout.cpp:495` — 整个模块入口用 `std::cout` 打 12 行进度，违反“不要用 std::cout”的约定，也不受 `--log-level` 过滤；建议改 `TEST_INFO`。
- [中] `agent/test/core/test_network_timeout.cpp:277` — `test_http_max_requests_per_connection` 注释说验证“2 次后服务器关闭连接”，但三次请求各自新建连接，断言只查 `has_value()`，把 limit 改成任意值测试都不会失败；建议用 keep-alive 复用同一连接发第 3 次并断言被断开/失败。
- [中] `agent/test/core/test_network_timeout.cpp`（`test_sse_writer_timeout_config`）— 只断言收到 "hello sse"，从未触发或断言 `sseWriteTimeout`；把该配置改成 1ms 也不会失败；建议补一个写端超时/关闭的断言或用例。
- [低] `agent/test/core/test_network_timeout.cpp`（`test_http_connect_timeout_total`、`test_ws_connect_timeout`）— 用 192.0.2.1:9999 连接并断言 `elapsed < 2s/3s`，在有防火墙/代理的环境会立刻拒绝而耗时接近 0，断言仍过但没测到超时；同时上界依赖真实时间，负载高时可能误报。
- [低] `agent/test/core/test_network_timeout.cpp`（`test_ws_recv_timeout_keeps_connection`）— 精确断言错误串 `"recv timeout"` / `"connection closed"`，改文案即失败。
- [低] `agent/test/core/test_network_timeout.cpp`（`run_network_timeout_tests`）— 入口未清零 `g_network_timeout_passed/failed`（同进程重复调用会累计）。
- [低] `agent/test/core/test_network_timeout.cpp`（`waitServerPort`）— 100×10ms 轮询等端口，失败白等 1s 且只返回 0；建议条件变量或事件通知。

## test_message_supplement.cpp
- [中] `agent/test/core/test_message_supplement.cpp:1167`（另 300、458 等处）— 直接改 `g_da_sim_*` 全局（`tool_calls_remaining`、`response_content`、`tool_calls`）；虽然下一次 `startDaSimServer()` 会重置这些全局，但同一用例内多个子步骤共用同一模拟器时状态会相互影响（例如先设 `tool_calls_remaining=2` 再复用），建议用局部辅助设置并恢复或每个用例单独起模拟器。
- [中] `agent/test/core/test_message_supplement.cpp:1226` — 十个用例被一个 `try/catch` 包在一起，任一用例抛异常后续用例全部跳过，只计一次失败；建议逐用例 try/catch。
- [低] `agent/test/core/test_message_supplement.cpp:490` — 注释写 slow “(2s 执行中)”，而 `SlowHangTool` 实际等 5 秒；`elapsedMs < 8000` 的上界也很松，最坏要跑 8 秒。
- [低] `agent/test/core/test_message_supplement.cpp`（`test_interrupt_auto_supplement`）— 未显式 `sim.stop()`（依赖析构），也未清 `g_da_sim_tool_calls`，与同文件 `test_cancel_auto_supplement` 的收尾方式不一致。
- [低] `agent/test/core/test_message_supplement.cpp:537` 附近 — 取消用例用 20ms 轮询 + 5s deadline 等待序列稳定，超时只给一个 `ok=false` 断言，缺少当时的消息转储。

## test_media_prepare.cpp
- [低] `agent/test/core/test_media_prepare.cpp`（`TempDir` 构造）— 目录名用 `steady_clock::now().time_since_epoch().count()`，同 tick 内建两个 TempDir 会共用目录并互相删除；建议加原子计数或用 `mkdtemp` 风格。
- [低] `agent/test/core/test_media_prepare.cpp`（`run_media_prepare_tests`）— 入口未清零 `g_mp_passed/g_mp_failed`；覆盖缺口：插件返回空 `std::optional`（无应答）、`action` 为非法字符串、附件类型不支持和 `maxBytes` 边界都没有用例。
- [低] `agent/test/core/test_media_prepare.cpp`（`test_prepare_plugin_answers`）— 只断言 `call.find("request") != end` 后访问 `call["request"]`，结构不符时 json 抛异常而非断言失败。
- [低] `agent/test/core/test_media_prepare.cpp`（注释编号）— 小节编号 3 / 3.5 重复，读起来不清楚顺序。

## test_memgrowth.cpp
- [中] `agent/test/core/test_memgrowth.cpp`（全文件）— 用 `std::printf` / `std::fprintf(stderr, ...)` 直接打进度（包括每轮 stderr 的 `[memgrow] turn ... begin/done`），违反项目“不要用 std::cout/std::cerr/fprintf、用 XX_LOG”的约定，测试默认输出会很吵；建议改 `TEST_INFO` 或受日志级别控制的输出。
- [中] `agent/test/core/test_memgrowth.cpp`（`runScenario`）— 直接改写 `g_da_sim_response_content` / `g_da_sim_prompt_tokens` / `g_da_sim_completion_tokens` 等模拟器全局（下次 `startDaSimServer()` 会重置，但同一场景内若外部已有设置会被覆盖）；另外 `g_da_sim_fail_count` / `g_da_sim_delay_ms` / `g_da_sim_tool_calls_remaining` 未在本函数重置（依赖 startDaSimServer 已重置），环境变量 MEM_* 只读不改，无大碍。
- [中] `agent/test/core/test_memgrowth.cpp`（`snapshotContainersOnAgentThread`、`runScenario` 跨线程段）— 在测试线程与 agent io 线程之间并发使用 `asio::experimental::channel` 收发；channel 不是线程安全的，存在数据竞争风险；建议改用 `asio::post` + promise 或明确只在单侧线程操作。
- [低] `agent/test/core/test_memgrowth.cpp:454` — 留了一个永不执行的占位循环（`for (int i = 1; ... && i < 0; ++i)`）和 `size_t lastLive = 0; (void)lastLive;`，属于死代码；建议删除。
- [低] `agent/test/core/test_memgrowth.cpp:228` — 注释说 CRT 堆快照“只在 Debug CRT 下可用”，但守卫用的是 `XX_IS_MSVC_D && defined(_DEBUG)`，在 Release 里 `_CrtMemCheckpoint` 是宏空实现的情况没被排除（项目规则要求平台宏用 XX_IS_*），建议与注释口径一致。

## test_misc_fixes.cpp
- [低] `agent/test/core/test_misc_fixes.cpp:74`（另 84、123、135）— 直接 `c.get(...).value()` 解引用 optional，取不到就抛 `bad_optional_access` 崩掉而不是断言失败；建议先断言 `has_value()`。
- [低] `agent/test/core/test_misc_fixes.cpp`（`test_lru_cache`）— 未覆盖 `put` 覆盖已有键时 `size()` 不变的新旧值比较（`test_lru_cache_more` 有）、`evict` 返回被删值等；属于覆盖缺口。
- [低] `agent/test/core/test_misc_fixes.cpp`（`test_router_more`）— `router.add("/x//y", ...)` 后 `get("/x/y")` 的断言只查 `hXY != nullptr`，没有断言命中的 path 或 handle；建议补上返回值比较。

## test_observability.cpp
- [中] `agent/test/core/test_observability.cpp:373` — 断言写成 `text.find("\"api_key_set\":true") != npos || text.find("api_key_set") != npos`，后一半把前一半变成恒真（只要出现字段名，值为 false 也通过）；建议只断言 `"api_key_set":true`。
- [低] `agent/test/core/test_observability.cpp`（`testDiagnosticsPackage` 收尾）— 临时目录删除重试 40 次×50ms，全部失败也不记录任何失败/清理提示；建议失败时 `TEST_INFO` 输出残留路径。
- [低] `agent/test/core/test_observability.cpp`（`testLogCapture`、`testLogCaptureDefaultCapacity`）— 依赖环形缓冲内容精确匹配（`lines[0]` 含 `line-2`），进程里若有其它线程写日志会挤掉目标行；建议在单线程状态下运行或过滤自己前缀后再断言。
- [低] `agent/test/core/test_observability.cpp:412` — `testObservability` 入口未清零 `g_ob_passed/g_ob_failed`；另 `testLogCapture` 直接 `disableLogCapture()` 关闭此前可能已开启的捕获，没有恢复原状态。

## self_11

覆盖文件: core/test_openai_provider.cpp, core/test_permission.cpp, core/test_persist_semantics.cpp, core/test_prompt_cache_prefix.cpp, core/test_prompt_sources.cpp, core/test_prompt_stability.cpp, core/test_provider_call_scope.cpp, core/test_race_guards.cpp

## test_openai_provider.cpp
- [高] `agent/test/core/test_openai_provider.cpp:1307`（至 1430 附近的 no_tags/unclosed/multiple_blocks/empty_block/only_think）— 这 6 个用例把 `extractThinkTags` 的解析循环整段抄进测试（`content.find(" thinking", pos)`…），只测了测试里的副本，生产函数改坏也不会失败；只有 `closed_then_unclosed`/`unclosed_direct` 两个真的调了 `OpenAIProvider::extractThinkTags`。建议全部改成调生产函数。
- [中] `agent/test/core/test_openai_provider.cpp:3624` — `test_custom_api_path` 的 mock 把同一处理函数同时挂到 `/chat/completions` 和 `/v1/chat/completions`，断言只查 `lastRequestBody` 的 model；即使 provider 忽略 `apiPath` 走默认路由也照样通过。建议给两个路由各自记录命中路径，或只保留自定义路由并断言请求到达。
- [中] `agent/test/core/test_openai_provider.cpp:1647` — `result.message.content.find("Hello") != npos || find("world")` 析取断言过松（后面的同名判断），固定文案下应断言完整文本 "Hello world"。
- [中] `agent/test/core/test_openai_provider.cpp:2847`（另 3099、5737）— 多个用例用真实时间窗口判定（流式增量 `spread >= 100ms`、读超时 `elapsed >= 1500ms`、取消耗时 `< 1500ms`），CPU 拥挤时可能偶发失败；建议放宽下限或用可观察状态代替时间差。
- [低] `agent/test/core/test_openai_provider.cpp:5840` — `run_openai_provider_tests` 用 `std::cout` 打 “Mock OpenAI server on port …”，违反“不要用 std::cout”的约定；建议改 `TEST_INFO`。
- [低] `agent/test/core/test_openai_provider.cpp:1702` — 注释写“非流式路径 id 为空字符串”，但下面的断言要求非空且以 `call_` 开头（已改为补齐），注释过期。
- [低] `agent/test/core/test_openai_provider.cpp:817` — `arr[0]` 未判空直接访问，`messages_to_json` 返回空数组会崩而不是断言失败。
- [低] `agent/test/core/test_openai_provider.cpp`（`MockOpenAIServer`）— `mode`、`sseChunks`、`customResponse`、`lastRequestBody` 等普通成员由测试线程写、服务线程读写，存在数据竞争（当前用例逐条发请求所以没暴露）；建议加锁或 `std::atomic`。
- [低] `agent/test/core/test_openai_provider.cpp`（`test_connect_timeout`）— 连 192.0.2.1:12345 只断言抛错且耗时 < 5s，没有断言错误类型/文本；环境立即拒绝时会很快返回但仍算通过（未真正验证超时）。

## test_permission.cpp
- [低] `agent/test/core/test_permission.cpp`（各 `describe().find("...")`）— 断言英文文案子串，文案改动会破坏测试；可接受但建议连同 reason 枚举一起只是辅助。
- [低] `agent/test/core/test_permission.cpp` — 覆盖缺口：只测了 Path 目标的复验，`check_paths` 多路径、Command/Prefix 目标、`explainTarget` 的隔离+规则组合没有用例。
- （其余用例判定/复验/隔离均测到具体值，未发现弱断言。）

## test_persist_semantics.cpp
- [低] `agent/test/core/test_persist_semantics.cpp`（`test_persist_levels`）— 依赖 `appendViewMessage`/`persistThrottled` 在真实节流窗口内被连续调用；若线程被抢占超过窗口，会多写一次导致 `counters.llm == 1` 之类断言失败（时间依赖）。
- [低] `agent/test/core/test_persist_semantics.cpp`（入口 `testPersistSemantics`）— 没有清零 `g_ps_passed/g_ps_failed`，与多数模块的写法不一致（重复执行会累计）。
- [低] `agent/test/core/test_persist_semantics.cpp`（`makeTempRoot`/`removeTempRoot`）— 目录名来自 steady_clock 计数（同 tick 冲突可能），删除重试 40 次失败后静默返回，没有残留提示。

## test_prompt_cache_prefix.cpp
- [中] `agent/test/core/test_prompt_cache_prefix.cpp`（`pumpIoUntil`）— 用 `io->run()` 轮询直到 done；若 done 后 io_context 还有未完成的定时器/工作，最后的 `io->run()` 会一直阻塞，进程可能挂死（无超时）。建议 `run_for` 加 deadline 或检查剩余工作。
- [中] `agent/test/core/test_prompt_cache_prefix.cpp`（压缩后 metrics 段）— `if (agent->agentContext->metrics) { XX_TEST_EXPECT_TRUE(compactions() >= 1); }`，metrics 为空时关键断言被静默跳过；建议先断言 metrics 非空。
- [低] `agent/test/core/test_prompt_cache_prefix.cpp` — 断言 `g_da_sim_last_cache_ratio >= 0.9` 与 `last_cached_tokens` 依赖模拟器的缓存估算细节，改模拟器实现/分词就可能需要调阈值；建议在注释里写明假设或把阈值定义成常量。
- [低] `agent/test/core/test_prompt_cache_prefix.cpp` — `removeTempRoot` 不报错即返回；`g_da_sim_response_content` 等模拟器全局覆盖后不恢复（下次 `startDaSimServer` 会重置）。

## test_prompt_sources.cpp
- [低] `agent/test/core/test_prompt_sources.cpp`（T1）— 先 `auto stats = registry.takeRefreshStats(); (void)stats;` 丢弃再取，属于摆设变量；建议删除。
- [低] `agent/test/core/test_prompt_sources.cpp` — 覆盖缺口：`PromptSource::timeout`（来源超时）没有用例（build 卡住或一直挂起），`perSession` + `refreshOnCompaction=false` 组合也未测。
- [低] `agent/test/core/test_prompt_sources.cpp`（入口）— 没有清零 `g_ps_*` 计数器，只靠增量返回。

## test_prompt_stability.cpp
- [低] `agent/test/core/test_prompt_stability.cpp:669` — `testPromptSectionOrder` 返回累计值 `TestResult{g_pr_passed, g_pr_failed}`（不是增量），而 `run_prompt_stability_tests` 返回增量，两者共用计数器；靠模块执行顺序才不出错。建议 sync 入口也用差值。
- [低] `agent/test/core/test_prompt_stability.cpp`（`test_refresh_after_compaction`）— `if (metrics) {...}` 包住指标断言（metrics 为空静默跳过）。
- [低] `agent/test/core/test_prompt_stability.cpp`（`test_dynamic_section_tail`）— 直接把 `TestDynamicSectionHandle` push 进 `handles` 并依赖其析构时 removeSource；若断言/异常导致提前退出，注册表里会留来源（用例进程内影响有限）。
- [低] `agent/test/core/test_prompt_stability.cpp`（`makeFixture`/`runOneTurn`）— `runOneTurn` 只等 TurnResult 计数增长，不检查结果是否失败；失败时后续断言依据可能是上一轮的 `g_da_sim_last_request`。
- [低] `agent/test/core/test_prompt_stability.cpp` — 重复 `#include "agentxx/agent/io/wire_protocol.h"` 两次。

## test_provider_call_scope.cpp
- [低] `agent/test/core/test_provider_call_scope.cpp` — 覆盖完整且断言具体；仅缺“markDone 后调用 token()->cancel()”与“子令牌先取消再 markDone”的顺序用例。

## test_race_guards.cpp
- [中] `agent/test/core/test_race_guards.cpp`（`test_parallel_reverse_completion_order`）— 用 100/80/60/40/20ms 睡眠制造“完成顺序完全相反”，但断言第一条完成记录必须是 `race_rev4`（20ms 那个）；线程调度抖动 >20ms 就偶发失败。建议用显式信号/屏障控制完成顺序。
- [中] `agent/test/core/test_race_guards.cpp`（`run_race_guard_tests`）— 5 个用例共用一个大 `try/catch`，一个用例抛异常后面的全部跳过；建议逐用例捕获。
- [中] `agent/test/core/test_race_guards.cpp`（`test_persist_throttle_vs_turn_end`）— 同 `test_persist_semantics`：依赖节流窗口内快速连续调用，若机器慢跨过窗口，写入次数变化但断言不检查次数（只查最终内容），风险较低但仍是时间依赖。
- [低] `agent/test/core/test_race_guards.cpp`（`TraceTool` 写 `trace_`）— 多个并行工具在同一个容器 push_back；若实现把工具调度到别的线程就是数据竞争，建议加锁或注明仅单线程运行。
- [低] `agent/test/core/test_race_guards.cpp`（`test_cancel_vs_tool_settlement` 收尾）— 等 `race_mid` 的结束记录用 300×10ms 轮询，超时也不报告；`race_mid` 的计时器 600ms 固定，属于时间依赖。
- [低] `agent/test/core/test_race_guards.cpp` — `removeTempRoot` 静默重试，失败不记录；`makeTempRoot` 用 steady_clock 计数命名。

## self_12

覆盖文件: core/test_regex.cpp, core/test_session_admin.cpp, core/test_session_schema.cpp

## test_regex.cpp
- [中] `agent/test/core/test_regex.cpp:381` — `test_regex_dot_not_match_newline` 里 `XX_TEST_EXPECT_TRUE(re->match("a\rc", results));` 被注释掉，`\r` 行为（hyperscan 默认是否匹配）实际没有验证；注释与断言不一致（上面注释写“匹配 \r”）。
- [低] `agent/test/core/test_regex.cpp:384` — `test_regex_empty_pattern` 只把 `match/remove/replace` 结果 `(void)` 丢弃，只验证“不崩”，不验证返回值的语义（空模式该不该匹配）；建议至少断言一个结果值或在注释里写明只做健壮性检查。
- [低] `agent/test/core/test_regex.cpp:497` — `TestResult testRegex()` 直接返回累计的 `g_regex_passed/g_regex_failed`，入口不重置计数器；与多数模块（返回增量）不一致，模块被重复调用时会重复计数。
- [低] `agent/test/core/test_regex.cpp:408` — `test_regex_escape_special` 之后 `re2.match("abc", results)` 时 `results` 里还留着上一个表达式的匹配结果（每次 match 是否清空 `results` 依赖实现）；测试没断言 `results` 被清空，用例无法暴露“不清空”的问题。

## test_session_admin.cpp
- [中] `agent/test/core/test_session_admin.cpp:392` — `test_rename_broadcast_to_other_clients`（名称近似，见 385 起）用 `co_await fx->ep->sleepFor(100ms)` 然后断言没有收到推送：靠固定等待时间做负向验证，慢机器上即使真推了也可能落在等待前（假通过），建议改成发一个哨兵消息并等它到达，再断言别名消息没到。
- [低] `agent/test/core/test_session_admin.cpp:404` — `run_session_admin_tests` 直接返回累计的 `g_sa_*`，未清零。
- [低] `agent/test/core/test_session_admin.cpp:96` — `removeTempRoot` 20×50ms 重试后静默返回，失败无日志。
- [低] `agent/test/core/test_session_admin.cpp:86` — `makeTempRoot` 用 steady_clock 计数生成目录名，同 tick 可能撞名。
- [低] `agent/test/core/test_session_admin.cpp:304,326,396` — 先 `removeTempRoot(fx->root)` 再让 fixture 析构（连接/端点还在）；Windows 上目录被占用，靠重试才删掉，用例顺序上建议先析构连接再删目录。

## test_session_schema.cpp
- [低] `agent/test/core/test_session_schema.cpp:341` — `(void)backupSize;` 未用变量（327 行取了备份文件大小），读起来像做了什么检查实际没有。
- [低] `agent/test/core/test_session_schema.cpp:371` 与 `421` — 两处小节注释都编号 “D2)”，后面的 `421` 应为 `D3)`（可读性）。
- [低] `agent/test/core/test_session_schema.cpp:329` — `sleep_for(30ms)` 后比较备份文件 `mtime`，时间窗口依赖；建议直接比 `last_write_time` 是否变化前先记录原值（对相等判断也稳妥）。
- [低] `agent/test/core/test_session_schema.cpp:692` — `testSessionSchema()` 返回累计的 `g_ss_*`，入口不重置计数器（与 regex/session_admin 相同）。
- [好] 该模块覆盖较全：新库建表、老库迁移、幂等、高版本拒绝、迁移中断回滚、v2→v3、用量记录、写租约、标题检索、消息序号；`removeTempRoot` 失败时有 `XX_LOGW`（比其它模块好）。

## self_12b

覆盖文件: core/test_rag_search_tools.cpp (1653 行)

说明: 测试经本地的 `RAGSearchTool`/`VectorStore` 薄转发调 `agentxx_rag_search/rag_search_impl.h`，点位覆盖广（切分、分隔符、结构、重叠、余弦相似度）。

## test_rag_search_tools.cpp
- [中] `agent/test/core/test_rag_search_tools.cpp:1066` — `test_chunks_whitespace_only` 调完 `splitTextToChunks` 直接 `g_rag_passed++`，没有任何断言（函数返回值丢弃），只验“不崩”；至少应断言返回块数/内容。
- [中] `agent/test/core/test_rag_search_tools.cpp:1104` — `test_fixed_length_overlap_zero` 用同一组参数 `splitByFixedLength(text, 10, 0.0)` 调两次再比较两次结果，恒真（名字说“overlap disabled”，实际没和未带 overlap 的结果比）；真正的比较在 `test_chunks_overlap_zero_disabled`（1318 行附近）。
- [中] `agent/test/core/test_rag_search_tools.cpp:1023` — `test_chunks_numbered_list` 断言 `result.size() >= 1`，几乎恒真；应检查列表项还在同一个块里或其他具体结果。
- [低] `agent/test/core/test_rag_search_tools.cpp:798,1340` — `test_chunks_default_config`、`test_chunks_overlap_default_config` 只断言 `result.size() >= 1`；`test_chunks_fallback_chain`、`test_chunks_overlap_all_modes` 只断言非空；`test_chunks_overlap_fixed_length` 只比块数；`test_structure_headings`/`test_structure_blockquote`/`test_structure_table`/`test_chunks_structural*`/`test_chunks_chinese_structural`/`test_chunks_overlap_structural` 只断言 `>= 2` / `>= 3`（可读性弱，实现退化容易漏）。
- [低] `agent/test/core/test_rag_search_tools.cpp:116,118,174,176,1183,1185,1241,1243` — 失败分支里用 `std::cout` 拼块内容（`for (auto& s : result) std::cout << ...`）；按约定应改用 `TEST_FAIL` 输出（文件头也 `#include <iostream>`）。
- [低] `agent/test/core/test_rag_search_tools.cpp:1536` — `run_rag_search_tools_tests` 的 `agentContext` 参数未使用（`(void)` 也没写，靠未命名参数或警告未开）；`TestResult{g_rag_passed, g_rag_failed}` 返回累计值，入口不清零；逐用例 `try/catch` 只捕 `std::exception`，取消/中断类异常会一路抛出去。
- [低] `agent/test/core/test_rag_search_tools.cpp:418`（`test_structure_single_paragraph`）与 420 附近 — 断言 `result.size() == 1 && result[0] == text`，结构切分对单段落文本原样返回，OK；但未覆盖“标题 + 空行 + 空标题”等边界（覆盖缺口，不作缺陷）。
- [低] `agent/test/core/test_rag_search_tools.cpp:1085` 附近（`test_fixed_length_overlap_utf8`）— 只断言块数 `>= 3`，未验证每块 ≤ 4 个 UTF-8 字符上限。
- [好] `cosineSimilarity` 9 个用例（含空、尺寸不一致、零向量、负值、部分重叠）断言具体数值，较完整。

## self_12c

覆盖文件: core/test_session_persistence.cpp (2133 行)

整体: 覆盖扎实（读写往返、分页、LRU、迁移、窗口化、节流、崩溃脏数据、析构线程安全、E2E 重启恢复）。问题集中在越界取下标与依赖时间/平台的断言。

## test_session_persistence.cpp
- [中] `agent/test/core/test_session_persistence.cpp:178,187,195` — `testViewMessagesRoundtrip` 在 `if (loaded.viewMessages.size() == msgs.size())` 判断块**之后**无保护地取 `loaded.viewMessages[2]` / `[3]` / `[5]`；恢复失败（size=0）时是越界读（UB/崩溃）而不是断言失败。应把这三段放进判断块里或先检查 size。
- [中] `agent/test/core/test_session_persistence.cpp:664-666,684` — `testSessionStoreIntegration` 断言 size==3 之后仍直接下标 `[0]`/`[1]`/`[2]`，且 `s3->viewWindow()[3]`（684）在只断言 size==4 之前未处在这个保护块内（顺序上断言失败后仍继续执行）；失败路径越界。E2E（1179-1198）同样：断言 size==4 后无 `if` 包裹直接下标 0..3。
- [中] `agent/test/core/test_session_persistence.cpp`（`testSessionDestructorThreadSafety` 与 `testPendingViewOpsIndexReplay`）— 依赖节流窗口：第一次 append 立刻写库后，第二次 append 必须落在节流窗口内才会进 `pendingViewOps_`；若机器卡顿跨过窗口（毫秒级窗口），`XX_TEST_EXPECT_FALSE(hookCalled)` 直接失败（时间依赖，风险低但存在）。
- [中] `agent/test/core/test_session_persistence.cpp:1498-1530`（`testStoreConnectionLruEviction`）— `countOpenFileDescriptors()` 仅在 Linux/Android 返回数字，Windows/macOS 返回 0，`if (fdBefore > 0 && fdAfter > 0)` 直接把 LRU 上限断言跳过；Windows 上这个用例实际上只验证“数据不丢”，不验证“连接被淘汰”。
- [低] `agent/test/core/test_session_persistence.cpp:1115,1116,1131,1253-1255` — E2E 直接改 `g_da_sim_response_content` / `g_da_sim_tool_calls` / `g_da_sim_reasoning_content` 全局，结束后不恢复；两个 E2E 都先 `startDaSimServer()`（会重置），本模块内无影响，但同进程其它模块若共用同一模拟器且不重新 start 会受影响（目前依赖模块执行顺序）。
- [低] `agent/test/core/test_session_persistence.cpp`（`run_session_persistence_tests` 同步部分 2077-2094）— 18 个同步用例直接调用、无 `try/catch`，任一用例抛异常（例如 `db.exec(...)` 抛错）会跳过其后全部用例；只有 E2E 走协程。
- [低] `agent/test/core/test_session_persistence.cpp:2115`（`io.run()`）— E2E 段在单独 `asio::io_context` 上 `io.run()`，没有超时/看门狗；模拟器或 agent 挂住时整个模块卡死（无法失败退出）。
- [低] `agent/test/core/test_session_persistence.cpp:1392-1394` — 脏数据注入的 `db.exec(...)` 若抛异常会中断模块（`SqliteDb::exec` 失败会抛）；注入语句本身没问题。
- [低] `agent/test/core/test_session_persistence.cpp:2078` — `testViewMessagesRoundtrip` 等多数用例返回 `TestResult{}` 而不是 `{g_sp_passed, g_sp_failed}`，入口才返回汇总；与返回增量的写法不同但不影响结果。
- [低] `agent/test/core/test_session_persistence.cpp:1496`（`testStoreConnectionLruEviction`）— 200 个会话逐个打开/关闭 sqlite，模块耗时明显；无断言依赖耗时，但会拖慢整体测试。
- [低] `agent/test/core/test_session_persistence.cpp`（`testSessionListPagination`）— 依赖 `title` 来自首条用户消息预览（`msg-t1`），标题生成规则改动会连带改测试；断言具体行为本身没问题。
- [好] `testViewWindowPaging` 的 Case 4 明确断言“读不到更早页时 collectViewRange 失败而不是返回不连续内容”，覆盖了降级行为。

## self_12d

覆盖文件: core/test_remote_agent.cpp (4186 行)

整体: 覆盖范围大（传输回环、握手/版本协商、重连与序号水位、分页同步、消息队列、多连接广播、附件、模型增删、AgentServer 多客户端）。问题主要是 `std::cout` 进度输出、大量固定 sleep 等待、以及模块级没有逐用例异常隔离。

## test_remote_agent.cpp
- [中] `agent/test/core/test_remote_agent.cpp:4070`（`run_remote_agent_tests`，共 36 处 `std::cout`）— 每个用例前用 `std::cout << "  [remote] ..." << std::endl` 打进度，违反“不用 std::cout 输出日志”的约定（会打乱 TUI 显示）；应改用 `TEST_INFO`/日志宏。文件也 `#include <iostream>`。
- [中] `agent/test/core/test_remote_agent.cpp:4070-4197` — 约 38 个协程用例顺序 `co_await`，无逐用例 `try/catch`；任一用例抛异常会跳过其后全部用例（且拿不到后续失败点）。
- [中] `agent/test/core/test_remote_agent.cpp:1393`（`test_remote_echo`）— 发 3 条输入后每次固定睡 200ms 再断言 `deltaCount == 3`：机器慢时第 3 条还没回来就失败；应用轮询等待（有超时）替代固定睡眠。
- [中] `agent/test/core/test_remote_agent.cpp:381`（`test_remote_client_handshake`）— 发用户输入后固定睡 500ms 再断言 `deltaCount > 0` / `turnResultCount > 0`；同样为固定睡眠等待（`test_remote_client_context_stats` 1225 行 300ms、`test_channel_client_integration` 100/300ms 同型）。
- [中] `agent/test/core/test_remote_agent.cpp:792`（`test_session_controller_grace`）— grace=200ms、睡 500ms 断言 `*done`；`test_session_controller_one_to_many`（2292）grace=400ms 睡 500ms 断言 `*turnCanceled`，余量只有 100ms，CPU 忙时可能偶发失败；建议轮询到状态变化或把余量拉大。
- [中] `agent/test/core/test_remote_agent.cpp:3054`（`test_session_controller_message_queue`）— 取消后固定睡 200ms 再断言 `countOf<WireTurnResult>() == 0`，这是负向断言（如果 turn 4 在 200ms 之后自动执行，用例已继续，测不出来）；负向验证改为“再等一轮哨兵事件到达后仍无 turn 4 结果”。
- [低] `agent/test/core/test_remote_agent.cpp:4119` 等 — 多个用例改全局模拟器变量 `g_da_sim_request_count`/`g_da_sim_response_content`/`g_da_sim_tool_calls`/`g_da_sim_fail_count`，不清回默认；依赖后续用例自己重新 `startDaSimServer()` 重置（当前顺序安全）。
- [低] `agent/test/core/test_remote_agent.cpp:3279,2812`（`test_add_model_config_via_wire`、`test_view_paging_with_store` 等）— 临时目录清理失败时静默（`remove_all(dataDir, ec)` 不看 ec；`test_view_paging_with_store` 重试 40 次后也不记日志）。
- [低] `agent/test/core/test_remote_agent.cpp:1942`（`test_remote_auth_timeout`）与 `test_session_controller_interrupt_timeout` — 断言耗时间隔 `elapsed >= 250ms && < 3000ms`，在负载极高时上限可能偶发超出（下限用于确认没被立刻判失败，合理；上限建议放宽）。
- [低] `agent/test/core/test_remote_agent.cpp:1225`（`test_remote_client_context_stats`）— `XX_TEST_EXPECT_TRUE(io->lastTps.load() > 12.0 && < 13.0)` 依赖浮点序列化精度（12.5 往返），一般没问题；其它计数断言精确。
- [低] `agent/test/core/test_remote_agent.cpp:2812`（`test_view_paging_with_store`）— `dataDir` 用 steady_clock 计数命名（同 tick 撞名可能），属常规写法；结束后 `co_return`。
- [低] `agent/test/core/test_remote_agent.cpp:3304` 附近 — `test_add_model_config_via_wire` 不调 `agent->init()`，只手工补模型注册表（注释已说明理由）；若后续端点路径要求 `init()`，用例会先崩在这里（依赖实现细节，可接受）。
- [低] `agent/test/core/test_remote_agent.cpp:1482`（`test_remote_concurrent_writes`）— 4 个线程直接并发调 `clientPtr->send`，验证的是 `ChannelAgentIOTransport::send` 的线程安全；若实现改成非线程安全，这是数据竞争（不是断言失败）；建议注释写明这是有意的并发调用。
- [好] `test_remote_reconnect_sync_watermark`（2160 附近）明确验证 sync 后去重序号按 `deltaSeq` 重置且旧序号增量被丢弃，断言具体到文本。
- [好] `test_agent_server_multi_client`（2549 附近）验证多连接并存与版本过高拒绝不影响其它连接。

## self_13

覆盖文件: core/test_session_sync.cpp, core/test_settings_db.cpp, core/test_share_store.cpp, core/test_shutdown_stages.cpp, core/test_startup_check.cpp, core/test_storage_consistency.cpp, core/test_string_tools.cpp, core/test_string_util.cpp, core/test_subagent_bus.cpp, core/test_subagent_tool.cpp, core/test_summarization.cpp, core/test_test_modules.cpp, core/test_toolcall_parallel.cpp, core/test_training.cpp, core/test_ui_items.cpp

## test_session_sync.cpp
- [中] `agent/test/core/test_session_sync.cpp:429,448` — `test_auto_title_push` 用 `co_await waitFor([]{ return false; }, 400)` 固定等待后断言“没有重复标题”（负向断言）；如果重复标题晚到 400ms 之后用例已经继续，测不出来。建议用一个哨兵事件（再跑一轮并等该轮统计到达）再断言标题数不变。
- [低] `agent/test/core/test_session_sync.cpp:458`（`run_session_sync_tests`）— 未清零 `g_sy_passed/g_sy_failed`，返回累计值；4 个用例无逐用例 `try/catch`。
- [低] `agent/test/core/test_session_sync.cpp:182`（`removeTempRoot`）— 40×50ms 重试后静默返回，无日志。
- [低] `agent/test/core/test_session_sync.cpp:202`（`makeFixture`）— 改全局模拟器变量（`g_da_sim_response_content` 等），下次 `startDaSimServer()` 重置；用例间顺序依赖。
- [低] `agent/test/core/test_session_sync.cpp:301` 附近（`test_incremental_replay` ⑤）— 用 `waitFor(..., 300)` 超时来断言“没有 Sync 快照”（负向断言，超时即通过；与实现一样依赖延迟）。

## test_settings_db.cpp
- [中] `agent/test/core/test_settings_db.cpp:240,248`（`testDefaultPath`）— 构造了默认路径的 `SettingsDb()` 和 `SettingsDb(getGlobalSettingsDbPath("/tmp/custom-data"))`：`SettingsDb` 构造会 `create_directories` + `open` 真库，用例往开发者本机真实数据目录（`~/.agentxx/sqlite/global.db`）和当前盘根 `/tmp/custom-data/sqlite` 里建库；应改成只算路径或放临时目录。
- [低] `agent/test/core/test_settings_db.cpp:98,135,231` — `fs::remove_all(root)` 不带 ec，Windows 上删除失败会抛 `filesystem_error` 直接中断模块。
- [低] `agent/test/core/test_settings_db.cpp` — `makeTempRoot` 用 steady_clock 计数命名；`testKvRoundtrip` 等未用 delta 计数，靠入口 `g_sdb_*` 清零（有清零，OK）。

## test_share_store.cpp
- [中] `agent/test/core/test_share_store.cpp`（多处 `e.what()` 子串断言）— 断言英文错误文案（`"not found"`、``"`opt` is invalid"``、`"renamed"`、`"scope"`、`"not a valid"`、`"out of range"`），文案改动即坏测试；建议同时断言原因码或改断言关键片段为共享常量。
- [低] `agent/test/core/test_share_store.cpp:70` 附近（`insertThenGet`）— `Json::parse(ins).value<size_t>("id", 0)`：如果 `new` 返回意外内容会得到 id=0，随后 `get` 抛 `invalid_argument`（没有 try/catch 包裹）中断整个模块。
- [低] `agent/test/core/test_share_store.cpp`（`run_share_store_tests`）— 入口清零（好），但整个函数无外层 try/catch；`ctx->store.reset(); sessions.reset();` 后删目录（顺序正确）。
- [好] schema 描述、`offset/limit` 切片、`id` 字符串形态、命名空间句柄、`offloadShareStoreIfOversized` 提示文案（含行号区间）都有精确断言。

## test_shutdown_stages.cpp
- [中] `agent/test/core/test_shutdown_stages.cpp:323,343`（`test_shutdown_does_not_wait_turn`）— `g_da_sim_delay_ms = 1200` 后用 `costMs < 900` 做时间断言；机器慢时 `shutdownAsync` 超过 900ms 会误报。更严重的是若中途失败/抛异常，全局 `g_da_sim_delay_ms` 不会复位（只在末尾复位），会影响后面用例。
- [中] `agent/test/core/test_shutdown_stages.cpp`（`testTaskScopeSemantics`）— 用 `io.run_for(50ms/20ms/60ms/300ms)` 固定时间等待协程，`awaitIdle(20ms)` 返回 false 依赖“stubborn 任务睡 200ms”，时间余量不大；实际是定时器驱动的测试，建议后续改成可控计时器或放宽。
- [低] `agent/test/core/test_shutdown_stages.cpp:118`（`makeTempRoot`/`removeTempRoot`）— 与其它模块重复实现，删目录失败静默。
- [低] `agent/test/core/test_shutdown_stages.cpp`（`run_shutdown_stage_tests`）— 用 delta 计数（好），无逐用例 try/catch。
- [低] `agent/test/core/test_shutdown_stages.cpp:300` 附近（`test_stages_input_stop_and_flush`）— 依赖会话库固定子路径 `root + "/sqlite/sessions"`，布局改变会破坏用例。

## test_startup_check.cpp
- [好] 用自定义 `WarnCaptureSink` 捕日志、`missingPluginPath` 不建文件、delta 计数、`removeSink` 收尾；未发现问题。
- [低] `agent/test/core/test_startup_check.cpp`（`WarnCaptureSink::lines`）— `lines` 无锁；当前 `pump()` 在用例线程执行（单线程）所以安全，若日志调度换成后台线程就是数据竞争（可加锁或在注释里写明假设）。

## test_storage_consistency.cpp
- [好] 共享契约 `runKvContract` 三个后端复用，语义与差异写进断言/注释；delta 计数。
- [低] `agent/test/core/test_storage_consistency.cpp`（`runKvContract` ⑥）— `failureVisibleOnReadBack == false` 分支目前无后端走（三个后端都是 true），属未覆盖分支；将来新增后端才会用到。
- [低] `agent/test/core/test_storage_consistency.cpp` — `ForeignWriterLock` 拿不到锁时抛 `std::runtime_error`（夹具失效），无 try/catch 会中断模块（可接受）。

## test_string_tools.cpp
- [中] `agent/test/core/test_string_tools.cpp:87,165,192,219,246` — 5 个“抛异常”用例：捕获到异常后若文案不匹配只打 `TEST_FAIL` 但**不增加 `g_st_failed`**，随后仍执行 `g_st_passed++`。文案错也计通过（断言实际失效）。应把不匹配计入失败或直接 `XX_TEST_EXPECT_TRUE(found)`。
- [低] `agent/test/core/test_string_tools.cpp`（`StringHtml2MarkdownTool`/`StringRegexpTool` 适配）— `get_definition()` 返回测试里写死的定义，只验证了 stub 名字，未验证插件真实 schema（插件定义无覆盖）。
- [低] `agent/test/core/test_string_tools.cpp:430`（`run_string_tools_tests`）— 返回累计 `TestResult{g_st_passed, g_st_failed}`，入口不清零；逐用例 `try/catch`（好）。
- [低] `agent/test/core/test_string_tools.cpp` 中错误文案子串断言（同 share_store）。
- [低] `agent/test/core/test_string_tools.cpp:381`（`test_regexp_replace_multi_patterns`）— `count >= 2` 过松（期望恰为 2）。
- [低] `agent/test/core/test_string_tools.cpp:4` `#include <iostream>` 未使用。

## test_string_util.cpp
- [好] 纯函数、无时间/全局依赖（`test_compareExtend_pinyin` 设置并在末尾恢复全局 `s_pinyinCallback`），入口清零计数器。
- [低] `agent/test/core/test_string_util.cpp:42,44` — 两条注释掉的 `shiftCompareExtend` 断言（其中一条已移到 pinyin 用例）；建议删除或说明为何保留。
- [低] `agent/test/core/test_string_util.cpp`（`test_convertCharset` 混合输出段）— `if (!ok) ... else ...` 接受两种结果（文档化行为），不算缺陷但断言弱。
- [低] `agent/test/core/test_string_util.cpp`（`test_toCurrentSystemStandardPath`）— 平台分支 `#if XX_IS_WIN_D`，Windows 上只验证分隔符没验证盘符映射（覆盖不对称）。

## test_subagent_bus.cpp
- [中] `agent/test/core/test_subagent_bus.cpp:234`（`run_subagent_bus_tests`）— 5 个用例包在**一个** try/catch 里，任一抛异常后面全部跳过；应逐用例捕获。
- [低] `agent/test/core/test_subagent_bus.cpp`（`test_subagent_progress_events`）— 订阅回调写普通 `std::string lastToken/lastSubagentId`，若总线改成跨线程投递就是数据竞争；`tokenCount` 是 atomic（不一致）。
- [低] `agent/test/core/test_subagent_bus.cpp`（`test_subagent_bus_timeout`）— 服务端定时器 1s 在 200ms 超时后仍 pending，依赖 io_context 析构取消（可接受）。

## test_subagent_tool.cpp
- [低] `agent/test/core/test_subagent_tool.cpp`（S2/S5）— 依赖错误文案子串（"`subagent` is empty"、"not one of [alpha,beta]"、"AgentContext not available"），文案改动即失败。
- [低] `agent/test/core/test_subagent_tool.cpp:500` 附近（S4）— `try { ... } catch (NodeInterrupt&) {}` 空 catch：若改为抛出其它异常类型会直接冒出中断模块。
- [低] `agent/test/core/test_subagent_tool.cpp`（`run_subagent_tool_tests`）— 巨大单函数，无逐用例 try/catch；入口清零（好）。
- [低] `agent/test/core/test_subagent_tool.cpp`（S3/S4）— 直接访问 `tool->subAgentList`（公有成员），测试与实现内部结构耦合。

## test_summarization.cpp
- [中] `agent/test/core/test_summarization.cpp:1133,1920`（T4、T22）— `XX_TEST_EXPECT_TRUE(!env->ctx->store || (...))`：`SummarizationTestEnv` 从未给 `ctx->store` 赋值（全文只有这两处读它），条件短路恒真，这两条“不写 share store”断言实际没验证任何东西。应给 env 装上 `ValueStore` 再断言 lastId()==0。
- [中] `agent/test/core/test_summarization.cpp:118,1647,2148` — 函数内 `static asio::io_context s_ioCtx;`：多次出现，进程内共享、永不 stop/restart；只是给 EventBus 提供 executor，但作为可变静态状态（不同用例的 EventBus 共享同一个 io_context）属跨用例共享全局（与插件/可重入约定不一致，测试内可接受但应集中一处）。
- [低] `agent/test/core/test_summarization.cpp`（小节编号）— `T19`（1765 与 2074）、`T20`（1775、1817、2142）、`T21`（1851、2247）、`T22`（1880、2297）、`T23`（1928、2352）重复使用同一编号，注释序号无法唯一定位用例（可读性）。
- [低] `agent/test/core/test_summarization.cpp:340`（`run_summarization_tests`）— 单个 2000 行的函数顺序执行 ~50 个场景，无逐场景 try/catch；任一未知异常中断后面全部断言。
- [低] `agent/test/core/test_summarization.cpp`（T5/T10/T13）— 断言精确 token 数字（29、10、9…），依赖 `asciiCharsPerToken=4.0`、`extraTokensPerMessage=3.0` 与角色文本长度；改默认系数就要改一批用例（可读性/维护成本，非错误）。
- [低] `agent/test/core/test_summarization.cpp`（T17、T20）— 自己再声明 `static asio::io_context s_ioCtx;`（1647、2148）与 env 内的重复；同一函数里并存多份“隐式全局”。
- [好] T11/T13/T15/T20/T21/T22 覆盖了同上下文压缩、thinking 保留、提示消息复用、用量改写、冷却期行为等语义并断言到具体文本/flags。

## test_test_modules.cpp
- [低] `agent/test/core/test_test_modules.cpp:124`（`testTestModules`）— 未清零 `g_tm_*`（同多数模块）；生成物比对依赖 `sourceRootDir()`，从非源码目录运行会定位不到。
- [好] 有扫描量下限 `>= 120` 与重名检查，防止清单宏失效时“零模块全通过”。

## test_toolcall_parallel.cpp
- [低] `agent/test/core/test_toolcall_parallel.cpp:666`（`run_toolcall_parallel_tests`）— 5 个用例包在一个 try/catch；入口清零 `g_tp_*`（好）。
- [低] `agent/test/core/test_toolcall_parallel.cpp:230` 附近（T1）— `maxConcurrentOf(trace) == 3`、`bEnd <= cEnd`、`cEnd < aEnd` 依赖 80/10/40ms 定时器与单 io 线程调度；极端调度抖动下可能偶发失败（低概率）。
- [低] `agent/test/core/test_toolcall_parallel.cpp`（T5 取消用例）— 依赖 30ms/800ms 定时器和轮询（5s 上限）；注释里说明了等待慢工具结束避免 ASan UAF，属必要的时间耦合。
- [好] T6 对 `[Error: ...]` 文案与 `extra.status` 做了精确断言。

## test_training.cpp
- [中] `agent/test/core/test_training.cpp:118`（`testLoadTestCasesFromFile`）— 固定文件名 `temp_directory_path() / "agentxx_training_test_cases.json"`（不唯一）：并发跑两份测试或上次残留会互相影响；`fs::remove` 失败会抛异常，且写入与删除之间失败会留下脏文件。应用唯一临时目录 + RAII 清理。
- [低] `agent/test/core/test_training.cpp:253`（`testTraining`）— 入口不清零 `g_training_*`（先构造 `TestResult` 再跑再覆盖，冗余）；其余用例断言具体值。

## test_ui_items.cpp
- [低] `agent/test/core/test_ui_items.cpp:449`（`testUiItems`）— 未清零 `g_ui_items_*`，多处精确断言描述层 kind 字符串（与描述层耦合，属预期）。
- [低] `agent/test/core/test_ui_items.cpp` — 无异常隔离；纯函数测试，无时间/全局依赖，风险低。

## self_14

覆盖文件: core/test_usage_ledger.cpp, core/test_worktree.cpp, core/test_writer_lease.cpp, core/test_view_replica.cpp, core/test_util_misc.cpp, core/test_ui_kit.cpp, core/test_web_search_tools.cpp, core/test_wire_schema.cpp, core/test_websocket.cpp, core/test_wire_roundtrip.cpp, fixtures/llm_simulator.cpp, fixtures/foreign_writer_lock.cpp, fixtures/fake_provider.cpp, fixtures/http_recorder.cpp, fixtures/endpoint_fixture.cpp

## test_usage_ledger.cpp
- [中] `agent/test/core/test_usage_ledger.cpp`（多处 `if (sess && sess->contextStats)` 条件断言）— 条件不成立时整段断言被静默跳过（该用例仍计通过）；应按 `XX_TEST_EXPECT_TRUE(sess != nullptr)` 再断言。
- [低] `agent/test/core/test_usage_ledger.cpp`（`run_usage_ledger_tests`）— 未清零 `g_ul_passed/g_ul_failed`，返回累计值。
- [低] `agent/test/core/test_usage_ledger.cpp`（`g_da_sim_fail_count = 5` + `llmMaxRetry = 0`）— 重试次数断言只写 `>= 1`，模拟器设 5 次失败没有体现；可断言精确次数。
- [低] 模拟器 `DaSimServer` 未显式 `stop()`（靠析构停），失败路径（抛异常）时清理顺序依赖对象析构。

## test_worktree.cpp
- [中] `agent/test/core/test_worktree.cpp`（`static std::mt19937 rng{std::random_device{}()}`）— 临时目录名随机，失败现场难以复现；建议加固定前缀 + 失败时打印路径。
- [低] 依赖真实 `git`：`TEST_SKIP` 不计入任何计数（跳过数不可见）；`rmRf` 忽略错误；`symbolic-ref` / `config` 返回值未检查。
- [低] `run_worktree_tests` 未清零 `g_wt_*`；整段生命周期被一个 `catch` 包住（好），但失败时后续用例全跳过。
- [好] 用真实 git 仓库验证 worktree 增删与分支语义，`catch` 包住整段以避免进程退出。

## test_writer_lease.cpp
- [中] `agent/test/core/test_writer_lease.cpp`（`osLockHeld`）— Windows 分支对 `CreateFileW` 返回 `INVALID_HANDLE_VALUE` 一律当作“已加锁”，文件不存在也被判为 locked；用例若要验证“没锁住”会误判。应按 GetLastError 区分 ERROR_SHARING_VIOLATION 与 ERROR_FILE_NOT_FOUND。
- [低] `run_writer_lease_tests` 未清零 `g_wl_*`。
- [好] 用 OS 原生文件锁（`ForeignWriterLock`）验证互斥，不靠进程内标志。

## test_view_replica.cpp
- [好] 计数清零、无固定 sleep、断言清晰；未发现问题。

## test_util_misc.cpp
- [中] `agent/test/core/test_util_misc.cpp`（`test_stream_throttle_debounce`）— 真实 `sleep` 1100ms / 100ms / 150ms / 100ms，Debounce 只留 50ms 余量，机器负载高时易 flaky。建议修改为可注入时钟或放大余量。
- [低] `agent/test/core/test_util_misc.cpp`（`test_system_utils_concurrent_cache`）— 8 线程 × 64 迭代的“尽力而为”并发测试，没有强制并发的同步点，覆盖力弱。
- [低] `agent/test/core/test_util_misc.cpp`（`test_async_file_io_support`）— 修改全局探测状态后恢复，若中途失败全局状态不复原（模块后续用例受影响）。
- [好] `testUtilMisc` 入口清零计数。

## test_ui_kit.cpp
- [中] `agent/test/core/test_ui_kit.cpp`（`findItem(plain, "Column")->children`）— 未判空直接解引用，生成物缺少组件时程序崩溃而不是用例失败。
- [低] `agent/test/core/test_ui_kit.cpp`（`checkGeneratedKitConsistency`）— 依赖 `sourceRootDir()` 定位源文件，找不到时打 `TEST_SKIP` 不计数（在 build 目录跑测试可能整块跳过）；靠字符串扫描生成头/JS，生成器输出格式小改即坏测试。
- [低] `run_ui_kit_tests` 未清零 `g_ui_kit_*`。

## test_web_search_tools.cpp
- [中] `agent/test/core/test_web_search_tools.cpp`（`test_web_search_empty_query`、`test_web_fetch_url_empty_url`、`test_web_fetch_invalid_format` 等）— 与 `test_string_tools.cpp` 同样的写法：捕获异常后错误文案不匹配只打 `TEST_FAIL`，不增加 `g_ws_failed`，随后仍 `g_ws_passed++`；文案改坏也计通过。
- [中] `agent/test/core/test_web_search_tools.cpp`（`test_web_fetch_url_default_timeout`）— 外层 `if` 没有 `else`，进入条件变化时用例不计数（静默通过）。
- [低] `agent/test/core/test_web_search_tools.cpp` — `result.find("\"error\"") == npos` 弱断言；`catch (...) {}` 吞解析异常；`TestResult{g_ws_passed, g_ws_failed}` 入口未清零（累计返回）。
- [低] 本地 HTTP server 线程 + 100 × 10ms 启动轮询；端口 0 失败时未报具体原因。

## test_wire_schema.cpp
- [好] 每个 Wire 变体一条示例 + 覆盖度校验 + 与生成物比对；计数清零；设计好。
- [低] `schemaPath()/docPath()` 找不到文件时静默返回空并跳过检查（生成物不同步时可能整块不跑）。

## test_websocket.cpp
- [中] `agent/test/core/test_websocket.cpp`（`test_ws_client_disconnect` 的 `serverDetectedClose`）— 普通 `bool` 在服务端线程写、用例线程读，属数据竞争；应改 `std::atomic<bool>`。
- [中] `agent/test/core/test_websocket.cpp`（`test_ws_connect_refused`）— 硬编码端口 19999，若被占用或系统临时端口范围覆盖会误判。
- [低] `run_websocket_tests` 约 24 处 `std::cout` 打进度（含 `#include <iostream>`）；GUIDE 规定测试用 `XX_LOG*` 或计数宏。
- [低] 17 处重复“起 server + 100×10ms 轮询”样板；多处固定 `wsSleep(200/100ms)`；无逐用例 `try/catch`，抛异常后余下用例全跳过。
- [低] 断言超时错误文案子串；`g_websocket` 入口未清零（累计返回）。
- [好] IPv6 先探测可用性再跑（不硬假定）。

## test_wire_roundtrip.cpp
- [好] 计数清零、无时间依赖、断言具体字段；未发现问题。

## fixtures/llm_simulator.cpp
- [好] 加锁的 `DaSimValue` + `daSimMutex()`；`startDaSimServer()` 在锁内重置全局并 `clearConnectionPool()`；记录请求先于 `request_count++`（有注释说明）。
- [低] `g_da_sim_prev_for_cache` 是 static 全局（跨用例残留）；批复全局清空只在 `remaining < 0` 分支执行（`startDaSimServer()` 重置依赖此机制）。

## fixtures/foreign_writer_lock.cpp
- [好] Windows 用 `CreateFileW` 不共享（OPEN_ALWAYS），POSIX 用 `flock` 非阻塞；析构释放。无问题。

## fixtures/fake_provider.cpp
- [好] 协程内 `shared_from_this()` 保活有注释；`waitInterruptible` 用 10ms 轮询可取消；分块按 UTF-8 边界对齐。
- [低] `requestAt` 越界 `throw std::out_of_range`（用例若未用 try 包住会中断模块）；`reset()` 不重置 `script_` 以外…实际都重置了（好）。

## fixtures/http_recorder.cpp
- [好] 请求头白名单 + 凭据只记存在标记 + 正文脱敏（`redactSecrets`）；回放逐条核对 method/path/digest 并记录 mismatches。
- [低] `HttpPlayer::setup` 的 handler 没 `co_await` 直接调 `self->handle(req, resp)`（同步函数，OK）；`startServerInThread` 200×10ms 轮询，失败返回 0 时未说明原因。
- [低] recorder/player 的 `setup()` 捕获 `this` 到共享 handler，`stop()` 顺序（先 stop server 再 join）正确。

## fixtures/endpoint_fixture.cpp
- [好] `send()` 用 `poll_one()` 推进而不是 `run_for(1ms)`，并有注释解释；`waitForMsg` / `waitUntil` 有超时；`close()` 回收对端接收协程避免 io_context 卡住。
- [低] `send()` 里 `while (agent_->ioCtx->poll_one() > 0) {}` 在连续事件很多时会长时间阻塞用例线程，且没有上界；正常。
- [低] `attachTransport` 用 `asio::detached` 启动 `serveTransport`，异常会被 detached 吞（与主程序同行为，可接受）。

## self_15

覆盖文件: plugin/test_codegraph_tools.cpp, plugin/test_cpu_gpu_use.cpp, plugin/test_ggml_runtime.cpp, plugin/test_client_plugins.cpp

## test_codegraph_tools.cpp
- [中] `agent/test/plugin/test_codegraph_tools.cpp`（`run_codegraph_tools_tests`）— 依赖后台 warmup 线程 2s 延迟 + 文件系统索引, 三个断言各轮询最多 20s (`kWaitTimeoutMs`), 超时只在 stderr `fprintf` 后继续断言失败；整模块最短耗时 ~2s, 机器慢时偶发失败会把插件索引写成索引未完成。属于外部插件集成测试, 可接受但应标注慢用例。
- [低] `create_temp_project` 走 `g_temp_project_counter` (每进程从 0 起) + 固定目录名 `codegraph_plugin_test_<idx>`, 并发跑两个测试进程会互相删目录。
- [低] 注释写"8 个工具全部注册"但列表只有 5 个名字 (`search/context/callers/callees/path`), 注释与代码不一致。
- [低] `context` / `callers` / `callees` / `path` 的断言都写成 `"...(" 出现 || "error:" 出现` — 出错也算通过（弱断言）。
- [低] 未遍历 `tmp_data_dir` 的删除结果 (`fs::remove_all(tmp_data_dir, ec)` 忽略 ec)；`cleanup_temp_project` 吞异常。
- [好] 入口清零计数；插件路径校验目录里真存在动态库/脚本；`pluginDirReady` 思路在别处复用。

## test_cpu_gpu_use.cpp
- [中] `agent/test/plugin/test_cpu_gpu_use.cpp`（能力 `agentxx.system_usage` 段）— `if (!payload.empty()) { ... }`：能力返回空正文（OP_OK 但无载荷）时整段字段断言静默跳过，用例仍算通过。
- [中] `findSystemMonitorPluginPath` 在 Linux 分支用 `read_symlink("/proc/self/exe")` 手工实现（与 `agent::executableDir()` 重复），Windows 分支又是一份 `GetModuleFileNameW` 实现；三平台各写一套, 容易改漏。
- [低] `XX_TEST_EXPECT_TRUE(elapsed < 5000)` / 循环 3 次 load/unload 耗时断言受机器负载影响；等待 spawn 注册用 100×10ms 轮询。
- [低] `TEST_FAIL << ...` 直接写（未走 `XX_TEST_EXPECT_*`），有的分支手工 `g_cpu_failed++`、有的没有（`err.data` 分支未加计数, 只打日志）。
- [好] 卸载回收循环（3 次）覆盖协程帧悬挂；GPU 条目字段有平台条件断言（Linux 不要求显存总量）。

## test_ggml_runtime.cpp
- [好] 本文件自己提供 `GgmlEnv` 测试替身（不链接真实 ggml），`FakeEngines` 记录每次加载的 context 值并可用 gate 阻塞；入口清零。
- [中] `testModelPoolConcurrentAcquire` 用 `std::this_thread::sleep_for(50ms)` 等线程 2 完成"没能加载第二份"；断言 `fake.llmContexts.size() == 1` 在慢机器上若 t2 还没跑到 acquire 也成立（恒真风险），且没等 t2 真正进入等待；应改为在 t2 进入后由 gate 释放。
- [中] `testEstimateModelBytes` 用固定目录 `fs::temp_directory_path() / "agentxx-ggml-runtime-test"`：并发测试进程共用一个目录。
- [低] `waitUntil` 用 2ms 轮询 + 5s 上限；`testTaskQueueWaitRemovesPending` 的 30ms 排队超时断言 (`timedOut.canceled`, `pending == 0`) 对调度有隐含依赖。
- [低] 多处 `if (x != nullptr) { ... }` 保护（用 `XX_TEST_EXPECT_TRUE` 前先判空，好）；错误文案子串断言 `"timed out"`。
- [好] 不依赖真实模型文件；`PanelSnapshot` 编码/解码 round-trip 与 `panelItemsOf` 都有断言。

## test_client_plugins.cpp
- [高] `agent/test/plugin/test_client_plugins.cpp`（约 8300 行单个 `run_client_plugin_tests()` 协程）— 全部 40 余段用例串在一个协程里, 没有任何逐段 try/catch：任一处 `Json::parse`（如 `parse(adapter->lastOverlayPayload())`）/ 插件加载失败抛异常, 后面 30 多个段的断言全部不执行, 报告的失败数只有 1。
- [中] `agent/test/plugin/test_client_plugins.cpp`（`g_toolRowContexts` 全局 `std::vector<std::string>`，在 `testToolRowGenerate` 插件线程写、在 36 段用例线程读写）— 无锁跨线程访问；只在 36 段开头 `clear()`, 靠"等缓存写入"间接同步, 属数据竞争隐患。
- [中] `agent/test/plugin/test_client_plugins.cpp`（35 段 `bad` 失败生成用例）— `co_await waitUntil([&]() { return badProbe->calls.load() + 0 >= 0; }, 200); (void)tried;` 是恒真占位等待（立即返回）; 之后只 `sleepMs(80)` 再断言 `!hasResult`, 失败路径几乎没有确定性等待。
- [中] `agent/test/plugin/test_client_plugins.cpp`（33 段定时器合并用例）— 依赖真实时钟：1500ms 窗口、回调阻塞 370ms、`ticks >= 4`、burst 阈值 20ms；注释已承认负载高会抖, 并行构建/其它用例同跑时易 flaky。
- [中] `agent/test/plugin/test_client_plugins.cpp`（30 段定时器用例）— 固定 sleep 200/120/400/150ms 后断言精确 tick 数（`XX_TEST_EXPECT_EQ(counter.ticks, 3)` 等）, 机器负载高时定时器回调可能被推迟而失败。
- [中] `agent/test/plugin/test_client_plugins.cpp`（35 段 `follow:false` / 未引用内容用例、22 段 overlay 用例）— 多处 `co_await sleepMs(20/30/80)` 之后的负向断言（`contentUpdated()` / `overlayUpdateCount()` 不变）, 属于"睡一小段看没变化"的时序断言。
- [中] `agent/test/plugin/test_client_plugins.cpp`（26 段 start 失败回滚）— 整段被 `#ifdef AGENTXX_TEST_CLIENT_START_FAIL_PLUGIN_PATH` 包住, 宏没定义时走 `#else // 跳过`：不打印 `TEST_SKIP` 也不计数（静默跳过）。
- [低] `agent/test/plugin/test_client_plugins.cpp`（23/24 段 `runLocal` / `drainIo`）— 自建 `asio::io_context` 用 `sleep_for(1ms)` / `200µs` 忙等 2000 轮 × 8 轮驱动, 纯靠时间推动协程完成。
- [低] `agent/test/plugin/test_client_plugins.cpp`（34/34b 段 JS 插件）— 断言 JS 脚本产出的 toast 文案（`"hello from JS"`、`"cleanup: binds="`、`"net info ok=true"` 等）, 改脚本文案即坏测试；enable 后重试 60 次 × 10ms 等脚本重新注册。
- [低] `agent/test/plugin/test_client_plugins.cpp`（29 段）— 直接扫盘上 `plugins/*/plugin.yaml` 校验清单声明, 依赖测试运行的 cwd/构建产物布局, 目录不存在时整段跳过（不计数）。
- [低] `agent/test/plugin/test_client_plugins.cpp`（14–17 段）— 直接要求 `agentxx_planning` / `agentxx_filesystem` / `agentxx_websearch` / `agentxx_execute_command` 都已构建（没有 `pluginDirReady` 跳过）, 没编这些插件时整模块失败；而 13c/13d 又允许未编跳过, 两种处理不一致。
- [低] 顶部辅助函数 `pluginDirReady` 与 `findPluginPath` 在多个插件测试文件里重复实现（codegraph_tools / cpu_gpu_use / client_plugins）。
- [好] 计数入口清零；`MockPluginUiAdapter` 全程加锁并暴露计数器；异步能力调用用带锁共享块 + 有界等待（`invokeCapability` 5s 上限, 不悬挂）；`drainPlugin` FIFO 探针把"插件线程上已投递回调跑完"变成确定性等待。

## self_16

覆盖文件: plugin/test_llm_uncensored.cpp, plugin/test_paddle_ocr.cpp, plugin/test_plugin_agent_runtime.cpp, plugin/test_plugin_bridge.cpp, plugin/test_plugin_broadcast.cpp, plugin/test_plugin_cleanup.cpp, plugin/test_plugin_dispatch.cpp, plugin/test_plugin_example_runtime.cpp, plugin/test_plugin_executor.cpp, plugin/test_plugin_feature.cpp, plugin/test_plugin_example_chatbot.cpp

## test_llm_uncensored.cpp
- [中] `agent/test/plugin/test_llm_uncensored.cpp`（`loadWithArgs`）— `Json::parse` 直接解析传入的参数串, 用例内部写错 JSON 会抛异常中断本模块; 没有逐用例 try/catch。
- [低] `findPluginDir` 与其它插件测试文件重复实现（第 5 份左右）；这里多接受"只有 plugin.yaml"的目录（内置合并模式）而与别处的 `hasLibFile` 判据不同。
- [低] `waitFor` 10ms 轮询 5s 上限；`TEST_INFO` 打印调试信息在失败时才有用。
- [好] 入口清零；`shutdownAsync` 收尾有注释说明为什么必须等。

## test_paddle_ocr.cpp
- [好] 纯算法单测（段落合并、列表、配置解析、YAML 字典、表格解码、HTML 转义、base64），无时间依赖、无外部文件；入口清零。
- [低] 无逐函数 try/catch（`parseConfig`/`Json::parse` 抛异常会中断模块）；`testRegions` 里 `regions` 声明在中间被重新赋值（风格小瑕）。
- [低] 断言若干错误文案片段（`hint.find("model_dir -> ppocr.dir")`、`"not a stable-diffusion-cpp parameter"` 类同）——文案改动即坏测试。

## test_plugin_agent_runtime.cpp
- [中] `agent/test/plugin/test_plugin_agent_runtime.cpp`（11(c) DROP_IF_BUSY）— 靠 `g_da_sim_delay_ms = 300` 把一轮拖慢再发事件, 然后断言 `g_da_sim_request_count == requestBefore + 1`；若机器卡顿第一轮在 emit 前就结束, 丢弃不生效, 计数多 1 而失败。
- [低] 多处直接改模拟器全局（`g_da_sim_response_content` / `_tool_calls` / `_tool_calls_remaining` / `_delay_ms`）且模块结束不复位；后续模块依赖 `startDaSimServer()` 重置。
- [低] `waitUntil` 30s 上限 + 10ms 轮询共 20 余处；`runBody` 失败时 `XX_TEST_EXPECT_TRUE(reply.ok)` 后仍继续用空 `rootA`/`channelA`（有 `if (rootA.empty()) co_return;` 保护, 但其它中途失败不早退, 后续断言仍会记失败）。
- [低] `makeInstance` 直接写 `mgr->plugins_[...]` 与 `TestHost` 暴露 `hostVtable`（测试手法, 可接受）。
- [好] 外层 `try { fut.get(); } catch` 包住整段 body, 异常记 `g_rt_failed++`；`EventSink` 全程加锁；错误原因用 `resultName` 的英文键（`invalid_argument` / `not_found` / `conflict`）断言, 不绑文案。

## test_plugin_bridge.cpp
- [好] 伪主程序 `Harness` 让"一次请求 = 一次 poll_one"可观察且确定性；`__TEST_PASSED` 直接映射 `result.passed/failed`（无全局计数累积问题）；用例注释说明设计意图。
- [中] `testPluginBridge` 的轮询用 `std::this_thread::sleep_for(10ms)` × 5s 上限等插件本地 asio timer（15ms/5ms）到期, 属真实时钟依赖（注释已说明重负载下会偶发, 用总时限重试缓解）。
- [低] `g_schedulerForTest`、`g_capturedTool` 为文件级全局可变状态, 用例间顺序依赖（未在每段前重置）；`g_agentRef`/`g_agentRefA`/`g_agentRefB` 三个内容完全相同的常量（冗余）。

## test_plugin_broadcast.cpp
- [好] 入口清零；`SubCounter` 加锁；注释解释"发布返回不代表回调跑过"；`settlePluginCallbacks(100ms)` 用于负向断言并写明理由。
- [低] `gLastBroadcastReason` 文件级全局, 只在最近一次 `broadcastCodeOf` 时更新（断言依赖调用顺序, 可读性弱）。
- [低] `test_publish_permission` 里 `if (registry->declares("agentxx.agent.round.start")) { ... }`：频道未声明时整段断言静默跳过。
- [低] `contains(gLastBroadcastReason, "no_value")` / `"not_declared"` / `"ended"` 文案片段断言。
- [低] 6 个用例函数共用一份 `findPluginDir` 副本；`waitFor` 10ms 轮询。

## test_plugin_cleanup.cpp
- [好] 用前后差值计数（`g_pc_passed - passedBefore`）不依赖入口清零；整套 `try/catch` 包住；图定义独占 slot 覆盖占用/拒绝/释放/禁用四条路径。
- [中] `test_load_failure_advice` 断言 `diagnosePluginPath` 的中文文案片段（`"path 为空"`、`"路径不存在"`、`"没有 plugin.yaml"`、`"解析失败"`、`"缺少主程序入口符号"`）——提示文案一改就坏。
- [低] "库缺入口符号"用例靠扫描构建目录里的 `libagentxxd.so/dll` 找样本, 找不到时只 `TEST_INFO` 跳过（不计数）。
- [低] `removeTempDir` 40×50ms 重试后静默返回；`writeTextFile` 不检查流状态；`makeTempDir` 用时钟计数命名。
- [低] `TEST_INFO` 里 `caps=` 打印两次（一次 `capabilities` 重复, 笔误）。

## test_plugin_dispatch.cpp
- [中] `run_plugin_dispatch_tests` 未清零 `g_pd_passed/g_pd_failed`（返回累计值）；套了 `catch (std::exception)` 与 `catch (...)`（好）。
- [中] `test_point_manifest` / `test_dev_mode_stats` 改全局 `AgentConfigStatic::devMode`, 中途 `co_await` 若抛异常由外层 catch 接住但 `devMode` 不复位, 影响后续模块。
- [低] `test_dispatch_without_subscriber` 的断言是两处 `XX_TEST_EXPECT_TRUE(true)`（只为"不崩", 无实际判定）。
- [低] `Subscription::open` 的调用捕获在 `Capture` 里由发布线程同步写, 用例在同一线程读（依赖"同线程"假设, 无锁）。
- [好] 每个点只发自己的频道/载荷字段/不带 messages 都有精确断言；`Subscription` RAII 退订。

## test_plugin_example_runtime.cpp
- [中] `agent/test/plugin/test_plugin_example_runtime.cpp:末尾`（`run_plugin_example_runtime_tests`）— `std::cout << "[INFO] example_runtime done: passed=..."`：违反"测试日志用 XX_LOG/TEST_INFO, 不用 std::cout"的项目规定。
- [中] 4 段（ping 合并）— `co_await delay(ex, 400ms)` 后断言 `g_da_sim_request_count == requestsBefore + 1`（"没有补投第二次"的负向时间断言, 依赖 120ms 合并窗口）。
- [低] 固定路径 `channelOf` 读 `mgr->runtimeChannels_`（私有成员）；`waitUntil` 60s/10ms 轮询多处；`JJ g_da_sim_*` 全局不留底。
- [低] `findPluginDir` 找不到时返回空串, 入口 `XX_TEST_EXPECT_TRUE(!pluginDir.empty())` 处理得当。
- [好] 真实 DSO + 真实 AgentHost 走完整"挂根 → 开通道 → 工具 → 一轮 → 卸载"链路；外层 `try/catch` 包住 body。

## test_plugin_executor.cpp
- [中] `run_plugin_executor_tests` 未清零 `g_pe_passed/g_pe_failed`, 且返回 `result.passed = g_pe_passed`（同一进程重复跑会累计）；无外层 try/catch（协程抛异常直接出模块）。
- [中] `test_real_host_js_engine_start` / `test_js_engine_on_plugin_thread` 在插件未构建时只 `TEST_INFO ... skip` 并不计数（跳过不可见）；两个用例各自 90s 等待上限。
- [低] `test_callback_budget` 用 `sleep_for(8ms)` + 1ms 预算断言 `overBudget == 1/3` 与 `maxMicros >= 7000`（时间断言, 依赖 sleep 精度）。
- [低] `test_operation_registry_bounded` 断言 `size() <= 1100`（绑定内部阈值常量）。
- [低] `findPluginDirForExecutor` 与其它文件重复（且这里也接受只有 plugin.yaml 的源码目录）。
- [好] `Fixture` 析构顺序有注释（管理器 → 插件线程 → io）；用 `std::thread::id` 比较证明"跑在插件线程"；lease 取用/关闭丢弃/执行器停止都有断言。

## test_plugin_feature.cpp
- [低] `test_plugin_own_points` 的异步实现行耗时断言 `cost >= 50`（插件睡 60ms）——负载高不会失败, 但机器定时器粒度粗的平台上偏紧。
- [低] `waitRowActive` 10ms 轮询 5s；`Fixture::points` 成员声明在尾部（未使用清理）。
- [好] 入口清零；核心实现 vs 插件实现行、缓存命中与禁用清缓存都覆盖；`emitPointJson` 用 `catchError` 处理解析失败不抛。

## test_plugin_example_chatbot.cpp
- [中] `agent/test/plugin/test_plugin_example_chatbot.cpp:末尾`（`run_plugin_example_chatbot_tests`）— `std::cout << "[INFO] example_chatbot done: passed=..."`，同样违反 std::cout 规定。
- [中] `agent/test/plugin/test_plugin_example_chatbot.cpp`（固定临时目录）— `cfg.dataDir = temp_directory_path() / "agentxx-chatbot-test-data"` 每次 `remove_all` 复用；7c/7d 的附件又用固定目录 `agentxx-chatbot-inline`：同机两个测试进程并发跑时互相清目录。
- [中] 多处负向时间断言：段 3 `co_await delay(ex, 400ms)` 后断言模型请求数不变（聚合窗口 150ms）；段 12b（next-step）`daSimSetDelayMs(1200)` 制造"一轮还在跑"的窗口再注入第二条——机器卡顿或提前返回时窗口可能错位。
- [中] 段落编号重复/乱序：`12b` 出现三次（兜底 always、一轮在跑时的新消息、被动回复过期）、`12c` 两次、`13b` 排在 `12b` 之前——读日志时难以定位。
- [低] 整段 body 一个协程 + 入口单个 `try/catch`：任一处 `Json::parse`（如 `Json::parse(status)` 多处直接解析工具返回）抛异常, 余下 10 多段全部不执行。
- [低] 大量 `waitUntil(..., 60s)` 10ms 轮询与 `waitOutbox` 30ms 轮询；`drain()` 硬编码 7 个会话 key 逐个查 `chatbot_chat_info`。
- [低] 断言多处插件输出的中文提示（`"找不到"`、`"已受理后台任务"`、`"静默标记"`、`"超出可撤回范围"`、`"还没有后台任务"`、`"[Unsupport media] 1/视频"`）与小节里的计数精确值（`passiveSeq == 1`、`duplicated == before + 1`）。
- [低] 13b 后台任务取消断言接受 `"已取消"` 或 `"已经结束"` 两种文案（宽断言, 但也说明"任一都算过"）。
- [好] 注释把每个用例的"为什么这么断言"写清楚（例如 7e 里明确说明为什么不能断言"正文里没有 [Unsupport media]"）；用假平台不碰真实账号；`injectJson` 用 Json 构参避免转义问题。

## self_17

覆盖文件: plugin/test_plugin_host_mount.cpp, plugin/test_plugin_multi_instance.cpp, plugin/test_plugin_multi_mount.cpp, plugin/test_plugin_net.cpp, plugin/test_plugin_point.cpp, plugin/test_plugin_resources.cpp, plugin/test_plugin_runtime.cpp, plugin/test_plugin_sdk.cpp

## test_plugin_host_mount.cpp
- [中] `agent/test/plugin/test_plugin_host_mount.cpp:末尾`（`run_plugin_host_mount_tests`）— `std::cout << "[INFO] host mount done: ..."`：违反"测试不用 std::cout"的规定。
- [中] `agent/test/plugin/test_plugin_host_mount.cpp`（`#ifdef AGENTXX_TEST_START_FAIL_PLUGIN_PATH` 段）— 宏未定义时整段（第 7 项"挂载失败只回滚该 agent"）静默消失, 无 `TEST_SKIP`、无计数。
- [低] 整个测试体是一个长协程, 无外层 try/catch：任一 `Json::parse`（`listMountsJson` / `mountInfoJson`）或插件加载抛异常会中断模块, 余下 10 多项断言不再执行。
- [低] `XX_TEST_EXPECT_EQ(snapshot["plugins_agent"].value("mount_seq", 0), 1)` —— 依赖"本模块是进程里第一个建挂载的", 与其它模块的执行顺序耦合。
- [低] `makeAgent` / `findPluginDir` 与 multi_mount / multi_instance / resources 重复。
- [好] 19 张接口表逐一校验 + 引用校验（空 / 未知 id / 过期序号）+ 工具名冲突隔离 + 挂载幂等都有精确断言；入口清零。

## test_plugin_multi_instance.cpp
- [中] `agent/test/plugin/test_plugin_multi_instance.cpp:末尾` — `std::cout << "[INFO] multi-instance done: ..."`。
- [中] 第 5 段"registerTask 托管语义"里 `XX_TEST_EXPECT_TRUE(st->done.exchange(true) == false)` —— 断言的是测试自己刚创建的结构体里的 `done` 标志（恒真）, 与主程序的"恰好一次"语义无关；`inflightAfter < inflightBefore || inflightBefore == 0` 也是弱断言。
- [低] 文件级 `static std::vector<std::shared_ptr<PluginThreadFixture>> g_threads` 全局, 末尾 `g_threads.clear()`；异常中断时不会清, 残留到进程结束。
- [低] 第 6/7 段（system_monitor / JS 双实例）在对应插件没构建时 `XX_TEST_EXPECT_TRUE(!dir.empty())` 直接判失败（而别的文件对同类插件用 `pluginDirReady` 跳过）, 处理不一致。
- [低] JS 段落大量 `for (int i = 0; i < 300/400 && ...; ++i) co_await sleepMsMI(10)` 轮询。
- [好] 工具路由按 `sessionId` 回显 + 互不串扰、卸载 A 不影响 B 都有断言；入口清零。

## test_plugin_multi_mount.cpp
- [中] `agent/test/plugin/test_plugin_multi_mount.cpp:末尾` — `std::cout << "[INFO] multi mount done: ..."`。
- [低] 第 2 段的工具计数断言是硬编码的 2/3/4/5（连同 `multi_mount_incr` 先自增 1）, 与插件实现细节强耦合, 但不是时序问题。
- [低] `findPluginDir` 重复；无外层 try/catch。
- [好] 挂载级 args 覆盖按 agent 对比（A 见 `mode_a`、B 见 `mode_b`, 互相不含）、旧引用序号拒绝都有断言。

## test_plugin_net.cpp
- [高] `agent/test/plugin/test_plugin_net.cpp`（`test_shutdown_cancels_pending`）— ① `for (int i = 0; i < 20 && state.done; ++i)` 条件写反：`state.done` 初始为 false, 循环体一次也不执行（本意是等请求跑起来 `!state.done`）; ② 之后的断言 `state.status == CANCELED || state.status == OK || state.status == FAILED` 覆盖了全部三个可能取值, **恒真**。这个用例实际什么都没验。
- [中] `agent/test/plugin/test_plugin_net.cpp`（`test_http_loopback` 末段"端口已释放: 再取同一个地址失败"）— 通过"连 127.0.0.1:<app port> 被拒"验证端口释放, 依赖操作系统不会把该端口立刻复用到别的监听者上（一般成立, 但 CI 上偶有误判）。`if (!state.payload.empty())`/`if (!routed.empty())` 等条件断言在载荷为空时静默跳过。
- [低] `test_shutdown_cancels_pending` 用 `http://127.0.0.1:9/nothing`（discard 端口）目标“保证请求还在飞”, 端口 9 上没有服务时通常立刻连接被拒, 请求并不会真的“挂着”——想测的在途取消很难触发。
- [低] 计数入口清零（好）。

## test_plugin_point.cpp
- [好] 入口清零；通知点 / 取值点 / 应用能力的声明面逐一断言；无真实时钟依赖（`waitFor` 5ms 轮询 3s 上限）。
- [低] `info.find("many")`、`info.find("\"declaredBy\":\"app\"")` 这类对 `infoJson` 输出文本的子串断言（字段改名即坏）。
- [低] 无外层 try/catch。

## test_plugin_resources.cpp
- [好] T1–T6 覆盖清单解析（含旧写法兼容）、接口协商、端声明、运行时注册冻结、声明式资源应用/禁用/卸载、超限记忆文件警告; 入口清零; 全部用表调用等待而不是时间抓取。
- [中] `T4` 的禁用/启用等待循环 `for (int i = 0; i < 200 && ...; ++i) co_await sleepMs(5)` 之后再断言, 超时无提示（断言失败会给出"未包含"信息, 可行）; `T3` 的 `co_await sleepMs(150)` 是固定等待（注释写"退订/投递"), 属于睡眠后断言。
- [低] 末尾 `co_await sleepMs(100)` 等后台协程收尾（固定等待）；`fs::remove_all(tmpRoot, ec)` 忽略错误。
- [低] `copyExampleLib` 依赖 `example_plugin` 的动态库存在, 找不到时 copyExampleLib 返回 false → `XX_TEST_EXPECT_TRUE(...)` 失败（不是跳过）。
- [低] `get_own_resources` 的断言只看 JSON 文本里有没有某个字符串（`"runtime_skills"` / `"t_mcp"` 不出现）, 弱于解析后看字段。

## test_plugin_runtime.cpp
- [好] 直接计进 `TestResult result`（无全局计数残留）；`RuntimeFixture` 用 `drain()` / `drainUntil()` / `waitFutureReady()` 有界等待（10s 上限）, 注释详细解释了 Windows IOCP 与 Linux epoll 的投递差异、为什么需要轮询时同时推进 io；`_T` 场景有 `barrier`/`promise` 控制线程同步, 不靠纯睡眠。
- [低] `drain()` 的静默窗口（5 轮 empty poll + 1~5ms 退避, 总预算 500ms）与 `drainAll(8)` 的 1ms 让出仍是真实时间驱动, 在极慢机器上可能提前判定"没有就绪处理"（注释已说明取舍）。
- [低] 个别用例 `try { ... } catch (const utilxx_base::AsioSystemError&)` / `catch (const std::exception&)... catch (...)` 局部吞异常（如 1504-1511）, 会把意外异常转成不计数。
- [低] 文件 ~3200 行单个 `testPluginRuntime()`, 依赖 `manager->plugins_`、`PluginHostControl` 等内部成员构造伪实例（测试手法, 可接受但耦合内部布局）。
- [好] 接口表版本门槛/基线字节数、async work 轮次、取消、禁用级联、展示历史与 LLM 上下文存取都有专门段落。

## test_plugin_sdk.cpp
- [好] 用伪主程序接口表捕获 SDK 注册出来的 spec, 精确控制"借用缓冲区失效后协程仍读到原值"; `XX_TEST_PASSED` 直接映射 `result.passed/failed`。
- [低] `g_captured`、`g_clientUiCapture`、`g_asyncSend`、`g_pendingDriver`、`g_fakeTimers` 五个文件级全局可变状态, 靠每段手工重置（漏重置即互相污染）。
- [低] `pumpUntil` / `runDriver` 以 1ms `sleep_for` 轮询 + 5s 上限; `fakeSendInputDelayed` 起 detached 线程睡 20ms 回调（跨线程完成语义的真实模拟, 但 detached 线程在进程退出时可能未结束）。
- [低] 大量断言是"JSON 文本包含子串"（`find("\"Table\"")`、`find("APPLY")` 等）。
- [好] 编译期实例化检查（`compileCheckAsyncTableHelpers`）用取地址触发模板实例化而不执行, 白盒验证 asio 形态入口可实例化。

## self_18

覆盖文件: test/test.cpp, plugin/test_text_selection_monitor.cpp, plugin/test_screen_capture.cpp, plugin/test_plugins.cpp, test/test_ffi_c_api.cpp

## test.cpp (runner)
- [中] 同步路径 `fn()` 只 catch `FailFastException`：其它 `std::exception` 直接冲出 `main`，没有汇总（已跑模块的 passed/failed 丢失，后续模块不再跑）；异步路径（`co_spawn` + 等待）逐模块 catch `std::exception` → 计一条失败并继续，两者行为不一致。
- [好] 跳过模块走白名单 `--skip-allow`，不在白名单里拒绝；`--log-level` 过滤只影响 info 级输出，`[FAIL]` 不过滤。
- [好] runner 自己用 `std::cout` 打印进度/汇总属于正常实现（测试代码里用才是违规）。

## plugin/test_text_selection_monitor.cpp
- [好] 非 Windows 平台 `TEST_SKIP` 返回，入口清零计数；用 `start` → 立即 `stop` 后检查状态，不做时序睡眠。
- [中] start 会真实拉起系统级文本选择监听（Windows 剪贴板/UIA 监听）再立即 stop：短时间内占有系统资源，与同时运行的其它实例或用户正在用的程序有干扰，属于"污染真实环境"。
- [低] `Json::parse` 没包 try（`j["ok"].get<bool>()` 缺键即抛 `type_error`）：抛异常会冲出模块，由 runner 计一条失败，但没有具体断言信息。

## plugin/test_screen_capture.cpp
- [好] 非 Windows 平台 `TEST_SKIP`；`g_sc_*` 入口清零；每段用唯一临时 dataDir；截图失败按状态分支判断，不当成失败；schema 逐项断言；卸载时验证 computer_use 级联拆除。
- [低] 一处 `std::cerr` 诊断输出（规定要求日志走 `XX_LOG` / 框架宏，测试代码不用 `std::cerr`）。
- [低] `Json::parse` 无 try，同 text_selection_monitor。

## plugin/test_plugins.cpp (4397 行, 一个协程 45 段)
- [高] 三段无超时的无限等待：`while (!cbDone) { co_await sleepMs(2); }`（1821）、`while (!ares.done)`（2214 / 2258 / 2304）、`while (!cbStarted.load(std::memory_order_acquire)) std::this_thread::yield();`（2778）。回调/线程一次没到就永远卡住：前两处在 io 线程上 2ms 轮询，第三处忙等（yield 空转吃 CPU），模块和整个测试进程都退不出来。
- [中] 第 6 段广播发布断言写成 `publish(...) || !pubError.empty()`（610）：发布被拒但带错误串时也通过，等于半恒真（后面还有 `received` 断言兜底，但这条本身没有验证作用）。
- [中] 四处静默跳过，都没有 `TEST_SKIP`/计数：39 段 `if (std::filesystem::exists(sysMonPath))`（3915）、40 段 `#ifdef AGENTXX_TEST_START_FAIL_PLUGIN_PATH`（`#else` 里只有注释，3969）、43 段 `if (fs::is_directory(mathDir, ec))`（4269）、43b 段 `hasLib(...)`（mediaxx / paddle_ocr）。
- [中] 43 段往临时目录写的清单固定写 `entry: libagentxx_math.so`（4296 / 4305）：Windows 上插件库是 `agentxx_math.dll`，能通过说明加载器忽略了 `entry`；这份清单本身是错的，别人照抄会踩坑。清单里 `depends:\n` 后面空着再接 `sides:` 也是不对的 yaml 写法。
- [中] 真实时钟断言较多：33 段锚定精度 `ms >= 45 && ms <= 120`（2339）；23 段 `elapsedMs >= 250`（1415，依赖 600ms 线程池回调 + 固定 sleep 250ms）；34 段卸载耗时 `ms < 1000`；38c 段 `wallMs < 3000`、`elapsedMs >= 40`；38f 段 `unloadMs < 5000`；31.3 段 30ms 定时器取消。机器负载高时这些会误报。
- [中] 手工 `handles.pop_back()` 摘权限中间件（3424、3647）：没有 RAII 守卫，中途抛异常或提前 `co_return` 就把权限中间件留在链上，后面 5 段起全部跟着变。
- [中] 38 段 1000 并发调用等待 500×10ms（5s 上限），超时后 `XX_TEST_EXPECT_TRUE(false); co_return` —— 直接把整个模块结束，后面 10 多段不再执行（且前面失败计数留着）。
- [低] 函数级 `static` 可变状态：`static SlowCtx slowCtx`（1355、2033、…）、`static AgentxxPluginToolSpec asyncSpec/cSpec/throwSpec/nullSpec`、`static bool s_cancelCalled`（1885）、`static CancelOp* s_activeOp`。模块重复运行时不复位；`s_activeOp` 的释放依赖 cancel 回调里 `delete`。
- [低] 38e 段 `std::thread serverThread` 启动 `HttpServer` 后靠 `port()` 轮询 200×10ms；函数末尾 `server.stop(); serverThread.join();` 没有作用域守卫，中途抛异常时线程未 join 就析构 `std::thread` → `std::terminate`。
- [低] 35 段自建整套图引擎 + `MockProvider`（复制了 `BaseAgent` 的节点注册逻辑约 200 行）：主程序注册工厂签名一改这里要跟着抄。
- [低] 第 12~27 段反复"加载引擎 + 加载 example_js + 轮询 20×50ms 等 js_hello"多次，卸载/级联/依赖检查都靠 `sleepMs` 轮询工具出现与否，没有统一辅助函数。
- [好] 入口清零（`g_plugin_passed = 0`，115）；45 段覆盖面很广：接口表 v3/v7 追加成员、事务回滚、disable/enable/卸载/级联、超时收割与 dlclose 顺序、受控轮询、路径权限 `check_paths`、sides 过滤、10 实例并发隔离。

## test/test_ffi_c_api.cpp (2821 行, 22 个用例函数)
- [中] `g_ffi_passed` / `g_ffi_failed` 文件级全局，`testFfiCApi()` 入口没有清零（2795）：重复跑一轮返回的是累计值（与 plugin_executor / plugin_dispatch 相同的写法）。
- [中] 两处 `std::cout` 打印失败详情（1903、2215）：违反"测试代码不用 std::cout"的规定（runner 用 stdout 输出，测试打印会混进去）。
- [中] 22 个用例里约 14 个 `ffiCreate(client, nullptr, ...)` 不给 dataDir（802、1024、1109、1170、1350、1412、1491、1554、1664、1789、2046、2137 …）：`dataDir` 为空时按默认数据目录（`~/.agentxx`）解析，用到了开发者机器上的真实目录；而 7/13/18/21 等又各自建唯一临时目录，隔离口径不一致。
- [中] 依赖真实时间的等待：7 段 `sleep_for(900ms)` 等合并窗口结束后断言"仍然只有一条应答"（1201）；9 段 900ms/1ms（1382）；14 段独立线程睡 200ms 再应答权限中断（1980）；15/17 段 300ms、30/50ms 轮询（2051、2151、2154、2164）；`FfiEventRecorder::wait` 10ms 轮询、`waitResult` 5ms 轮询（183、238）；`FfiMockLLM::start` 100×10ms（623）。
- [低] 大量 `try { Json::parse(...) } catch (...) {}` 空吞（139、215）与带 `g_ffi_failed++` 的 catch 混着写（279、853、915、1140、1188、1222、1458、1936、1962、1996、2057）：前者在解析失败时静默，后续断言可能基于空值继续。
- [低] 21 段往临时目录写一个"垃圾字节的 session.db"验证损坏会话库不拖垮 `session.list`（1883 起）：写死了内部目录布局 `dataDir/sqlite/sessions/<id>/session.db`，布局一改用例就失去意义。
- [低] `findPluginDir` 找不到时返回相对路径 `"plugins/<name>"`（117），调用处只判 `!pluginDir.empty()`（恒真），错误路径照样塞进 `plugins` 配置；加载失败要靠后面的断言暴露。
- [低] 15 段 `FfiMockLLM::slowMs` 在 HTTP handler 里同步 `sleep_for`（597），阻塞的是服务器 io 线程，属故意延迟但把"慢响应"和"服务端不处理别的请求"绑在一起。
- [好] 覆盖完整：错误码与字符串表、create 入参校验（`struct_size` / `reserved`）、reqId 恰好一条应答、取消幂等与迟到应答丢弃、回调内调 API（不死锁）、运行中 destroy 拒绝、headless 无回调、并发 20 调用各自归属、多运行时互不干扰；`FfiEventRecorder::onEvent` 在回调里立刻 `agentxx_ffi_free`（所有权与泄漏在 ASan 下能看出来）。

## self_19

覆盖文件: test/test_toolcall_args.cpp (1804 行), core/test_agent_host.cpp (2548 行)

## test/test_toolcall_args.cpp
- [好] 全部是纯函数测试（`autoFixArgsType` / `findConsecutiveRepeatCallKeys` / `autoFixToolArgsTypes` / `ToolRegistry` 查找），无睡眠、无真实时钟、无 `std::cout`；入口清零（111）；90 段断言细，含两条带背景说明的回归（#51、#52）。
- [中] #53（repeatCallCheck 配置语义）在测试里自己写 `struct MockTool : neograph::Tool` 和一个 `isRepeatCheckEnabled` lambda（判断 `extra["repeatCallCheck"] == "true"`），断言测的是这个 lambda，不走产品代码——复制实现，产品代码改坏这条也不失败。
- [中] #51 / #52 里的"正向下标查找"循环是测试自己重写的 baseRun 下标算法（`for (size_t i = msgs.size(); i > 0; --i) ...`），产品侧的调用点（baseRun 里怎么算下标）没有被执行；即使把那处改回 `++assistantMsgIndex` 的旧写法，这两段仍会通过。
- [低] `constexpr size_t T5 = 5; // 与 AgentConfig::toolcallRepeatCheckThreshold 默认值一致`（343 附近）：默认值改成别的数时这里不会跟着变，测试仍用 5。（注意：若希望测试"默认值就是 5"，应直接读配置默认常量。）
- [低] 两套工具基类混用：#53 用 `neograph::Tool`，其余（`MockRegistryTool`）用 `agentxx::tools::XXToolBase`，同类替身各写一份。
- [低] `makeParams` / `makeParamsOf` 两个几乎相同的构造辅助并存（前者单属性、后者多属性）。

## core/test_agent_host.cpp (2548 行, 21 个子测)
- [高] `pumpIoUntil`（70-79）没有超时：`while (!done.load()) { 5ms 定时器; io->run(); }`，全文件 23 处调用。被泵的协程是 `asio::co_spawn(..., asio::detached)` 且绝大多数没有 try/catch，`finished = true` 只写在 lambda 末尾——中间任一 `co_await`（`init()`、`request()` 超时）抛异常，asio 的 detached 处理会把异常吞掉，`finished` 永远为假，`pumpIoUntil` 死循环，测试进程退不出来。外层 `run_agent_host_tests` 的 try/catch 捕不到（异常不在这一层）。至少应在辅助函数里加总超时（失败 + 继续），并给协程包 try/catch。
- [中] 远程 A2A 段（892）`while (a2aServer->port() == 0 && !a2aServer->isStopped())` 每 5ms 等端口，没有次数上限；服务起不来就一直等。
- [中] 远程 A2A 段 `serverThread.detach()`（注释说明了原因：`utilxx::HttpServer` 在跑过 agent 任务后 worker 线程回收有边界问题）——线程泄漏到进程结束，且后台线程还持有 `a2aServer` 的 shared_ptr。
- [中] 共享的模拟 LLM 全局状态（`fixtures/llm_simulator.h` 的 `g_da_sim_response_content` / `g_da_sim_tool_calls` / `g_da_sim_tool_calls_remaining` / `g_da_sim_delay_ms` / `g_da_sim_requests` / `g_da_sim_last_request` / `g_da_sim_response_script`）：每个子测只重置自己关心的几个（例如 417-424 段清了 response/tool_calls/delay/requests，没清 `g_da_sim_last_request`），`g_da_sim_response_script` 靠用例末尾手动清空（1843、1945、2122、2248、2312）；中途失败就留到下一个用例/别的模块。
- [低] 子测之间每个都自己 `std::make_shared<asio::io_context>()` 再 `co_spawn` + `pumpIoUntil`，同一套 40 行模板重复 20 多次，超时/异常处理各写各的。
- [低] `keepAliveRun([&] ...)` 把 `agent` / `host` / `resp` / `finished` / `doneCount` 等局部变量按引用捕进 detached 协程；目前靠"pumpIoUntil 等 finished 才返回"保证帧还活着，一旦有人给 pumpIoUntil 加超时就变成悬空引用（改的时候要注意）。
- [低] 1541 起"子代理: 权限 / 工作目录继承与展示消息归属"一段 900 多行，内部再分 8 个子场景，只用注释分隔，没有各自的函数或计数归组。
- [好] 21 个子测覆盖面广：注册表、端点所有权（`weak_ptr::expired()` 顺序验证）、存储根冲突、派生端到端、同上下文派生、工具策略、环境继承、权限恢复、HIL 冒泡、摘要开关、嵌套委派、批量、邮箱、远程 A2A、多根与批量卸载、会话占用、共享模型表（provider 同实例）、hub 隔离、借用 hub 取消等待；`run_agent_host_tests` 入口清零并有 suite 级 try/catch 计一条失败。
- 备注：本文件 166 行等处已有 `// [workaround] 聚合提取为具名变量, 绕过 g++ 16.1 ICE (gimplify.cc:841)` 的写法，与本次 `builtin_commands.cpp` 的 GCC 16 修法同源，可作为后续遇到同类 ICE 的现成参照。

## self_20

覆盖文件: plugin/dso_plugins/test_start_fail/test_start_fail.cpp (512 行), plugin/dso_plugins/test_client_start_fail/test_client_start_fail.cpp (424 行), plugin/negative_compile/*.cpp (4 个小文件)

## plugin/dso_plugins/test_start_fail/test_start_fail.cpp
- 用途: 测试专用 agent 侧 DSO 插件，mount 依次注册 7 项（工具 / 图节点类型 / 广播订阅 / prompt / 埋点订阅 / 能力 / skill 目录）后主动失败，供 `test_plugins.cpp` 第 40 段验证回滚。
- [好] 只依赖纯 C ABI 头；`MountJob` 堆对象用 `syncDepth` + `completed` 处理"表调用内联完成时回调可能在入口返回前跑到"的删除时机，注释讲清了为什么；只用 `constexpr`，没有可变全局状态；`error_out` 经 `host->vtable->alloc` 分配。
- [低] 第 7 步注册的 skill 目录固定写 `/tmp/agentxx_dso_rollback_skills`（POSIX 路径），在 Windows 上也是一样的字符串，只是记录所有权不真正扫目录，属测试夹具层面的不严谨。
- [低] `report()` 用 `char buffer[64]` + `snprintf` 拼进度 JSON，`snprintf` 的返回值没做截断检查（当前内容够短，属潜在隐患）。
- [低] `probeMount` 是 `static` 内部函数，`agentxx_agent_plugin_mount` 只是转调；`error_out` 入参 `(void)error_out;` 完全忽略，插件自己失败时不回填错误串（靠 notify 的 payload 传消息）。
- [低] `agentxx_agent_plugin_create` 每次 create 都直接回 OK（不检查 host 状态）；`agentxx_agent_plugin_unmount` / `stop` 直接回 OK，不清理 `MountJob` —— 挂载失败路径下由主程序回滚，成败不在这里判断，可以接受。

## plugin/dso_plugins/test_client_start_fail/test_client_start_fail.cpp
- 用途: 客户端 side DSO 插件，start 注册 3 份界面内容 + 1 个斜杠命令 + 1 个订阅后主动失败；设置环境变量 `AGENTXX_TEST_CLIENT_START_OK=1` 时改为成功返回（供"回滚后同名可再注册"第二段用）。
- [中] `notifyFailure()` 把 `out->data` 直接指向字符串字面量（`out->data = const_cast<char*>(msg.data)`），而同一文件另一处 `setError()` 用 `host->vtable->alloc` 分配：两种 error_out 所有权约定混用。主程序侧对插件回填的错误串有统一释放路径（如 `pluginxx/host/ui_generate.h` 的 `releaseError`、库侧 `PluginString::free`），走到 invalid create / OOM 分支时释放的就是字面量。这两条分支测试没覆盖。
- [中] 用进程环境变量 `AGENTXX_TEST_CLIENT_START_OK` 切换行为：同一 DSO 的行为取决于当前进程环境，测试若在中途失败没清掉变量，后续加载就变成"成功"分支，用例结果与顺序相关。
- [低] `CallResult::handleText[32]` 放句柄正文（进程内地址的十进制文本），超过 31 字节就静默不拷（不报错）；当前代码虽不再用 `handleText` 做断言，字段留着容易误导。
- [低] `waitCall` 用 `cv.wait_for(10s)`，在加载线程上阻塞等表调用完成：若某次调用恰好在同一线程（io 线程）上执行且不内联完成就会死等到 10s。属于临界假设，注释已说明。
- [好] 只用纯 C ABI 头，没有可变全局；`registerContent` 每份注册后都推一份内容自检（"走到最后一步"代表前面真实生效）。

## plugin/negative_compile/*.cpp (4 个)
- `positive_control.cpp`: 正向对照，覆盖 `toolAsync` 三种体（协程 / `onWorkerAsync` / 受控轮询）、`providePointAsync`、`capabilityAsync`、`graphNodeAsync`——确认检查脚本的编译环境可用，避免"所有片段都失败"的假阳性（好）。
- `stl_param_capability.cpp` / `wrong_capability_return.cpp` / `wrong_tool_return.cpp`: 三份必须编译失败的反例（跨 C ABI 传 `std::vector`、capability 返回 `int`、工具提体返回 `int`），都是单函数 15~23 行，注释写清"必须编译失败"的原因。
- [低] 反例只要求"编译失败"，没约束失败原因（报错文本）：将来的改动若因别的原因失败（比如头文件不兼容）同样通过。检查脚本 `check_sdk_negative_compile.sh` 里是否核对错误文本需要另看（属 W-11 脚本范围）。
