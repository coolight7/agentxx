# 实施记录

## 进度

- [x] 新增 `agentxx/util/name_match.h` (名字查找公共函数)
- [x] `tool_args_fix.cpp`: 参数名改正 (忽略大小写与下划线)
- [x] `ToolRegistry`: 查找 / 白名单 / 参数 schema 查询忽略大小写, 只差大小写的名字拒绝注册
- [x] `ToolcallWrapNode`: 静态工具列表按名字查找 + 结果消息用规范名
- [x] 内置工具索引查找 (`async_work.cpp` / `commands_app.cpp` / `async_tools.cpp`)
- [x] 测试用例 (`test_toolcall_args.cpp` #78~#90)
- [x] 文档 (`docs/zh-cn/design/index.md`、`docs/en/design/index.md`、两个 `plugins.md`)
- [ ] 构建与测试

## 第一步：名字查找公共函数

- 新增 `agent/lib/include/agentxx/util/name_match.h`
  - `isSameNameIgnoreCase`: 包一层 `utilxx_base::isIgnoreCaseEqual`
  - `findByNameIgnoreCase(map<string, T, std::less<>>, name)`: 先精确, 未命中忽略大小写找唯一一个,
    命中多个返回 `end()`
- 只做头文件, 由使用方包含 (CMake 按目录收集源码, 无需改构建脚本)

## 第二步：参数名改正

- `agent/lib/src/util/tool_args_fix.cpp`
  - 新增 `argKeyForCompare` (去掉 `_` 并转小写)、`isReservedArgKey` (`sessionId` / `tool_call_id`)、
    `autoFixArgKeyNames`
  - `autoFixToolArgsTypes` 在类型改正之前先做名字改正, 改名数量计入返回值
  - 改名规则: 声明名未精确传入 + 比较写法唯一命中一个传入键 + 声明本身无歧义
  - 先拷值再删旧键: `utilxx_base::Json` 的对象是保序数组存储, 插入新键会让旧键引用失效
- `agent/lib/include/agentxx/util/tool_args_fix.h`: 文档注释同步

## 第三步：工具名查找

- `agent/lib/include/agentxx/plugin/tool_registry.h` / `src/plugin/tool_registry.cpp`
  - 表类型改为别名 `ToolMap` / `SchemaMap`, 新增 `findEntry` / `findSchemaEntry`
  - `find` / `contains` / `parametersOf` 忽略大小写; 白名单按规范名判断
  - 注册时拒绝只差大小写的名字 (表内与静态工具名都比对)
  - `unregisterTool` 同样按忽略大小写查找, 并按登记名清插件定义缓存
- `agent/lib/src/nodes/toolcall.cpp`
  - 新增 `findStaticTool` (精确 → 忽略大小写唯一命中), `prepareToolCall` 用它取静态工具
  - 解析出执行体后 `out.name` 改为工具自己的名字 (结果消息与工具事件用规范名)
- `agent/lib/src/agent/async_work.cpp`、`agent/lib/src/control/commands_app.cpp`、
  `agent/lib/src/tools/async_tools.cpp`: `builtinToolIndex` 查找改用同一函数

## 第四步：测试

- `agent/test/test_toolcall_args.cpp`
  - #78~#86 参数名改正: 改名、改名后继续类型转换、精确写法不改、多候选不改、
    声明歧义不改、保留键不改、嵌套不改、文本级入口
  - #87~#90 工具注册表: 忽略大小写查找、不忽略下划线、只差大小写拒绝注册、
    `parametersOf` 忽略大小写、白名单与移除

## 验证结果

- `agent/script/windows_debug_build.bat`: 构建通过 (EXITCODE=0)
- `agentxx_test --log-level warn toolcall_args`: passed=306 failed=0 (新增 #78~#90 全绿)
- `boundaries` 22 / `event_bridge` 241 / `session_persistence` 735 / `tui_tool_header` 179 /
  `view_replica` / `plugin_runtime` 844 / `plugin_sdk` 142 / `filesystem` 285 /
  `math_tools` 82 / `codegraph` 28 / `toolcall_parallel` 58 / `control_identity` 59 /
  `control_mcp` 51 / `control_peer` 30 / `control_uri` 80 / `config_keys` 229 /
  `config_loader` 444 / `events` 21 / `sessionId` 10015 / `util_misc` 241 /
  `assembly_snapshot` 38: 全部 failed=0
- 编码检查: 新增与修改的 17 个文件均为 UTF-8 (无 BOM) + LF
- 全量 `agentxx_test`: 除 `test_modules` 外全部通过。`test_modules` 报
  `test-modules.md out of date` (文档记 144 个模块, 注册表 148 个): 该文档最后更新于 2026-11-18,
  而 `agent/test/test.cpp` 在 2026-12-02 的控制面提交里新增了模块, 与本次改动无关, 未处理

## 遗留事项

- 参数名改正只处理 schema 顶层 `properties`, 嵌套对象与数组元素里的键不改
- 改名后键在对象里排到最后 (`utilxx_base::Json` 保序存储), 仅影响展示文本顺序
