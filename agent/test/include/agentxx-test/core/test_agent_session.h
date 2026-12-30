#pragma once

#include <asio/awaitable.hpp>

#include "agentxx-test/test_framework.h"

namespace agentxx {
namespace test {

/// agent 会话 (`agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query`) 在主程序里的行为
/// - 覆盖待注入输入 (next-step) 在中断中与运行中的投递、取消与队列暂停、
///   空闲回收与 LRU、父销毁级联、从会话库加载继续运行、重启后恢复待处理中断与 Tip
asio::awaitable<TestResult> run_agent_session_tests();

} // namespace test
} // namespace agentxx
