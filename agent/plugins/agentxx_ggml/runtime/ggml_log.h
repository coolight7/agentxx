/// llama.cpp / ggml 的日志转出。
///
/// 上游默认的日志回调 (`ggml_log_callback_default`) 直接 `fputs` 到 stderr。
/// 主程序跑在 TUI 全屏画面里，任何一行 stderr 都会把画面顶乱：启动时
/// `llama_backend_init()` 注册后端就会打两行 register_backend / register_device，
/// 界面上会多出一行，等下一帧重画才恢复。
///
/// 所以插件在第一次碰 ggml 之前先换掉这个回调，把日志交给插件日志（TUI 的日志视图）。
/// 只转发警告与错误：加载模型时上游会打上千行 INFO，全转会把日志刷满。
#pragma once

#include "runtime/engine.h"

namespace agentxx_ggml {

/// 安装转出回调，回调要读的状态记在调用者持有的 [state] 里
/// - [sink] 为空时日志被丢掉，不会写回 stderr
/// - 必须在第一次调用 ggml / llama 之前安装，后端注册的那几行才接得住
/// - 上游只保存一份回调：后安装的会覆盖先安装的，最近一次安装者负责清掉回调
void installGgmlLogSink(UpstreamLogState& state, LogFn sink);

/// 清掉 [state] 里的日志出口并恢复 ggml 的默认回调（日志重新写 stderr）
void clearGgmlLogSink(UpstreamLogState& state);

} // namespace agentxx_ggml
