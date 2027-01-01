#pragma once

#include <asio/awaitable.hpp>

#include "agentxx-test/test_framework.h"

namespace asio = ::boost::asio;

namespace agentxx {
namespace test {

/// agentxx_paddle_ocr 插件的纯逻辑部分
///
/// 覆盖: 文本框排序与段落切分、markdown / 纯文本输出、列表项各自成段、
/// 中英文拼接、表格 HTML 渲染、插件参数解析与旧键提示、推理结果 JSON 的解析。
/// 模型推理在 agentxx_ggml 插件里, 由那边的自检与运行期能力调用验证。
asio::awaitable<TestResult> run_paddle_ocr_tests();

} // namespace test
} // namespace agentxx
