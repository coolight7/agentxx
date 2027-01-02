# benchmark.md 旧实测数据拆到 benchmark/ 目录

## 基准
- 日期：2026-12-22
- 提交：`5bf5058a`
- 难度：B
- 分类：文档

## 目标
- 把 `docs/zh-cn/design/benchmark.md` 里第 5、8~22 节的历史实测拆到
  `docs/zh-cn/design/benchmark/` 下的多个文件, 主文档只保留采集方法、场景清单与最新一批
  实测 (第 23 节)。
- 其它文档与 `resource/benchmark/` 里按 "第 N 节" 写下的引用继续可用。

## 状态
- 已完成

## 范围
- 主文档: `docs/zh-cn/design/benchmark.md` (2538 行 → 464 行)。
- 新增: `docs/zh-cn/design/benchmark/` 下 10 个历史实测文件, 按测量批次 (日期 / 主仓 commit) 命名。
- 引用更新: `docs/zh-cn/design/index.md`、`docs/zh-cn/design/implementation-notes.md`、
  `docs/en/design/index.md`、`docs/en/design/implementation-notes.md`、
  `docs/zh-cn/build/{linux,macos,windows}.md`、`docs/zh-cn/README.md`、`docs/en/index.md`、
  `resource/benchmark/` 下 13 个 `README.md`。
- 不改: `resource/history/` (历史记录不动); 数据本身 (表格与结论逐字保留)。

## 关键决策
- **节号沿用原文档编号**: 历史文件保留 `## 5.`、`## 12.` 等编号, 主文档保留 0~4、6、7 与 23。
  这样各处 "第 N 节" 的引用不用改号, 只把链接目标换成新文件; 主文档的编号有空缺, 由
  "历史实测数据" 一节说明。
- **按测量批次分文件**: 同批的多个小节放在一个文件里 (例如第 12、13 节同在
  `2026-09-28_c957b504-windows.md`), 文件名与 `resource/benchmark/` 的目录名对应。
  同文件内的 "见第 N 节" 保持纯文本, 跨文件的改成 Markdown 链接。
- **相对链接加一层 `../`**: 历史文件比原文档深一层, 正文里的 `../../../resource/...`
  等相对链接同步改成 `../../../../resource/...`; 以 `/resource/...` 开头的链接保持原样。

## 结论
- 主文档保留: 历史数据表、第 0~4 节 (标注规范 / 场景清单 / 采集指标 / 报告与对比 /
  已知限制)、第 6 节 (相关实现)、第 7 节 (与测试的分工)、第 23 节 (最新实测 `2026-12-08 / 587a5bb7`)。
- 历史文件: 第 8、5/9/10/11、12/13、14、15、16/17、18、19、20、21/22 节, 共 10 个。
- 校验: 相对链接全部可解析; `agentxx_test boundaries` 通过 (用词检查覆盖新文件)。
