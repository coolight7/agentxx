#include "agentxx/event/event_bus.h"

#include "utilxx_base/container_util.h"

namespace agentxx {
namespace events {

EventStreamInterface::EventStreamInterface(
    std::string_view      in_name,
    const std::type_info& elementType
) :
    name(in_name),
    elementType_(elementType) {}

EventBus::EventBus(asio::any_io_executor executor) :
    executor_(executor) {}

bool EventBus::remove(std::string_view topic) {
    return utilxx_base::eraseHeterogeneous(streams_, topic);
}

} // namespace events
} // namespace agentxx
