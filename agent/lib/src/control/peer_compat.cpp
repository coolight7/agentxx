#include "agentxx/control/peer_compat.h"

namespace agentxx {
namespace control {
namespace peer_compat {

namespace {

/// 指令号表 (与 plan 3.10 一致; 没列出的都按未知指令处理)
constexpr Entry kEntries[] = {
    {100001, "input.send"},
    {100002, "input.cancel"},
    {100003, "session.list"},
    {100004, "session.select"},
    {100010, "app.info"},
};

std::string stringField(const utilxx_base::Json& body, std::string_view key) {
    if (!body.is_object()) {
        return {};
    }
    auto it = body.find(std::string{key});
    if (it == body.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

} // namespace

std::optional<Entry> lookup(int64_t id) {
    for (const auto& entry : kEntries) {
        if (entry.id == id) {
            return entry;
        }
    }
    return std::nullopt;
}

std::optional<int64_t> idOf(std::string_view cmd) {
    for (const auto& entry : kEntries) {
        if (entry.cmd == cmd) {
            return entry.id;
        }
    }
    return std::nullopt;
}

std::string sessionIdOf(const utilxx_base::Json& body) {
    if (auto session = stringField(body, "sessionId"); !session.empty()) {
        return session;
    }
    return stringField(body, "session");
}

utilxx_base::Json argsFor(const Entry& entry, const utilxx_base::Json& body) {
    utilxx_base::Json args = utilxx_base::Json::object();
    if (entry.cmd == "input.send") {
        args["text"] = stringField(body, "text");
        if (auto model = stringField(body, "model"); !model.empty()) {
            args["model"] = model;
        }
        // 对方的控制入口是"发一句话", 不等回答; 结果由事件通道推送
        args["wait"] = false;
    } else if (entry.cmd == "session.select") {
        // 对方这一条带的是它自己记的会话名, 对应我们的会话 id
        args["id"] = stringField(body, "sessionId");
    }
    return args;
}

utilxx_base::Json reply(int code, utilxx_base::Json data, std::string tip) {
    utilxx_base::Json out = utilxx_base::Json::object();
    out["code"]           = code;
    out["tip"]            = std::move(tip);
    out["data"]           = data.is_null() ? utilxx_base::Json::object() : std::move(data);
    return out;
}

} // namespace peer_compat
} // namespace control
} // namespace agentxx
