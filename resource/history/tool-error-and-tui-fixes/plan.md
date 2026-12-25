# 计划：工具报错与 TUI 三个问题修复

## 1. 背景
- 工具报错正文里带 `[... at 文件:行:列 in function '...']`，模型与用户看到的长文本里
  大部分是 C++ 源位置，对排查没有帮助
- TUI 点击附件行后打开文件管理器，定位不到文件，总是落到默认的 C 盘目录
- 内置 Info / Logs 侧边栏 tab 的 id 还是旧的 `xx_` 前缀

## 2. 现状调查
- 工具失败正文由 `agentxx/util/tool_result.h` 的 `toolResultTextForModel` 统一排版
  （`nodes/toolcall.cpp` 的 `formatToolResultText` 也调用它）
- Boost.System 的 `error_code::what()` / `system_error::what()` 末尾格式为
  `<message> [<错误码> at <源位置>]`，例：
  `read_failed: header limit exceeded [beast.http:8 at .../basic_parser.ipp:422:9 in function '...']`
  来源是 Boost.Beast / Boost.Asio 给错误码附加了源位置
- 后台工具任务在 `async_work.cpp` 的 `runToolWork` 里直接使用 `result.text` 作为
  `errorMessage`，不经过 `toolResultTextForModel`
- 附件路径由 `file_picker_overlay` / `resolveAttachmentLocalPath` 以通用形式保存（正斜杠）
- `revealPathInFileManager` 的 Windows 分支用 `_wsystem("explorer /select,\"<路径>\"")`；
  Explorer 的 `/select,` 不认正斜杠，且目标不存在时 Explorer 会打开默认目录
- `sidebar.h` 的 `kSidebarInfoTabId` / `kSidebarLogsTabId` 为 `xx_info` / `xx_logs`

## 3. 方案
1. 在 `tool_result.h` 新增 `stripBoostErrorLocationSuffix`：识别并去掉末尾方括号里的
   ` at <文件>:<行>[:<列>][ in function '...']`，保留 `[<错误码>]`；不匹配时原样返回
2. `toolResultTextForModel` 的 `Failed` 分支先清理正文；成功结果不改
3. `async_work.cpp` 的工具失败/取消文本与异常文本同样清理
4. `message_list.cpp` Windows 分支：`utf8ToPath(p).make_preferred()` 转成原生反斜杠路径，
   路径不存在时不启动 Explorer，存在则用 `ShellExecuteW` 启动 `explorer.exe /select,"<路径>"`
5. `sidebar.h` 两个 tab id 改为 `agentxx.info` / `agentxx.logs`；测试夹具改用常量并断言前缀
6. 在 `test_misc_fixes` 加错误文本清理用例，并更新 `TODOS.md` 移除已修复条目

## 4. 边界与兼容
- 只处理失败状态的工具文本；`ok` 结果正文原样保留
- 清理规则限定额外严格（要求方括号里是错误码 + ` at ` + 带冒号且以数字结尾的位置或
  未知位置占位），普通错误里的方括号（如 `[see note at page: 12]`）不受影响
- tab id 仅客户端内部使用，不落盘、不发往远端

## 5. 验证
- 构建：`agent\script\windows_debug_build.bat --quick lib client test`
- 测试：`agentxx_test --log-level warn misc_fixes tui_sidebar boundaries async_work async_tools toolcall_parallel`

## 6. 风险
- `ShellExecuteW` 启动 Explorer 依赖系统默认的 shell32 链接（MSVC / MinGW 已显式 pragma）
- 若以后有工具把 Boost 源位置放在非末尾（后面还接了别的文本），该清理不会命中，
  但仍保持原文，不会误删
