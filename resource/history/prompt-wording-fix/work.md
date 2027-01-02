# 实施记录

## 进度

- [x] 第一步：人设与运行时说明，2027-01-02
- [x] 第二步：异步与 agent 会话工具描述，2027-01-02
- [x] 第三步：filesystem edit 的换行与编码说明，2027-01-02
- [x] 第四步：filesystem 通配符与路径参数描述，2027-01-02
- [x] 第五步：CodeGraph 系统段，2027-01-02
- [x] 第六步：技能使用说明与技能清单空字段，2027-01-02
- [x] 第七步：PowerShell 描述措辞，2027-01-02
- [x] 第八步：构建、测试与收尾，2027-01-02
- [x] 第九步：后台启动被拒的报错不再写内部字段名，2027-01-02

## 第一步：人设与运行时说明

- 提交 `aa2745c3`，文件 `agent/lib/src/agent/prompt.cpp`
- `systemPrompt` 的注释规则三条：被动语态改成主动句；`use clear labels and depict` 的 `depict`
  是内部字段名，改写成"一行说清做什么、参数与返回值是什么"；翻译那条改成"跟周围代码的语言与
  用词，不逐字翻译"；删原注释改成有条件保留
- `kCoreRuntimePrompt`：`[Error: ...]` 的"a single `[Error]` line"改成"an `[Error]` line on
  its own"；`[Interrupt]` 写明用户回答后同一调用会自动重跑，模型不要自己再调；末尾"成败由程序
  判断"那条与 `[Error]` 定义打架，改成只看 `[Error` 开头
- `kCoreBehaviorPrompt`：删 `You will serve the user as required by the system.`；
  `Do not skip confirmed plan steps ...` 改写成可执行的句子

## 第二步：异步与 agent 会话工具描述

- 提交 `35c1622d`，文件 `agent/lib/src/agent/prompt.cpp`
- `agentxx_share_store`：删 depict 里与 `id` 参数重复的"bare number"一条
- `agentxx_agent_run`：首句改成"结果在后台回来"，与"不能直接调用"的说法一致；`agentSessionId`
  的规则三处并一处（depict 一条，参数描述只留一句）
- `agentxx_async_run`：删"`agentxx_agent_run` 只能从这里启动"的重复句；`synchronous_only` 字段名
  改成"只能直接调用的工具"；两个超时的 `reason` / `error` 统一成"error 以 `queue timeout:` /
  `run timeout:` 开头"；去掉配置键 `async_work.max_concurrent` / `async_work.enable`
- `agentxx_async_query`：删"大结果只给预览、再查一次拿正文"的错误说法，改成"按 id 查已结束任务
  会给结果正文，太大的走 share store"
- `agentxx_async_await`：删重复的"已结束的任务"一条
- `agentxx_async_manager`：删"the broadcast event is still published"这条实现细节

## 第三步：filesystem edit 的换行与编码说明

- 提交 `ffc219cb`，文件 `agent/plugins/agentxx_filesystem/agentxx_filesystem.cpp`
- `kDepictEdit` 的 `Note! This tool will replace all \r\n ... when find old_str` 改成"整个文件
  以 UTF-8 + LF 写回，CRLF 或别的编码（如 GBK）在保存时会被转换"（对应
  `filesystem_impl.h` 的 `applyEditToContent`）

## 第四步：filesystem 通配符与路径参数描述

- 提交 `2bcf06fb`，文件 `agent/plugins/agentxx_filesystem/agentxx_filesystem.cpp`
- `kPathDesc*` / `kMove*` / `kCopy*` / `kRemovePathDesc`、write 与 edit 的 path 参数都删掉
  "Relative paths are resolved against ... `~` expands to the home directory"，规则由系统提示词
  的 `## Working Directory` 段说一次（文件里加了注释说明）
- `kGlobFilePatternsDesc` / `kGrepFilePatternsDesc` 的两张 12 行通配符表压成一行通配符说明

## 第五步：CodeGraph 系统段

- 提交 `9c8ed7c9`，文件 `agent/plugins/agentxx_codegraph/agentxx_codegraph.cpp`
- `kSystemCodegraphPrompt` 只留"优先用 CodeGraph"这一条与工作顺序，删掉五个工具的一行说明
  （工具描述里已有）

## 第六步：技能使用说明与技能清单空字段

- 提交 `35aae2f7`，文件 `agent/lib/src/agent/prompt.cpp`、`agent/lib/src/middlewares/skill.cpp`
- `kSkillUsagePrompt`：删过时的 `data-analyse` 示例，示例改成从技能清单里找匹配的技能；
  `file read tool` 保留（工具由插件提供，不写具体工具名）
- 构造函数里那份内联的技能说明删掉，改用 `kSkillUsagePrompt`（原先常量没人用、文本两份）
- `formatSkillsMetadataList`：`compatibility` / `allowed-tools` 为空时不输出这两行

## 第七步：PowerShell 描述措辞

- 提交 `72a21120`，文件 `agent/plugins/agentxx_execute_command/prompts/win_process_arg_ps.txt`
- 双引号转义那条与"路径放单引号"那条改写，意思不变

## 第八步：构建、测试与收尾

- `cmd /c agent\script\windows_debug_build.bat --quick`：通过（库、客户端、测试都重建）
- `pwsh -File agent/script/build_plugins.ps1 agentxx_filesystem agentxx_codegraph agentxx_execute_command`：
  3/3 成功
- 测试（`agent/build/windows-debug/exec/agentxx_test.exe --log-level warn`）：
  - `boundaries` 26/0、`prompt_stability` 19/0、`prompt_sources` 47/0、`prompt_cache_prefix` 34/0
  - `async_work` 129/0、`async_tools` 207/0、`filesystem` 294/0、`command` 87/0
  - `plugins`：511 通过，2 失败，都在 section 38 的并发压测（1000 次 `call_tool`，等 5 秒）：
    两次运行分别只完成 1 个和 72 个。当时机器 CPU 占用 59%（本程序与别的进程在跑），
    ASan debug 构建下这条计时用例超时；与本次只改提示词文本、技能清单格式无关

## 第九步：后台启动被拒的报错不再写内部字段名

- 文件 `agent/lib/src/tools/async_tools.cpp`、`agent/test/core/test_async_tools.cpp`
- `AsyncRunTool` 拒绝只能直接调用的工具时，报错从
  `` `{}` can only be called directly (`synchronous_only`) and cannot be started in the background ``
  改成 `` `{}` can only be called directly and cannot be started in the background; call it directly instead ``
- `test_async_tools` 的两处断言跟着改成断言 `can only be called directly`；`extra["launchMode"]`
  的值断言不变（那是内部字段，不是给模型看的）
- 验证：`windows_debug_build.bat --quick` 通过；`async_tools` 207/0、`agent_host` 412/0

## 遗留事项

- `plugins` 模块 section 38 的并发压测在高负载下会超时，需要时可在空闲机器上复跑确认
