# 计划：命令输出的非 UTF-8 文本

## 1. 背景

Windows 上跑 `agentxx_execute_command` 时，`modelcallNode` 偶尔打印：

```
[MODELCALL]   - Message.content is not utf8 available:
[ExitCode]
1
[StdOut: empty]
[StdErr]
ParserError: ...
   1 |  �� om) { $bad += ... }
```

工具执行层与 `toolcallNode` 都做过编码转换，仍出现非法字节，说明转换链路里有一步"报成功但
没有真正转"。模型请求里带非法 UTF-8 会被上游拒绝或显示成 `��`，必须查清并堵住。

## 2. 现状调查

### 2.1 命令输出的产生与转换

- `execute_command_impl.h` 的 `buildWinProcLaunch` 拼出包装脚本：`-NoProfile -NonInteractive
  -Command`，脚本开头有 `[Console]::OutputEncoding=[System.Text.Encoding]::UTF8`。
- `runProcPipeline`（约 880~970 行）收 stdout / stderr，原来对每一路调
  `autoConvertToUtf8`，失败就写 `[StdOut conversion to utf8 failed, discard]` 或
  `[StdErr conversion to utf8 failed, discard]`，整段内容丢掉。
- `makeTimeoutResult`（约 815~845 行）同样处理。
- `bashExecute` 的 popen 回退（约 1300 行）只调 `autoConvertToUtf8`，不看返回值。

### 2.2 "包装脚本里的设置没执行"

`-Command` 的内容由 PowerShell 先解析再执行。命令里只要有一个语法错误（例如用户写
`... ) { $bad += ... }`），解析阶段就失败，整段脚本一句都不执行，包括设置输出编码那句。
此时宿主按**子进程控制台的代码页**（`CreateNoWindow` 新建的控制台，默认 936）把
`ParserError` 写成 GBK 字节。

实测：`CreateNoWindow` 启动 `pwsh -Command "echo '中文测试' )"`，stderr 中是
`d6 d0 ce c4 b2 e2 ca d4`（GBK 的"中文测试"），整段不是合法 UTF-8。

### 2.3 库层的两个漏洞（`string_util.cpp`）

1. `convertCharset(src, "UTF-8", "UTF-8")`：源编码与目标编码相同时直接返回 `{true, nullopt}`，
   一个字节都不校验。
2. `autoConvertCharset`：优先候选里判成 `UTF-8` 时，只有 `str.size() < defShortStringLength`
   （30 字节）才用 `utf8GetLengthCheckAvail` 验证。长文本一律信任 uchardet 的判断，于是
   "判成 UTF-8 + 字节非法" 被送进 `convertCharset`，命中第 1 条，返回成功。

两者叠加：`autoConvertToUtf8` 返回 true、文本一个字节没变，调用方（工具层、`toolcallNode`、
插件结果适配）以为已经合法，非法字节就这样进到会话，最后由 `modelcall` 的
`utf8Repair` 修复并记日志 —— 这正是用户看到的那条日志（日志里的 `��` 是修复结果）。

### 2.4 已有的兜底

- `modelcall.cpp`（约 1135~1153 行）在组请求前对 `content` / `reasoning_content` /
  `tool_calls.arguments` 逐条 `utf8Repair` 并打印上面那条日志。
- `plugin_manager_adapters.cpp` 的 `mapPluginOpResult` 只做 `autoConvertToUtf8`，不看返回值。

## 3. 方案

按"库层不再谎报 → 工具层保证合法 → 插件适配层兜底"三层改：

1. `string_util.cpp`
   - `autoConvertCharset`：判成 `UTF-8` 时不论长度都验一遍字节，不合法就换下一个候选；
     fallback 分支选中 `UTF-8` 但内容非法时改用 `GB18030`。
   - `autoConvertToUtf8(std::string_view, bool)`：已是合法 UTF-8 直接返回成功（不改文本）；
     转换后再验一次结果，仍非法就返回失败。
2. `string_util.h`：注释写清"报成功就是合法 UTF-8，失败时文本不变"。
3. `execute_command_impl.h`：新增 `detail::ensureUtf8Output(std::string&)`：
   合法不动 → `autoConvertToUtf8` → 按 `systemCodePages()` 的 OEM/ANSI 代码页转
   （936 用 `GB18030`，其它用 `CP<页号>`）→ `utf8Repair`。超时结果、正常结果、popen 回退
   三处统一调用，去掉整段丢弃分支。
4. `plugin_manager_adapters.cpp`：转换失败时 `utf8Repair` 兜底。
5. 测试：库层加三组（混合 ASCII+GBK 长文本、已合法 UTF-8、≥30 字节纯 GBK 长文本）；
   命令工具加 `test_exec_parse_error_encoding`（纯函数两例 + Windows 真跑语法错误命令）。

## 4. 边界与兼容

- `autoConvertToUtf8` 的返回值含义收紧：以前"源编码=目标编码"总返回 true，现在只在结果合法时
  返回 true。调用方基本都是忽略返回值或失败后保持原样，没有依赖"总成功"的分支。
- 插件接口不变：`result` 段仍允许非 UTF-8 字节，转换仍由主程序做，只是失败后不再放行非法字节。
- 混合编码无法完全还原：能整体识别就整体转，识别不出就保留可读部分（非法字节换 U+FFFD），
  不整段丢弃。
- `[StdOut conversion to utf8 failed, discard]` 这个标记不再出现；如有文档或测试依赖它要一并改。

## 5. 验证

- `agentxx_test string_util`：新增的三组用例通过，原有 526 个断言不回归。
- `agentxx_test command`：新用例通过，`oem == 936` 时语法错误里的"中文测试"能还原。
- 全量 `agentxx_test`（在 `agent/build/windows-debug/exec` 下跑，`--log-level warn`）。
- 重编插件 `agentxx_execute_command`（实现头文件在插件里）。

## 6. 风险

- 库层返回值收紧可能影响其他调用点（文件读取、用户输入、异常信息）：这些地方本来就忽略
  返回值或失败后保持原样，行为只会"更少改动文本"。全量测试覆盖。
- `GB18030` 有极少数双字节组合会被判成合法但转成生僻字：只影响"整段拼不出正确编码"的文本，
  比原来的 `��` 更可读。
