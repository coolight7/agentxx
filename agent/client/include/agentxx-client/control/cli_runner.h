/// `agentxx cli` —— 控制命令行
///
/// 这个形态连到一个**正在运行**的 agentxx 进程, 执行一条命令后退出。它不加载
/// yaml 配置、不建模型、不加载插件: 配置文件写坏了、模型没配也能用来看进程、
/// 发命令。
///
/// 退出码 (脚本据此判断, 不用解析文本):
/// - 0 成功
/// - 1 参数错误 (含"原来的 stdio 交互模式已改名 `agentxx stdio`"的提示)
/// - 2 找不到唯一目标 (没有运行中的, 或本机有多个且没指定 `--target`)
/// - 3 等待超时
/// - 4 命令执行失败 (`ok:false`) 或服务端 5xx
/// - 5 协议版本不匹配
/// - 6 鉴权失败
/// - 7 目标不支持该命令
#pragma once

namespace agentxx {
namespace client {

/// 退出码 (与头文件说明一致)
enum class CliExitCode : int {
    Ok           = 0,
    Usage        = 1,
    NoTarget     = 2,
    Timeout      = 3,
    CommandError = 4,
    Protocol     = 5,
    Auth         = 6,
    Unsupported  = 7,
};

/// 运行控制命令行 (`argv` 已去掉可执行程序名, 第一项是 `cli` 或子命令)
/// - `return` 进程退出码
int runControlCli(int argc, char** argv);

} // namespace client
} // namespace agentxx
