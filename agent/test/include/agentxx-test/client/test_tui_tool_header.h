#pragma once

#include "agentxx-test/test_framework.h"
#include "agentxx/plugin/client/client_plugin_manager.h"
#include <memory>

namespace agentxx {
namespace test {

std::shared_ptr<agentxx::plugin::ClientUiRegistry> makeTestToolRegistry();

TestResult testTuiToolHeader();

} // namespace test
} // namespace agentxx