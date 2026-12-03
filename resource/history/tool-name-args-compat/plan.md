# 计划：工具名与参数名的写法兼容

## 1. 背景

模型给出的工具调用有两处写法容易与声明不一致:

- 工具名大小写: 声明 `agentxx_filesystem_read_file`, 模型写 `Filesystem_Read_File`
- 参数名写法: 声明 `delayMs` / `TIMEOUT` / `target_ARGS`, 模型写 `delayms` / `timeout` / `targetArgs`

现在这两种情况都直接失败: 工具名找不到就返回 `tool not found`, 参数名对不上就是参数缺失,
工具读不到值再报参数错误。这类失败对模型没有提示价值, 用户看到的是"工具不存在"。

不做的代价: 每次模型写错写法都要多一轮对话 (模型看到错误后重试), 长会话里重复发生。

## 2. 现状调查

### 2.1 工具名查找

| 位置 | 代码 | 现在的行为 |
|---|---|---|
| `ToolcallWrapNode::prepareToolCall` (`agent/lib/src/nodes/toolcall.cpp:601`) | `std::find_if(tools_...)` + `t->get_name() == tc.name` | 精确比较, 大小写不同即未命中 |
| 同上 (行 608) | `agentCtxPtr->toolRegistry->find(tc.name)` | `ToolRegistry::find` 用 `std::map::find`, 精确 |
| `resolveCreatorTool` (`agent/lib/src/agent/async_work.cpp:298`) | `creator->builtinToolIndex.find(toolName)`、`toolRegistry->find` | 精确 |
| `ControlPlane::cmdToolCall` (`agent/lib/src/control/commands_app.cpp:412`) | `builtinToolIndex.find`、`toolRegistry->find` | 精确 |
| `creatorHasTool` (`agent/lib/src/tools/async_tools.cpp:120`) | `builtinToolIndex.find`、`toolRegistry->contains` | 精确 |
| 展示侧 schema 查询 (`agent/lib/src/agent/base_agent.cpp:856`、`agent/lib/src/event/event_stream.cpp:51`) | `ToolRegistry::parametersOf` | 精确 |

`AgentContext::builtinToolIndex` (`agent/lib/include/agentxx/agent/context.h:998`) 是
`std::map<std::string, neograph::Tool*, std::less<>>`, 由 `BaseAgent::init` 的 `bind_tools` 填。
`ToolRegistry::tools_` 是 `std::map<std::string, shared_ptr<XXToolBase>, std::less<>>`。

### 2.2 参数名

`agentxx::util::autoFixToolArgsTypes` (`agent/lib/src/util/tool_args_fix.cpp:410` 起) 遍历
`parameters["properties"]`, 用 `args.contains(name)` 判断参数是否传入 —— 键名对不上就当作没传,
后面所有类型改正都不发生。调用点:

- 执行前: `ToolcallWrapNode::autoFixArgsType` (`toolcall.cpp:301`) → `prepareToolInvocation` (行 460)
- 后台工具任务: `AsyncWorkManager::runToolWork` (`async_work.cpp:355`)
- 控制面手工调用: `ControlPlane::cmdToolCall` (`commands_app.cpp:436`)
- 展示侧: `autoFixedToolArgsJson` (`tool_args_fix.cpp:499`) ← `base_agent.cpp:859`、`event_stream.cpp:54`

`sessionId` / `tool_call_id` 在参数改正**之前**注入 (`toolcall.cpp:630`、`async_work.cpp:364`、
`commands_app.cpp:431`), 所以它们会出现在 `args` 里, 改名时要跳过。

`utilxx_base::isIgnoreCaseEqual` / `charToLower` (`agent/third_party/cxx_utilxx_base/include/utilxx_base/string_util.h`)
已提供忽略大小写的比较与 ASCII 转小写。

## 3. 方案

1. 新增 `agent/lib/include/agentxx/util/name_match.h`:
   - `isSameNameIgnoreCase`: 包一层 `utilxx_base::isIgnoreCaseEqual`, 统一工具名的比较方式
   - `findByNameIgnoreCase(map<string, T, std::less<>>, name)`: 先精确, 未命中再忽略大小写找唯一一个,
     命中多个返回 `end()`
2. `tool_args_fix.cpp` 增加参数名改正 (在类型改正之前):
   - 比较写法: 去掉 `_` 并转小写 (`delayMs` / `delay_ms` / `DELAYMS` → `delayms`)
   - 只改声明名缺失、且比较写法唯一命中一个传入键的情况; 该键若是另一个声明名的精确写法则不动
   - 跳过 `sessionId` / `tool_call_id`
   - 改名后继续走原有的类型改正 (顺序: 改名 → 类型 → 枚举)
3. `ToolRegistry::find` / `contains` / `parametersOf` 改成经 `findByNameIgnoreCase` 查找,
   白名单判断用规范名; 插件定义缓存用工具自己的 `get_name()` 作键
4. `toolcall.cpp`: 静态工具列表按名字查找改成"精确 → 忽略大小写唯一命中";
   解析出执行体后把 `PreparedToolCall::name` 换成工具规范名 (结果消息与事件用规范名)
5. `async_work.cpp` / `commands_app.cpp` / `async_tools.cpp` 的 `builtinToolIndex` 查找改用同一函数
6. 测试 (`agent/test/test_toolcall_args.cpp`): 参数名改正的各分支 + `ToolRegistry` 名字查找
7. 文档: `docs/zh-cn/design/index.md` 的"参数自愈"一条补充名字兼容; 英文同步

## 4. 边界与兼容

- 只有**唯一**匹配才改: 两个名字只有大小写不同 (`Read` / `read`) 时, 大小写写错就当作没找到
- 参数名改正只处理 schema 顶层的 `properties`, 不递归进对象与数组元素
- 模型原文不动: 会话里 `assistant` 消息的 `tool_calls.arguments` 与 `name` 保持模型写的写法
  (展示侧参数文本走 `autoFixedToolArgsJson`, 与工具实际收到的一致)
- 结果消息的 `tool_name` 由模型写法变成工具规范名: 提供方只用 `tool_call_id` 关联, 不影响请求
- 插件接口、wire 协议、配置文件都不变

## 5. 验证

- `agent/script/windows_debug_build.bat` 编译通过
- `agentxx_test toolcall_args` (新增用例全绿)
- `agentxx_test event_bridge session_persistence client_plugins tui_tool_header` 等相关模块
- `agentxx_test boundaries` (用词与分层检查)

## 6. 风险

- 参数名改错会导致工具收到错误的值: 用"唯一匹配"与"不抢别的参数的精确写法"两条约束限制,
  并有测试覆盖
- 改名让 `args` 的键顺序按字母序变化 (Json 对象本就按字母序存储), 仅影响展示文本
- 回滚: 本次改动集中在参数改正与名字查找两处, 回滚对应提交即可
