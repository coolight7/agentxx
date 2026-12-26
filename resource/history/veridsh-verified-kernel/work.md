# 实施记录

## 进度

- [x] 建立任务目录与骨架（2026-12-25）
- [x] veriDSH 理念与总架构通读记录（`veridsh-analysis.md` §0–§2）
- [x] veriDSH 微内核形态、适配器与证明范围记录（`veridsh-analysis.md` §3–§7）
- [x] veriDSH 宿主集成点、测试与门禁记录（`veridsh-analysis.md` §8–§9）
- [x] agentxx 核心源码对照（`agentxx-analysis.md`）
- [x] 重构设计与验证方案（`plan.md`，初稿）
- [x] 按用户答复修订方案（`plan.md`、`index.md`、分析分册同步）
- [x] 核对整理
- [x] 按用户第二轮答复更新方案（Lean 路径、独立脚本、ESBMC、旧会话处理、阶段自定）
- [x] 写 `rationale.md`（veriDSH 的理念/原理/预期效果；各模块的缺陷原因与预期效果）
- [x] 第二轮核对
- [x] 按用户第三轮意见调整 M2（参数只记摘要、超时 0 保留、fullAuth 与权限模式可注册）
- [x] 第三轮核对
- [x] 按第四轮讨论改 M2（按会话 + tool_call_id 授权，状态机不记参数，判定在参数修正后，批准后修改接口）
- [x] 第四轮核对
- [x] 按第五轮意见再改 M2：调用身份改为 `declare` 签发的 token（槽位 + 代次），状态机不做 id 检查
- [x] 第五轮核对

## 第一步：建立任务目录与骨架（2026-12-25）

- 新建 `resource/history/veridsh-verified-kernel/`：`index.md`、`plan.md`、`work.md`、
  `veridsh-analysis.md`、`agentxx-analysis.md`。
- 只写文档，不改产品代码。

## 第二步：veriDSH 通读（`veridsh-analysis.md`）

- 读：`README.zh.md`、`AGENTS.md`、`docs/architecture.zh.md`、`docs/sedsh/ARCHITECTURE.md`、
  `docs/SECURITY_DIFFERENCES.md`、`docs/UPSTREAM_SYNC.zh.md`、`docs/core-guidelines/*`、
  `docs/defensive-patterns/*`、`docs/testing.zh.md`、`docs/glossary.zh.md`、
  `docs/subsystems/{tools,approval}.zh.md`、`docs/agent-lifecycle.zh.md`、
  `docs/tool-execution-pipeline.zh.md`。
- 读微内核与校验链：`vendor/vharness-dist/runtime.json`、`sdk/dsh/wasm-manifest.json`、
  `adapters/*.min.d.ts`（surface、tools、runtime、cordis、permission-admission、path-policy、
  filesystem、compaction、compaction-policy、verified-edit、events、worker-lane、child-runs、
  agent-registration、driver-lane、run-lane、verified-journal、store-lanes、value-envelope、stream、
  structured-output、approval-boundary）与 `approval-boundary.min.js`、`runtime.min.js` 片段；
  `scripts/sedsh/{prepare,runtime,smoke}.mjs`、`apps/cli/src/kernel.ts`。
- 读宿主接入点：`packages/core/tools/src/pipeline.ts`（ToolControl 调用顺序）、
  `packages/core/session-store/src/{index,surface}.ts`（发布凭据、DshSurface）、
  `packages/core/agent-loop/src/{agent,inbox}.ts`（Activity、inbox claims）、
  `packages/session/session-persistence-jsonl/src/index.ts`（JournalFile/DurableEffects）、
  `packages/session/session-projection/src/index.ts`（DshProjectionOwners）、
  `packages/fs/tool-fs`（路径解析与写入判定）、`vendor/cordis/src/{index,events,fiber,context}.ts`
  的 verified 导入。
- 记录：`veridsh-analysis.md` §0–§10（总架构、内核形态、适配器分类、证明范围、工程实践、
  宿主集成点、测试与门禁、对 agentxx 的启示）。
- 验证：每个结论都带来源文件/行（例如 ABI 导出与 no-import 校验来自 `scripts/sedsh/runtime.mjs`，
  1,995 条检查与工具链版本来自 `docs/sedsh/ARCHITECTURE.md`）。未跑代码。

## 第三步：agentxx 对照（`agentxx-analysis.md`）

- 读：`agent/lib/include/agentxx` 下的 `agent/{base_agent,context,session_store,writer_lease,
  llm_context,view_history,session_claims,agent_host,agent_runner,async_work,async_work_delivery}.h`、
  `nodes/{toolcall,wrap_handle}.h`、`middlewares/{middleware,middleware_handle,permission,
  summarization}.h`、`event/hub.h`、`plugin/{plugin_manager,plugin_mount}.h`、
  `agent/io/{host_endpoint,session_inbox,input_ledger}.h`、`tools/tool.h`；
  对应实现 `src/agent/{base_agent,context,agent_runner,agent_host}.cpp`、`src/nodes/toolcall.cpp`
  （prepare/run/finalize、取消占位、中断缓存）、`src/middlewares/permission.cpp`、
  `src/event/hub.cpp`、`src/agent/async_work.cpp`、`src/plugin/{plugin_manager_lifecycle,
  plugin_mount}.cpp`、`src/agent/io/host_endpoint.h` 的方法表。
- 记录：按 G1/G2/G3 逐条对照（§3–§6）、状态归属（§7）、对照总表（§8）、可借鉴机制（§9）。
- 验证：关键结论带文件/函数级位置；发现的缺口都是"实现里没有对应机制的"或"靠多个调用点约定"
  的位置，没有断言不可能验证的内部行为。

## 第四步：重构设计与验证方案初稿（`plan.md`，已被第五步修订）

- 初稿按「独立验证内核 + 可信宿主」写（C ABI 静态库、Rust+Verus 备选）；用户答复后改为
  「整个 libagentxx 视为内核 + 选定模块形式化证明、纯 C++ + Lean」。

## 第五步：按用户答复修订（2026-12-25）

用户确认的六点（写入 `plan.md` §1、§8，`index.md` 关键决策）：

1. 无需区分内核：把整个 libagentxx 视为内核，只对部分模块做形式化证明设计；
2. 实现语言纯 C++；证明部分搭配 Lean；
3. 已有会话库可以丢弃，无需兼容与迁移；
4. 插件同步改造；
5. 事件与订阅重放要做；
6. 客户端暂不修改；方便的话可同步重构/复用代码。

据此改动：

- `plan.md` 重写：
  - 标题与 §1/§3.1 改为「libagentxx 整体作为内核」；去掉独立内核库、C ABI 静态库、
    Rust+Verus 首选与 wasm 取舍；
  - 受检模块由 K1–K6 改名 M1–M6（`SessionModule`、`ToolModule`+`PolicyModule`、`TaskModule`、
    `EventModule`、`ExtensionModule`、`SubscriberModule`），状态/转移/不变量基本保留；
  - §3.5 改为「Lean 4 模型 + 纯 C++ 实现」：Lean 模型与归纳证明、C++ 对齐约定、
    Lean 生成测试向量回放、可选 CBMC、证明覆盖与可信基说明；
  - §3.2、§4：旧会话库丢弃、不写迁移；新 schema 从零；
  - §3.7 取舍表按新口径更新；§5 阶段 0 改为 Lean 证明设施与 C++ 状态机整理；
  - §6 表格改用 M 编号与 `agent/spec/lean/...`；§7 风险表更新；
  - §8 改为「已确认（用户 6 条）」+「待确认（4 条）」。
- `index.md`：目标、状态、关键决策、结论同步为新口径。
- `veridsh-analysis.md` §10 与 `agentxx-analysis.md` 开头补一句说明：分析里 veriDSH 的做法是
  参考，本仓库落地口径以 `plan.md` 为准（纯 C++、Lean 证明、整个 libagentxx 为内核）。

## 第六步：核对（2026-12-25）

- 检查标题编号连续（`plan.md` 1–8、`agentxx-analysis.md` 1–9、`veridsh-analysis.md` 0–10），
  分册之间的引用（§号、文件名）存在且相符。
- 去重与用词整理：删掉 `veridsh-analysis.md` 中重复列出的 `dshOwnCatalogEvent`；把
  `agentxx-analysis.md`/`plan.md` 里几处口语化或比喻性的说法改成普通表述。
- 检查文件格式：5 个文件均为 UTF-8 无 BOM、LF 换行（脚本核对）。
- 检查范围：只新增 `resource/history/veridsh-verified-kernel/` 下 5 个文件；没有修改
  `agent/lib`、`docs/` 或 veriDSH 仓库。
- 修订后复查：`plan.md` 不再含独立内核/跨语言 ABI 方案；M1–M6 编号与 §6 表格一致；
  §8 已确认与待确认分开列出。

## 第七步：按用户第二轮答复更新（2026-12-25）

用户第二轮答复：

1. Lean 证明代码放 `agent/test/lean/`，用独立脚本执行即可，CI 暂时不用管；
2. 阶段划分由实施者自己定，能完成任务就行；
3. 可以增加 ESBMC 做检查；
4. 旧会话目录：按现有逻辑，加载时记录日志并返回失败，客户端提示版本不兼容。

据此改动：

- `plan.md`：
  - 路径 `agent/spec/lean/` 全部改为 `agent/test/lean/`（§3.5.1、§3.5.2、§5 阶段 0、§6.1 表格）；
  - 「CI 里跑」「作为 CI 检查」「在 CI 可复跑」等改为 `agent/script/` 下的独立脚本运行，
    注明不进普通构建、不进 CI；
  - §3.5.3 的「可选 CBMC/ESBMC」改为「ESBMC 有界检查（已确认要做）」，写明检查范围与记录方式；
  - §5 开头注明阶段划分由实施者自行决定；阶段 0 增加 ESBMC 接入项；阶段 1、5 与 §7 同步措辞；
  - §2.3、§3.2、§4 的旧会话处理改为：加载旧会话目录沿用现有失败路径，记录日志并返回失败，
    客户端提示版本不兼容；
  - §6.2 增补 ESBMC 条目；§7 风险表增补 ESBMC 与旧数据不兼容两行；
  - §8 改为「用户确认（第一轮）」6 条 +「用户确认（第二轮）」4 条，待确认清空。
- `index.md`：目标、状态、关键决策（规则 1–10）、结论同步；记录分册加入 `rationale.md`。

## 第八步：写 `rationale.md`（2026-12-25）

按用户要求详细说明两组内容，依据都来自前面的通读与分析：

- §1–§3：veriDSH 的理念（证明控制决定、三条保证、主程序可能出错、可信基写清楚、可机检约定）、
  原理（纯决策内核 + 主程序做效果、凭据、每次等待后重新出示授权、取消推进 epoch、日志与提交
  前缀、扩展效果的句柄与隔离、wasm 与摘要链）、预期效果（排除的错误、得不到的、代价、对
  agentxx 的取舍）。
- §4：agentxx 的五个共同原因；M1–M6 每个模块的现状结构、缺陷原因、预期效果；整体预期效果
  （行为、结构、验证资产、代价）。

## 第九步：第二轮核对（2026-12-25）

- 全文检索 `agent/spec/lean`、`CI`、`待确认`、`CBMC`：路径已全部改为 `agent/test/lean/`；
  `CI` 只剩「不进 CI」「暂不接 CI」；`待确认` 只剩「没有待确认的问题」与不变量名
  「待确认语义」；`CBMC` 已替换为 ESBMC。
- 6 个文件均为 UTF-8 无 BOM、LF 换行；只改了 `resource/history/veridsh-verified-kernel/`
  下的文件，没有动产品代码、`docs/` 或 veriDSH 仓库。

## 第十步：按用户第三轮意见调整 M2（2026-12-25）

用户的三点意见：

1. 参数快照若保留正文，长参数会占用大量内存；
2. 超时默认 0（不限）是预期设计，保留；
3. 完全授权保留；权限管理模式可自定义实现，供后续内置新增或插件注册。

据此改动：

- `plan.md`：
  - §1 与 §8 增补第三轮 3 条（编号 11–13）；
  - §3.3「哈希/规范化」改为：模块只记 `args_id` / `args_len` / `args_digest` 定长字段，
    正文留在调用方；摘要增量计算，不生成整段规范字符串；逐字节复核由调用方做；
  - §3.4 M2：槽位说明注明只有定长字段；`snapshot_args` 注释改为“记下编号、长度与摘要”；
    不变量后补一段说明；`PolicyModule` 增加权限模式（内置按规则判定与完全授权、插件经
    `register_mode` 登记）、`set_full_auth(true, AskToken)` 与 `disable_full_auth`、
    `set_mode` / `unregister_mode` / `StaleMode`；
  - §3.7 改掉表增两行（字节快照改为摘要；固定审批服务改为可注册模式）；
  - §4 增“等待超时（0 不限保留）”与“权限模式”两条；
  - §5 阶段 1 改为算摘要不复制正文；`PermissionMiddlewareHandle` 一条写权限模式与 `fullAuth`
    保留；中间件约定改为“记下参数摘要之后不得再改 arguments”；中断应答一句补“默认超时 0
    不限，保留”；
  - §6.1 M2-b / M2-c 行补上相应不变量。
- `rationale.md` §4.1 第 4 条、§4.2 第 3 / 6 条与预期效果：去掉把超时 0 当缺陷的说法；
  “批准绑定参数”改为只记长度与摘要；策略模块补权限模式、`fullAuth` 保留、等待与超时。
- `agentxx-analysis.md` §4.3 第 3、7 条补注：不限时保留；无权限模式概念（`fullAuth` 保留）。
- `index.md` 关键决策补 3 条与一条设计取舍。

## 第十一步：第三轮核对（2026-12-25）

- 检索确认：文档里不再把“超时 0（不限）”当作缺陷（保留处均注明为预期设计）；
  `fullAuth` 只作为保留功能出现；参数快照的表述统一为“只记长度与摘要，正文留在调用方”；
  权限模式在 `plan.md` §3.4、§4、§5、§6.1 与 `rationale.md` §4.2 均有说明。
- 6 个文件仍为 UTF-8 无 BOM、LF 换行；只改了 `resource/history/veridsh-verified-kernel/` 下的文件。

## 第十二步：第四轮讨论后的 M2 调整（2026-12-25）

讨论中的四点（用户提出，已写进 `plan.md` §8 第四轮 14–17）：

1. 同一份上下文里 `tool_call_id` 唯一，与会话 id 一起可以做调用身份；
2. 工具参数在批准后被插件、中间件修改是预期效果，授权确认的是这一次调用的意图；
3. 权限确认放在参数修正、其他模块改参数之后；
4. 也提供接口让插件在权限确认之后再改参数。

核对代码的事实（用来支撑第 1 点）：

- 提供方在结果缺 id 时补齐：`makeUniqueToolCallId`（`protocol/openai_provider.cpp`、
  `anthropic_provider.cpp`，形如 `call_{毫秒}_{序号}_{随机}`）；
- `ModelCallWrapNode::repairMessages`（`modelcall.cpp`，`repairMessages` 默认 true）在请求前
  把重复的 `tool_call_id` 改成新 id 并同步对应的 tool 结果，修复后通过 `session->replaceMessages`
  写回会话；注意它的快速体检 `repairNeeded` 只在单条 assistant 消息内查重 id，跨消息重复要靠
  全局 `seenIds` 的改名段（被其他问题触发修复时才跑到）；
- 所以状态机自己还要做前提检查：空 id 拒绝、同一会话里同一 id 已有未结束记录时拒绝声明。

据此改动：

- `plan.md`：
  - §1 规则、§2.2 第 1 条、§3.3 的「状态机 + 凭据」示例与「参数与规范化」一条：去掉摘要/快照，
    改为调用身份 `tool_call_id`；
  - §3.4 M2 重写：槽位 `call(tool_call_id)`；状态去掉 `Snapshot` 与 `args_*` 字段；转移去掉
    `snapshot_args`，`dispatch(grant, args_digest)` 改为 `dispatch(grant)`；不变量增加「调用 id
    非空且同时只有一条活动记录」「授权不绑定参数内容」；新增「调用身份与一次授权」与
    「参数修改与权限判定的先后」两段（含批准后修改接口 `onToolcallArgsAfterApproval`）；
  - §3.6 API 示例去掉 `snapshot_args`，`dispatch(ToolGrant, DispatchToken*)`；
  - §3.7 改掉表：参数字节快照改为按调用身份 + 意图授权；
  - §4 边界增加「调用身份」一条；
  - §5 阶段 0 状态序列去掉 Snapshot；阶段 1 流程改为「解析 → autoFixArgsType → 中间件改参数 →
    权限判定 → 决策 → grant → 可选批准后修改 → dispatch」；中间件一条改为写清时点并加批准后
    修改入口；验证一条补重复 id、空 id、批准后修改审计的测试；
  - §6.1 M2-b 行改为「调用 id 非空且同时只有一条活动记录；授权不绑定参数内容」；
  - §8：第三轮第 11 条改为「不保存参数正文（第四轮改为按调用身份、参数与摘要都不进状态机）」，
    新增第四轮 14–17。
- `rationale.md` §4.2：缺陷 1、2 改为「没有一次性约束、不按会话清理」与「参数修改与判定的先后
  只写在调用链里」；预期效果改为「一次性授权按调用身份」「调用身份与唯一性」「参数与判定的
  先后」，删除摘要/快照相关表述。
- `agentxx-analysis.md` §4.3 第 1、2、6 条按新口径改写。
- `index.md` 关键决策第 11 条改写，并补第 14、15 条与一条设计取舍。

## 第十三步：第四轮核对（2026-12-25）

- 全文检索 `args_digest`、`snapshot_args`、`args_id`、`ArgsSnapshot`、`Snapshot`：plan 里只剩
  M1 事件的 `system_snapshot`；`rationale.md` 的「摘要」只剩 wasm 摘要与审计用参数摘要。
- `plan.md` / `rationale.md` / `agentxx-analysis.md` / `index.md` 的 M2 表述一致：调用身份
  =（会话, `tool_call_id`）；状态机不记录参数；权限判定在参数修正之后；批准后修改走显式接口。
- 6 个文件仍为 UTF-8 无 BOM、LF 换行；只改了 `resource/history/veridsh-verified-kernel/` 下的文件。

## 第十四步：第五轮意见后的 M2 再调整（2026-12-25）

用户的意见：

1. 状态机里做 id 检查不合适，又变成散落各处的重复检查；应当先定下同会话同 id 的处理；
2. 回过头想：状态机为什么需要一个唯一字段跟踪一次工具调用，有没有更好的设计。

结论（写进 `plan.md` §8 第五轮 17–19 与 §3.4 M2）：

- 状态机的调用身份改由自己签发：`declare(step, tool_hash) -> CallToken`（槽位下标 + 代次），
  后续转移都出示 token；`tool_call_id` 不进模块，也不做任何唯一性检查。
- 同会话同 id 的处理：按不同的调用处理。每次 `declare` 一个新槽位、一个新 token；槽位
  回收后复用时序次加一，旧 token 被拒；旧授权无法套到新调用上。
- 消息层的 id 问题留在消息层：一条消息内的重复 id 由 `RepairMessages` 改名（它的体检正好
  查单条消息内的重 id），缺失 id 由提供方补齐；都不进状态机。
- `end_step` / `cancel_all` 返回的缺失项与待补占位是 token，调用方用自己的调用记录对应到
  `tool_call_id`。

改动：`plan.md` §3.4 M2（槽位、状态、转移、不变量、调用身份说明）、§3.3、§4 边界、§5 阶段 1、
§6.1 M2-b、§8（第四轮 14–17 改写，新增第五轮 17–19）；`rationale.md` §4.2 预期效果两条；
`agentxx-analysis.md` §4.3 第 1 条；`index.md` 第 11、15 条与设计取舍。

## 第十五步：第五轮核对（2026-12-25）

- 全文检索「调用身份」「tool_call_id」：plan 里状态机部分不再出现 `tool_call_id` 作为槽位键；
  它只出现在消息配对、日志定位与消息修复的描述里。
- 核对 `plan.md` §3.4 M2 的状态/转移/不变量前后一致：`declare -> CallToken`，`grant` 一次性，
  token 代次、`step_end` 返回 `MissingTokens`。
- 6 个文件仍为 UTF-8 无 BOM、LF 换行；只改了 `resource/history/veridsh-verified-kernel/` 下的文件。

## 第十六步：实施受检模块（Lean 模型 + C++ 实现 + 测试）

按用户要求开始完整实施 `plan.md`，每完成一段单独提交。

已完成并提交（git log 由旧到新）：

1. `f60116f5` 验证: 新增 M2 工具调用状态机与 Lean 模型证明
   - Lean 工程 `agent/test/lean/`（`lean-toolchain` leanprover/lean4:v4.36.0、`lakefile.toml`、
     `AgentxxVerify.lean`、`AgentxxVerify/Common.lean`、`AgentxxVerify/M2Tool.lean`）；
   - 生成器 `GenVectors.lean` 与向量 `agent/test/fixtures/state_machine/m2_tool_vectors.txt`；
   - 脚本 `agent/script/{lean_check,esbmc_check,verify_check}.{ps1,sh}`；
     `agent/test/lean/esbmc/m2_tool_bmc.cpp`（本地 clang++ 编译断言成立，ESBMC 未安装未跑）；
   - C++：`verify/code.h`、`verify/token.h`、`verify/tool_module.{h,cpp}`；
   - 测试：`test_state_machine`（向量回放 + 定向用例）、`TokenReplay`、模块清单与
     `docs/zh-cn/design/test-modules.md` 重生成；boundaries 规则 20（受检凭据工厂不进军产品代码）。
2. `22712f1a` 文档: 新增受检模块与形式化验证说明（`docs/zh-cn/design/verification.md` 与 README 目录）。
3. `14a4cb5b` 工具调用: 接入受检模块 verify::ToolModule 的生命周期与取消
   （`src/nodes/toolcall.cpp` 的 baseRun；判定码非 Ok 只记日志）。验证：`state_machine toolcall_parallel
   cancel race_guards permission agent interrupt_bus message_supplement` 全过。
4. `ca321727` 验证: 新增 M4 事件模块（`M4Event.lean` + `verify/event_module.{h,cpp}`）。
5. `e97e372e` 验证: 新增 M3 任务模块（`M3Task.lean` + `verify/task_module.{h,cpp}`）。
6. `a94efb1a` 验证: 新增 M6 订阅模块（`M6Subscriber.lean` + `verify/subscriber_module.{h,cpp}`）。
7. `b0891c6d` 验证: 新增 M5 扩展模块（`M5Extension.lean` + `verify/extension_module.{h,cpp}`；
   判定码新增 `Cycle`、`NotDrained`）。
8. `f3088648` 验证: 新增 M1 会话模块（`M1Session.lean` + `verify/session_module.{h,cpp}`；
   判定码新增 `PairingBroken`）。

验证：`lake build` 0 error 0 warning；`agent/script/lean_check.ps1 -Check` 向量一致；
`agentxx_test state_machine` 1193 条断言全过；其余相关测试模块仍过。

## 第十七步：受检模块接入（第二轮）

继续按 `plan.md` 推进，每完成一段单独提交（git log 由旧到新）：

1. `e18a8104` 验证: 修正受检模块注释用词（boundaries 规则 15）。
2. `68488b92` 文档: 更新受检模块实施进度与说明。
3. `1563b97b` 验证: 新增 M2 权限策略模块 `PolicyModule`（`M2Policy.lean` +
   `verify/policy_module.{h,cpp}` + `state_machine` 定向用例）。
4. `5dd5dc93` 权限: `PermissionMiddlewareHandle` 接入 `PolicyModule`，删除
   `approvedTargets_` / `reverifyApprovedTargets` 与总线上的 PermissionReverify 主题。
5. `9ec0e1bd` 工具调用: 新增批准后改参数入口 `onToolcallArgsAfterApprovalFunc` 与审计日志。
6. `01878451` 任务: `AsyncWorkManager` 接入 `verify::TaskModule`（统一锁内转移，
   `TaskModule::forget` 回收表项；排队超时按 `finish(id, false)` 处理，模型同步改为
   允许排队中的任务结束）。
7. `3fa6475a` 事件: `EventHub` 接入 `verify::EventModule`（记录编号与归属编号映射，
   等待一条记录只跟踪一个，定时器与重开差异见 `verification.md` §2.3）。
8. `c4cd3cb9` 订阅: `SessionRuntime` / `HostEndpoint` 接入 `verify::SubscriberModule`
   （attach/detach/publish/replay_request/宽限；`SubscriberModule::forget` 与
   `DeltaReplayBuffer::retainedFrom`）。
9. `b38c6c97` 会话: `Session` 持 `verify::SessionModule`，`AgentRunner` 的中断询问用
   `open_interrupt` / `resolve_interrupt`（`ReqInterrupt` / `RespInterrupt` 新增
   `reqId` / `epoch` 回显；取消推进代次并清掉位置，迟到应答判 `Stale`）。

验证：`lake build` 0 error 0 warning；`agentxx_test state_machine` 1269 条断言全过；
`async_work async_tools event_* session_sync session_admin local_host_runtime interrupt_bus
interrupt_ui permission summarization cancel race_guards message_supplement toolcall_parallel
agent boundaries` 全过。每个接入点实际跑一遍日志确认没有意外的判定码告警
（事件重开是模型与产品的已知差异，只记日志）。

## 第十八步：会话事件日志与投影（阶段 2 第一步）

按 `plan.md` §3.2 与阶段 2 的会话存储改写：

1. `5aaa53f6` 会话: 会话库改为事件日志加投影（schema v5）
   - 新增 `agent/lib/include/agentxx/agent/session_journal.h`、`src/agent/session_journal.cpp`：
     事件种类 `SessionEventKind`、事件与帧结构、CRC32（查表 IEEE）、`makeSessionJournalFrame`
     （dump 后修复非法 UTF-8）与 `sessionJournalFrameValid`。
   - 新增 `session_journal_db.h/.cpp`：`journal` 表读写（`appendEvent` / `commitEvent` / `readFrames` /
     `deleteFrom`）、进度计数与 `writer_epoch`（`committedSeq` / `projectionSeq` / `writeProgress` /
     `claimWriterEpoch`）、`validate`（尾部不完整 / 中间损坏判定）、`recover`（裁断+重放+Recovery
     事件；投影落后补播；投影超前重建；中间损坏抛异常拒绝打开）、`applyProjection`（按事件写投影表）、
     `clearProjection` / `nextViewSeq`、`replay`（内存重放：展示历史、LLM 上下文、计数、标题、用量）。
   - `session_db.h/.cpp`：`kSchemaVersion = 5`，新表 `journal` 与 `idx_view_message_msg_id`；
     只接受当前版本（旧库/高版本库记日志拒绝）；`dbs()` 里 `recover` + `claimWriterEpoch`；
     删掉迁移函数（`applyMigrationStep` / 备份）；`SessionConnection` 加 `writerEpoch`。
   - `session_tables.h/.cpp`：写方法改为静态投影应用（`applyAppend` / `applyUpdate` /
     `applyRewrite` / `applySave` / `applyAdd` / `applyPromoted` / `applyStatus` / `applyAdd`），
     `SessionCatalog::applyTitle` 取代直接写方法；分页与增量补拉在投影落后时按日志重放。
   - `session_store.cpp`：所有写入改为“一条日志事件 + 投影 + 进度同事务”；`loadSession` 先校验
     日志（中间损坏返回空；尾部不完整/投影落后按日志在内存重放；否则读投影表）。
   - 测试：重写 `test_session_schema.cpp`（新库结构、旧库/v4/高版本拒绝、尾部坏帧裁断与
     Recovery 事件、缺帧裁断、中间损坏拒绝、投影落后重放、投影超前重建、`writer_epoch`、
     各写入 API 的日志事件与重放一致性、`msg_id` 为空时的更新回退）；
     `test_session_persistence.cpp` 的旧迁移用例改为“旧 schema 拒绝、老库原样保留、清目录后重建”。
2. 文档: 会话库 schema 与恢复说明（`docs/zh-cn/design/index.md`（含文件树）、
   `docs/en/design/index.md`、`docs/zh-cn/design/roadmap.md`）。

验证：`lake build`（未改 Lean）无变化；`agentxx_test session_schema persist_semantics observability
storage_consistency view_replica wire_roundtrip writer_lease session_persistence share_store input_delivery
session_admin session_sync local_host_runtime event_bridge agent jsonl_mode summarization cancel race_guards
toolcall_parallel message_supplement boundaries state_machine` 全过。

## 第十九步：会话模块接入（阶段 2 第二步）

继续按 `plan.md` 推进，每完成一段单独提交：

1. `edfa2df3` 会话: SessionModule 接入日志写入、轮次步骤、工具配对、压缩与收件箱
   - Lean 与模块：`M1Session.lean` 新增 `openSession`（条件 `epoch < writerEpoch ∨ last < committed ∨
     committed < committedSeq` → `wrongEpoch`）与四条定理（`open_adopts`、`open_refuses_stale_epoch`、
     `open_refuses_bad_progress`、`open_refuses_rewind`）；`verify::SessionModule::open(epoch, lastSeq,
     committedSeq)` 对齐打开进度；`state_machine` 的 `testSessionModule` 增加定向用例（1283 条断言）。
   - 会话存储：`SessionStore::LoadedSession` 加 `journalSeq`（快路径取已提交序号，重放路径取
     重放到的序号）；`appendViewMessage` / `updateViewMessage` / `rewriteViewMessages` /
     `saveLlmMessages` / `addSessionInput` / `markSessionInputPromoted` / `setSessionInputStatus` /
     `addUsage` 返回 `bool`（空闲参数早退返回 false，`writeOp` 返回写库成败）。
   - 打开对齐：`SessionsManager::restoreSessionFrom` 增参 `journalSeq`，调
     `sessionModule().open(writerEpoch, journalSeq, journalSeq)`，被拒记警告。
   - 日志写入：`session_store_hooks.cpp` 新增 `writeJournalEvent`（`prepare_append(1)` → 写库 →
     `commit(1)`，失败 `release()`；`pending && pendingCount == 1` 时这次写入直接提交那条），
     追加/更新展示历史、保存 LLM 上下文、重写展示历史四个回调都包上。
   - 流式输出：`context.h` 的五个直播槽方法改为非内联实现（`context.cpp`），对应 `stream_begin` /
     `stream_chunk` / `stream_finalize` / `stream_abort`，只在装了写入回调的会话上跟踪；再次定稿前
     先 `flushPendingWrites`，队列已被清掉时 `release()` 归还位置。
   - 轮次与步骤：`agent_runner.h/.cpp` 新增 `SessionTurnScope`，`AgentRunner::run` 与
     `BaseAgent::runInternalAsync` 用它开轮开步并收尾（`end_step` 被拒、`end_turn` 被拒或异常退出
     `cancel()`）；`BaseAgent::runTurnAsync` 去掉原先的开关轮次代码，只在出错/取消时 `cancel()`。
   - 工具配对：`toolcall.cpp` 的 `declareCall` 调 `declare_tool`，`publishCall` 调 `settle_tool`。
   - 压缩事务：`summarization.cpp` 的 `runCompaction` 加 `compaction_begin` / `compaction_commit`
     与局部守卫 `CompactionGuard`（未提交离开时 `compaction_abort`）。
   - 收件箱：`session_endpoint.cpp` 加 `enqueue_input(1)`（受理与恢复）、`claim_input()`、
     `commit_claim()`。
2. 文档：`docs/zh-cn/design/verification.md`（模块表、2.3 接入点、新增 2.3.1 与已知差异、
   M1 定理行、§5 未接入清单）、本文件。

验证：`agent/script/lean_check.ps1 -Check` 通过（向量一致）；`agentxx_test state_machine` 1283、
`session_schema` 225、`boundaries` 26 全过；其余相关模块（`agent permission race_guards
session_persistence session_sync input_delivery session_admin event_bridge interrupt_bus interrupt_ui
persist_semantics observability jsonl_mode agent_host checkpoint_store subagent_bus subagent_tool
async_work async_tools training a2a acp event_stream event_hub event_tools event_delivery
event_subagent feature_points media_prepare local_host_runtime prompt_stability_io prompt_sources
prompt_cache_prefix assembly_snapshot_io startup_check shutdown_stages openai_provider fake_provider
anthropic_provider usage_ledger memgrowth remote_agent summarization cancel toolcall_parallel
message_supplement storage_consistency view_replica wire_roundtrip writer_lease`）全过，日志里没有
`session model refused` 告警。
## 第二十步：插件挂载、依赖与分发接入受检模块（阶段 4）

按 `plan.md` 阶段 4 推进（插件 ABI 的凭据化没做，差异见 `verification.md` §2.3.2）：

1. `22350aee` 插件: 挂载生命周期、依赖检查与事件分发接入受检模块 verify::ExtensionModule
   - `verify/extension_module.{h,cpp}`：新增 `forget(id)`（只回收已销毁的表项，同
     `TaskModule` / `SubscriberModule` 的表项回收）；`state_machine` 加对应断言。
   - `PluginManager`（`plugin_manager.h` / `plugin_manager_lifecycle.cpp`）：持一份
     `verify::ExtensionModule`，封装 `extensionBeginMount`（新建记录 + 第一代挂载）、
     `extensionNoteRegistration`、`extensionSealMount`、`extensionBeginUnmount`、
     `extensionCompleteUnmount`（`cleanup_complete` → 停止 → 销毁 → 回收名额；租约没归零
     时按清理超时进隔离）、`extensionAcquireLease` / `extensionReleaseLease`（隔离中的记录在
     最后一个租约归还时补清理应答并收尾）。判定码不是 `Ok` 只记日志；冻结之后的登记
     （脚本运行器在挂载回调返回之后登记工具）记调试日志。
   - `PluginMount`（`plugin_mount.h` / `plugin_mount.cpp` 及 prompt / resources /
     adapters 的登记入口）：`Entry::mount` 加 `extensionRecordId`；挂载开头建记录并开挂载、
     各登记入口记 `register_item`、挂载成功（或无挂载入口）`seal`；失败回滚与记录消失路径
     用同一个编号收尾；`unmountOneAsync` / `detachInstance` 开头 `unmount_begin`，
     注册撤销后 `cleanup_complete` 并回收记录。
   - `PluginTool`（`plugin_manager_adapters.cpp`）：构造时带上记录编号；`execute_async` 开头
     取一个租约，结束（含取消、异常）时归还。
   - 依赖检查：`loadConfiguredPlugins` 在 `topoSortPlugins` 之后把依赖边与排序结果交给
     `check_dependencies`，不是 `Ok` 记日志。
   - 分发计划：`EventStream::publish`（`event_bus.h`）改用 `plan_dispatch` /
     `next_listener` / `leave_listener` / `close_plan`。
   - `boundaries` 规则 18：`plugin` 子模块允许引用 `verify`。
2. 文档：`docs/zh-cn/design/verification.md`（M5 模块行、2.3 接入点、新增 2.3.2 与已知差异、
   §5 未接入部分）、本文件。

验证：`agentxx_test state_machine`（含新增 `forget` 断言）、`boundaries`、
`plugin_runtime plugin_sdk plugin_bridge plugin_cleanup plugins plugin_feature plugin_multi_mount
plugin_multi_instance plugin_host_mount plugin_agent_runtime plugin_dispatch plugin_broadcast
plugin_resources plugin_point plugin_net plugin_executor client_plugins event_stream event_hub
event_tools event_delivery event_subagent event_bridge agent toolcall_parallel message_supplement
interrupt_bus interrupt_ui async_work permission summarization cancel race_guards` 全过；
日志里没有 `extension model refused` 告警。

## 第二十一步：收尾（阶段 5）

1. `090dcb94` 文档: 新增英文验证说明并补受检模块开发纪律
   - 新增 `docs/en/design/verification.md`（中文页的英文版，文首写翻译基准）；
   - `docs/zh-cn/develop.md` 与 `docs/en/develop.md` 新增 §8「受检模块与形式化检查」；
   - `AGENTS.md` 文档入口加 `verification.md`，硬性规则新增 §3.8「受检模块（verify）」。
2. 检查：
   - `agent/script/lean_check.ps1 -Check` 通过（Lean 4.36.0，26 jobs，测试向量与仓库一致）；
   - `agentxx_test`（全量，`--log-level warn`）49362 条断言全过，日志里没有 `model refused` 告警；
   - `boundaries` 26 项全过；
   - `agentxx_benchmark code_agent_init` 可跑通（10 次，中位 205.96 ms；运行时机器 CPU 约
     34%~38%，其余基准未复测——本次没有为性能改代码）；
   - ESBMC 未安装（`esbmc_check.ps1` 退出码 2，如实记录）。

## 第二十二步：ESBMC 有界检查跑通（ESBMC 8.9）

1. 工具：下载 ESBMC 8.9 Windows x86_64 发行包（放在仓库外的
   `D:\0Acoolight\Program\cpp\.tools\esbmc-8.9-windows\`，自带 Z3 v4.13.3），
   脚本通过 `AGENTXX_ESBMC` 找到它。
2. `33556802` 验证: ESBMC 有界检查改用 __ESBMC_execution 判断、assume 取值与 4 步展开
   - `agent/test/lean/esbmc/m2_tool_bmc.cpp`：
     - 判断 ESBMC 的宏改用 `__ESBMC_execution`：8.x 定义它，不定义 `__ESBMC__`。原来只认
       `__ESBMC__`，入口走了本地伪随机分支，断言被常量折叠，第一次跑出的 30 条全是指针与
       对齐属性，一条自己写的断言都没检查到；
     - 非确定值改由 `pick` 取（ESBMC 下用 `__ESBMC_assume` 限定范围，本地复核用取模），
       不写 `nondet_uint() % k`：4 步下取模 82 秒，assume 56 秒；
     - 主循环 8 步改为 4 步：Z3 的求解时间随步数增长很快（2 步 3.6 秒，4 步约 55 秒，
       6 步超过 10 分钟没有结束，中断），4 步已能走到声明到发布与取消的序列；
     - 去掉注释里不存在的 `-DESBMC_LOCAL_RUN` 宏。
   - `agent/script/esbmc_check.ps1` 与 `.sh`：加 `--ir`（整数算术；默认的位向量编码下 2 步
     超过 5 分钟没有结果，手动中断）与 `--quiet`（不打印展开信息），注释写明步数与理由。
     试过 `--parallel-solving`，4 步要 174 秒，没有采用。
3. 验证：
   - `esbmc_check.ps1`（`AGENTXX_ESBMC` 指向 8.9 的 `esbmc.exe`）：退出码 0，两次实测 53.8 秒
     与 57.1 秒，`0 of 103 properties failed`，`VERIFICATION SUCCESSFUL`；自己写的断言有
     `check_inv.assertion.1`、`check_inv.assertion.4` 与 `main.assertion.1` 到 `main.assertion.9`，
     全部 PASSED；
   - 本地 `clang++ -std=c++23 -Wall -Wextra m2_tool_bmc.cpp` 编译运行，退出码 0（4 步断言成立）；
   - `agentxx_test boundaries` 26 项全过。
4. 文档：`docs/zh-cn/design/verification.md` §4.2、`docs/en/design/verification.md` §4.2、
   本文件。

## 遗留事项

- 插件 ABI 的凭据化未做：`PluginxxScopeRef.mount_seq` 仍是挂载序号，vtable 调用没有带模块签发的
  凭据；中间件链与广播订阅的分发未走 `plan_dispatch`（见 `docs/zh-cn/design/verification.md` §2.3.2）。
- 阶段 2 还剩 `EventBridge` 的 delta 派生没有改成由已提交日志派生；其余接入差异记在
  `docs/zh-cn/design/verification.md` §2.3.1。
- ESBMC 有界检查只在 Windows 上跑过（ESBMC 8.9 发行包），Linux 上还没跑；展开步数固定为 4 步。
