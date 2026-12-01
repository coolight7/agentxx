#pragma once

#include "agentxx-test/test_framework.h"
#include "agentxx/agent/context.h" // asio 命名空间别名定义来源
#include <asio/awaitable.hpp>
#include <string>

namespace agentxx {
namespace test {

/// 会话 SQLite 持久化测试: viewMessages/LLM 上下文/share store 的
/// 写入数据库与重启恢复、id 延续、链式哈希一致性、sessionId 清洗,
/// 以及真实 BaseAgent 全流程持久化
asio::awaitable<TestResult> run_session_persistence_tests();

} // namespace test
} // namespace agentxx
