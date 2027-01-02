# 工具名与参数名的写法兼容

## 基准

- 日期：2026-12-03
- 提交：`ce7b7c21`
- 难度：B
- 分类：新功能

## 目标

- 模型给出的工具名忽略大小写也能找到工具 (`Filesystem_Read_File` → `agentxx_filesystem_read_file`)
- 参数名按工具 schema 的声明自动改正: 忽略大小写与下划线, 兼容驼峰与下划线写法
  (声明 `delayMs` / `TIMEOUT` / `target_ARGS`, 传入 `delayms` / `timeout` / `targetArgs` 时改成声明写法)
- 执行前与展示侧共用同一份改正逻辑, 特化渲染器看到的参数与工具实际收到的一致

## 状态

- 已完成

## 范围

- `agent/lib/include/agentxx/util/name_match.h` (新增): 按名字查表的公共函数
- `agent/lib/src/util/tool_args_fix.cpp` / 头文件: 参数名改正
- `agent/lib/src/plugin/tool_registry.cpp` / 头文件: 工具名忽略大小写查找
- `agent/lib/src/nodes/toolcall.cpp`: 静态工具列表按名字查找
- `agent/lib/src/agent/async_work.cpp`、`agent/lib/src/control/commands_app.cpp`、
  `agent/lib/src/tools/async_tools.cpp`: 内置工具索引按名字查找
- `agent/test/test_toolcall_args.cpp`: 用例
- 文档: `docs/zh-cn/design/index.md`、`docs/en/design/index.md`
- 不做: 嵌套对象里的参数名 (只处理 schema 顶层的 `properties`); 不改正模型原文
  (`assistant` 消息里的 `tool_calls.arguments` 保持原样)

## 关键决策

- 名字查找分两步: 先精确匹配, 未命中再忽略大小写找**唯一**一个; 命中多个 (只有大小写不同的
  两个工具) 时当作没找到, 不猜
- 参数名改正只在"声明名没有精确传入"且"忽略大小写与下划线后唯一命中一个传入键"时改名;
  多个候选、或该键本身是另一个声明名的精确写法时不动
- 执行层注入的 `sessionId` / `tool_call_id` 不参与改名 (工具与中间件按这两个名字读会话与调用 id)
- 结果消息的 `tool_name` 用工具自己的规范名, 展示侧按规范名找特化渲染器

## 结论

- 工具名: 精确 → 忽略大小写唯一命中 (`findByNameIgnoreCase`), 覆盖 `ToolRegistry`
  (`find`/`contains`/`parametersOf`)、`ToolcallWrapNode` 静态列表与 `builtinToolIndex`
  (前台/后台/控制面); 只差大小写的名字拒绝注册, 查找不会歧义; 结果消息与工具事件用规范名
- 参数名: `autoFixToolArgsTypes` 在类型改正前先按声明名改正键名 (忽略大小写与下划线),
  执行侧与展示侧共用, 所以特化渲染器看到的参数名与工具实际收到的一致
- 验证: debug 构建通过; `toolcall_args` / `boundaries` / `event_bridge` /
  `session_persistence` / `tui_tool_header` / `view_replica` / `plugin_runtime` /
  `plugin_sdk` / `filesystem` / `math_tools` / `codegraph` / `toolcall_parallel` /
  `control_*` / `config_*` / `events` / `sessionId` / `util_misc` / `assembly_snapshot` 全绿
- 未做: 嵌套对象与数组元素里的参数名; 工具名不忽略下划线 (只忽略大小写)
