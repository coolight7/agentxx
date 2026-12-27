# 计划：受检模块运行时检查完善

## 1. 现状调查

### 1.1 判定码的现有处理

接入点（lib 里 26 个文件、约 146 处 `verify::`）各自写日志，没有统一入口：

| 文件 | 现有写法 |
|---|---|
| `src/event/hub.cpp` | `logEventModelCode(what, name, code)` → `XX_LOGW("[event_hub] event model {} refused: ...")` |
| `src/agent/async_work.cpp` | 同上形式的局部函数（`[async_work] task model ...`） |
| `src/agent/context.cpp` | `XX_LOGW("Session: session model refused {}: {}", what, verify::codeName(code))` |
| `src/agent/agent_runner.cpp` | 多处直接 `XX_LOGW(... verify::codeName(code))` |
| `src/agent/io/session_endpoint.cpp` | 两个局部函数（subscriber model / session model） |
| `src/agent/session_store_hooks.cpp` | 直接 `XX_LOGW` |
| `src/middlewares/summarization.cpp` | 直接 `XX_LOGW` |
| `src/nodes/toolcall.cpp` | 局部 `logVerifyCode(what, code, index)` |
| `src/plugin/plugin_manager_lifecycle.cpp`、`src/plugin/plugin_mount.cpp` | 局部函数（`extension model refused`） |

共同点：判定码非 `Ok` 只记一条警告，没有等级、没有断言选项、编译期也不能去掉。

### 1.2 编译开关的落点

- 顶层 `agent/CMakeLists.txt` 在构建配置（`cmake/agentxx_build_profile.cmake`）之后把
  `XX_IS_RELEASE_D` 归一成 0/1（第 198~205 行）；
- 公共参数表 `_AGENTXX_COMMON_CMAKE_ARGS`（第 873 行起）把开关逐个传给嵌套工程
  （lib / test / client / benchmark），`AGENTXX_ENABLE_SANITIZER` 在这里传递；
- `agent/lib/CMakeLists.txt` 第 188 行起对 `_AGENTXX_USAGE_TARGETS` 加 PUBLIC 编译宏
  （`AGENTXX_ENABLE_HYPERSCAN` 等），PUBLIC 会随安装的包导出给 test/client。

### 1.3 配置读取

- yaml 结构 `YamlAppConfig`（`agent/client/include/agentxx-client/config_loader.h`），
  每段一个 `parseXxxSection`（`agent/client/src/config_loader_sections.cpp`），
  键名常量在 `agent/lib/include/agentxx/agent/config_map.h`（`ConfigKeyName{yaml, json}`）；
- `agent/client/main.cpp` 的 `applyServerRuntimeConfig` 把 yaml 值写进 `AgentConfig`；
- `agent/test/core/test_config_keys.cpp` 的 `configKeyEntries()` 逐键登记
  （默认值 + 样例 + 观测函数），并生成 `agent/schema/config-keys.json` 与
  `docs/zh-cn/design/config-keys.md`（`AGENTXX_UPDATE_CONFIG_KEYS=1 agentxx_test config_keys`）。

### 1.4 EventHub 的产品状态（核对用）

- 记录：`EventHub::RecordEntry`（`rec.state` 取 `agentxx::EventState{Open,Ended,Expired}`，
  `Expired` 从未赋值；`rec.owner` / `rec.publishMask`）；
- 等待：`waits_` 的 `WaitEntry::wait.state`（`agentxx::WaitState{Armed,Satisfied,Canceled,TimedOut}`），
  模块里一条记录只跟踪一条等待（`RecordEntry::verifyWaitId` / `verifyWaitUsed`）；
- 定时器：`timers_`（事件名 → `TimerSource`），`fireTimer` 一次性定时器删除表项、
  重复定时器留在表里（`module` 侧 `fire_timer` 之后 `timerArmed` 为假，需在重复定时器
  触发后重新 `arm_timer`，否则下一次触发判 `Stale`）；
- `sweepExpired`（500ms 周期由 `armSweepTimer` 调）已经遍历等待与记录，可在末尾加全表核对。

### 1.5 向量回放

- `agent/test/lean/GenVectors.lean`：固定种子伪随机序列，写
  `agent/test/fixtures/state_machine/m2_tool_vectors.txt`（两段各 400 步）；
- `agent/test/core/test_state_machine.cpp` 的 `replayM2Vectors()` 逐行回放，比对判定码、
  凭据（位置:代次）与缺失列表；
- 其余五个模块只有手写定向用例（`testEventModule` 等），没有自动向量。

## 2. 方案

### 2.1 `verify::runtime`（新增）

`agent/lib/include/agentxx/verify/runtime.h` + `agent/lib/src/verify/runtime.cpp`：

- `kRuntimeChecks`：`AGENTXX_VERIFY_RUNTIME != 0`（未定义时按 0）；
- `CheckLevel {Low, Medium, High}`、`CheckAction {Warn, Assert}`、`RuntimeOptions{level, action}`；
- `runtimeOptions()` / `setRuntimeOptions()`：两个原子量，默认 中 + 警告；
- `levelEnabled(level)`：`level <= options.level`；
- `reportCode(level, what, code, subject)`：`Ok` 或等级被过滤时直接返回；否则按处理方式
  记 `XX_LOGW` 或 `XX_LOGE` 后调用断言失败处理（默认 `std::abort()`，测试可换回调）；
- `check(level, what, code, fmt, args...)`：只在需要报告时才格式化 subject；
- `reportMismatch(level, what, subject, detail)`：产品状态与模块记录不一致的上报，等级与
  处理方式同上；
- 文本解析：`checkLevelFromText` / `checkActionFromText`（配置用）。

### 2.2 编译开关

- 顶层 `agent/CMakeLists.txt`：`option(AGENTXX_VERIFY_RUNTIME_CHECKS ...)`，
  Debug 默认 ON、Release 默认 OFF；加进 `_AGENTXX_COMMON_CMAKE_ARGS`；
- `agent/lib/CMakeLists.txt`：独立构建时补默认值；对使用目标加
  `AGENTXX_VERIFY_RUNTIME=1/0`（PUBLIC）；
- 接入点：模块调用与上报整块包在 `if constexpr (verify::kRuntimeChecks) { ... }` 里，
  关闭时不参与编译。

### 2.3 配置

- yaml `verify.check_level`（low/medium/high，默认 medium）、`verify.on_fail`
  （warn/assert，默认 warn）；归属：服务端；非法值告警并保留默认；
- `YamlVerifyConfig` 段 + `parseVerifySection` + `config_map.h` 两个键名常量；
- `main.cpp` 的 `applyServerRuntimeConfig`：`verify::setRuntimeOptions(...)`；
- `test_config_keys.cpp` 登记两个键，重新生成 `config-keys.json` 与 `config-keys.md`。

### 2.4 接入点改造与等级

- 低：把一次转移喂给受检模块并看判定码（现有的全部调用）；
- 中：每次转移后核对这一条记录的产品字段与模块记录（EventHub）；
- 高：`sweepExpired` 末尾遍历全部记录核对（EventHub）。

### 2.5 向量回放

`GenVectors.lean` 增加 `runM1` / `runM3` / `runM4` / `runM5` / `runM6`，各自维护一张
`键 → 模型状态` 的列表（`forget` 按 C++ 的规则在生成器里模拟，模型没有这个转移），
每行 `<op> <参数...> | <判定码>`；C++ 侧加对应回放函数，容量与生成器一致（4）。

## 3. 边界与兼容

- 编译开关关闭时行为与现在一致（判定码调用不参与编译）；
- 配置项只在编译开关打开时有意义（关闭时 `setRuntimeOptions` 无效）；
- 默认（中 + 警告）下日志内容改变（统一为 `[verify] ...`），行为不变。

## 4. 验证

- `agent/script/windows_debug_build.bat --quick test` 构建；
- `agentxx_test state_machine config_keys boundaries` 与事件、会话相关模块；
- `agent/script/lean_check.ps1` 生成向量并核对；
- 关闭编译开关再构建一次，确认能编译（Release 默认路径）。

## 5. 风险

- 接入点改造面大（26 个文件），要逐文件核对语义不变；
- EventHub 核对可能暴露模型与产品的既有差异（如重复定时器），需按产品行为处理。

## 6. 实施中的调整

- 上报入口最终叫 `verify::check(level, what, subject, code)` 与
  `verify::reportMismatch(level, what, subject, detail)`，另加主题延迟格式化的
  `verify::checkf(level, what, code, fmt, args...)`；计划里写的 `reportCode` 是早期名字。
- 接入点写法：整段只有检查的函数写成 `if constexpr (verify::kRuntimeChecks) { ... }`，
  需要返回值的函数关闭时直接返回原结果；不用 `if constexpr (!...) { return ...; }` 提前返回，
  因为关闭的构建（Release）会引出大量 MSVC C4702 警告。
- 核对除计划里的 EventHub 状态与等待外，还处理了核对暴露的其他差异：重复登记 `define`
  的对齐、非 owner 结束事件、收件箱按条记账、取消后的中断应答应答、
  订阅模块重放区间核对（`DeltaReplayBuffer` 增加 `newestSeq()`）、重复定时器重新 `arm_timer`。
- 编译开关关闭路径的验证方式：复制 nested lib 的缓存到单独构建目录，用
  `-DAGENTXX_VERIFY_RUNTIME_CHECKS=OFF` 配置并只编 `agentxx_static`（不安装，避免影响现有
  构建目录），验证完删掉该目录。
