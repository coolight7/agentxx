#pragma once

#include "agentxx-test/test_framework.h"

namespace agentxx {
namespace test {

/// 会话目录写租约 (agentxx::agent::SessionWriterLease) 测试:
/// 进程内可重入、系统级互斥、释放后回收、多目录独立
TestResult testWriterLease();

} // namespace test
} // namespace agentxx
