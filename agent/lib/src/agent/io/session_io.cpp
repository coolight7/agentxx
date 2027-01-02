#include "agentxx/agent/io/session_io.h"

#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/middlewares/interrupt_handle_arg.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/ui_desc/interrupt_presets.h"
#include "neograph/graph/cancel.h"
#include "utilxx_base/log.h"

namespace agentxx {
namespace agent {

SessionIO::~SessionIO() {
    unregisterSessionBus();
}

void SessionIO::unregisterSessionBus() {
    auto bus = registeredBus_.lock();
    if (!bus) {
        return;
    }
    if (interruptServerId_ != 0) {
        bus->getRR<events::RequestInterrupt, events::RespInterrupt>(events::Topic::Interrupt)
            .unregisterServer(interruptServerId_);
        interruptServerId_ = 0;
    }
    if (permissionServerId_ != 0) {
        bus->getRR<events::RequestPermission, events::RespPermission>(events::Topic::Permission)
            .unregisterServer(permissionServerId_);
        permissionServerId_ = 0;
    }
}

void SessionIO::registerSessionBus(std::shared_ptr<agentxx::events::EventBus> sessionBus) {
    if (!sessionBus) {
        return;
    }

    // 重复注册时先移除旧处理器, 避免 handler 累积/泄漏, 以及旧输出口销毁后悬空 this
    unregisterSessionBus();
    registeredBus_ = sessionBus;

    // 注册 interrupt 处理器
    // - 取消 (WireCancel → onCancel) 与 HIL 等待互斥: requestInterrupt
    //   被取消信号打断时返回特殊标记 `{"__Canceled__":true}`, 调用方
    //   (AgentRunner) 据此不 resume 而直接抛 CanceledException,
    //   避免"取消 HIL 弹窗后自动以空结果 resume 继续执行"的死循环
    auto& interruptRR
        = sessionBus->getRR<events::RequestInterrupt, events::RespInterrupt>(events::Topic::Interrupt);
    interruptServerId_ = interruptRR.registerServer(
        [this](const events::RequestInterrupt& req, size_t /*corrId*/)
            -> asio::awaitable<events::RespInterrupt> {
            auto result = co_await this->requestInterrupt(
                req.sessionId,
                req.interruptNode,
                req.interruptValue,
                req.interruptArgsJson
            );
            // 取消标记: requestInterrupt 被取消时返回 {"__Canceled__":true},
            // handled=false 使调用方不写回 resume 值 (见 AgentRunner)
            if (result.is_object() && result.value("__Canceled__", false)) {
                co_return events::RespInterrupt{
                    .handled    = false,
                    .resultJson = result.dump(),
                    .requestId      = req.requestId,
                    .epoch      = req.epoch,
                };
            }
            // 结果恒为对象形态 {"values": {控件 id: 值}} (见 makeInterruptResult):
            // 图状态 resume 只接收值对象, 故取 values 写回 (处理方按控件 id 取值)
            if (!result.is_object() || !result.contains("values")) {
                // 违反约定 (非对象形态): 按中断未应答处理并告警
                XX_LOGW(
                    "[io] interrupt `{}` result is not an object with values, dropped: {}",
                    req.interruptNode,
                    result.dump()
                );
                co_return events::RespInterrupt{
                    .handled    = false,
                    .resultJson = "{}",
                    .requestId      = req.requestId,
                    .epoch      = req.epoch,
                };
            }
            co_return events::RespInterrupt{
                .handled    = true,
                .resultJson = result["values"].dump(),
                .requestId      = req.requestId,
                .epoch      = req.epoch,
            };
        }
    );

    // 注册 permission 处理器
    auto& permRR
        = sessionBus->getRR<events::RequestPermission, events::RespPermission>(events::Topic::Permission
        );
    permissionServerId_ = permRR.registerServer(
        [this](const events::RequestPermission& req, size_t /*corrId*/)
            -> asio::awaitable<events::RespPermission> {
            auto arg     = agentxx::middleware::InterruptHandleArg{};
            arg.name     = "permission";
            arg.resultId = "";
            // 原样转发权限上下文给客户端 (记住权限选择时使用):
            // - category: 权限分类 ("filesystem_read" / "filesystem_write")
            // - target:   受约束目标 (已标准化的绝对路径, 与中间件与规则匹配时一致)
            // - targets:  批量询问的目标列表 (一次性询问多个目标时才有)
            arg.arg = utilxx_base::Json{
                {"category", req.category},
                {"target",   req.target  },
            };
            if (!req.targets.empty()) {
                auto targets = utilxx_base::Json::array();
                for (const auto& item : req.targets) {
                    targets.push_back(item);
                }
                arg.arg["targets"] = std::move(targets);
            }
            // 中断 UI 描述 (预设模板生成): 权限卡片形态由此描述数据决定, 客户端
            // 不含任何 permission 分支 —— 与普通中断共用同一套通用渲染/交互实现;
            // 结果控件: decision (允许 "true" / 拒绝 "false") + remember (勾选项)
            // - 批量询问时一张卡片列出这批目标 (最多显示的条数见预设模板说明)
            arg.ui = req.targets.empty()
                         ? agentxx::middleware::preset::permissionCard(
                               req.toolName,
                               req.category,
                               req.target
                           )
                         : agentxx::middleware::preset::permissionCard(
                               req.toolName,
                               req.category,
                               req.targets
                           );

            auto result = co_await this->requestInterrupt(
                req.sessionId,
                "permission",
                req.argumentsJson,
                arg.toJson().dump()
            );

            // 取消传递: HIL 等待被 WireCancel 打断时 requestInterrupt 返回
            // {"__Canceled__":true}, 此处必须抛取消而非判为拒绝,
            // 否则取消权限弹窗会被当成"[Permission denied]"正常继续执行
            if (result.is_object() && result.value("__Canceled__", false)) {
                throw neograph::graph::CancelledException("permission interrupted by cancel");
            }
            // 结果恒为对象形态 {"values": {控件 id: 值}} (见 makeInterruptResult);
            // 非对象形态按"未应答"处理并告警。权限卡片控件: decision + remember + allowAll
            bool              allowed  = false;
            bool              remember = false;
            bool              allowAll = false;
            utilxx_base::Json values   = utilxx_base::Json::object();
            if (!result.is_object() || !result.contains("values")) {
                XX_LOGW(
                    "[io] permission result is not an object with values, denied: {}",
                    result.dump()
                );
            } else {
                const auto& valueObj = result["values"];
                if (valueObj.is_object()) {
                    values = valueObj;
                }
                allowed  = agentxx::middleware::interruptValueBool(valueObj, "decision", false);
                remember = agentxx::middleware::interruptValueBool(valueObj, "remember", false);
                allowAll = agentxx::middleware::interruptValueBool(valueObj, "allowAll", false);
            }
            // 记住本次选择: 客户端只回传表单值 (是否勾选 remember), 规则注册由
            // 请求方 ([PermissionMiddlewareHandle]) 按响应中的 remember 自行完成
            // —— 规则表归中间件所有, 它订阅的是 agent 全局总线, 而本输出口注册的权限
            // 服务在会话总线上, 输出口不能跨总线直接改规则表 (会丢失)
            const bool rememberRule = remember && hasConfirmedValues(values);
            const bool allowAllRule = allowAll && allowed && hasConfirmedValues(values);
            co_return events::RespPermission{
                .reason   = allowed ? "" : "user denied",
                .decision = allowed ? events::RespPermission::Decision::Allow
                                    : events::RespPermission::Decision::Deny,
                .remember = rememberRule,
                .allowAll = allowAllRule,
            };
        }
    );
}

/// 结果是否包含已确认的输入值 (空对象 = 用户取消/中断过期, 不注册规则)
bool SessionIO::hasConfirmedValues(const utilxx_base::Json& values) {
    return values.is_object() && !values.empty();
}

} // namespace agent
} // namespace agentxx
