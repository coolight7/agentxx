# 计划：提示词措辞整理

## 1. 背景

评审 system prompt 与各工具提示词时发现几类问题：

- 与实现不一致：`[Interrupt]` 说"之后会再跑一次"但没说由谁再跑；`[Error]` 末条与前面
  "按标记判断成败"的说法打架；`agentxx_async_query` 说大结果只给预览、再查一次拿正文，
  实际单条查询直接给全文，任务项里没有第二份；两个超时一处写 `reason` 一处写 `error`；
  `agentxx_filesystem_edit` 只说"替换 `\r\n`"，实际整个文件会被转成 LF 与 UTF-8 写回。
- 读不通：`use clear labels and depict`（`depict` 是内部字段名）、英文断句、被动语态等。
- 重复：`agentxx_agent_run` 把 `agentSessionId` 的续跑规则讲了三遍；`agentxx_async_await`
  两条"已结束的任务"；CodeGraph 系统段与五个工具的描述重复；glob 与 grep 各一份
  12 行通配符表；每个 path 参数都重复相对路径说明。
- 内部细节：提示词里出现 `synchronous_only` 字段名、配置键等。
- 技能说明：示例引用了不存在的 `data-analyse` 技能；技能清单把空的
  `compatibility` / `allowed-tools` 也打印出来。

## 2. 现状调查

| 位置 | 现状 |
|---|---|
| `agent/lib/src/agent/prompt.cpp` | `systemPrompt`（注释规则三条）、`kCoreRuntimePrompt`（`[Error]` / `[Interrupt]`）、`kCoreBehaviorPrompt`、`kSkillUsagePrompt`（常量，无人引用）、构造函数里内联的一份技能说明、`toolPrompt` 表中的内置工具描述 |
| `agent/lib/src/middlewares/skill.cpp` | `formatSkillsMetadataList`（第 37 行）无条件打印 `compatibility` / `allowed-tools` |
| `agent/plugins/agentxx_filesystem/agentxx_filesystem.cpp` | `kDepictEdit`（第 58 行）、`kPathDesc*` / `kMove*` / `kCopy*` / `kRemovePathDesc`、`kGlobFilePatternsDesc` / `kGrepFilePatternsDesc`（第 108、136 行）、write 与 edit 的内联 path 描述 |
| `agent/plugins/agentxx_codegraph/agentxx_codegraph.cpp` | `kSystemCodegraphPrompt` 列出五个工具的用途，与 `defaultToolPrompt` 的 depict 重复 |
| `agent/plugins/agentxx_execute_command/prompts/win_process_arg_ps.txt` | 反斜杠与双引号示例两处措辞 |

约束：

- 提示词文本改动会改变 `AgentPrompt::promptHash()`，不涉及对外接口
- 测试不校验提示词原文（`test_prompt_stability` 只校验段落拼接与动态段），技能清单格式
  没有测试依赖
- 文档只描述到段落归属（`docs/zh-cn/design/index.md` 附录），不列举文本内容，不需要同步

## 3. 方案

按提交分组，每步一个提交：

1. 人设与运行时说明：注释三条、`[Error]` / `[Interrupt]` 标记说明、行为准则两条
2. 异步与 agent 工具：去重、去内部字段名、超时措辞统一、查询结果说明改成实际行为
3. filesystem edit 的换行与编码说明
4. filesystem 的通配符表与路径参数描述
5. CodeGraph 系统段
6. 技能说明与技能清单空字段（`kSkillUsagePrompt` 统一给构造函数用）
7. PowerShell 描述两处措辞
8. 任务记录收尾

## 4. 边界与兼容

- 只改提示词文本与技能清单的输出格式，不改代码行为与对外接口
- 自定义 `systemPrompt` 时内置段照旧拼入，不受本次改动影响
- 技能清单少了两行空字段，按名字找技能不受影响

## 5. 验证

- `agent/script/windows_debug_build.bat --quick` 编译通过
- `agentxx_test --log-level warn` 相关模块：`prompt_stability`、`prompt_sources`、
  `prompt_cache_prefix`、`async_tools`、`plugins`、`boundaries`
- `git ls-files --eol` 检查改动文件为 LF（提交后用 `git show --stat` 核对）

## 6. 风险

- 文字改动可能让某条断言找不到关键字：搜索过测试目录，没有对本次文本的断言
- `kSkillUsagePrompt` 改成构造函数使用后，文本与原来的内联版略有差异（标点），属于预期
