# agentxx 客户端专属块

> 本文件由 `tools/gen_ui.dart` 生成，请勿手工修改。
> 定义来源：`agent/schema/agentxx-ui-kit.def.json + agent/schema/agentxx-ui-blocks.def.json`

这些块只属于 `agentxx`：其它客户端遇到它们会整块忽略（不是“不支持”，而是不属于自己）。字段解析与回写按定义里的字段表完成。

| 块 | 不支持时的降级 | 展开字段 | 纯文本配方 |
|---|---|---|---|
| `agentxx.Diff` | plainTextMono | — | fallback |
| `agentxx.Diagram` | plainTextMono | — | fallback |

## 追加的枚举取值

这些取值只在 `agentxx` 里有效（基础取值仍然可用）。

| 枚举 | 追加取值 |
|---|---|
| `color` | `tool` / `thinking` / `user` / `assistant` / `system` |

## `agentxx.Diff`

差异对比：路径 + 旧内容 + 新内容。渲染形态由本客户端决定（整行统一视图；行太长时按宽度折行），其它客户端不实现这个块

| 字段 | 类型 | 必填 | 默认值 |
|---|---|---|---|
| `path` | string | 否 | — |
| `oldStr` | string | 是 | — |
| `newStr` | string | 是 | — |

## `agentxx.Diagram`

状态图：mermaid 文本（本客户端只认 stateDiagram-v2 的子集，认不出的行按源码显示）

| 字段 | 类型 | 必填 | 默认值 |
|---|---|---|---|
| `mermaid` | string | 是 | — |
