#include "agentxx-client/io/stdio/agent_stdio.h"

#include "agentxx-client/io/stdio/stdin_reader.h"
#include "agentxx-client/util/console_state.h"
#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/middlewares/interrupt_handle_arg.h"
#include "agentxx/ui_desc/interrupt_ui.h"
#include "agentxx/util/exception.h"
#include "asio/this_coro.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <utility>

namespace agentxx::client {

StdIOClientAgentIO::StdIOClientAgentIO() :
    logSink_(std::make_shared<StderrLogSink>()) {
    utilxx_base::LogDispatcher::instance().addSink(logSink_);
}

StdIOClientAgentIO::~StdIOClientAgentIO() {
    if (logSink_) {
        utilxx_base::LogDispatcher::instance().removeSink(logSink_);
    }
}

void StdIOClientAgentIO::onDelta(const agentxx::agent::WireDelta& delta) {
    using Type = agentxx::agent::WireDelta::Type;
    using Role = agentxx::agent::ViewMessage::Role;
    // 输出前自检控制台代码页: 工具子进程 (chcp 等) 会改掉共享控制台的输出代码页,
    // 之后本进程写的 UTF-8 中文会被按旧代码页解码成乱码 (见 util/console_state.h)。
    // 这里逐次检查 (只多一次 GetConsoleOutputCP), 行式输出无需重新对齐画面
    (void)consoleStateGuard_.check();

    /// 工具终态文案由状态位给出, 不看结果文本
    auto toolStateText = [](agentxx::util::ToolStatus status) -> std::string_view {
        switch (status) {
            case agentxx::util::ToolStatus::Failed:
                return "error";
            case agentxx::util::ToolStatus::Interrupted:
                return "interrupted";
            case agentxx::util::ToolStatus::Canceled:
                return "canceled";
            case agentxx::util::ToolStatus::Ok:
            default:
                return "done";
        }
    };
    /// 历史行 (整条下发) 的打印: 流式已实时打印过的部分只补打尾部
    auto printRow = [&](const agentxx::agent::ViewMessage& msg, bool update) {
        if (msg.role == Role::Tool && msg.tool) {
            // 工具行: 开始/结束各打一行 (与改造前 ToolStart/ToolEnd 的观感一致)
            if (!msg.tool->toolFinished) {
                std::cout << std::endl
                          << fmt::format("[Tool] {} running...", msg.tool->toolName)
                          << std::endl;
            } else {
                std::cout << std::endl
                          << fmt::format(
                                 "[Tool] {} {}",
                                 msg.tool->toolName,
                                 toolStateText(msg.tool->status)
                             )
                          << std::endl;
            }
            return;
        }
        if (msg.role == Role::Tip && msg.tip) {
            std::string prefix;
            switch (msg.tip->tipLevel) {
                case agentxx::agent::ViewMessage::TipLevel::Warning:
                    prefix = "[Warning] ";
                    break;
                case agentxx::agent::ViewMessage::TipLevel::Error:
                    prefix = "[Error] ";
                    break;
                default:
                    prefix = "[Info] ";
                    break;
            }
            std::cout << std::endl << prefix << msg.text << std::endl;
            return;
        }
        if (msg.role == Role::User || msg.role == Role::Event) {
            if (!update) {
                std::cout << "> " << msg.text << std::endl;
            }
            return;
        }
        if (msg.role != Role::Assistant && msg.role != Role::Think) {
            return; // 中断表单等纯界面行: 行式输出不展示
        }
        const bool isCurrentStream = !msg.id.empty() && msg.id == streamId_;
        if (update && !isCurrentStream) {
            return; // 非当前流的整条覆盖: 正文已经打过/已打过, 不重复
        }
        // 同一段已实时打印过: 只补打未打印的尾部 (按字符数, 与改造前的"只打一次"等价)
        const size_t already = isCurrentStream ? streamPrintedLen_ : 0;
        if (already < msg.text.size()) {
            if (already == 0 && !isThinking_) {
                std::cout << std::endl;
            }
            std::cout << msg.text.substr(already) << std::flush;
        }
        if (isCurrentStream) {
            streamPrintedLen_ = msg.text.size();
            if (update) {
                // 定稿行已打全: 该段收尾
                std::cout << std::endl;
                streamId_.clear();
                streamPrintedLen_ = 0;
                isThinking_       = false;
            }
        }
    };

    switch (delta.type) {
        case Type::StreamBegin:
            // 新的一段流: 记住 id 与角色 (思考段要打 [Think] 前缀)
            streamId_         = delta.msgId;
            streamPrintedLen_ = 0;
            isThinking_       = false;
            if (delta.streamRole == Role::Think && delta.think
                && delta.think->isEncrypted) {
                // 加密思考首包: 开始思考提示 (与改造前一致)
                std::cout << std::endl << "[Think] (思考内容被加密)" << std::flush;
                isThinking_ = true;
            }
            break;
        case Type::TextToken:
            if (streamId_ != delta.msgId) {
                streamId_         = delta.msgId;
                streamPrintedLen_ = 0;
                isThinking_       = false;
            }
            if (isThinking_) {
                std::cout << std::endl << "[Content] ";
                isThinking_ = false;
            }
            std::cout << delta.text << std::flush;
            streamPrintedLen_ += delta.text.size();
            break;
        case Type::ThinkToken:
            if (streamId_ != delta.msgId) {
                streamId_         = delta.msgId;
                streamPrintedLen_ = 0;
                isThinking_       = false;
            }
            if (!delta.text.empty()) {
                if (!isThinking_) {
                    std::cout << std::endl << "[Think] ";
                    isThinking_ = true;
                }
                std::cout << delta.text << std::flush;
                streamPrintedLen_ += delta.text.size();
            }
            break;
        case Type::InsertMessage:
        case Type::UpdateMessage:
            if (delta.message) {
                printRow(*delta.message, delta.type == Type::UpdateMessage);
            }
            break;
        case Type::StreamEnd:
            if (!streamId_.empty() && streamId_ == delta.msgId) {
                streamId_.clear();
                streamPrintedLen_ = 0;
                isThinking_       = false;
            }
            break;
        case Type::MessageUITip: {
            std::string prefix;
            using TipType = agentxx::agent::WireDelta::TipType;
            switch (delta.tipType) {
                case TipType::Warning:
                    prefix = "[Warning] ";
                    break;
                case TipType::Error:
                    prefix = "[Error] ";
                    break;
                default:
                    prefix = "[Info] ";
                    break;
            }
            std::cout << std::endl << prefix << delta.text << std::endl;
            break;
        }
        case Type::TurnStart:
            isThinking_       = false;
            streamId_.clear();
            streamPrintedLen_ = 0;
            break;
        case Type::TurnEnd: {
            if (pendingTurns_ > 0) {
                --pendingTurns_;
            }
            std::cout << "\n>>> " << std::flush;
            isThinking_       = false;
            streamId_.clear();
            streamPrintedLen_ = 0;

            // 首次会话结束时输出汇总信息
            if (!firstSessionDone_) {
                if (mcpCount_ > 0 || skillCount_ > 0 || memoryCount_ > 0 || pluginCount_ > 0) {
                    firstSessionDone_ = true;
                    std::cout << fmt::format(
                        R"_(
┏━━━━━━ Session Startup ━━━━━━┓
┣━ MCP Tools: {}
┣━ Skills: {}
┣━ Memory Files: {}
┣━ Plugins: {}
┗━━━━━━ Session Startup ━━━━━━┛
)_",
                        mcpCount_,
                        skillCount_,
                        memoryCount_,
                        pluginCount_
                    ) << std::endl;
                }
            }
            break;
        }
        default:
            break;
    }
}

void StdIOClientAgentIO::onSync(const agentxx::agent::WireSyncPayload& payload) {
    for (const auto& vm : payload.messages) {
        // 事件投递的输入 (Role::Event) 在命令行下与用户输入同样回放
        if (vm.role == agentxx::agent::ViewMessage::Role::User
            || vm.role == agentxx::agent::ViewMessage::Role::Event) {
            std::cout << "> " << vm.text << std::endl;
        } else if (vm.role == agentxx::agent::ViewMessage::Role::Assistant) {
            std::cout << vm.text << std::endl;
        }
    }
}

void StdIOClientAgentIO::onPeerMessage(agentxx::agent::WireMessage msg) {
    // 同上: 控制台代码页可能被工具子进程改掉 (消息/提示均为 UTF-8 文本)
    (void)consoleStateGuard_.check();
    // 输入受理应答: 统计待完成的轮次 (已开始 / 已排队各对应一次 TurnEnd;
    // 注入当前轮次的 steered 不另计), 被拒绝的不产生轮次
    if (auto* reply = std::get_if<agentxx::agent::WireReply>(&msg)) {
        if (reply->reqId != 0 && inputReqIds_.erase(reply->reqId) > 0) {
            if (reply->ok && reply->data.is_object() && reply->data.contains("status")) {
                const auto data = agentxx::agent::io::replyDataUserInputFromJson(reply->data);
                if (std::string_view{data.status} == agentxx::agent::InputStatus::Started
                    || std::string_view{data.status} == agentxx::agent::InputStatus::Queued) {
                    ++pendingTurns_;
                }
            }
            return;
        }
    }
    // 传输层内部重连后会再收到 hello_ack: 新连接在服务端眼里是新的, 旧连接的
    // 关注集合已随断开清掉, 这里重新关注会话 (带上次的序号续传)。
    // 首次 hello_ack 不重发: 本地模式由运行壳发了 focus, 远程模式由连接协程发。
    if (auto* ack = std::get_if<agentxx::agent::WireHelloAck>(&msg)) {
        if (ack->ok && helloAckSeen_ && transport_ && !sessionId_.empty()) {
            agentxx::agent::WireSessionFocus focus;
            focus.agentId      = agentId();
            focus.sessionId    = sessionId_;
            focus.reqId        = nextReqId();
            focus.lastSeq      = transport_->lastDeltaSeq();
            focus.afterViewSeq = transport_->lastViewSeq();
            focus.historyTail  = 0; // 命令行无滚动翻页: 完整同步
            focus.language     = "en";
            XX_LOGI("[stdio] hello ack after reconnect: refocus session {}", sessionId_);
            sendToPeer(std::move(focus));
        }
        if (ack->ok) {
            helloAckSeen_ = true;
        }
    }
    // 拦截启动信息响应 (按请求时记下的 reqId 识别), 整批统计 MCP/Skill/Memory/Plugins
    if (auto* reply = std::get_if<agentxx::agent::WireReply>(&msg)) {
        if (appendInfoReqId_ == 0 || reply->reqId != appendInfoReqId_) {
            agentxx::agent::AgentIOBase::onPeerMessage(std::move(msg));
            return;
        }
        appendInfoReqId_ = 0;
        if (!reply->ok || !reply->data.is_object()) {
            return;
        }
        const auto info = agentxx::agent::io::replyDataAppendComponentsFromJson(reply->data);
        using Type = agentxx::agent::AppendComponentNotification::Type;
        for (const auto& notif : info.notifications) {
            switch (notif.type) {
                case Type::Mcp:
                    ++mcpCount_;
                    break;
                case Type::Skill:
                    ++skillCount_;
                    break;
                case Type::Memory:
                    ++memoryCount_;
                    break;
                case Type::Plugin:
                    ++pluginCount_;
                    break;
            }
        }
        XX_LOGI(
            "AppendComponentInfo: MCP={}, Skill={}, Memory={}, Plugins={}",
            mcpCount_,
            skillCount_,
            memoryCount_,
            pluginCount_
        );
        return;
    }
    agentxx::agent::AgentIOBase::onPeerMessage(std::move(msg));
}

asio::awaitable<std::optional<std::string>> StdIOClientAgentIO::getInput() {
    auto& stdinReader = StdinReader::instance(co_await asio::this_coro::executor);
    co_return co_await stdinReader.readLine();
}

uint64_t StdIOClientAgentIO::sendUserInput(std::string sessionId, std::string text) {
    const uint64_t reqId = AgentIOBase::sendUserInput(std::move(sessionId), std::move(text));
    if (reqId != 0) {
        inputReqIds_.insert(reqId);
    }
    return reqId;
}

uint64_t StdIOClientAgentIO::requestAppendComponentInfo(std::string sessionId) {
    const uint64_t reqId
        = AgentIOBase::requestAppendComponentInfo(std::move(sessionId));
    if (reqId != 0) {
        appendInfoReqId_ = reqId;
    }
    return reqId;
}

// ---------------------------------------------------------------------------
// 插件适配器接口 (CliPluginAdapter 在 client io 线程调用)
// ---------------------------------------------------------------------------

void StdIOClientAgentIO::sendPluginUserInput(const std::string& text) {
    if (text.empty() || sessionId_.empty()) {
        return;
    }
    // 与用户输入同路径: 发送 WireUserInput (发送后通知事件接收器)
    sendUserInput(sessionId_, text);
}

bool StdIOClientAgentIO::sendPluginDataUp(const std::string& topic, const std::string& json) {
    if (!transport_ || !transport_->alive()) {
        XX_LOGW("[stdio] sendPluginDataUp dropped (no transport): {}", topic);
        return false;
    }
    agentxx::agent::WirePluginDataUp up;
    up.topic = topic;
    up.data  = json;
    sendToPeer(std::move(up));
    return true;
}

asio::awaitable<utilxx_base::Json> StdIOClientAgentIO::handleInterrupt(
    std::string_view sessionId,
    std::string_view interruptNode,
    std::string_view interruptValue,
    std::string_view interruptArgJson
) {
    // 与 TUI 版一致: 容错解析中断参数 JSON, 避免非法数据抛异常使整个中断请求失败
    std::optional<agentxx::middleware::InterruptHandleArg> argOpt;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            argOpt = agentxx::middleware::InterruptHandleArg::fromJson(
                utilxx_base::Json::parse(interruptArgJson)
            );
            return true;
        },
        [](std::string errinfo) -> bool {
            XX_LOGE("StdIOClientAgentIO::handleInterrupt json::parse failed: {}", errinfo);
            return true;
        }
    );
    if (!argOpt.has_value()) {
        co_return utilxx_base::Json::object();
    }
    const auto& handleArg = argOpt.value();

    // 显示中断通知
    std::cout << fmt::format(
        R"_(
┏━━━━━━ Interrupted ━━━━━━┓
┣━ Interrupted at: {}
┣━ Value: {}
{}
┗━━━━━━ Interrupted ━━━━━━┛
)_",
        interruptNode,
        interruptValue,
        (!handleArg.name.empty()) ? fmt::format("┣━ Interrupt Handle: {}", handleArg.name)
                                  : "┣━ Unknown InterruptHandleArg"
    ) << std::endl;

    // 内容 + 控件全部来自描述 (无 inputs[] 参数类型声明; 行式前端按控件形态问答)
    const auto&       ui    = handleArg.ui;
    const std::string plain = agentxx::middleware::interruptUiPlainText(ui, 0);
    if (!plain.empty()) {
        // 内容块降级为纯文本 (markdown 打印原文; diff 统一 diff 文本;
        // 控件块的候选/默认值说明也在其中)
        std::cout << "\n  ┏━━━━━━ Prompt ━━━━━━┓\n"
                  << plain << "\n"
                  << "  ┗━━━━━━ Prompt ━━━━━━┛\n"
                  << std::flush;
    }

    namespace mw                    = agentxx::middleware;
    utilxx_base::Json values        = utilxx_base::Json::object();
    bool              haveWaitInput = false;
    std::cout << "\n  ┏━━━━━━ Input ━━━━━━┓\n" << std::flush;

    /// 候选项标签 (label 优先, 空则用原始值文本)
    auto optionLabelOf = [](const mw::InterruptUiOption& opt) -> std::string {
        if (!opt.label.empty()) {
            return opt.label;
        }
        if (opt.value.is_string()) {
            return opt.value.get<std::string>();
        }
        return opt.value.is_null() ? std::string{"-"} : opt.value.dump();
    };

    for (const auto& block : ui.blocks) {
        if (block.kind != "control") {
            continue;
        }
        const std::string id    = block.id.empty() ? std::string{"value"} : block.id;
        std::string       title = block.label.empty() ? id : block.label;
        if (!block.help.empty()) {
            title += fmt::format(" ({})", block.help);
        }

        // 候选项为空的可选控件 (buttons/select): 无可取值, 跳过并提示
        if ((block.control == "buttons" || block.control == "select") && block.options.empty()) {
            std::cout << fmt::format("  ┣━ ## {} : (no options, skipped)\n", title) << std::flush;
            continue;
        }

        bool inputSuccess = false;
        do {
            std::cout << fmt::format("  ┣━ ## {}\n", title) << std::flush;
            // 控件形态提示 (与候选列表)
            if (block.control == "buttons" || block.control == "select") {
                for (size_t i = 0; i < block.options.size(); ++i) {
                    std::cout
                        << fmt::format("  ┣━ [{}] {}\n", i + 1, optionLabelOf(block.options[i]))
                        << std::flush;
                }
                std::cout << "  ┣━ Type | option index or value\n";
            } else if (block.control == "checkbox") {
                std::cout << "  ┣━ Type | checkbox | `yes/y` or `no/n`\n";
            } else if (block.control == "number") {
                std::cout << fmt::format(
                    "  ┣━ Type | {}{}{}\n",
                    block.integer ? "integer" : "number",
                    block.hasMin ? fmt::format(", min {}", block.minValue) : "",
                    block.hasMax ? fmt::format(", max {}", block.maxValue) : ""
                );
            } else {
                std::cout << "  ┣━ Type | string\n";
            }
            // 默认值提示
            std::string defaultText;
            if (block.control == "buttons" || block.control == "select") {
                if (!block.defaultValue.is_null()) {
                    defaultText = block.defaultValue.is_string()
                                      ? block.defaultValue.get<std::string>()
                                      : block.defaultValue.dump();
                }
            } else if (block.control == "checkbox") {
                defaultText = (block.defaultValue.is_boolean() && block.defaultValue.get<bool>())
                                  ? "yes"
                                  : "no";
            } else if (block.control == "number") {
                defaultText = block.defaultValue.is_number()
                                  ? fmt::format("{}", block.defaultValue.get<double>())
                                  : "0";
            } else if (!block.defaultValue.is_null()) {
                defaultText = block.defaultValue.is_string() ? block.defaultValue.get<std::string>()
                                                             : block.defaultValue.dump();
            }
            std::cout << fmt::format("  ┣━ Default Value: {}\n", defaultText) << std::flush;
            std::cout << "  ┣━ >>> " << std::flush;

            haveWaitInput = true;
            std::string inputValue;
            auto        inputValueOpt = co_await getInput();
            if (inputValueOpt.has_value()) {
                inputValue = inputValueOpt.value();
            }

            if (block.control == "buttons" || block.control == "select") {
                // 空输入: 取默认值 (默认值即候选项 value; 缺失取首项)
                if (inputValue.empty()) {
                    size_t index = 0;
                    if (!block.defaultValue.is_null()) {
                        for (size_t i = 0; i < block.options.size(); ++i) {
                            if (block.options[i].value.dump() == block.defaultValue.dump()) {
                                index = i;
                                break;
                            }
                        }
                    }
                    values[id]   = block.options[index].value;
                    inputSuccess = true;
                } else {
                    // 输入序号 (1-based) 或候选项值
                    int64_t    index = 0;
                    const bool isIndex
                        = utilxx_base::parseNumberFromString(inputValue, index).ec == std::errc{}
                          && index >= 1 && index <= static_cast<int64_t>(block.options.size());
                    if (isIndex) {
                        values[id]   = block.options[static_cast<size_t>(index - 1)].value;
                        inputSuccess = true;
                    } else {
                        for (const auto& opt : block.options) {
                            if (opt.value.is_string()
                                && opt.value.get<std::string>() == inputValue) {
                                values[id]   = opt.value;
                                inputSuccess = true;
                                break;
                            }
                            if (optionLabelOf(opt) == inputValue) {
                                values[id]   = opt.value;
                                inputSuccess = true;
                                break;
                            }
                        }
                    }
                }
            } else if (block.control == "checkbox") {
                std::string v = inputValue;
                utilxx_base::toLowerSelf(v);
                if (v.empty()) {
                    values[id] = block.defaultValue.is_boolean() && block.defaultValue.get<bool>();
                    inputSuccess = true;
                } else if (v == "yes" || v == "y" || v == "true" || v == "1") {
                    values[id]   = true;
                    inputSuccess = true;
                } else if (v == "no" || v == "n" || v == "false" || v == "0") {
                    values[id]   = false;
                    inputSuccess = true;
                }
            } else if (block.control == "number") {
                double num = 0.0;
                if (inputValue.empty()) {
                    num = block.defaultValue.is_number() ? block.defaultValue.get<double>() : 0.0;
                    if (block.integer) {
                        num = std::trunc(num);
                    }
                    inputSuccess = true;
                } else if (utilxx_base::parseNumberFromString(inputValue, num).ec == std::errc{}
                           && (!block.integer || num == std::trunc(num))
                           && (!block.hasMin || num >= block.minValue)
                           && (!block.hasMax || num <= block.maxValue)) {
                    inputSuccess = true;
                }
                if (inputSuccess) {
                    // 括号构造: 单元素花括号会生成数组而非数值
                    values[id] = block.integer ? utilxx_base::Json(static_cast<int64_t>(num))
                                               : utilxx_base::Json(num);
                }
            } else if (block.control == "text") {
                // 文本控件: 空输入取默认值 (默认值可为空串)
                if (inputValue.empty()) {
                    values[id] = block.defaultValue.is_string()
                                     ? block.defaultValue.get<std::string>()
                                     : std::string{};
                } else {
                    values[id] = inputValue;
                }
                inputSuccess = true;
            } else {
                // 未知控件形态: 跳过 (不参与结果; 与 TUI 诊断行一致)
                std::cout << "  ┣━ Unsupported control, skipped.\n" << std::flush;
                inputSuccess = true;
                continue;
            }

            if (inputSuccess) {
                std::cout << fmt::format(
                    "  ┣━ Value: {}\n",
                    values[id].is_string() ? values[id].get<std::string>() : values[id].dump()
                ) << std::flush;
            } else {
                std::cout << "  ┣━ Invalid Input, please try again.\n" << std::flush;
            }
        } while (false == inputSuccess);
    }

    if (false == haveWaitInput) {
        std::cout << "  ┣━ Wait user review, `Enter` to continue.\n" << std::flush;
        std::cout << "  ┣━ >>> " << std::flush;
        co_await getInput();
    }
    std::cout << "  ┗━━━━━━ Input ━━━━━━┛\n\n" << std::flush;
    // 结果恒为对象形态 {"values": {控件 id: 值}} (与客户端约定一致;
    // 空对象 = 未提交/取消, 处理方按未应答处理)
    co_return agentxx::middleware::makeInterruptResult(values);
}

} // namespace agentxx::client
