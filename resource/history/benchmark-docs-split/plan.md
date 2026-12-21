# 计划：benchmark.md 旧实测数据拆到 benchmark/ 目录

## 1. 背景
`docs/zh-cn/design/benchmark.md` 已经有 2538 行, 从第 8 节起几乎每一节都是一次新的实测,
越往后越长。读者关心的方法 (采集指标、场景清单) 与最新一批数据被大批历史数据挤在后面。

## 2. 现状调查
- `docs/zh-cn/design/benchmark.md`:
  - 第 1~27 行: 标题、说明、用法、数据标注现状 (停在 `2026-10-12 / fc66f870`, 已过时)。
  - `## 0.` ~ `## 4.`: 标注规范、场景清单、采集指标、报告与对比、已知限制 (保留)。
  - `## 5.`、`## 8.` ~ `## 22.`: 各批实测 (拆分对象)。
  - `## 6.`、`## 7.`: 相关实现、与测试的分工 (保留)。
  - `## 23.`: 最新一批实测 (`2026-12-08 / 587a5bb7`, 保留)。
  - 正文有约 100 处 "第 N 节" / "§N" 形式的引用, 其中约 40 处跨小节。
  - 相对链接 15 处指向 `resource/benchmark/`、`resource/history/`、`agent/...`; 另有 8 处
    以 `/resource/...` 开头; 1 处指向 `index.md`。
- 外部引用 (按 `benchmark.md 第 N 节` 或 `§N`):
  - `docs/zh-cn/design/index.md`: 第 18、18.4、9、10、12、8、20.9 节。
  - `docs/en/design/index.md`: sections 8、9、10、12、20.9。
  - `docs/zh-cn/design/implementation-notes.md` / `docs/en/design/implementation-notes.md`: 第 13 节。
  - `docs/zh-cn/build/linux.md`、`windows.md`: 第 9、10、12 节; `macos.md`: 第 9 节。
  - `resource/benchmark/` 各批 `README.md` 与 `harness/README.md`: 第 5、9、10、11、12、13、
    13.3、14、14.1、14.2、15、15.1、16.1、17、19、20、20.7、20.9、21、22 节; 第 0、1、3、23 节
    留在主文档, 不用改。
  - `resource/history/` 里的引用不改 (该目录是历史记录)。
- `boundaries` 规则 15 会扫描 `docs/**` 的所有文件 (含新目录), 用词需要符合规范。
- 没有英文版 benchmark.md (`docs/en/index.md` 标注为 "Chinese only for now")。

## 3. 方案
1. 在 `docs/zh-cn/design/benchmark/` 下按测量批次建 10 个文件 (日期 + 主仓 commit 命名):
   - `2026-09_memory-volume.md` (第 8 节)
   - `2026-09-26_88fee6e0-linux-windows.md` (第 5、9、10、11 节)
   - `2026-09-28_c957b504-windows.md` (第 12、13 节)
   - `2026-10-07_d6e21470-windows.md` (第 14 节)
   - `2026-10-11_5062151e-windows.md` (第 15 节)
   - `2026-10-12_fc66f870-windows.md` (第 16、17 节)
   - `2026-10-17_prefix-cache.md` (第 18 节)
   - `2026-11-26_576f36ce-tui-longctx.md` (第 19 节)
   - `2026-11-28_tui-longctx-gb.md` (第 20 节)
   - `2026-12-05_longctx-7pt.md` (第 21、22 节)
2. 每个历史文件开头加标题与一行说明: 原来在主文档的第几节、节号沿用原编号、方法与标注见主文档。
3. 用脚本按行号切分正文, 同时做两类替换:
   - 跨文件的 "第 N 节" 改成 Markdown 链接 (同文件内保持纯文本);
   - 历史文件里的 `../../../...` 相对链接改成 `../../../../...`。
4. 主文档: 重写开头 (最新一批改为 `2026-12-08 / 587a5bb7`, 第 23 节), 增加 "历史实测数据" 表
   (文件 / 原节号 / 日期与 commit / 内容), 保留第 0~4、6、7、23 节。
5. 更新外部引用: 把指向已搬走小节的链接改为新文件路径, 节号不变。
6. 校验: 相对链接可解析; `agentxx_test boundaries` 通过; 检查改动文件的行尾与编码。

## 4. 边界与兼容
- 节号不变: 避免一次性改动所有引用处的编号。
- `resource/history/` 中出现的旧路径引用保持原样 (历史记录不修改)。
- 数据、表格、结论不改一个字; 只改引用与链接。

## 5. 验证
- `agentxx_test boundaries` (用词、路径、文档检查)。
- 脚本检查 `docs/zh-cn/design/benchmark.md` 与 `benchmark/*.md` 的相对链接全部能解析。
- `git diff --stat` 与行尾检查 (`git ls-files --eol` 或脚本查 CR/BOM)。

## 6. 风险
- 引用改写遗漏: 用正则扫描每个新文件里剩下的 "第 N 节" / "§N", 逐条确认是同文件引用或主文档引用。
- 链接层级写错: 用脚本按文件所在目录解析每条相对链接。
- 用词检查失败: 新写的标题与说明遵循 `writing-style.md` 的用词规则。
