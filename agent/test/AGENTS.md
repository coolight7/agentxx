# agent/test 局部约束

本文件只写本目录内的硬约束；跨目录规则见仓库根 `AGENTS.md`。

## 目录与 include

- 源码按业务分目录：`core/` 放 lib 核心代码，`plugin/` 放插件测试，`client/` 放界面测试，
  `fixtures/` 放各测试共用的夹具实现。
- 头文件统一放 `include/agentxx-test/{,core/,plugin/,client/,fixtures/}`，
  `core/` `plugin/` `client/` 与源码目录同名对应；共用夹具头放 `fixtures/`，源码和头文件都写
  `agentxx-test/fixtures/` 前缀。`include/` 是测试唯一的 include 根，源码一律写完整路径
  例如 `#include "agentxx-test/core/test_xxx.h"`；不要用相对路径或短名引用，
  避免与其它库同名头文件歧义。
- 测试目标不再直接编译 `client/src` 或插件源码: client 实现链接安装前缀的
  `agentxx_client_static`，它来自 `agentxx_client` 包；chatbot / paddle_ocr / ggml 的纯逻辑实现
  链接 `agentxx_plugin_logic` 包的三个静态库；测试用到的插件 `*_impl.h` 与纯逻辑头由 lib
  构建安装到安装前缀 `include/` 下，不要把 `plugins/` 源码目录当包含根。

## 模块注册

- 模块清单只在 `include/agentxx-test/test_module_list.h` 的 `AGENTXX_TEST_MODULE_LIST` 里写一份
  每项给出模块名、调度类 `Sync` / `Async` / `Ctx`、构建类 `Common` / `Client` 与函数名；
  `test.cpp` 按它展开 `runSync(...)` / `run(...)` / `runCtx(...)` 注册，`test_modules` 按它
  生成清单文档。未注册的测试等于不存在。
- 模块名用小写下划线，例如 `session_persistence`，与运行参数
  `agentxx_test <module>` 一致。

## 用例写法

- 断言用 `test_framework.h` 的 `XX_TEST_EXPECT_*` 宏；模块 cpp 内定义匿名
  命名空间计数器 `g_xxx_passed` / `g_xxx_failed`，再用 `#define XX_TEST_PASSED`
  / `XX_TEST_FAILED` 覆盖，函数末尾 `return TestResult{g_xxx_passed, g_xxx_failed};`
  —— 头文件只保留函数声明，不导出计数器，避免跨模块计数错乱。
- 每个功能至少覆盖：正常路径、边界值、失败/异常路径；并发改动要测两种顺序。
- 测试不得依赖真实网络、真实模型额度或机器特定路径；需要模型响应时用替身
  provider 或本模块内的假实现。
- 临时文件写到 `fs::temp_directory_path()` 下的唯一子目录，测试结束自行清理。
- 加 `XX_TEST_EXPECT_*` 前先想清楚"这条断言失败说明什么"，避免写只能证明
  自己实现的空断言。

## 测试替身

- 夹具统一放在 `include/agentxx-test/fixtures/`，实现放 `agent/test/fixtures/`；
  声明头只放接口，较长的实现放在同名 `.cpp` 里，例如 `http_recorder.h/.cpp`、
  `endpoint_fixture.h/.cpp`、`fake_provider.h/.cpp`、`llm_simulator.h/.cpp`、
  `foreign_writer_lock.h/.cpp`；其余小夹具为头文件内实现。
- 假 provider 在 `include/agentxx-test/fixtures/fake_provider.h`，是 provider **之上**的替身，
  脚本化响应/错误/延迟/工具调用，经 `ModelProviderRegistry::setProvider` 注入，覆盖重试、
  压缩、取消、工具循环与用量记账。
- HTTP 录制/回放在 `include/agentxx-test/fixtures/http_recorder.h`，模块 `http_recorder`：
  provider **之下**的夹具 —— 录制器把请求转发给上游并保存「请求摘要 + 响应」，
  回放器按顺序回放固定装置；覆盖真实 HTTP/SSE 编解码。
  固定装置写入磁盘前会脱敏：请求头白名单、凭据只记 `*_present`、正文过
  `redactSecrets` 与调用方 `secrets`，因此可以提交进仓库；
  需要真实上游时只在本地录制，不要把线上响应直接入库。
- 本地 LLM 模拟器在 `include/agentxx-test/fixtures/llm_simulator.h`，入口是
  `startDaSimServer` / `DaSimServer`：
  与 OpenAI 兼容的本地 HTTP 服务，各模块共用；`core/test_agent.h` 只保留该模块的函数声明。
- host 端点夹具在 `include/agentxx-test/fixtures/endpoint_fixture.h`，由 `EndpointFixture`
  建 AgentHost + 端点连接；用到它或 `pumpEndpointIos()` 的异步模块要在入口函数栈上建
  `EndpointIoScope`；夹具把 agent io_context 登记到该作用域，模块结束自动丢弃，没有作用域时
  登记与推进都不生效。
- 其余共用夹具：`table_op.h` 用于插件表调用的同步等待，`plugin_thread_fixture.h` 提供插件执行
  线程与工作池，`schema_artifact.h` 用于生成物比对，`ui_snapshot.h` 用于界面快照，
  `foreign_writer_lock.h` 用于外部目录写锁；另有 `coroutine_runner.h` 与 `coro_util.h`。

## 检查与快照

- 一次命令检查：Linux / macOS 用 `agent/script/gate.sh`，Windows 用 `agent/script/gate.ps1`。
  改动渲染、协议、配置、持久化后至少跑一次 `agentxx_test -f`，它会遇到失败即停，并包含
  `boundaries` 边界检查。
- UI 快照基线在 `agent/test/snapshots/ui/`，内容为固定尺寸纯文本画面与命中区清单，
  由 `ui_snapshot` 模块比较；渲染改动后人工确认差异并更新：
  `AGENTXX_UPDATE_UI_SNAPSHOTS=1 agentxx_test ui_snapshot`，然后 review
  git diff 再提交，不要直接无条件更新基线。
