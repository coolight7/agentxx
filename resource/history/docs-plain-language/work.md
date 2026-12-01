# 实施记录

## 进度

- [x] 第一步：docs/zh-cn 与根 README/TODOS 的用词替换
- [x] 第二步：代码注释用词替换（agentxx 与 cxx_*），规则 15 增加停用词
- [x] 第三步：AGENTS.md 精简 + 细节迁入设计文档 + docs 索引/写作规范
- [x] 第四步：docs/en 修正（中小文档重译、超大文档同步结构与关键事实）
- [x] 第五步：验证（boundaries / config_keys / 链接检查）

## 第一步：文档用词

改动文件：`README.md`、`TODOS.md`、`docs/zh-cn/design/{benchmark,configuration,events,ffi,index,plugins,roadmap,tui}.md`、
`docs/zh-cn/develop.md`。

- `兜底` → `后备`（"轮末兜底" 单独改为 "轮末补入下一轮"）
- `在途` → `进行中`；`收口` → `统一处理`；`铁律` → `硬性规则`
- `高水位` → `峰值`；`冒烟验证` → `快速验证`；`透传` → `原样传递`
- `回填` → `写回`（迁移场景单独改为 `补齐`）；`明细` 保留（"用量明细" 是正常用法）
- `事件中枢` → `事件中心`；`底座` → `基础`；`串起来` → `连接起来`；`卸载到线程池` → `交给线程池`
- `堆明细` → `堆分配统计`；`插件底座` → `插件基础占用`
- 复查并修正了替换后生硬的句子（"事件事件中心"、README 里把示例词一起换掉等）

验证：逐文件 `git diff` 复查；用脚本统计 14 个停用词在 docs 内清零。

提交：`1ce8fc8d`（文档: 中文文档与 README 改用通俗用词）。

## 第二步：代码注释

范围：`agent/lib`、`agent/client`、`agent/test`、`agent/plugins`、`agent/tools`、
`agent/third_party/cxx_utilxx_base|utilxx|pluginxx|pluginxx_ui` 的注释行。

- 注释行替换与第一步同一张对照表；`回填` 按语境区分 `写回` / `补齐`
- `票`（驱动票 / 续票 / 要票）改为 `驱动请求` / `续请求` / `申请驱动`，`进行中的票` 改为 `进行中的请求`
- 非注释位置：日志文本、系统提示词示例词表、测试数据里的同名词一并改（chatbot 日志、
  summarization、pluginxx_ui 测试名与字符串、net_hub 注释等）
- `agent/plugins/agentxx_chatbot/README.md`、`agent/plugins/AGENTS.md` 同步替换
- `agent/test/core/test_boundaries.cpp` 规则 15 新增 14 条停用词，并加整篇豁免名单
  （`docs/{zh-cn,en}/design/writing-style.md`）

验证：`agentxx_test boundaries`（22 项全过）；`git diff` 抽查注释语义，修正了
"公共基础"→"公共入口"、"直接统一处理"→"直接收尾"、"逐步连接起来"→"逐步推进" 等生硬处。

提交（子模块各自提交，再更新主仓库指针）：
- `cxx_utilxx` 2fd7405、`cxx_pluginxx` 704e35b、`cxx_pluginxx_ui` f0d0d06
- 主仓库 `d71928d2`（注释: 改用通俗用词…）

## 第三步：AGENTS.md 与 docs 整理

- `AGENTS.md` 从 1489 行压到约 330 行：工作方式、代码结构、硬性规则、构建与测试、
  常见问题速查、文档维护；细节全部指向 docs。
- 新增 `docs/zh-cn/design/writing-style.md`：用词原则、术语对照表（含本次新增停用词）、
  注释/文档/提交信息写法、文件编码与换行、自动检查。
- 新增 `docs/zh-cn/design/implementation-notes.md`：协程帧、结构化绑定告警、协程闭包生命周期、
  插件表调用形态、asio 析构顺序、Windows 控制台状态、SSE 收尾、"卡在 llm 节点"、重试与压缩、
  测试辅助约定。
- 新增 `docs/README.md`（文档目录、语言同步、任务记录三文件格式）与 `docs/zh-cn/README.md`（中文索引）。
- `docs/zh-cn/develop.md`：测试模块清单改为指向生成物 `test-modules.md`；工具结果约定改为
  `ToolResult{text,status}`；权限表名与编译排障更新。
- `docs/zh-cn/build/FAQ.md`：新增增量编译（vcpkg / `/FS` `/MP` / 拆分 OBJECT 工程）、
  安装前缀头文件、插件单独构建、运行中占用四节。
- 修正失效链接：`docs/zh-cn/design/index.md` 的 `resource/history` 相对路径、
  `plugins.md` 的 `plugin_kit.h` 引用、`docs/zh-cn/README.md` 的英文索引路径。
- 修正过时名称：`agentxx_agent_permission` 保持接口表 IID 不变（域内名 `agentxx.agent.permission`
  只用于说明），`agentxx_async_start` → `agentxx_async_run`。

验证：`boundaries` 22 项通过（规则 7~10 要求 AGENTS.md 写明 18/16 张接口表，已补）；
`config_keys` 220 项通过；链接检查脚本 0 个失效链接（381 条相对链接）。

提交：`4e874cfb`（文档: 精简 AGENTS.md…）。

## 第四步：英文文档

新增（整篇翻译，文首标注翻译基准）：
`docs/en/design/writing-style.md`、`implementation-notes.md`、`configuration.md`、`security.md`、
`ui-layer.md`、`docs/en/index.md`（英文文档索引）。

重写/更新：
- `docs/en/develop.md`：按当前中文版重译（测试模块、工具结果、插件开发、编译排障）。
- `docs/en/build/FAQ.md`：重译并补上增量编译等四节。
- `docs/en/README.md`：补齐 Download / Screenshots，替换已过时的特点列表（24+ 小时、10 亿 token、
  插件/事件/后台任务/多模态等），更新兼容性表，加翻译状态说明。
- `docs/en/design/index.md`：新增缺失的 3 个小节（JSONL 模式、内存占用与分配器调整、
  文件编码与换行），文首加翻译基准。
- `docs/en/design/plugins.md`：接口表 IID/版本修正（`agentxx_agent_permission` v3）、
  "Three Iron Rules" 改为 "Three Hard Rules"，文末补 §16~23 的中文版索引。
- `docs/en/design/ffi.md`：文首加翻译基准。

说明（未完成部分）：`docs/en/design/{index,plugins,ffi}.md` 是较早版本的翻译，本轮只同步了
结构、缺失小节与关键事实；`events.md`、`tui.md`、`benchmark.md`、`roadmap.md`、`build/macos.md`
与三份生成物文档暂无英文版，`docs/en/index.md` 的 "Chinese only for now" 已如实列出。

## 第五步：验证

- `agentxx_test boundaries`：22 项通过。
- `agentxx_test config_keys`：220 项通过。
- 链接检查：381 条相对链接，0 个失效。
- 行尾检查：本次改动的 19 个文件均为 LF，无 BOM。
- 未做的验证：`agentxx` / 插件的完整重建（本轮只改注释、文档与新增文件，未改实现；
  插件 DLL 未重编，运行插件相关用例前需要按 `build_plugins` 脚本重编）。

## 第六步：第二批用词替换与规则 15 修正

用户在清点清单上逐项确认后，第二批停用词全量替换（`一、二` 两组 + `灰度` / `值守` / `回执` / `契约`）。

对照表（详见 `docs/zh-cn/design/writing-style.md` 术语表）：

| 原词 | 改成 | 处理要点 |
|---|---|---|
| 落盘 | 写入磁盘 / 保存 | `待落盘队列` → `待写入磁盘队列`；错误文本里的同名词一并改 |
| 落库 | 写入数据库 | 与 `落盘` 区分：会话消息进 SQLite 用这一条 |
| 骨架 | 结构 / 框架 / 模板 | 指各库公共实现时写"框架"，指格式模板时写"格式"/"模板" |
| 拉起 | 启动 / 取出执行 | 从队列取出执行写"取出执行" |
| 收束 | 结束 / 收尾 | `收束协议` → `结束流程` |
| 装配 | 创建 / 初始化 | `装配顺序` → `创建顺序` |
| 拼装 | 拼接 / 生成 | 字符串相加用"拼接"，建对象用"生成" |
| 组装 | 拼接 / 生成 | 同上；`组装器` → `构建器` |
| 闸门 / 安全闸 | 检查 / 拦截 | |
| 重活 | 耗时操作 | |
| 开箱即用 | 直接可用 | |
| 一键（按钮 / 更新 / 检查） | 提交按钮 / 一条命令更新 / 一次命令检查 | 保留 `同一键位` 一类正常用法 |
| 节拍 | 周期 / 定时 | `刷新节拍` → `刷新周期`，`节拍在跑` → `定时器在跑` |
| 宿主 | 主程序 / 外层 App | iOS 的 `宿主 App` 改 `外层 App` |
| 吃掉 / 吞掉 / 吐 / 喂 / 塞进 | 拦截·占用·取走 / 忽略 / 输出 / 传给 / 插入 | 按句意逐处改，例如 `Expanded 吃掉剩余宽度` → `占满` |
| 槽位 | 插槽 / 位置 | 界面 `slot` 写"插槽"，数组下标写"位置"（`outMsgs` 对应位置、图类型登记项） |
| 摘除 | 移除 | |
| 组装（保留）| — | 仅当确实是"拼接字符串/JSON"时保留"拼接" |
| 我们 | 本项目 | 文档与注释里的第一人称 |
| 明细 | 详情 | |
| 灰度 | 预发布 / 部分环境 | |
| 值守 | 自动（跑测试） | `无人值守跑测试` → `自动跑测试` |
| 回执 | 应答 | FFI 提交/应答模型；`ack` 说明行改"通用确认"，避免与 wire 应答混淆 |
| 契约 | 约定 | `异步操作契约` → `异步操作约定`；英文版仍用 contract（英文惯用词） |

同批修正的界面生成物：`agent/schema/agentxx-ui-kit.def.json`（槽位/闪光骨架）、
`cxx_pluginxx_ui/schema/{ui,kit}.def.json` 与 `tools/gen_ui.dart` 的生成文本，随后重跑
`agent/script/gen_ui_kit.ps1` 与 `dart run tools/gen_ui.dart`（两处 `--check` 均通过）。

规则 15：

- 新增 14 条停用词：落盘 / 落库 / 骨架 / 拉起 / 收束 / 装配 / 拼装 / 闸门 / 重活 /
  开箱即用 / 槽位 / 摘除 / 回执 / 契约；`一键`、`节拍`、`灰度`、`值守`、`组装`、`明细`
  容易与正常中文混用，只做替换不进规则。
- `isSkippedDir()` 改为按路径判断：只跳过仓库根与 `agent/` 下的 `build`；`docs/zh-cn/build`
  这类构建文档从此参与检查（原先被整目录跳过，`宿主` 就漏在这里）。
- 系统提示词示例词表（`agent/lib/src/agent/prompt.cpp`）同步补上新词。

验证（改用 `exec` 目录为工作目录，否则插件用例按相对路径找不到 DLL）：

- 全量 `agentxx_test`：全部模块 `failed=0`，退出码 0。
- `boundaries` 22 项、`config_keys` 220 项、`wire_schema` 1377 项、`ui_kit` 167 项全过。
- 插件用例需要先跑 `agent/script/build_plugins.ps1`（24/24 成功，403 s），再在
  `agent/build/windows-debug/exec` 下运行。
- 改动文件（主仓 334 个 + 四个子模块）均为 UTF-8 无 BOM + LF。

提交记录：

| 提交 | 内容 |
|---|---|
| 子模块 `05d77ac` / `2ee268b` / `176aa2a` / `e69001f` | 各库用词修改（含生成物重跑） |
| `93774363` | 更新子模块指针 |
| `5ea47b3c` | 注释: 用词改为通俗说法（297 个文件，只改注释与两处错误文本） |
| `9309314e` | 文档: 中文文档与 README 改用通俗用词（26 个文件） |
| `c38bfe93` | 测试: 规则 15 增加停用词并修正 build 目录判断 |
| `21e4aaa2` | 文档: 英文文档同步用词修正与直译改写 |

## 遗留事项

- `docs/en` 的大文档（index / plugins / ffi）仍是旧版翻译，需要按中文版逐章补译。
- `events.md` / `tui.md` / `benchmark.md` / `roadmap.md` / `build/macos.md` 与三份生成物文档没有英文版。
- `resource/history/` 与 `resource/benchmark/` 内的历史记录保持原用词（按项目约定不批量替换）。
- `一键` / `节拍` / `灰度` / `值守` / `组装` / `明细` 已替换但没有进规则 15（容易与正常中文混用），
  后续若又出现，需要人工判断。
- 英文版仍用 `contract`（ 中文已改"约定"），因为英文 API 场景里 contract 是惯用词。
- 翻译子代理因 API 额度不足失败，本轮英文文档由主会话手工翻译。

## 提交记录

| 提交 | 内容 |
|---|---|
| `5951afca` | 建立任务记录 |
| `1ce8fc8d` | 中文文档与 README 改用通俗用词 |
| `d71928d2` | 代码注释改用通俗用词 + 写作规范/文档索引 |
| `4e874cfb` | 精简 AGENTS.md，细节迁入设计文档 |
| `f7b50fcc` | 英文文档补译与同步，修正中文文档过时内容 |
| 最后一次提交 | 英文版 "Three Iron Rules" 改为 "Three Hard Rules"，AGENTS.md 接口表 IID 说明修正 |

子模块：`cxx_utilxx` 2fd7405、`cxx_pluginxx` 704e35b、`cxx_pluginxx_ui` f0d0d06。
