#pragma once

#include "agentxx-test/test_framework.h"
#include <asio/awaitable.hpp>

namespace agentxx {
namespace test {

/// 控制面命令直连测试 (命令实现直接调用 host 端点与会话运行时, 不经连接)
///
/// 覆盖:
/// - app.ping / app.commands / agent.list / tool.list / event.read
/// - session.new / current / select / context / stats, 以及会话库开启后的 list / rename
/// - input.send 等本轮结束并取回助手正文, 以及不等待时的队列查看 / 删除 / 清空 / 取消
/// - permission.* / interrupt.* / async.list
/// - model.list / select / add / remove (写临时数据目录)
/// - 事件流订阅者收到经 host 端点观察者转来的轮次结果
::boost::asio::awaitable<TestResult> run_control_command_tests();

} // namespace test
} // namespace agentxx
