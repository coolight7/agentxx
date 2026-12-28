#pragma once

#include "agentxx-test/test_framework.h"

namespace agentxx::test {
/// 插件 C++ SDK 根操作适配测试，覆盖 Request 输入所有权、完成守卫与通知的同步异步分发。
TestResult testPluginSdk();
} // namespace agentxx::test
