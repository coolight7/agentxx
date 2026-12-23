#pragma once

#include <asio/awaitable.hpp>

#include "agentxx-test/test_framework.h"

namespace asio = ::boost::asio;

namespace agentxx {
namespace test {

/// agentxx_ggml 插件的纯逻辑部分
///
/// 覆盖: 配置解析与合并（模型 args / 任务缺省 / 相对路径估算）、模型池
/// （并发 acquire、声明更新与卸载）、任务队列（等待超时摘掉排队任务）、
/// 面板快照 JSON 往返。真实引擎加载与推理不在这里测。
asio::awaitable<TestResult> run_ggml_runtime_tests();

} // namespace test
} // namespace agentxx
