#pragma once

#include <asio/awaitable.hpp>
#include <neograph/api.h>
#include <string>

#include "agentxx-test/test_framework.h"

namespace agentxx {
namespace test {

/// SubAgentManagerTool (`service.subagent.execute` 执行服务) 单元测试
/// - 覆盖: 参数校验错误兼容 / NodeInterrupt 中断流程与参数存储 /
///   resume 结果提取 (单发纯文本、批量 json 数组、resultId 缺失按序号回退) /
///   parseSubagentBatchFromInterrupt 批量与旧单发格式解析 /
///   makeSubagentResumeKey + buildSubagentResumeValues 写入-读取 key 规则 /
///   agent 类型注册表 (命名规则、重名拒绝、按 owner 注销)
asio::awaitable<TestResult> run_subagent_tool_tests();

} // namespace test
} // namespace agentxx
