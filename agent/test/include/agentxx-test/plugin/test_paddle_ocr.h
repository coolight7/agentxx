#pragma once

#include <asio/awaitable.hpp>

#include "agentxx-test/test_framework.h"

namespace asio = ::boost::asio;

namespace agentxx {
namespace test {

/// agentxx_paddle_ocr 插件的纯逻辑部分
///
/// 覆盖: 文本框排序与段落切分、markdown / 纯文本输出、列表项各自成段、
/// 中英文拼接、插件参数解析、路径解析、base64 往返、VL 请求与响应解析。
/// 模型推理需要外部文件, 由插件目录里的 selftest 程序验证。
asio::awaitable<TestResult> run_paddle_ocr_tests();

} // namespace test
} // namespace agentxx
