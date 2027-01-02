# 提示词措辞整理

## 基准

- 日期：2027-01-02
- 提交：`90cdc44b`
- 难度：B
- 分类：优化

## 目标

- 修正 system prompt 与工具提示词里读不通、与实现不一致的句子
- 合并重复的说明：agent 会话工具、异步工具族、通配符表、文件路径参数
- 提示词里不写启动方式一类的内部字段名（`synchronous_only` 等）
- 修正技能使用说明的过时示例；技能清单不输出空的元数据字段

## 状态

- 进行中

## 范围

| 位置 | 内容 |
|---|---|
| `agent/lib/src/agent/prompt.cpp` | 人设的注释规则、`[Interrupt]` 与 `[Error]` 标记说明、通用行为准则、技能使用说明、内置工具提示词 |
| `agent/lib/src/middlewares/skill.cpp` | 技能清单里为空的元数据字段不输出 |
| `agent/plugins/agentxx_filesystem/agentxx_filesystem.cpp` | edit 的换行与编码说明、glob/grep 的通配符表、路径参数描述 |
| `agent/plugins/agentxx_codegraph/agentxx_codegraph.cpp` | CodeGraph 系统段去掉与工具描述重复的清单 |
| `agent/plugins/agentxx_execute_command/prompts/win_process_arg_ps.txt` | PowerShell 描述的两处措辞 |

不做（按要求保持原样）：把仓库专属规则（停用词表、逐模块写设计文档、benchmark 前看系统负载）
搬出 systemPrompt；合并 `You never manage the context limit yourself` 与
`Content being moved does not mean the context is insufficient` 两条；把技能使用说明里的
`file read tool` 改成具体工具名；性能测试、十六进制查看、破坏性操作确认三条。

## 关键决策

- `file read tool` 不写成 `agentxx_filesystem_read`：读文件工具由插件提供，不一定装了
- 提示词不写内部字段名，改成模型能照着做的说法
- 文件路径的相对路径规则由 `## Working Directory` 段统一说明，参数描述只写是什么路径
- 技能使用说明原来在 `prompt.cpp` 里有两份（`kSkillUsagePrompt` 常量没人用，构造函数里又
  内联抄了一份），统一用常量，避免以后只改一份

## 结论

- 待补
