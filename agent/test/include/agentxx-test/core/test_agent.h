#pragma once

#include "agentxx-test/test_framework.h"
#include "utilxx_base/asio_error.h"
#include <asio/awaitable.hpp>

namespace agentxx {
namespace test {

/// LLM API 持续失败时重试耗尽的行为测试 (重试停止 + 不重复执行 toolcall)
asio::awaitable<void> test_agent_llm_retry_exhaust();

/// Toolcall 拦截普通异常继续运行的行为测试 (错误消息化 + agent 继续)
asio::awaitable<void> test_agent_toolcall_intercept_exception();

asio::awaitable<TestResult> run_agent_tests();

} // namespace test
} // namespace agentxx
