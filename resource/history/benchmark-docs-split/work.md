# 实施记录

## 进度
- [x] 读 benchmark.md 全文, 列出章节边界、内部引用与外部引用 (日期: 2026-12-21)
- [x] 写拆分脚本, 生成 `docs/zh-cn/design/benchmark/` 下 10 个历史文件与新主文档
- [x] 改写历史文件与主文档里的跨节引用 (改为链接), 调整相对链接层级
- [x] 更新外部文档与 `resource/benchmark/` README 的引用
- [x] 校验: 链接、行尾/编码、行数对账、`agentxx_test boundaries`
- [x] 补记 `docs/zh-cn/README.md` 与 `docs/en/index.md` 的目录说明

## 第一步: 拆分脚本
- 脚本位置: 临时目录 `split_benchmark.py` (不入库), 按原文档行号切分:
  - 第 283~351 (第 5 节)、440~786 (第 9~11 节) → `2026-09-26_88fee6e0-linux-windows.md`
  - 369~439 (第 8 节) → `2026-09_memory-volume.md`
  - 787~1041 (第 12、13 节) → `2026-09-28_c957b504-windows.md`
  - 1042~1162 (第 14 节) → `2026-10-07_d6e21470-windows.md`
  - 1163~1324 (第 15 节) → `2026-10-11_5062151e-windows.md`
  - 1325~1605 (第 16、17 节) → `2026-10-12_fc66f870-windows.md`
  - 1606~1779 (第 18 节) → `2026-10-17_prefix-cache.md`
  - 1780~1921 (第 19 节) → `2026-11-26_576f36ce-tui-longctx.md`
  - 1922~2219 (第 20 节) → `2026-11-28_tui-longctx-gb.md`
  - 2220~2389 (第 21、22 节) → `2026-12-05_longctx-7pt.md`
  - 28~282 (第 0~4 节)、352~368 (第 6、7 节)、2390~2538 (第 23 节) 留在主文档
- 每个历史文件加 4 行头: 标题、空行、说明 (`> 原 benchmark.md 第 N 节; ...`)、空行。
- 逐行替换 65 处: 跨文件引用改成 Markdown 链接, 同文件引用保持纯文本,
  历史文件里的 `../../../` 相对链接改成 `../../../../`。

## 第二步: 外部引用
- `docs/zh-cn/design/index.md`: 7 处 (第 18、18.4、9、10、12、8、20.9 节)。
- `docs/en/design/index.md`: 4 处 (sections 8、9、10、12、20.9); `docs/en/design/implementation-notes.md`: 1 处。
- `docs/zh-cn/design/implementation-notes.md`: 1 处。
- `docs/zh-cn/build/linux.md` (3 处)、`windows.md` (2 处)、`macos.md` (1 处)。
- `resource/benchmark/` 下 12 个 README 与 `harness/README.md` (该目录被 `.gitignore` 排除,
  改动只在本地工作区生效)。
- `resource/history/` 里的旧引用保持原样 (历史记录不改)。

## 第三步: 验证
- `agentxx_test boundaries --log-level warn`: passed=24 failed=0。
- 链接检查 (Python): 35 个改动/新增文件的相对链接全部可解析 (另有 4 处是代码片段里的
  `](...)`, 与 Markdown 无关); 无 CR、无 BOM。
- 内容对账: 10 个历史文件的非空行数与原文对应区间逐项相同; 主文档非空 370 行
  (含新增的历史表与说明), 原文保留区 335 行。
- 引用扫描: 历史文件里剩下的 "第 N 节" 都是同文件引用或指向主文档; 主文档里只剩第 0~4、
  6、7、23 节编号 (其它引用已改成链接)。

## 遗留事项
- `resource/benchmark/` 被 `.gitignore` 排除, 该目录 README 的改动不会出现在 git diff 里。
- 工作区里还有与本任务无关的未提交改动 (代码文件、`TODOS.md`、
  `resource/history/architecture-review-2/work.md` 等), 未动它们。
