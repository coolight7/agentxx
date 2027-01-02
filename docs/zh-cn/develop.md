# 开发指南

> 关联文档: [design](design/index.md) 架构 · [plugins.md](design/plugins.md) 插件 · [ffi.md](design/ffi.md) FFI · [tui.md](design/tui.md) TUI

## 1. 测试

### 运行测试

```bash
# 运行全部 (同步+异步, 含 client 侧)
./agent/build/linux-debug/exec/agentxx_test

# 失败即停
./agent/build/linux-debug/exec/agentxx_test -f

# 仅指定模块
./agent/build/linux-debug/exec/agentxx_test string_util regex agent plugins
```

测试模块名以 `agent/test/include/agentxx-test/test_module_list.h` 的模块清单为准，`test.cpp`
按它展开注册。完整清单按同步/异步与构建条件分类，是生成物，见
[design/test-modules.md](design/test-modules.md)；重新生成用
`AGENTXX_UPDATE_TEST_MODULES=1 path/to/agentxx_test test_modules`。client 侧模块需要 `AGENTXX_BUILD_CLIENT`。

自动运行时建议加 `--log-level warn`：`[PASS]` / `[INFO]` / `[SKIP]` 属于 info，只要警告与错误
时输出量小很多；`[FAIL]` 不受日志级别影响。

结束时汇总 `Total: passed=… failed=… skipped=…`，调用过 `TEST_SKIP` 的模块会在 `Skipped modules`
里列出，这类模块是因环境不满足而跳过。`--skip-allow name1,name2` 给出允许跳过的模块名单，空表示都
不允许；名单外模块报告跳过时测试程序以非零退出。`gate.sh` / `gate.ps1` 用它要求跳过为 0 或
落在白名单内，环境变量 `AGENTXX_TEST_SKIP_ALLOW` 可替换默认名单。

几个容易出问题的测试约定：

- 少数模块读源码自检：`config_keys` 扫 `client/src/config_loader*.cpp`，`boundaries` 查分层规则。
  源码根目录经构建期宏 `AGENTXX_TEST_SOURCE_ROOT` 传入，解析见 `test_framework.h` 的
  `sourceRootDir` / `sourceFilePath`；**不能**用 `__FILE__` 推导 —— ccache 规范化会把编译器
  收到的路径改成相对路径，导致 `boundaries` 静默跳过、`config_keys` 扫到 0 个键。
- 堆用量断言在 ASan 构建下要用 `__sanitizer_get_current_allocated_bytes`，例如 `ftxui_text`
  的渲染树上界：ASan 接管分配器后，`mallinfo2` / malloc zone / CRT 存活分配都读不到它的内存，
  读数恒 0。
- debug 下断言不弹框，`_CRTDBG_MODE_FILE` 指向 stderr，否则自动跑测试会卡在模态对话框上。

### 新增测试模块约定

- 头文件位置: `agent/test/include/agentxx-test/<core|plugin|client>/test_xxx.h` (与实现 `agent/test/<core|plugin|client>/test_xxx.cpp` 同名对应); 共享的 `test_framework.h` 位于 `agent/test/include/agentxx-test/`; 共用夹具头在 `include/agentxx-test/fixtures/`, 实现放 `agent/test/fixtures/`
- 源码引用统一带 `agentxx-test/` 前缀 (唯一 include 根为 `agent/test/include/`): `#include "agentxx-test/core/test_xxx.h"` / `#include "agentxx-test/test_framework.h"`, 不再以源码目录作为 include 根, 避免与其它库同名头文件歧义
- 头文件仅保留函数声明；断言计数器定义在 `*.cpp` 匿名命名空间内，并在 `cpp` 内 `#define XX_TEST_PASSED g_xxx_passed` / `XX_TEST_FAILED` 映射 `test_framework.h` 宏；末尾 `return TestResult{g_xxx_passed, g_xxx_failed};`
- 禁止在头文件做宏覆盖或 `extern` 导出计数器 (跨 TU 宏泄漏曾导致多模块计数错乱)
- 异步模块签名 `asio::awaitable<TestResult> run_xxx_tests()` / 同步模块 `TestResult testXxx()`
- 用到 `EndpointFixture` 或 `pumpEndpointIos()` 的异步模块在入口函数栈上建 `EndpointIoScope`，定义在 `fixtures/endpoint_fixture.h`；夹具的 io_context 登记到该作用域，模块结束自动丢弃

### 模拟 LLM (DaSimServer)

`include/agentxx-test/fixtures/llm_simulator.h` 提供的 `DaSimServer` 为共享 mock LLM Server，其它模块 (`agent_host/session_persistence/remote_agent/cancel/memgrowth` 等) 直接复用；支持按请求体返回 `content/thinking/tool_calls` 流式 SSE。`core/test_agent.h` 只保留该模块的函数声明。

## 2. 新增工具 / 中间件

- **内置工具**：已全部迁移至插件 `agent/plugins/agentxx_*`，新增工具优先以插件形式实现，经 `plugin_kit.h` 的 `tool` 注册，按体形态分 kit 协程体、同步体与 asio 协程体；同名同行为，测试直测同一 `*_impl.h` 实现
- **中间件**：继承 `MiddlewareWrapHandle<TState>` 并用 `MiddlewareHooks` 指定要挂载的回调，
  可取 `onAgentcallStart/End`、`onModelcallStart/Run/End`、`onToolcallStart/End`，未指定的阶段天然不执行；
  在 `BaseAgent::initMiddleware` / `CodeAgent::initMiddleware` 中按栈顺序注册；中间件的 toolcalls 由
  `initMiddlewareTools` 自动收集进工具列表
- **权限**：文件系统权限经 `PermissionMiddlewareHandle` 做最长前缀匹配，匹配器是 `utilxx::XXRouter`，默认规则由 `permission.mode` 决定；权限状态按根共享在 `PermissionGroupState`，授权策略 (`AccessPolicy`: `ask` / `allow` / `deny`) 按会话解析并沿创建者继承；需要询问时先问功能埋点 `agentxx.agent.interrupt`，再走 `service.permission` 主题。插件工具在访问路径前自己查权限，接口表为 `agentxx.agent.permission`（`check_paths` 三态查询 / `ask_paths` 询问）；主程序不在调用前预检，也不保存声明表
- **工具结果**：工具返回 `agentxx::util::ToolResult{text, status}`，成败只看 `status`。
  参数检查失败抛 `std::invalid_argument`，运行期错误抛 `std::runtime_error`，或直接返回
  `ToolResult::fail(...)`；执行层 `nodes/toolcall.cpp` 会把失败结果排版成 `[Error: ...]`。
  `text` 里不要写 `[Error: ...]` 前缀，也不要返回 `{"error": ...}` 形态，
  详见 [plugins.md](design/plugins.md) §8。

## 3. 插件开发

- **声明式宏**: 推荐直接使用 `AGENTXX_AGENT_PLUGIN_EXPORT`，client 侧用 `AGENTXX_CLIENT_PLUGIN_EXPORT`，它会自动生成入口符号并包装 C ABI 异常守卫与实例生命周期
- **声明式 Schema & 提取**: 通过 `ctx.schema(toolName)` 链式声明参数类型与说明，自动与主程序 `toolPrompt` 覆盖融合；在执行函数内用 `ArgReader` 按目标类型读取参数，转不了就是参数错误，不猜也不取一部分
- **事件驱动取消**: 长耗时外部进程或阻塞 IO 统一通过 `ctx.cancelRegistry.registerCallback(sessionKey, cb)` 注册取消动作，支持 `ScopedRegistration` RAII 自动反注册与防回调悬空保护，实现毫秒级即时终止
- **遵守三条硬性规则**：无可变全局 static / 状态经 `user_data` 闭包恢复 / 接口表缓存入实例上下文
- **组件异常记录**：MCP、Skill、Memory 等外部资源初始化失败时统一记录于 `appendComponentInfo.failedComponents`，供客户端查看详细错误信息
- **复用 `cxx_utilxx_base` / `cxx_utilxx`**：内置插件用 `find_package(cxx_utilxx_base|cxx_utilxx)` 加 `target_link_libraries(PRIVATE cxx_utilxx_base_static|cxx_utilxx_static)`；第三方插件只需包含纯 C ABI 头
- **平台支持**：在各插件 `CMakeLists.txt` 开头经 `plugin_platform_support.cmake` 的 `gate` 函数按需控制编译平台

详见 [plugins.md](design/plugins.md)

## 4. 调试与日志

- 统一使用 `XX_LOG*`，见 `agent/third_party/cxx_utilxx_base/include/utilxx_base/log.h`，而非 `std::cout/cerr`，避免干扰 TUI
- `TUILogSink` 接入右侧日志面板；`TestWarnErrorLogSink` 在测试中把 Warn/Error 输出到 stderr
- 捕获异常优先 `agentxx::util::catchError/catchErrorAsync`，它会放行 `neograph::graph::CancelledException/NodeInterrupt`；协程中勿用 `catch(...)` 吞取消

## 5. 网络与重连测试

可利用 `clash` 等代理在运行时手动切断网络，测试自动重连与增量重放：

```sh
export http_proxy=http://127.0.0.1:7980
export https_proxy=http://127.0.0.1:7980
agentxx tui
# 在 clash「连接」页面关闭 agent 连接，观察重连、Hello(lastSeq/tailHash) 与 Delta 去重
```

## 6. 编码与路径

- 优先 `std::string_view` 替代 `const std::string&`
- 路径统一经 `string_util` 的 `toCurrentSystemAbsolutePath` / `normalizePermissionPath` 做 `~/ ${VAR}` 展开与 `unix/windows/auto` 标准化；会话工作目录统一经 `AgentContext::getSessionWorkDir(sessionId)` 取值

## 7. 编译加速与排障

- Debug 默认启用 `ccache` + `mold/gold` + `PCH` + 单次编译复用多个源文件；可用环境变量或
  选项覆盖，见 [build/linux.md](build/linux.md)。
- 编译器 ICE 时先重试或清理缓存，例如 `echo 3 > /proc/sys/vm/drop_caches`，仍失败再排查代码。
- Windows 增量编译容易被三件事破坏：vcpkg 用户级集成、`/FS` `/MP`、同工程不并行。
  处理方式与验证数据见 [build/FAQ.md](build/FAQ.md) 的「增量编译」一节。
- 插件动态库不随顶层构建产出，要单独编插件目标，见 [build/FAQ.md](build/FAQ.md) 与
  `agent/script/build_plugins.{ps1,sh}`。
- 改了 `agent/lib/include/` 的头之后，只编内层 test/client 构建目录会用到旧安装头；
  要么编顶层目录，要么先 `cmake --install`，见 [build/FAQ.md](build/FAQ.md)。

## 8. 受检模块与形式化检查

控制类的状态机在 `agent/lib/include/agentxx/verify/` 与 `agent/lib/src/verify/`，与
`agent/test/lean/AgentxxVerify/` 的 Lean 模型同名同义；说明见
[design/verification.md](design/verification.md)。

- 改受检模块的状态或转移：同时改 Lean 模型与证明，跑 `agent/script/lean_check.ps1`
  重新生成测试向量，Linux 与 macOS 上使用 `lean_check.sh`；只核对、不改文件时加 `-Check`。
- `agentxx_test state_machine` 回放测试向量并运行定向用例；`agentxx_test boundaries`
  检查模块边界与凭据工厂不进产品代码。
- ESBMC 有界检查用 `agent/script/esbmc_check.ps1`，未安装时退出码 2。
- 接入点调受检模块时，判定码不是 `Ok` 只记日志，不改现有行为；接入点有 `Session`、
  `PluginManager`、`EventHub` 等。