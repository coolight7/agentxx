# 文档

本目录同时维护中文与英文文档。中文文档是内容基准，英文文档按它翻译。

## 1. 目录

| 路径 | 内容 |
|---|---|
| [zh-cn/README.md](zh-cn/README.md) | 中文文档索引 |
| [en/index.md](en/index.md) | 英文文档索引 |
| `zh-cn/build/` | 各平台构建与依赖说明（linux / windows / macos / android / 交叉编译 / FAQ） |
| `zh-cn/develop.md` | 开发指南：测试、工具与中间件、权限、错误约定 |
| `zh-cn/design/` | 设计文档：架构、插件、事件中心、TUI、界面描述层、FFI、配置、基准、安全等 |
| `en/README.md` | 项目英文介绍（对应根目录 `README.md`） |
| `en/build/`、`en/design/` | 对应中文文档的英文翻译 |

项目规则与"必须遵守的约定"写在根目录 [AGENTS.md](../AGENTS.md)。注释、文档、提交信息的
写法见 [zh-cn/design/writing-style.md](zh-cn/design/writing-style.md)。

## 2. 语言与同步

- 改中文文档时，同步检查英文文档对应章节；暂时无法同步的，在英文文首写"翻译基准"（对应中文
  文档的日期或提交），并列出未同步的章节。
- 新增文档要同时在两个索引里登记语言版本；英文版缺失时在索引里标注。
- 生成物不要手改：`zh-cn/design/config-keys.md` 与 `zh-cn/design/wire-protocol-fields.md`
  分别由配置键扫描与 `AGENTXX_UPDATE_WIRE_SCHEMA=1` 生成，`agentxx_ui_kit.g.h` /
  `agentxx_ui_blocks.g.h` 与对应的 `zh-cn/design/agentxx-ui-*.md` 由 `agent/schema/` 生成
  （`agent/script/gen_ui_kit.ps1`）。脚本生成物统一入口是 `agent/script/gen_all.ps1`
  （`ids` / `ui_kit` / `ffi` 三个目标，`-List` 列出对应生成脚本）。

## 3. 任务记录（`resource/history/`）

跨模块改动、改对外接口、或预计耗时较长的任务，先在 `resource/history/<任务短名>/` 建目录。
目录名用小写英文加短横线，能看出主题（例：`docs-plain-language`、`async-tool-family`）。
目录里放三个文件：

### 3.1 `index.md`（任务卡片）

事后来看这一页就够：

```markdown
# <任务名>

## 目标
- 这次要解决什么问题 (2~5 条)

## 状态
- 进行中 / 已完成 / 暂停 (暂停写原因)

## 范围
- 涉及的模块与文件；明确不做的部分

## 关键决策
- 方案选择与原因；与计划不一致的地方

## 结论
- 最终结果、验证方式、遗留事项
```

### 3.2 `plan.md`（设计方案）

先列提纲再逐节补齐，允许边分析边写；全部写完后通读一遍，去重、调整顺序、补漏项，再开工。

```markdown
# 计划：<任务名>

## 1. 背景          为什么要做，不做的代价
## 2. 现状调查      写到文件与函数一级：现在怎么实现的、有哪些约束
## 3. 方案          分步实施顺序，每步改什么、怎么验证
## 4. 边界与兼容    对外接口、数据格式、旧数据怎么办
## 5. 验证          要跑哪些测试、构建、手工检查
## 6. 风险          可能改坏的地方与回滚方式
```

### 3.3 `work.md`（实施记录）

每完成一步就更新，不要攒到最后补。

```markdown
# 实施记录

## 进度
- [x] 第一步：<内容>（日期）
- [ ] 第二步：<内容>

## 第一步：<内容>
- 改了哪些文件、关键改动
- 验证结果（命令与结论）

## 遗留事项
- 没做完的、绕过的、交给后续处理的
```

`resource/history/` 是历史记录，整理文档、批量改命名时不修改里面的文件（`boundaries` 的用词
检查也跳过该目录）。值得长期保留的结论在收尾时搬到 `docs/zh-cn/design/` 对应分册。

## 4. 自检

- `agentxx_test boundaries`：注释与文档用词、分层规则、接口表清单、平台宏。
- `agentxx_test config_keys`：`config-keys.md` 与源码里的配置键一致。
- 相对链接检查：改动文档路径或标题编号后，确认引用处仍然有效。
