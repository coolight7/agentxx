# 文档用词清理与 AGENTS.md 迁移整理

## 目标

1. 清理 `agentxx`、`cxx_*` 的文档与代码注释里的产品黑话、直译词，改成开发人员常用的说法。
2. 精简 `AGENTS.md`，把细节搬进 `docs/`。
3. 整理、修正 `docs/zh-cn`，补齐文档索引与写作规范。
4. 参照 `zh-cn` 修正 `docs/en`。

## 状态

- 进行中：见 [work.md](work.md)

## 关键决策

- 停用词清单继续放在 `agent/test/core/test_boundaries.cpp` 的规则 15（静态检查，防回潮），
  本次把新增停用词加进去；写作规范说明放 `docs/zh-cn/design/writing-style.md`。
- 停用词只在"说明文字"范围内替换：日志文本、测试数据里的同名词按可读性顺手改，
  但不改标识符、配置键、协议字段。
- `resource/history/**` 是历史记录，不参与批量替换（与规则 15 的豁免一致）。
- `cxx_*` 是独立仓库（git submodule），改动在各自仓库提交，再更新主仓库指针。
- 英文文档以 `zh-cn` 为准：中小篇幅文档整篇重译，超大文档（index/plugins/tui/benchmark）
  先同步章节结构与关键事实，并标注翻译基准。

## 结论

（完成后补）
