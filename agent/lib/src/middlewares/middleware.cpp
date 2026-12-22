#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/middleware_chain.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/tools/tool.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "utilxx_base/container_util.h"
#include <algorithm>
#include <charconv>
#include <map>
#include <typeindex>

agentxx::middleware::BaseMiddlewareHandleInterface::BaseMiddlewareHandleInterface(
    std::string_view                            in_name,
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
) :
    name(in_name),
    agentContext(in_agentContext) {}

agentxx::middleware::BaseMiddlewareHandleInterface::~BaseMiddlewareHandleInterface() = default;

namespace agentxx {
namespace middleware {

utilxx_base::Json
    BaseMiddlewareHandleInterface::getLastMessageJson(const neograph::graph::NodeInput& in) {
    auto messages = in.state.get("messages");
    if (messages.is_array() && messages.size() > 0) {
        return agentxx::util::fromNeographJson(messages.back());
    }
    return utilxx_base::Json(nullptr);
}

std::optional<neograph::ChatMessage>
    BaseMiddlewareHandleInterface::getLastMessage(const neograph::graph::NodeInput& in) {
    auto lastMsgJson = getLastMessageJson(in);
    if (false == lastMsgJson.is_object()) {
        return std::nullopt;
    }
    auto result  = neograph::ChatMessage{};
    auto neoJson = agentxx::util::toNeographJson(lastMsgJson);
    neograph::from_json(neoJson, result);
    return result;
}

std::optional<neograph::ChatMessage>
    BaseMiddlewareHandleInterface::getLastMessage(const std::vector<neograph::ChatMessage>& messages
    ) {
    if (messages.empty()) {
        return std::nullopt;
    }
    return messages.back();
}

const neograph::ChatMessage* BaseMiddlewareHandleInterface::getLastAssistantToolcallMessage(
    std::vector<neograph::ChatMessage>& messages
) {
    const neograph::ChatMessage* assistant_msg = nullptr;
    if (false == messages.empty()) {
        for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
            if (it->role == "assistant" && !it->tool_calls.empty()) {
                assistant_msg = &(*it);
                break;
            }
        }
    }
    return assistant_msg;
}

const neograph::ChatMessage* BaseMiddlewareHandleInterface::getLastToolcallResultMessage(
    std::vector<neograph::ChatMessage>& messages
) {
    const neograph::ChatMessage* tool_msg = nullptr;
    if (false == messages.empty()) {
        for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
            if (it->role == "tool") {
                tool_msg = &(*it);
                break;
            }
        }
    }
    return tool_msg;
}

void BaseMiddlewareHandleInterface::printMessage(const neograph::ChatMessage& msg, size_t index) {
    std::string toollist;
    if (false == msg.tool_calls.empty()) {
        toollist += "┣━ Toolcall: \n";
        for (const auto& tool : msg.tool_calls) {
            toollist += fmt::format(
                R"_(  - {}/{}
    {}
)_",
                tool.name,
                tool.id,
                tool.arguments
            );
        }
    }
    XX_OUT(
        R"_(
┏━━━━━━ Message/{} ━━━━━━┓
┣━ Role: {}
{}
┣━ Think: {}
┣━ Content: {}
┗━━━━━━ Message/{} ━━━━━━┛
)_",
        index,
        msg.role,
        toollist,
        msg.reasoning_content,
        msg.content,
        index
    );
}

void BaseMiddlewareHandleInterface::printMessages(
    const std::vector<neograph::ChatMessage>& messages,
    bool                                      printSystemMsg
) {
    size_t index = 0;
    for (const auto& msg : messages) {
        ++index;
        if (false == printSystemMsg && msg.role == "system") {
            continue;
        }
        printMessage(msg, index);
    }
}

bool InterruptHandleArg::isAccordingFormat(const utilxx_base::Json& data) {
    return data.is_object() && data["name"].is_string();
}

std::optional<InterruptHandleArg> InterruptHandleArg::fromJson(const utilxx_base::Json& data) {
    if (false == isAccordingFormat(data)) {
        return std::nullopt;
    }
    auto result = InterruptHandleArg{};
    if (data.is_object()) {
        if (data["name"].is_string()) {
            result.name = data["name"].get<std::string>();
        }
        result.arg      = data["arg"];
        result.resultId = data.value("resultId", std::string{});
        if (data["ui"].is_object()) {
            result.ui = InterruptUi::fromJson(data["ui"]);
        }
    }
    return result;
}

utilxx_base::Json InterruptHandleArg::toJson() const {
    // 描述原样下发 (生产者负责构造; 缺失 = 该中断不进入客户端渲染路径,
    // 客户端按约定错误处理并输出诊断行)
    auto j = utilxx_base::Json{
        {"name",     name       },
        {"arg",      arg        },
        {"resultId", resultId   },
        {"ui",       ui.toJson()},
    };
    return j;
}

std::vector<InterruptHandleArg> InterruptHandleArg::listFromJson(const utilxx_base::Json& data) {
    auto relist = std::vector<InterruptHandleArg>{};
    if (data.is_array()) {
        for (const auto& item : data) {
            auto arg = fromJson(item);
            if (arg.has_value()) {
                relist.push_back(arg.value());
            }
        }
    }
    return relist;
}

utilxx_base::Json InterruptHandleArg::listToJson(const std::vector<InterruptHandleArg>& data) {
    auto relist = utilxx_base::Json::array();
    for (const auto& item : data) {
        relist.push_back(item.toJson());
    }
    return relist;
}

namespace {

using GraphValueCodec = agentxx::middleware::detail::GraphValueCodec;

template<typename T>
constexpr GraphValueCodec graphValueCodecFor() {
    return GraphValueCodec{
        &agentxx::middleware::detail::GraphValueErased<T>::toJsonAny,
        &agentxx::middleware::detail::GraphValueErased<T>::fromJsonAny,
    };
}

/// graphData 值类型转换表 (新增类型时在这里登记一份; 转换本体在 GraphValueTraits)
const std::map<std::type_index, GraphValueCodec>& graphValueCodecTable() {
    static const std::map<std::type_index, GraphValueCodec> table{
        {std::type_index(typeid(utilxx_base::Json)), graphValueCodecFor<utilxx_base::Json>()},
        {std::type_index(typeid(neograph::json)), graphValueCodecFor<neograph::json>()},
        {std::type_index(typeid(std::nullptr_t)), graphValueCodecFor<std::nullptr_t>()},
        {std::type_index(typeid(bool)), graphValueCodecFor<bool>()},
        {std::type_index(typeid(int)), graphValueCodecFor<int>()},
        {std::type_index(typeid(int64_t)), graphValueCodecFor<int64_t>()},
        {std::type_index(typeid(uint64_t)), graphValueCodecFor<uint64_t>()},
        {std::type_index(typeid(size_t)), graphValueCodecFor<size_t>()},
        {std::type_index(typeid(float)), graphValueCodecFor<float>()},
        {std::type_index(typeid(double)), graphValueCodecFor<double>()},
        {std::type_index(typeid(std::string)), graphValueCodecFor<std::string>()},
        {std::type_index(typeid(const char*)), graphValueCodecFor<const char*>()},
        {std::type_index(typeid(std::string_view)), graphValueCodecFor<std::string_view>()},
        {std::type_index(typeid(std::vector<std::string>)),
         graphValueCodecFor<std::vector<std::string>>()},
        {std::type_index(typeid(std::map<std::string, std::string, std::less<>>)),
         graphValueCodecFor<std::map<std::string, std::string, std::less<>>>()},
        {std::type_index(typeid(std::vector<neograph::ChatMessage>)),
         graphValueCodecFor<std::vector<neograph::ChatMessage>>()},
        {std::type_index(typeid(std::vector<InterruptHandleArg>)),
         graphValueCodecFor<std::vector<InterruptHandleArg>>()},
    };
    return table;
}

} // namespace

namespace detail {

const GraphValueCodec* graphValueCodec(const std::type_info& type) {
    const auto& table = graphValueCodecTable();
    auto        it    = table.find(std::type_index(type));
    return it == table.end() ? nullptr : &it->second;
}

} // namespace detail

utilxx_base::Json MiddlewareContext::anyToJson(const std::any& val) {
    if (!val.has_value()) {
        return nullptr;
    }
    if (const auto* codec = detail::graphValueCodec(val.type());
        codec != nullptr && codec->toJson != nullptr) {
        return codec->toJson(val);
    }
    // 未覆盖类型: 记录错误并返回 null，避免静默丢值导致 checkpoint 恢复丢失
    XX_LOGE(
        "MiddlewareContext::anyToJson: unsupported type `{}`, checkpoint value lost",
        val.type().name()
    );
    return nullptr;
}

void MiddlewareContext::removeGraphDataItemByName(
    std::string_view sessionId,
    std::string_view key
) {
    auto it = graphData.find(sessionId);
    if (graphData.end() != it) {
        auto resultIt = it->second.find(key);
        if (it->second.end() != resultIt) {
            it->second.erase(resultIt);
        }
    }
}

bool MiddlewareContext::hasSessionGraphData(std::string_view sessionId) const {
    return graphData.find(sessionId) != graphData.end();
}

void MiddlewareContext::clearSessionGraphData(std::string_view sessionId) {
    // 与会话里其他索引一致: 异质查找取已有条目, 没有则建一条空表
    // (clear 后条目仍在: [hasSessionGraphData] 仍为真, 与旧 graphData[id].clear() 一致)
    utilxx_base::getOrCreateHeterogeneous(graphData, sessionId).clear();
}

size_t MiddlewareContext::graphDataSessionCount() const {
    return graphData.size();
}

std::vector<std::shared_ptr<BaseMiddlewareHandleInterface>>
    snapshotMiddlewareHandles(const std::weak_ptr<agentxx::agent::AgentContext>& agentContext) {
    auto ctx = agentContext.lock();
    if (!ctx || !ctx->middlewareHandleContext) {
        return {};
    }
    return ctx->middlewareHandleContext->handles;
}

void MiddlewareContext::cleanupSession(std::string_view sessionId) {
    // 异构查找删除, 免除 string_view→string 拷贝 (libc++ 无 C++23 异构 erase)
    utilxx_base::eraseHeterogeneous(graphData, sessionId);
    // 各中间件按 session 的 state
    for (auto& handle : handles) {
        if (handle) {
            utilxx_base::eraseHeterogeneous(handle->states, sessionId);
        }
    }
}

void MiddlewareContext::throwNodeInterruptBase(std::string_view sessionId) {
    // 上下文无需在此保存: LLM 上下文由会话持有 (唯一权威), 不随图状态回滚,
    // 节点在抛出前已写入会话的消息依然保留 (见 Session::messages 系列接口)
    (void)sessionId;
    throw neograph::graph::NodeInterrupt{"xx-NodeInterrupt"};
}

asio::awaitable<utilxx_base::Json> MiddlewareContext::requestInterrupt(
    std::string_view                           sessionId,
    const std::function<InterruptHandleArg()>& onCreateArg
) {
    auto result = std::move(getGraphDataItemValue<utilxx_base::Json>(
        sessionId,
        MiddlewareContext::graphDataKey_interruptResult
    ));
    removeGraphDataItem(sessionId, MiddlewareContext::graphDataKey_interruptResult);
    if (false == result.is_null()) {
        co_return result;
    }

    auto arg = onCreateArg();
    modifyGraphDataItemValue<std::vector<InterruptHandleArg>>(
        sessionId,
        MiddlewareContext::graphDataKey_interruptArgs,
        [&](std::vector<InterruptHandleArg>& args) {
            args.push_back(arg);
        }
    );
    throwNodeInterruptBase(sessionId);
}

neograph::json MiddlewareContext::getGraphDataToState(
    neograph::graph::GraphState& /*state*/,
    std::string_view             sessionId
) {
    neograph::json saved = neograph::json::object();
    auto           it    = graphData.find(sessionId);
    if (it != graphData.end()) {
        for (const auto& [key, val] : it->second) {
            saved[key] = agentxx::util::toNeographJson(anyToJson(val));
        }
    }
    return saved;
}

void MiddlewareContext::setGraphDataFromState(
    neograph::graph::GraphState& state,
    std::string_view             sessionId
) {
    setGraphDataFromState(
        agentxx::util::fromNeographJson(state.get(channel_savedGraphData)),
        sessionId
    );
}

void MiddlewareContext::setGraphDataFromState(utilxx_base::Json j, std::string_view sessionId) {
    if (j.is_object()) {
        auto data = std::map<std::string, std::any, std::less<>>{};
        for (auto it = j.begin(); it != j.end(); ++it) {
            utilxx_base::insertOrAssignHeterogeneous(data, it.key(), it.value());
        }
        utilxx_base::insertOrAssignHeterogeneous(graphData, sessionId, std::move(data));
    }
}

} // namespace middleware
} // namespace agentxx
