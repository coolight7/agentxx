# FFI 能力改为"导出符号 + 同名 op"

## 基准

- 日期：2026-12-02
- 提交：`b1a7e368`
- 难度：A
- 分类：重构

## 需求

用户要求: 删掉 `agent/lib/ffi_symbols.map` 里"新增能力只加 op 名, 不加符号"的约定,
FFI 接口要提供导出函数符号, 便于生成带严格参数校验的 SDK; 每个能力同时保留同名 op。

## 背景

- 当前导出面 24 个符号 (v5): 内存/版本/错误信息 + 生命周期 + `call` / `call_cancel` +
  `drain_logs` + 客户端插件界面 9 个;
- 其余 28 个 op (`input.send`、`model.list`、`cli.exec` …) 只能经 `agentxx_ffi_call`
  传 JSON 调用, 绑定生成器只能生成"提交一段 JSON"的函数, 参数错误要到运行期才发现;
- 上一轮做的控制面 `cli.exec` 就是因为这条约定没有加导出符号。

## 结论

- 约定改为: **每个能力 = 导出函数符号 + 同名 op**。符号是 op 的薄封装 (结构体内参 →
  op 参数 JSON → 同一份实现), op 保留给脚本/动态调用与老客户端;
- 首轮补齐三个嵌入方必用的入口: `agentxx_ffi_cli_exec`、`agentxx_ffi_input_send`、
  `agentxx_ffi_host_tool_respond`;
- API 版本 5 → 6。

## 文件

- 计划: [plan.md](plan.md)
- 实施记录: [work.md](work.md)
