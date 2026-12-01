# 实施记录

## 进度

- [x] 复现：`CreateNoWindow` 启动 pwsh 跑语法错误的命令，确认 stderr 是 GBK 原始字节（2026-12-01）
- [x] 定位库层"报成功但字节没变"的两个漏洞（2026-12-01）
- [x] 改 `autoConvertCharset` / `autoConvertToUtf8` 并补测试（2026-12-01）
- [x] 命令工具新增 `ensureUtf8Output`，三处输出处理统一走它（2026-12-01）
- [x] 插件结果适配层转换失败时 `utf8Repair`（2026-12-01）
- [x] 构建 + `string_util` / `command` / `boundaries` / `config_keys` / 全量测试（2026-12-01）
- [x] 文档与任务记录（2026-12-01）

## 第一步：复现

- 用 `CreateNoWindow` 启动 `pwsh -Command "echo '中文测试' )"`，stderr 里是
  `d6 d0 ce c4 b2 e2 ca d4`（GBK），整段不是合法 UTF-8
- 说明包装脚本里的 `[Console]::OutputEncoding=...` 在解析失败时根本没执行

## 第二步：库层

改了 `agent/third_party/cxx_utilxx_base/src/string_util.cpp`：

- `autoConvertCharset`：判成 `UTF-8` 的候选不论长度都验字节，不合法就换下一个；fallback
  分支选中 `UTF-8` 但内容非法时改用 `GB18030`
- `autoConvertToUtf8(std::string_view, bool)`：已是合法 UTF-8 直接返回成功；转换后仍非法
  则返回失败（文本不变）

`include/utilxx_base/string_util.h` 补注释写明"报成功就是合法 UTF-8"。

测试：`agent/test/core/test_string_util.cpp` 新增三组用例（长文本里的 ASCII+GBK 混合、
已合法 UTF-8、≥30 字节纯 GBK）。

验证：`string_util` 模块 `passed=529 failed=0`。改之前同样的用例是 `passed=526 failed=2`。

## 第三步：工具层

`agent/plugins/agentxx_execute_command/execute_command_impl.h`：

- 新增 `hasUtfBom` / `isCjkCodePage` / `ensureUtf8Output`
- `makeTimeoutResult`、`runProcPipeline`、`bashExecute` 的 popen 回退统一调用
  `ensureUtf8Output`，删掉 `[StdOut conversion to utf8 failed, discard]` 两个分支

第一版顺序是"先 `autoConvertToUtf8` 再按代码页"，实测把 GBK 的"中文测试"判成 KOI8-R，
转出西里尔字母（`ол АГ`）；改成 CJK 代码页系统先按代码页转，单字节代码页系统仍先判定。
真跑语法错误命令的用例从失败变为通过。

## 第四步：插件结果适配

`agent/lib/src/plugin/plugin_manager_adapters.cpp` 的 `mapPluginOpResult`：转换失败时
`utf8Repair` 兜底，非法字节换 U+FFFD，不整段丢弃。

## 第五步：验证

- `command`：`passed=80 failed=0`（新增 `test_exec_parse_error_encoding`）
- `boundaries` / `config_keys`：`passed=242 failed=0`
- 全量 `./agentxx_test --log-level warn`（在 `agent/build/windows-debug/exec` 下）：
  `Total: passed=44395 failed=0`，退出码 0
- 构建：`cmake --build agent/build/windows-debug --config Debug --parallel 16` 成功；
  内置插件 `agentxx_execute_command` 随之重编到 `exec/plugins/agentxx_execute_command/`

## 第六步：开销核查

临时在测试模块里加了计时（测完删掉），debug 构建、8 MB 文本：

| 处理 | 耗时 |
|------|------|
| 合法 UTF-8：一次合法性检查（现在的快路径） | 123 ms |
| 合法 UTF-8：改动前的 uchardet + 转换 | 228 ms |
| GBK：按代码页转 + 校验结果（现在） | 307 ms |
| GBK：改动前的 uchardet + 转换 | 30.5 s |
| GBK：只做 convertCharset | 160 ms |

结论：

- 合法输出（常态）比改动前快：原来每段输出都要跑一遍 uchardet，现在只是一次线性扫描
- 本地编码输出快两个数量级：uchardet 在高字节多的样本上很慢（8 MB 要 30 s）
- 顺带把 `plugin_manager_adapters.cpp` 的 `needsUtf8Conversion` 去掉：`autoConvertToUtf8`
  自己会先判合法性，多一次"有没有非 ASCII"的扫描没有必要（改名 `normalizeToolResultEncoding`）

## 过程中的两个插曲

- 一次全量构建在链接 `libagentxxd` 时报 `mcp_server.obj : fatal error LNK1103 (调试信息损坏)`：
  删掉 `agentxx_obj_11.dir/Debug/mcp_server.obj` 重编即通过，与本次改动无关
- 第一次全量测试里 `plugin_executor` 报 `top[0].second.count` 期望 3 实际 2：机器在跑构建时
  的计时抖动，单独重跑该模块通过

## 遗留事项

- `PowerShell` 会把出错的源码行按控制台宽度截断（后面接 ` …`），所以真跑命令的用例只断言
  首个汉字被转对；完整词组的转换由纯函数用例覆盖
- 混合编码（UTF-8 正文里夹代码页字节）仍无法完全还原，读不准的部分是乱码
- 30k 字符的截断发生在转换之后：一次输出上百 MB 的命令会把整段处理一遍（既有行为，未改）
- 工作区里 `agent/third_party/cxx_utilxx` 的指针变化（`d009ea4` TLS 根证书）不是本次改动，
  没有一起提交
