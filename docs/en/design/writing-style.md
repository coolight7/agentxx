# Writing Style (Comments, Documents, Commit Messages)

> Related: project rules in [AGENTS.md](../../../AGENTS.md), task record format in
> [docs/README.md](../../README.md), document index in [docs/en/index.md](../index.md).

This style guide covers three things: code comments, documents and commit messages. The goal is
simple: a reader should understand what a piece of code or a document says without first guessing
which English word a term came from, or learning an internal product name.

## 1. Word Choice

Three principles:

1. **Describe what the code actually does.** "Write the result back to the session" is clearer than
   a product term; "use the default when the value is missing" is clearer than a metaphor.
2. **Use everyday developer wording.** "load / implement / call site / callback / task table / hand
   over" are ordinary words. Internet-product filler (empower, lever, combined punch, closed loop)
   says nothing specific and is not used at all.
3. **Do not translate word by word.** Decide what the Chinese sentence means, then write it. Terms
   produced by translating English morpheme by morpheme must be translated back in the reader's
   head; avoid them.

### 1.1 Term Mapping

The left column lists words we no longer use in Chinese text; the right column gives the wording
to use instead.

| Do not write | Write instead | Note |
|---|---|---|
| 宿主 / 应用侧 | 主程序, 嵌入方程序 | Use "embedding application" when the FFI host calls this library |
| 基座 | 插件框架 | |
| 装载 / 载入 | 加载 | Fixed phrases such as "挂载入口" are unaffected |
| 承载 / 载体 | 保存, 包含, 提供, 内容, 数据块 | Pick by meaning |
| 编排 | 调度, 组织 | |
| 接缝 | 对接点 | |
| 链路 | 流程, 调用路径 | |
| 视角 | 角度 | |
| 口径 | 规则, 定义 | |
| 落地 | 实现 | |
| 门禁 | 校验, 检查 | |
| 颗粒度 | 划分粗细, 粒度 | |
| 票据 | 等待登记, 请求 | A registration that waits for a result is a "wait registration" |
| 台账 | 任务表, 记录 | Product words such as "平台账号" are fine |
| 钩子 | 回调, 通知, 接入点 | |
| 交付 | 交给, 投递, 发送 | |
| 在途 | 进行中, 未完成 | in flight |
| 收口 | 统一处理, 收尾 | |
| 铁律 | 硬性规则 | |
| 水位 | 峰值, 占用水平 | Write "峰值" for high water mark |
| 触达 | 传递到, 送达 | |
| 沉淀 | 保留, 积累 | |
| 冒烟 | 快速验证 | Write "快速验证" for smoke test |
| 透传 | 原样传递 | |
| 底座 | 基础, 公共入口 | |
| 兜住 | 捕获, 拦截, 保证 | Pick by meaning, do not translate literally |
| 回填 | 写回, 补齐 | "写回" for writing a result back, "补齐" for filling missing fields |
| 中枢 | 中心 | `EventHub` is always "事件中心" |
| 串起来 | 连接起来, 推进 | |
| 落盘 | 写入磁盘, 保存到磁盘 | |
| 落库 | 写入数据库 | |
| 骨架 | 结构, 框架, 模板 | "框架" for the shared implementation inside a library |
| 拉起 | 启动 | "取出执行" for taking an item out of a queue |
| 收束 | 结束, 收尾 | |
| 装配 | 创建, 初始化 | |
| 拼装 | 拼接, 生成 | "拼接" for joining strings, "生成" for building an object |
| 闸门 | 检查, 拦截 | |
| 重活 | 耗时操作 | |
| 开箱即用 | 直接可用 | |
| 槽位 | 插槽, 位置 | "插槽" for a UI `slot`, "位置" for an array index |
| 摘除 | 移除 | |
| 回执 | 应答 | |
| 契约 | 约定 | |
| 赋能 / 抓手 / 组合拳 / 弹药 | Describe the concrete action | They carry no specific meaning; do not use them |
| 倒逼 / 脱节 | 迫使, 不一致 | |
| 旗标 / 旁路 / 闭环 | 标记, 绕过, 完整流程 | |
| 感知度 / 方法论 / 点线面 / 体验度量 / 信息屏障 | Describe the concrete content | |
| 鲁棒性 / 心智 / 卡点 / 打法 / 复盘 / 拉齐 / 生态位 | 稳定性, 认知负担, 阻塞点, 做法, 回顾, 保持一致, 定位 | |
| 矩阵 | 清单, 组合, 支持情况 | Write "平台支持" for a platform matrix, "场景清单" for a scenario matrix |
| 归一 / 归一化 | 规范化, 统一为 | Not for paths or values; numeric and image normalization (0..1 normalization, mean/std normalization, normalized distance) keeps its wording |
| 语义对齐 / 已对齐 | 语义一致, 已与…一致, 已提供 | `对齐` itself stays for text and memory layout |
| 收敛 | 集中到一处, 合并, 减少 | Numeric iteration terms (convergence check, convergence threshold) stay |
| 存在性 | 是否存在 | "Path existence check" becomes "check whether the path exists" |
| 可观测性 | 监控与诊断 | The umbrella term for metrics and diagnostic bundles |
| 平台化 | 按平台改写 | For example rewriting library file extensions per platform |
| 拆解 | 拆分 | |
| 大概率 | 通常 | |
| 东西 | 内容, 对象, 注册项, 数据 | Use a concrete noun instead of "this thing" |
| 免得 | 以免 | |
| 顺手 | 同时, 一并 | |
| 弄坏 / 弄错 / 弄反 | 破坏, 写错, 写反 | |
| 踩坑 / 踩过的坑 | 遇到问题, 容易出问题 | |

### 1.2 Wording We Keep

- "兜底" (fallback): a common Chinese word; use it as is, including "兜底发送" for `fallbackReply`.
- "埋点" (feature point): `agentxx.agent.*` is a defined concept (value points declare a capability only, notify points declare a channel only); keep using it.
- "对齐" (align): an ordinary word for text and memory layout, such as byte alignment, left
  alignment, scrolling a row to the top, or keeping a request prefix identical.
- "归一化": numeric and image normalization, such as 0..1 normalization or normalized distance.
- "收敛判定" / "收敛检测" / "收敛阈值": fixed terms in training and iteration.
- "可见性", "结构化", "序列化": ordinary technical words.
- "挂载", "句柄", "回调", "投递", "序列化", "幂等", "复用": ordinary developer words.
- "事件中心", "后台任务", "展示历史", "功能埋点", "界面描述层": project concepts. Write the full
  name when they first appear.

### 1.3 Parentheses and Tone

Parentheses hold a unit, a value range, a short note after `=`, or a very short clarification, for
example `(milliseconds)`, `(default 8)`, `(0 means unlimited)`. Do not write:

- a whole sentence in parentheses, especially one that needs nested parentheses; move it into the
  sentence or drop it, because the comment already says what the code does;
- a restatement such as "that is, ..." inside parentheses;
- colloquial Chinese wording (东西, 顺手, 免得, 弄坏, 搞定); write 内容, 同时, 以免, 破坏, 完成;
- direct address to the reader ("note that", "never do this"); state the constraint as a plain
  sentence, for example "do not wait here".

## 2. Code Comments

- Use `///` for multi-line comments. The first line states what the function or type does.
- Document parameters and return values with fixed labels; not every parameter needs one:

```c++
/// Convert an ASCII letter to lower case
/// - Supports **unicode** input; [A, Z] becomes [a, z], other values are returned unchanged
/// - Related: upper case in [charToUpper]
///
/// - `args`:
///     - [c] single unicode code point, should be >= 0
///
/// - `return` the lower-case letter, or the original value
int charToLower(int c);
```

- Explain "why" and "what to watch out for"; do not repeat what the code already says.
- Do not put task ids or priority markers (`A1`, `C2`, `P0`) in comments.
- Do not delete existing comments when editing code; update comments that no longer match the code.
- Chinese comments use normal Chinese punctuation and wording; avoid abbreviations only insiders know.

## 3. Documents

- Documents live under `docs/zh-cn/` (Chinese, source of truth) and `docs/en/` (English
  translations). After changing a Chinese page, check the matching English page; when the English
  page is not synchronized yet, state the translation base at the top.
- One document covers one topic. Merge duplicated paragraphs into one place and link to them.
- Section numbers (`## 1.`, `### 1.2`) are used by other documents when referencing; do not
  renumber a referenced section without updating every reference.
- Use backticks for code identifiers, config keys, protocol fields and file paths; use code blocks
  for examples.
- Generated files (`config-keys.md`, `wire-protocol-fields.md`, `agentxx_ui_kit.g.h`, ...) are not
  edited by hand. Change the generator or the source definition, regenerate, and put the command in
  the commit message.
- Tables are for lookup data only; put long explanations in the body text.
- English documents follow normal technical writing: imperative mood, present tense. Use `fallback`,
  `in flight`, `write back` as English does, not as word-for-word renderings of Chinese terms.

## 4. Commit Messages

Format: `scope: what changed`; add the reason in the body when needed.

```text
plugins: report tool results in two parts (text + metadata)
docs: use plain wording in Chinese documents
build: fix broken incremental builds after splitting MSVC targets
```

- Scope is a module or directory name (plugins, docs, build, tests, events, TUI, ...), not a task id.
- One commit does one thing. Commit document rewrites separately from code changes so they can be
  reverted independently.
- Commit messages are written in Chinese, matching code comments.

## 5. File Encoding and Line Endings

Every file we write is **UTF-8 (no BOM) + LF**: code (`agent/lib` `agent/client` `agent/test`
`agent/benchmark` `agent/plugins` `agent/tools`), scripts (`agent/script`, `tool`), documents
(`docs`, `resource`), configuration (`*.yaml` / `*.json` / `.env`), schemas and generated files
(`agent/schema`, `agent/client/schema`).

Why: the same file is used on Linux, Windows and macOS. CRLF breaks the shebang of shell scripts,
turns a one-line change into a whole-file diff, and adds a `\r` to string and hash comparisons.

- Exception: `agent/third_party/` contains upstream repositories (including submodules); keep their
  line endings and encoding. Only files we add or modify must be LF.
- Check: `git ls-files --eol`; files you changed should report `w/lf`.
- On Windows, `Out-File` / `Set-Content` / `Add-Content` and Notepad write CRLF by default, and some
  IDEs do the same for new files. Select LF explicitly. Store Chinese as UTF-8 and do not add a BOM
  (a BOM ends up inside string literals and breaks checks such as `starts_with`).

## 6. Automated Checks

- Rule 15 of the `boundaries` module scans code comments and documents under the directories
  listed in `agent/schema/boundaries.json` (`terminology.scanDirs`, including `docs/**`,
  `AGENTS.md` and the in-house `cxx_*` libraries) and fails on any retired term. The word list,
  exceptions and exempt files live in the `terminology` section of that file; the check logic is
  in `agent/test/core/test_boundaries.cpp`; this document is exempt as a whole.
- Rule 17 checks platform macros: use `XX_IS_*_D` in code, not compiler built-ins.
- When adding a retired term, clean every hit first, then add it to `terminology.words`;
  otherwise the build is blocked by its own rule.
- Fixed phrases and numeric terms go into `terminology.words[].exceptInLine` (any hit on the
  line exempts the word); uses allowed only before certain suffixes go into
  `terminology.suffixRules`, and identifier-only words go into `terminology.lineRules`.
- Scan lower bounds are in `scanMinFiles` and `terminology.minScannedPercent` of the same file.
