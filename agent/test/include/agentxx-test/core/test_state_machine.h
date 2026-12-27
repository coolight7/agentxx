#pragma once

#include "agentxx-test/test_framework.h"

namespace agentxx {
namespace test {

/// 受检模块（verify）的状态机测试：回放 Lean 生成的测试向量，加上定向的边界用例
TestResult testStateMachine();

/// 隐藏模式（`--verify-eval <操作文件>`）：按操作序列打印各模块的实际结果
/// - 输出每行 `<op> <参数...> | <实际结果>`，供 `agent/script/verify_shrink` 与模型比对
int runVerifyEval(const std::string& opsPath);

} // namespace test
} // namespace agentxx
