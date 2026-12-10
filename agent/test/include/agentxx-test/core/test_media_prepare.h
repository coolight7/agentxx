#pragma once

#include <asio/awaitable.hpp>

#include "agentxx-test/test_framework.h"

namespace agentxx {
namespace test {

/// 附件准备与识别测试 (`agentxx/agent/attachment_prepare.h`)
/// - 请求 / 结果编解码往返 (请求里不带附件字节)
/// - 没有插件实现时: 本地文件读成 Data URL, 读取失败给出原因
/// - 插件实现返回 `drop` / `replace` / `use` 三条路径
/// - `media.detect` 有实现与没实现两种结果
boost::asio::awaitable<TestResult> run_media_prepare_tests();

} // namespace test
} // namespace agentxx
