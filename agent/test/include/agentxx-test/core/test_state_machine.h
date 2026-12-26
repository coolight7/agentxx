#pragma once

#include "agentxx-test/test_framework.h"

namespace agentxx {
namespace test {

/// 受检模块（verify）的状态机测试：回放 Lean 生成的测试向量，加上定向的边界用例
TestResult testStateMachine();

} // namespace test
} // namespace agentxx
