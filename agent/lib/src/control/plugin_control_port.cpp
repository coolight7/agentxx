/// 插件命令接口表 (`agentxx.agent.control`) 的端口实现
///
/// 插件模块只看 [PluginCommandPort] (`agentxx/plugin/plugin_command_port.h`);
/// 这里把注册、注销、调用接到控制面的命令表上: C ABI 声明转成
/// `control::CommandSpec`, 调用走与 HTTP / MCP / FFI 同一份
/// `normalizeCommandRequest` 与 `runCommandEnvelope`。
#include "plugin_control_port.h"

#include "agentxx/agent/context.h"
#include "agentxx/control/command.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/control/request.h"
#include "agentxx/plugin/plugin_framework.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/plugin_mount.h"
#include "agentxx/util/exception.h"
#include "asio/experimental/concurrent_channel.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace agentxx {
namespace control {

namespace {

/// 参数结构 (JSON Schema 片段) → 命令参数声明
///
/// 插件写的是标准 Schema (`properties` + `required`), 命令表要的是平坦参数列表;
/// 不认识的类型按 `string` 处理 (参数检查只做"存在且类型可接受"的粗略判断)。
utilxx_base::Json parseJsonLoose(std::string_view text, utilxx_base::Json fallback) {
    if (text.empty()) {
        return fallback;
    }
    try {
        auto parsed = utilxx_base::Json::parse(text);
        if (!parsed.is_null()) {
            return parsed;
        }
    } catch (const std::exception& e) {
        XX_LOGW("plugin control: JSON parse failed: {}", e.what());
    }
    return fallback;
}

/// 结果文本 → JSON (合法 JSON 用解析结果, 否则当普通字符串)
utilxx_base::Json jsonOrString(std::string_view text) {
    if (text.empty()) {
        return utilxx_base::Json{};
    }
    try {
        return utilxx_base::Json::parse(text);
    } catch (const std::exception&) {
        return utilxx_base::Json{std::string{text}};
    }
}

std::vector<CommandParam> parseCommandParams(std::string_view paramsJson) {
    std::vector<CommandParam> out;
    if (paramsJson.empty()) {
        return out;
    }
    auto root = parseJsonLoose(paramsJson, utilxx_base::Json{});
    if (!root.is_object()) {
        return out;
    }
    std::set<std::string> required;
    if (auto it = root.find("required"); it != root.end() && it->is_array()) {
        for (const auto& item : *it) {
            if (item.is_string()) {
                required.insert(item.get<std::string>());
            }
        }
    }
    if (auto it = root.find("properties"); it != root.end() && it->is_object()) {
        for (auto prop = it->begin(); prop != it->end(); ++prop) {
            CommandParam param;
            param.name     = prop.key();
            param.type     = prop->is_object() ? prop->value("type", std::string{"string"})
                                               : std::string{"object"};
            param.required = required.contains(param.name);
            param.summary  = prop->is_object() ? prop->value("description", std::string{})
                                               : std::string{};
            out.push_back(std::move(param));
        }
    }
    return out;
}

/// 命令执行上下文的等待点 (插件侧的回调经它叫醒命令协程)
class CommandReply {
public:

    using Chan = asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, std::pair<int32_t, std::string>)>;

    explicit CommandReply(asio::any_io_executor ex) :
        chan_(std::make_shared<Chan>(std::move(ex), 1)) {}

    std::shared_ptr<Chan> chan() const {
        return chan_;
    }

private:

    std::shared_ptr<Chan> chan_;
};

/// 插件执行体 (或能力) 的回调: 只负责把结果扔回等待点, 自己释放
void PLUGINXX_CALL commandReplyDone(
    void*                     ud,
    int32_t                   status,
    const PluginxxStringView* result_json
) {
    std::unique_ptr<CommandReply> reply{static_cast<CommandReply*>(ud)};
    if (!reply || !reply->chan()) {
        return;
    }
    std::string payload;
    if (result_json && result_json->data != nullptr) {
        payload.assign(result_json->data, static_cast<size_t>(result_json->size));
    }
    reply->chan()->try_send(
        utilxx_base::AsioErrorCode{},
        std::make_pair(status, std::move(payload))
    );
}

/// 把一条命令的注册内容变成命令表条目
///
/// 处理函数分两种执行体:
/// - 插件给了 `execute`: 在插件自己的执行线程上调它 (主程序 io 线程不执行插件代码);
/// - 只给了 `target_json`: 能力走 `PluginManager::emitPoint`, 广播走广播服务。
CommandSpec buildPluginCommandSpec(
    plugin::PluginInstance*        inst,
    std::shared_ptr<plugin::PluginManager> mgr,
    std::string                    agentId,
    const AgentxxPluginCommandSpec& raw
) {
    CommandSpec       spec;
    const std::string shortName = plugin::svToStr(raw.name);
    const std::string source    = fmt::format("plugin.{}", inst->name);
    spec.name                   = fmt::format("{}.{}", source, shortName);
    spec.summary                = plugin::svToStr(raw.summary);
    spec.source                 = source;
    spec.safety                 = raw.safety == AGENTXX_PLUGIN_COMMAND_SAFETY_LOCAL
                                      ? CommandSafety::Local
                                      : CommandSafety::RemoteSafe;
    const uint32_t faces = raw.faces == 0 ? AGENTXX_PLUGIN_COMMAND_FACE_ALL : raw.faces;
    // 插件互调位不能去掉: 插件之间需要能互相调
    const uint32_t allFaces = faces | AGENTXX_PLUGIN_COMMAND_FACE_PLUGIN;
    uint32_t       mask     = 0;
    if ((allFaces & AGENTXX_PLUGIN_COMMAND_FACE_HTTP) != 0) {
        mask |= CommandFace::Http;
    }
    if ((allFaces & AGENTXX_PLUGIN_COMMAND_FACE_MCP) != 0) {
        mask |= CommandFace::Mcp;
    }
    if ((allFaces & AGENTXX_PLUGIN_COMMAND_FACE_FFI) != 0) {
        mask |= CommandFace::Ffi;
    }
    if ((allFaces & AGENTXX_PLUGIN_COMMAND_FACE_PLUGIN) != 0) {
        mask |= CommandFace::Plugin;
    }
    spec.faces  = mask;
    spec.params = parseCommandParams(plugin::svToStr(raw.params_json));
    // MCP 里单独出工具要插件明说: 默认只经通用入口 `agentxx_command` 调用
    spec.mcpTool = raw.mcp_tool != 0;

    auto              execute    = raw.execute;
    void*             executeUd  = raw.execute_ud;
    const std::string targetJson = plugin::svToStr(raw.target_json);
    spec.handler = [inst, mgr, agentId, execute, executeUd, targetJson](
                       CommandCall& call
                   ) -> asio::awaitable<CommandOutcome> {
        const auto ex = co_await asio::this_coro::executor;
        // 命令协调器已经把参数拼成 JSON 对象: 插件拿到的是同一份文本
        const std::string argsText = call.args.dump();
        utilxx_base::Json context  = utilxx_base::Json::object();
        context["cmd"]             = call.source;
        context["source"]          = call.source;
        context["sessionId"]       = call.sessionId;
        if (!targetJson.empty()) {
            // 只声明了能力或频道: 这里直接调它, 不需要回到插件线程
            auto       target = parseJsonLoose(targetJson, utilxx_base::Json{});
            const auto kind   = target.value("kind", std::string{});
            const auto id     = target.value("id", std::string{});
            if (kind == "capability" && !id.empty()) {
                auto result = co_await mgr->emitPoint(agentId, id, argsText);
                if (!result.has_value()) {
                    co_return CommandOutcome::failure(
                        CommandError::Internal,
                        fmt::format("能力没有给出结果: {}", id)
                    );
                }
                utilxx_base::Json data = utilxx_base::Json::object();
                data["result"]         = jsonOrString(*result);
                co_return CommandOutcome::success(std::move(data));
            }
            if (kind == "broadcast" && !id.empty()) {
                std::string error;
                if (auto b = mgr->broadcasts();
                    !b || !b->publish(id, argsText, inst->name, &error)) {
                    co_return CommandOutcome::failure(
                        CommandError::Internal,
                        error.empty() ? std::string{"广播发布失败"} : error
                    );
                }
                utilxx_base::Json data = utilxx_base::Json::object();
                data["published"]      = true;
                co_return CommandOutcome::success(std::move(data));
            }
            co_return CommandOutcome::failure(
                CommandError::InvalidArgs,
                "target_json 只支持 capability / broadcast"
            );
        }
        if (execute == nullptr) {
            co_return CommandOutcome::failure(
                CommandError::Internal,
                "命令没有执行体 (execute 与 target_json 都为空)"
            );
        }

        // 有执行体: 把执行交给插件线程, 结果经等待点回来
        // - 等待点用裸指针交给回调 (回调负责释放), 所以闭包可拷贝 (postToPluginIo 要 std::function)
        auto*       reply       = new CommandReply(ex);
        auto        chan        = reply->chan();
        std::string contextText = context.dump();
        mgr->postToPluginIo([reply, execute, executeUd, argsText, contextText]() mutable {
            const PluginxxStringView argsView{argsText.data(),
                                               static_cast<uint64_t>(argsText.size())};
            const PluginxxStringView ctxView{contextText.data(),
                                             static_cast<uint64_t>(contextText.size())};
            auto* handle = execute(executeUd, &argsView, &ctxView, &commandReplyDone, reply);
            // 受理时回调所有权归插件; 未受理由这里交回失败
            if (handle == nullptr) {
                commandReplyDone(reply, PLUGINXX_OPERATOR_FAILED, nullptr);
            }
        });
        auto received = co_await agentxx::util::catchErrorAsync<
            std::optional<std::pair<int32_t, std::string>>>(
            [&]() -> asio::awaitable<std::optional<std::pair<int32_t, std::string>>> {
                auto value = co_await chan->async_receive(asio::use_awaitable);
                co_return value;
            },
            [&](std::string) -> asio::awaitable<std::optional<std::pair<int32_t, std::string>>> {
                co_return std::nullopt;
            }
        );
        if (!received.has_value()) {
            co_return CommandOutcome::failure(CommandError::Canceled, "命令执行被取消");
        }
        const auto& [status, payload] = *received;
        if (status != PLUGINXX_OPERATOR_OK) {
            co_return CommandOutcome::failure(
                CommandError::Internal,
                payload.empty() ? std::string{"命令执行失败"} : payload
            );
        }
        utilxx_base::Json data = utilxx_base::Json::object();
        data["result"]         = jsonOrString(payload);
        co_return CommandOutcome::success(std::move(data));
    };
    return spec;
}

/// 插件命令端口: 三个入口都按挂载的 agent 上下文取控制面
class PluginControlPort final : public plugin::PluginCommandPort {
public:

    std::string registerCommand(
        plugin::PluginMount&            mount,
        plugin::PluginInstance&         inst,
        const AgentxxPluginCommandSpec& spec
    ) override {
        if (!CommandRegistry::isValidPluginShortName(plugin::svToStr(spec.name))) {
            return "短名只能用大写字母以外的字符: 小写字母/数字/_/. 且不能带 plugin. 前缀";
        }
        auto ctx = mount.agentContext();
        if (!ctx || !ctx->controlPlane) {
            return "本 agent 没有控制面: 无法注册命令";
        }
        auto plane = ctx->controlPlane;
        auto built = buildPluginCommandSpec(&inst, mount.host(), mount.agentId(), spec);
        return plane->registerPluginCommand(std::move(built));
    }

    std::string unregisterCommand(
        plugin::PluginMount&    mount,
        plugin::PluginInstance& inst,
        std::string_view        name
    ) override {
        auto ctx = mount.agentContext();
        if (!ctx || !ctx->controlPlane) {
            return "本 agent 没有控制面: 无法注销命令";
        }
        // 短名补上自己的前缀; 带别的插件前缀直接拒绝
        const std::string ownPrefix = fmt::format("plugin.{}.{}", inst.name, "");
        std::string       full{name};
        if (full.rfind("plugin.", 0) != 0) {
            full = fmt::format("plugin.{}.{}", inst.name, full);
        } else if (full.rfind(ownPrefix, 0) != 0) {
            return "ERR_NOT_OWNER: 只能注销本插件注册的命令";
        }
        if (!ctx->controlPlane->unregisterPluginCommand(full)) {
            return fmt::format("命令不存在: {}", full);
        }
        return {};
    }

    plugin::PluginCommandCallStart callCommand(
        plugin::PluginMount&                mount,
        plugin::PluginInstance&             inst,
        plugin::PluginManager&              mgr,
        const plugin::PluginCommandRequest& request
    ) override {
        (void)mgr;
        plugin::PluginCommandCallStart out;
        auto                           ctx = mount.agentContext();
        if (!ctx || !ctx->controlPlane) {
            out.kind = plugin::PluginCommandCallStart::Kind::Failed;
            out.text = "本 agent 没有控制面: 无法调用命令";
            return out;
        }
        auto plane = ctx->controlPlane;

        // 三种请求写法统一到一次命令调用: 与 HTTP /cli 共用同一份解析
        utilxx_base::Json wrapper = utilxx_base::Json::object();
        if (!request.cmd.empty()) {
            wrapper["cmd"] = request.cmd;
        }
        if (!request.argsJson.empty()) {
            wrapper["args"] = parseJsonLoose(request.argsJson, utilxx_base::Json::object());
        }
        if (!request.argvJson.empty()) {
            wrapper["argv"] = parseJsonLoose(request.argvJson, utilxx_base::Json::array());
        }
        if (!request.uri.empty()) {
            wrapper["uri"] = request.uri;
        }
        if (!request.sessionId.empty()) {
            wrapper["sessionId"] = request.sessionId;
        }

        auto normalized = normalizeCommandRequest(wrapper);
        if (!normalized.errorCode.empty()) {
            out.kind = plugin::PluginCommandCallStart::Kind::InvalidRequest;
            out.text = utilxx_base::Json{
                {"ok", false},
                {"error",
                 utilxx_base::Json{
                     {"code", normalized.errorCode},
                     {"message", normalized.errorMessage}
                 }}
            }
                           .dump();
            return out;
        }

        const std::string source = fmt::format("plugin.{}", inst.name);
        out.kind                 = plugin::PluginCommandCallStart::Kind::Started;
        out.run                  = [plane,
                                     cmd      = std::move(normalized.cmd),
                                     args     = std::move(normalized.args),
                                     session  = std::move(normalized.sessionId),
                                     deeplink = normalized.deeplink,
                                     source]() mutable -> asio::awaitable<std::string> {
            CommandCall call;
            call.face      = CommandFace::Plugin;
            call.fromLocal = true;
            call.source    = source;
            call.sessionId = std::move(session);
            call.nested    = 1;
            call.args      = std::move(args);
            // 链接形态与 HTTP 一致: 只放行 remote_safe 命令
            call.deeplink = deeplink;
            auto envelope = co_await plane->runCommandEnvelope(std::move(cmd), std::move(call));
            co_return envelope.dump();
        };
        return out;
    }
};

} // namespace

std::shared_ptr<plugin::PluginCommandPort> createPluginControlPort() {
    return std::make_shared<PluginControlPort>();
}

} // namespace control
} // namespace agentxx
