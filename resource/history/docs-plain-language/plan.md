# 计划：文档用词清理与 AGENTS.md 迁移整理

## 1. 背景

`AGENTS.md` 已经长到 1400+ 行，里面同时承担四种职责：项目介绍、架构说明、开发规范、构建与排错手册。
它每次对话都会整体进入上下文，细节越多，真正需要遵守的规则越容易被淹没。另一方面，文档与注释里
仍有一批互联网产品用语和英文直译词（例如"兜底、在途、收口、铁律、水位、透传、回填、事件中枢"），
读代码的人需要先猜它们对应的英文或产品语境。`docs/en` 与 `docs/zh-cn` 的差距也在扩大：
英文侧只有 7 个文件，且内容是较早版本。

## 2. 现状调查

### 2.1 文档

- `docs/zh-cn/develop.md`：开发指南（测试、工具/中间件、权限、错误约定）。
- `docs/zh-cn/build/*.md`：linux / windows / macos / android / cross-linux-for-windows / FAQ。
- `docs/zh-cn/design/*.md`：index（架构）、plugins、events、tui、ui-layer、ffi、configuration、
  config-keys（生成物）、wire-protocol-fields（生成物）、benchmark、security、roadmap、
  test-modules、agentxx-ui-kit。
- `docs/en`：README、develop、build/{android,cross-linux-for-windows,FAQ,linux,windows}、
  design/{index,plugins,ffi}。缺 macos 构建文档与 9 个设计文档；已有文档内容落后于 zh-cn。
- 根目录 `README.md`（中文）与 `docs/en/README.md`（英文）是项目介绍，英文版落后较多。
- `AGENTS.md` 引用了 `docs/README.md`，但该文件不存在。

### 2.2 用词检查

`agent/test/core/test_boundaries.cpp` 的规则 15 已经在扫描 `docs/`、`AGENTS.md` 与
`lib/client/plugins/test/third_party/cxx_*`，停用词包括：宿主、应用侧、基座、装载、载入、承载、
载体、编排、接缝、链路、视角、口径、落地、门禁、颗粒度、票据、台账、钩子、交付，另有 `内核`、
`领域`、`拓扑` 的用法限制。

本次待处理（统计口径：`docs/zh-cn/**/*.md`、`README.md`、`TODOS.md`，以及代码里的注释行）：

| 词 | docs | 代码注释 | 改成 |
|---|---|---|---|
| 兜底 | 10 | 80 | 后备 |
| 在途 | 2 | 6 | 进行中 |
| 收口 | 0 | 2 | 统一处理 |
| 铁律 | 5 | 3 | 硬性规则 |
| 水位 | 2 | 0 | 峰值 / 占用水平 |
| 冒烟 | 1 | 0 | 快速验证 |
| 透传 | 2 | 8 | 原样传递 |
| 底座 | 1 | 3 | 基础占用 |
| 兜住 | 0 | 4 | 接住 |
| 回填 | 13 | 78 | 写回 |
| 中枢 | 35 | 121 | 中心（事件中心） |
| 明细 | 4 | 3 | 逐项 / 统计 |
| 触达 / 沉淀 | 2 | 0 | 传递到 / 保留 |
| 串起来 | 0 | 3 | 连接起来 |

保留的常用词：复用、对齐（技术含义）、收敛、归零、归一、埋点（项目定义的功能埋点）、
骨架、前置/后置、在线/离线、粒度、面向。

### 2.3 AGENTS.md 的重复内容

`AGENTS.md` 的"功能设计"一节（约 700 行）与 `docs/zh-cn/design/index.md`、`plugins.md`、`events.md`、
`tui.md`、`ui-layer.md`、`configuration.md` 大量重复，只是措辞更密。可以搬进对应设计文档的
"实现要点"小节，`AGENTS.md` 只留规则与入口。

## 3. 方案

### 3.1 用词替换（第一、二步）

1. 先做机械替换（词 → 替代词），只处理注释行与 Markdown/`AGENTS.md`：
   - `兜底` → `后备`；`轮末兜底` → `轮末补入下一轮`（单独处理）
   - `在途` → `进行中`；`收口` → `统一处理`；`铁律` → `硬性规则`
   - `高水位` → `峰值`，其余 `水位` → `占用水平`；`冒烟` → `快速验证`
   - `原样透传` → `原样传递`，其余 `透传` → `原样传递`
   - `兜住` → `接住`；`回填` → `写回`；`明细` → `逐项统计`（按句意微调）
   - `中枢` → `中心`（项目内的 `事件中枢` 统一为 `事件中心`）
2. 逐文件复查替换后的句子，修掉"后备的后备"这类重复与生硬处。
3. 把新增停用词写进规则 15，并加白名单文件（写作规范文档）。

### 3.2 AGENTS.md 精简（第三步）

结构改为：

```text
# Agentxx
- 项目一句话、兼容性
## 工作方式          （规划、history 记录、提交、注释、编码）
## 代码结构          （目录 + 关键类，指向 design/index.md）
## 必须遵守的规则    （插件 ABI、多实例、UI 层、事件中心、展示历史、FFI，各 1~4 行 + 链接）
## 构建与测试        （脚本、插件单独构建、常见构建问题）
## 常见问题          （只留高频且容易踩的，各 1~3 行 + 链接）
## 文档维护          （文档位置、更新要求、用词规范）
```

细节去处：

| 内容 | 去处 |
|---|---|
| 注释/用词/文档写作规范 | 新增 `docs/zh-cn/design/writing-style.md` |
| 插件生命周期、接口表、多实例规则 | `docs/zh-cn/design/plugins.md`（补齐） |
| 事件中心、后台任务 | `docs/zh-cn/design/events.md`（补齐） |
| 展示历史、Delta、会话上下文 | `docs/zh-cn/design/index.md`（补齐） |
| TUI 渲染、侧边栏、消息折叠 | `docs/zh-cn/design/tui.md`（补齐） |
| 界面描述层 | `docs/zh-cn/design/ui-layer.md` |
| 配置归属 | `docs/zh-cn/design/configuration.md` |
| 构建问题、并行编译、vcpkg | `docs/zh-cn/build/*.md` 与 `docs/zh-cn/build/FAQ.md` |
| 测试与新增模块 | `docs/zh-cn/develop.md` |
| 任务记录格式 | 新增 `docs/README.md` 第 3 节 |

### 3.3 docs/zh-cn 整理（第三步）

- 新增 `docs/README.md`（语言入口 + 文档写作与任务记录规范）与 `docs/zh-cn/README.md`（中文索引）。
- 修正失效链接（`AGENTS.md` 指向的 `docs/README.md`、跨文档锚点）。
- 检查 `config-keys.md`、`wire-protocol-fields.md` 的生成说明是否与脚本一致。
- 把各文档里过时的路径/名称（`agentxx_agent_permission`、旧测试模块数、旧协议版本）改对。
- 去重：设计文档之间重复的段落合并到一处，其它处给链接。

### 3.4 docs/en 修正（第四步）

1. 整篇重译（篇幅可控）：`develop.md`、`README.md`、`build/macos.md`、`design/{configuration,
   config-keys,security,test-modules,wire-protocol-fields,ui-layer,agentxx-ui-kit,events}.md`、
   新增 `design/writing-style.md` 与 `docs/en/README`（索引）。
2. 结构同步 + 关键事实修正（篇幅过大）：`design/{index,plugins,tui,benchmark,ffi}.md`。
   在文首标注翻译基准（对应 zh-cn 的提交/日期），并列出尚未同步的章节。
3. 英文用词同样避免直译：`fallback`、`in flight`、`write back` 等按英文技术写作的常规表达。

### 3.5 验证

- `agentxx_test boundaries`（规则 15 与分层规则）。
- `agentxx_test config_keys`（文档里的键名与源码一致）。
- 文档链接检查脚本（相对路径是否存在）。
- 构建：仅文档与注释改动，仍跑一次 `windows_debug_build.bat` 的关键目标与测试模块。

## 4. 风险

- 批量替换可能改坏句子：先小范围替换、逐文件复查；替换只作用于注释/文档。
- 停用词写进规则 15 后，任何遗漏都会让 `boundaries` 失败：按扫描结果清零后再加规则。
- `cxx_*` 是子模块：改动要单独提交并更新指针，主仓库构建才一致。
- 翻译是长期工作：超大文档本轮只做结构与事实同步，避免产出"看着新、实际漏"的内容。
