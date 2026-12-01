#pragma once

#include "agentxx-test/test_framework.h"

namespace agentxx {
namespace test {

/// 进程身份与注册文件: ID 格式、注册文件读写、过期判断、并发写同一目录
TestResult testControlIdentity();

} // namespace test
} // namespace agentxx
