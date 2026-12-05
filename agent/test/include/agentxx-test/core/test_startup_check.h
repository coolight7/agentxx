#pragma once

#include <asio/awaitable.hpp>
#include <neograph/api.h>

#include "agentxx-test/test_framework.h"

namespace agentxx {
namespace test {

/// 启动检查测试:
/// 配置里的插件条目只在启用时才检查路径, 禁用条目 (含空 path) 不产生启动警告
asio::awaitable<TestResult> run_startup_check_tests();

} // namespace test
} // namespace agentxx
