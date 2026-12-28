/// 反例，必须编译失败：跨 C ABI 边界不能传 STL 类型。
/// 能力实现体的参数只接受 `std::string_view`，method 和输入 JSON 视图都经它传入；写
/// `std::vector` 参数说明调用方误以为可以跨边界传标准库容器，必须编译期拒绝。
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"

#include <string>
#include <vector>

using namespace agentxx::plugin;

struct Ctx : PluginBase {};

asio::awaitable<void> useStlParam(Ctx& ctx) {
    co_await capabilityAsync(
        ctx,
        "bad.cap",
        [](Ctx&, std::string_view, const std::vector<std::string>&) -> std::string {
            return {};
        }
    );
    co_return;
}
