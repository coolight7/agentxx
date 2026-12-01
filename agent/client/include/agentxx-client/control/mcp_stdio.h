/// `agentxx mcp`: 以 stdio 提供 MCP 服务 (JSON-RPC 逐行)
///
/// 用途: MCP 客户端 (编辑器、桌面程序) 只能连 stdio 时, 用它把控制命令暴露给客户端。
/// 这一层不重复实现命令: 每条 `tools/call` 都变成一条 `POST /cli`, 与命令行走同一条
/// 路; 目标解析规则也与 `agentxx cli` 一致 (当前工作目录 → 唯一 runtime → `--target`)。
///
/// 输出约定: stdout 只放 JSON-RPC 行 (一个请求一行应答), 诊断信息走 stderr ——
/// 客户端会把 stdout 的每一行当协议数据。
#pragma once

namespace agentxx {
namespace client {

/// 运行 stdio 版 MCP 服务 (阻塞到 stdin 关闭)
/// - `argc`/`argv` 从 `mcp` 这一项开始 (argv[0] == "mcp"), 后面的选项自己解析
int runControlMcpStdio(int argc, char** argv);

} // namespace client
} // namespace agentxx
