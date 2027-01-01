/// 插件命令接口表 (`agentxx.agent.control`) 的端口实现
///
/// 插件模块只看 [PluginCommandPort] (`agentxx/plugin/plugin_command_port.h`);
/// 这里把注册、注销、调用接到控制面的命令表上: C ABI 声明转成
/// `control::CommandSpec`, 调用走与 HTTP / MCP / FFI 同一份
/// `normalizeCommandRequest` 与 `runCommandEnvelope`。
#include "plugin_control_port.h"

#include "agentxx/agent/context.h"
#include "agentxx/control/command.h"
#include "agentxx/control/constants.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/control/json_util.h"
#include "agentxx/control/request.h"
#include "agentxx/plugin/plugin_framework.h"
#include "agentxx/plugin/extension_lease.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/plugin_mount.h"
#include "agentxx/util/exception.h"
#include "asio/any_io_executor.hpp"
#include "asio/as_tuple.hpp"
#include "asio/cancel_after.hpp"
#include "asio/cancellation_type.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/error.hpp"
#include "asio/experimental/channel_error.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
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
            if (prop->is_object()) {
                if (auto def = prop->find("default"); def != prop->end()) {
                    param.defaultValue = *def;
                }
                if (auto en = prop->find("enum"); en != prop->end() && en->is_array()) {
                    param.enumValues = *en;
                }
                if (auto lo = prop->find("minimum"); lo != prop->end() && lo->is_number()) {
                    param.minimum = lo->get<double>();
                }
                if (auto hi = prop->find("maximum"); hi != prop->end() && hi->is_number()) {
                    param.maximum = hi->get<double>();
                }
            }
            out.push_back(std::move(param));
        }
    }
    return out;
}

/// 一次带超时的等待结果分类
enum class WaitStatus {
    Got,      ///< 收到结果
    Timeout,  ///< 等满超时时间 (不是外部取消)
    Canceled, ///< 调用协程被外部取消
    Error,    ///< 通道关闭等其它失败
};

/// 带超时的等待结果 (`value` 只在 `Got` 时有效)
template<typename T>
struct WaitResult {
    WaitStatus  status = WaitStatus::Error;
    T           value{};
    std::string error;
};

/// 从一个 1 容量的通道收一条结果, 可选超时; 超时与外部取消分开报告
template<typename T, typename Chan>
asio::awaitable<WaitResult<T>> receiveMessage(std::shared_ptr<Chan> chan, int64_t timeoutMs) {
    using Wait = WaitResult<T>;
    auto cancelState = co_await asio::this_coro::cancellation_state;
    if (timeoutMs > 0) {
        auto result = co_await chan->async_receive(asio::cancel_after(
            std::chrono::milliseconds{timeoutMs},
            asio::as_tuple(asio::use_awaitable)
        ));
        auto& [ec, value] = result;
        if (!ec) {
            co_return Wait{WaitStatus::Got, std::move(value), {}};
        }
        if (ec == asio::error::operation_aborted
            || ec == asio::experimental::error::channel_cancelled) {
            if (cancelState.cancelled() != asio::cancellation_type::none) {
                co_return Wait{WaitStatus::Canceled, {}, {}};
            }
            co_return Wait{WaitStatus::Timeout, {}, {}};
        }
        co_return Wait{WaitStatus::Error, {}, ec.message()};
    }
    auto result = co_await chan->async_receive(asio::as_tuple(asio::use_awaitable));
    auto& [ec, value] = result;
    if (!ec) {
        co_return Wait{WaitStatus::Got, std::move(value), {}};
    }
    if ((ec == asio::error::operation_aborted
         || ec == asio::experimental::error::channel_cancelled)
        && cancelState.cancelled() != asio::cancellation_type::none) {
        co_return Wait{WaitStatus::Canceled, {}, {}};
    }
    co_return Wait{WaitStatus::Error, {}, ec.message()};
}

/// 当前正在处理的插件命令深度 (按插件实例名记录)
///
/// 插件代码在自己的线程上执行, 但命令处理协程在主程序 io 线程上; 同一个插件
/// 可能有多个处理中的命令交错挂起, 所以每个插件记一组深度并取最深的一层。
/// 插件再发起命令调用时, 嵌套深度取它当前活动处理深度加一。
class CommandNestingTracker {
public:

    void enter(const std::string& pluginName, int depth) {
        active_[pluginName].insert(depth);
    }

    void leave(const std::string& pluginName, int depth) {
        auto it = active_.find(pluginName);
        if (it == active_.end()) {
            return;
        }
        if (auto found = it->second.find(depth); found != it->second.end()) {
            it->second.erase(found);
        }
        if (it->second.empty()) {
            active_.erase(it);
        }
    }

    /// 该插件当前正在处理的最深命令层数 (没有处理中的命令 = 0)
    int deepest(const std::string& pluginName) const {
        auto it = active_.find(pluginName);
        if (it == active_.end() || it->second.empty()) {
            return 0;
        }
        return *it->second.rbegin();
    }

private:

    std::map<std::string, std::multiset<int>, std::less<>> active_;
};

/// 记录一次插件命令处理的开始和结束 (异常与取消时也会扣回)
class CommandNestingScope {
public:

    CommandNestingScope(
        std::shared_ptr<CommandNestingTracker> tracker,
        std::string                            pluginName,
        int                                    depth
    ) :
        tracker_(std::move(tracker)), pluginName_(std::move(pluginName)), depth_(depth) {
        if (tracker_) {
            tracker_->enter(pluginName_, depth_);
        }
    }

    ~CommandNestingScope() {
        if (tracker_) {
            tracker_->leave(pluginName_, depth_);
        }
    }

    CommandNestingScope(const CommandNestingScope&)            = delete;
    CommandNestingScope& operator=(const CommandNestingScope&) = delete;

private:

    std::shared_ptr<CommandNestingTracker> tracker_;
    std::string                            pluginName_;
    int                                    depth_ = 0;
};

/// 一次插件命令等待的状态 (协程与插件回调共享持有)
struct CommandReplyWait {
    using Chan = asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, std::pair<int32_t, std::string>)>;

    explicit CommandReplyWait(asio::any_io_executor ex) :
        chan(std::make_shared<Chan>(std::move(ex), 1)) {}

    std::shared_ptr<Chan> chan;
};

/// 交给插件回调的凭据 (插件回调负责交回并释放)
///
/// 只弱引用等待状态: 等待超时后协程先释放等待状态, 插件迟到或重复的回调
/// 找不到等待方只释放凭据本身; 回调一直不来时凭据留在插件手里, 不占等待状态。
class CommandReplyTicket {
public:

    explicit CommandReplyTicket(std::weak_ptr<CommandReplyWait> wait) :
        wait_(std::move(wait)) {}

    std::weak_ptr<CommandReplyWait> wait_;
};

/// 插件命令回调: 只负责把结果扔回等待点, 自己释放凭据
void PLUGINXX_CALL commandReplyDone(
    void*                     ud,
    int32_t                   status,
    const PluginxxStringView* result_json
) {
    std::unique_ptr<CommandReplyTicket> ticket{static_cast<CommandReplyTicket*>(ud)};
    if (!ticket) {
        return;
    }
    auto wait = ticket->wait_.lock();
    if (!wait || !wait->chan) {
        return;
    }
    std::string payload;
    if (result_json && result_json->data != nullptr) {
        payload.assign(result_json->data, static_cast<size_t>(result_json->size));
    }
    wait->chan->try_send(
        utilxx_base::AsioErrorCode{},
        std::make_pair(status, std::move(payload))
    );
}

/// 把一条命令的注册内容变成命令表条目
///
/// 处理函数分两种执行体:
/// - 插件给了 `execute`: 在插件自己的执行线程上调它 (主程序 io 线程不执行插件代码);
/// - 只给了 `target_json`: 能力走 `PluginManager::emitPoint`, 广播走广播服务。
///
/// 处理函数只弱引用插件实例: 插件卸载或禁用后命令条目即使还在也不会调用失效指针。
CommandSpec buildPluginCommandSpec(
    const std::shared_ptr<plugin::PluginInstance>& inst,
    std::shared_ptr<plugin::PluginManager>         mgr,
    std::string                                    agentId,
    const AgentxxPluginCommandSpec&                raw,
    std::shared_ptr<CommandNestingTracker>         nesting,
    uint64_t                                       extensionRecordId
) {
    CommandSpec       spec;
    const std::string pluginName = inst ? inst->name : std::string{};
    const std::string shortName  = plugin::svToStr(raw.name);
    const std::string source     = fmt::format("plugin.{}", pluginName);
    spec.name                    = fmt::format("{}.{}", source, shortName);
    spec.summary                 = plugin::svToStr(raw.summary);
    spec.source                  = source;
    spec.safety                  = raw.safety == AGENTXX_PLUGIN_COMMAND_SAFETY_LOCAL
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
    // 命令默认超时: 0 = 主程序默认等待上限; <0 = 不限
    if (raw.timeout_ms > 0) {
        spec.defaultTimeoutMs = raw.timeout_ms;
    } else if (raw.timeout_ms < 0) {
        spec.defaultTimeoutMs = 0;
    } else {
        spec.defaultTimeoutMs = kPluginCommandWaitTimeoutMs;
    }
    const int64_t waitTimeoutMs = spec.defaultTimeoutMs;

    auto                                  execute    = raw.execute;
    void*                                 executeUd  = raw.execute_ud;
    const std::string                     targetJson = plugin::svToStr(raw.target_json);
    const std::weak_ptr<plugin::PluginInstance> weakInst   = inst;
    const std::weak_ptr<plugin::PluginManager>  weakMgr    = mgr;
    spec.handler = [weakInst,
                    pluginName,
                    weakMgr,
                    mgr,
                    agentId,
                    execute,
                    executeUd,
                    targetJson,
                    nesting,
                    waitTimeoutMs,
                    extensionRecordId](CommandCall& call) -> asio::awaitable<CommandOutcome> {
        auto instPtr = weakInst.lock();
        if (!instPtr) {
            co_return CommandOutcome::failure(CommandError::Internal, "插件实例已卸载");
        }
        if (!instPtr->enabled.load(std::memory_order_acquire)) {
            co_return CommandOutcome::failure(CommandError::Internal, "插件实例已禁用");
        }
        // 受检扩展模块（verify::ExtensionModule）：命令执行期间持一个租约（插件代码执行中），
        // 返回、超时或取消时归还；租约记不上不阻止执行
        plugin::ExtensionLease extensionLease(weakMgr, extensionRecordId, pluginName);
        CommandNestingScope nestingScope{nesting, pluginName, call.nested};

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
                using EmitChan = asio::experimental::concurrent_channel<
                    void(utilxx_base::AsioErrorCode, std::optional<std::string>)>;
                auto chan = std::make_shared<EmitChan>(ex, 1);
                auto mgrKeep = mgr;
                asio::co_spawn(
                    ex,
                    [mgrKeep, chan, agentId, id, argsText]() -> asio::awaitable<void> {
                        auto result = co_await mgrKeep->emitPoint(agentId, id, argsText);
                        chan->try_send(utilxx_base::AsioErrorCode{}, std::move(result));
                    },
                    asio::detached
                );
                auto wait = co_await receiveMessage<std::optional<std::string>>(
                    chan,
                    waitTimeoutMs
                );
                if (wait.status == WaitStatus::Timeout) {
                    co_return CommandOutcome::failure(
                        CommandError::Timeout,
                        fmt::format("能力在 {}ms 内没有给出结果: {}", waitTimeoutMs, id)
                    );
                }
                if (wait.status == WaitStatus::Canceled) {
                    co_return CommandOutcome::failure(
                        CommandError::Canceled,
                        "命令执行被取消"
                    );
                }
                if (wait.status == WaitStatus::Error) {
                    co_return CommandOutcome::failure(
                        CommandError::Internal,
                        fmt::format("等待能力结果失败: {}", wait.error)
                    );
                }
                auto& result = wait.value;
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
                    !b || !b->publish(id, argsText, pluginName, &error)) {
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
        // - 凭据只弱引用等待状态, 超时后协程先离开, 插件迟到的回调只释放凭据
        auto        waiting     = std::make_shared<CommandReplyWait>(ex);
        auto        chan        = waiting->chan;
        auto*       ticket      = new CommandReplyTicket(waiting);
        std::string contextText = context.dump();
        mgr->postToPluginIo([weakInst, ticket, execute, executeUd, argsText, contextText]() mutable {
            auto instAlive = weakInst.lock();
            if (!instAlive || !instAlive->enabled.load(std::memory_order_acquire)) {
                const std::string       reasonText = "插件实例已卸载或已禁用";
                const PluginxxStringView reason{reasonText.data(),
                                                static_cast<uint64_t>(reasonText.size())};
                commandReplyDone(ticket, PLUGINXX_OPERATOR_FAILED, &reason);
                return;
            }
            const PluginxxStringView argsView{argsText.data(),
                                               static_cast<uint64_t>(argsText.size())};
            const PluginxxStringView ctxView{contextText.data(),
                                             static_cast<uint64_t>(contextText.size())};
            auto* handle = execute(executeUd, &argsView, &ctxView, &commandReplyDone, ticket);
            // 受理时回调所有权归插件; 未受理由这里交回失败
            if (handle == nullptr) {
                commandReplyDone(ticket, PLUGINXX_OPERATOR_FAILED, nullptr);
            }
        });
        auto wait = co_await receiveMessage<std::pair<int32_t, std::string>>(
            chan,
            waitTimeoutMs
        );
        if (wait.status == WaitStatus::Timeout) {
            co_return CommandOutcome::failure(
                CommandError::Timeout,
                fmt::format("插件在 {}ms 内没有回答命令", waitTimeoutMs)
            );
        }
        if (wait.status == WaitStatus::Canceled) {
            co_return CommandOutcome::failure(CommandError::Canceled, "命令执行被取消");
        }
        if (wait.status == WaitStatus::Error) {
            co_return CommandOutcome::failure(
                CommandError::Internal,
                fmt::format("等待插件命令结果失败: {}", wait.error)
            );
        }
        const auto& [status, payload] = wait.value;
        if (status != PLUGINXX_OPERATOR_OK) {
            if (status == PLUGINXX_OPERATOR_CANCELED) {
                co_return CommandOutcome::failure(
                    CommandError::Canceled,
                    payload.empty() ? std::string{"命令执行被取消"} : payload
                );
            }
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

    PluginControlPort() : nesting_(std::make_shared<CommandNestingTracker>()) {}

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
        auto instPtr = inst.self.lock();
        if (!instPtr) {
            if (auto* entry = mount.findEntry(&inst); entry != nullptr) {
                instPtr = entry->inst;
            }
        }
        if (!instPtr) {
            return "插件实例已失效: 无法注册命令";
        }
        auto mgr = mount.host();
        if (!mgr) {
            return "本挂载不属于任何插件管理器: 无法注册命令";
        }
        auto plane = ctx->controlPlane;

        // 受检扩展模块的记录编号: 命令执行期间持租约用
        uint64_t extensionRecordId = 0;
        if (const auto* entry = mount.findEntry(&inst); entry != nullptr) {
            extensionRecordId = entry->mount.extensionRecordId;
        }
        auto built = buildPluginCommandSpec(
            instPtr,
            mgr,
            mount.agentId(),
            spec,
            nesting_,
            extensionRecordId
        );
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
            return "ERROR_NOT_OWNER: 只能注销本插件注册的命令";
        }
        if (!ctx->controlPlane->unregisterPluginCommand(full)) {
            return fmt::format("命令不存在: {}", full);
        }
        return {};
    }

    void unregisterInstanceCommands(
        plugin::PluginMount&    mount,
        plugin::PluginInstance& inst
    ) override {
        auto ctx = mount.agentContext();
        if (!ctx || !ctx->controlPlane) {
            return;
        }
        const std::string source  = fmt::format("plugin.{}", inst.name);
        const auto        removed = ctx->controlPlane->commands().removeBySource(source);
        if (removed > 0) {
            XX_LOGI(
                "[control] plugin `{}` detached: {} command(s) removed",
                inst.name,
                removed
            );
        }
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

        int64_t effectiveTimeoutMs = 0;
        if (request.timeoutMs > 0) {
            effectiveTimeoutMs = request.timeoutMs;
        } else if (request.timeoutMs == 0) {
            if (const auto targetSpec = plane->commands().find(normalized.cmd); targetSpec) {
                effectiveTimeoutMs = targetSpec->defaultTimeoutMs;
            }
        }

        const std::string pluginName = inst.name;
        const std::string source     = fmt::format("plugin.{}", pluginName);
        const int         nested     = nesting_->deepest(pluginName) + 1;
        out.kind                     = plugin::PluginCommandCallStart::Kind::Started;
        out.run                      = [plane,
                                        cmd               = std::move(normalized.cmd),
                                        args              = std::move(normalized.args),
                                        session           = std::move(normalized.sessionId),
                                        deeplink          = normalized.deeplink,
                                        source,
                                        pluginName,
                                        nested,
                                        effectiveTimeoutMs]() mutable
            -> asio::awaitable<std::string> {
            CommandCall call;
            call.face       = CommandFace::Plugin;
            call.fromLocal  = false;
            call.source     = source;
            call.pluginName = pluginName;
            call.sessionId  = std::move(session);
            call.nested     = nested;
            call.args       = std::move(args);
            // 链接形态与 HTTP 一致: 只放行 remote_safe 命令
            call.deeplink = deeplink;

            const auto startMs = std::chrono::steady_clock::now();
            if (effectiveTimeoutMs <= 0) {
                auto envelope = co_await plane->runCommandEnvelope(cmd, std::move(call));
                co_return envelope.dump();
            }
            const auto ex = co_await asio::this_coro::executor;
            using EnvelopeChan = asio::experimental::concurrent_channel<
                void(utilxx_base::AsioErrorCode, utilxx_base::Json)>;
            auto chan      = std::make_shared<EnvelopeChan>(ex, 1);
            auto planeKeep = plane;
            auto cmdKeep   = cmd;
            asio::co_spawn(
                ex,
                [planeKeep, chan, cmd, call = std::move(call)]() mutable -> asio::awaitable<void> {
                    auto envelope = co_await planeKeep->runCommandEnvelope(cmd, std::move(call));
                    chan->try_send(utilxx_base::AsioErrorCode{}, std::move(envelope));
                },
                asio::detached
            );
            auto wait = co_await receiveMessage<utilxx_base::Json>(chan, effectiveTimeoutMs);
            if (wait.status == WaitStatus::Got) {
                co_return wait.value.dump();
            }
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - startMs
            )
                                       .count();
            if (wait.status == WaitStatus::Timeout) {
                auto outcome = CommandOutcome::failure(
                    CommandError::Timeout,
                    fmt::format("命令在 {}ms 内没有返回", effectiveTimeoutMs)
                );
                co_return makeCliEnvelope(cmdKeep, planeKeep->runtimeId(), elapsedMs, outcome)
                    .dump();
            }
            auto outcome = wait.status == WaitStatus::Canceled
                               ? CommandOutcome::failure(
                                     CommandError::Canceled,
                                     "命令等待被取消"
                                 )
                               : CommandOutcome::failure(CommandError::Internal, wait.error);
            co_return makeCliEnvelope(cmdKeep, planeKeep->runtimeId(), elapsedMs, outcome).dump();
        };
        return out;
    }

private:

    std::shared_ptr<CommandNestingTracker> nesting_;
};

} // namespace

std::shared_ptr<plugin::PluginCommandPort> createPluginControlPort() {
    return std::make_shared<PluginControlPort>();
}

} // namespace control
} // namespace agentxx
