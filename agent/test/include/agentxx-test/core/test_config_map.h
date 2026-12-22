#pragma once

#include "agentxx-test/test_framework.h"

namespace agentxx {
namespace test {

/// 配置键名映射 (yaml 与 FFI 的 JSON 共用一份): 两种格式读出的结果一致
TestResult testConfigMap();

} // namespace test
} // namespace agentxx
