# 文档用词清理与 AGENTS.md 迁移整理

## 基准

- 日期：2026-12-01
- 提交：`9aed9ec9`
- 难度：A
- 分类：文档

## 目标

1. 清理 `agentxx`、`cxx_*` 的文档与代码注释里的产品黑话、直译词，改成开发人员常用的说法。
2. 精简 `AGENTS.md`，把细节搬进 `docs/`。
3. 整理、修正 `docs/zh-cn`，补齐文档索引与写作规范。
4. 参照 `zh-cn` 修正 `docs/en`。

## 状态

- 已完成（英文大文档仍需继续补齐，见"遗留"）

## 范围

- `AGENTS.md`、`README.md`、`docs/**`、`agent/plugins/*/README.md`
- `agent/{lib,client,test,plugins,tools}` 与 `cxx_*` 的注释
- 不在范围：`resource/history/**`（历史记录）、`agent/third_party/` 上游库

## 关键决策

- 停用词清单继续放在 `agent/test/core/test_boundaries.cpp` 的规则 15（静态检查，防回潮），
  本次新增 14 条；写作规范说明放 `docs/zh-cn/design/writing-style.md`，该文件整篇豁免。
- 停用词只在说明文字范围内替换：日志文本、测试数据里的同名词按可读性顺手改，
  但不改标识符、配置键、协议字段与接口表 IID。
- `cxx_*` 是独立仓库（git submodule），改动在各自仓库提交，再更新主仓库指针。
- 英文文档以 `zh-cn` 为准：中小篇幅文档整篇重译；超大文档（index/plugins/ffi）先同步结构、
  缺失小节与关键事实，并在文首标注翻译基准与未同步章节。

## 结论

- 用词清理：14 个产品用语/直译词从文档与注释中清零，并由 `boundaries` 规则 15 拦住回退。
- `AGENTS.md` 1489 行 → 约 330 行，细节迁入 `writing-style.md`、`implementation-notes.md`、
  `develop.md`、`build/FAQ.md` 与各设计文档。
- 文档重新组织：新增 `docs/README.md`（含任务记录格式）与 `docs/zh-cn/README.md` 索引，
  修正 20 余处过时名称、失效链接与重复内容。
- 英文文档：6 篇新增/整篇翻译，4 篇重写或补充，3 篇超大文档加翻译基准与缺失小节。
- 验证：`boundaries` 22 项、`config_keys` 220 项通过；381 条相对链接 0 失效；改动文件均为 LF。

## 遗留

- `docs/en/design/{index,plugins,ffi}.md` 仍是旧版翻译，需要逐章补译。
- `events.md`、`tui.md`、`benchmark.md`、`roadmap.md`、`build/macos.md` 与生成物文档没有英文版
  （`docs/en/index.md` 已列出）。
- 未重编插件 DLL；运行插件相关测试前需要执行 `agent/script/build_plugins.*`。
