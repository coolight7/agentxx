#include "agentxx/tools/share_store.h"
#include "agentxx/util/neograph_json_bridge.h"

#include "agentxx/agent/context.h"
#include "agentxx/store/value_store.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace agentxx {
namespace tools {

namespace {

/// 读取 `id` 参数原文 (声明为字符串: 模型传数字时主程序已按模式改成字符串;
/// 这里同时接受数字与字符串, 便于直接调用实现体的场合)
/// - 缺失或空值返回空串 (调用方按"未给 id"处理)
std::string shareStoreIdText(const utilxx_base::Json& arguments) {
    const auto& id = arguments["id"];
    if (id.is_string()) {
        return id.get<std::string>();
    }
    if (id.is_number()) {
        return std::to_string(static_cast<size_t>(id.get<double>()));
    }
    return {};
}

} // namespace

SessionShareStoreTool::SessionShareStoreTool(
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
) :
    XXToolBase("agentxx_share_store", in_agentContext, false, false, 0, true) {}

std::optional<agentxx::middleware::SummarizationToolHandle>
    SessionShareStoreTool::createSummarizationToolHandle() const {
    return agentxx::middleware::SummarizationToolHandle{
        .generateDeduplicationKey
        = [](const utilxx_base::Json& args) -> std::optional<std::string> {
            if (args.is_object() && args["id"].is_string()) {
                auto offset = args.value<int64_t>("offset", -1);
                auto limit  = args.value<int64_t>("limit", -1);
                // 键里带作用域与命名空间 (句柄原文): 不同命名空间的同号 id
                // 不能被当成同一个调用
                return fmt::format(
                    "share_store:{}:offset:{}:limit:{}",
                    args["id"].get<std::string>(),
                    offset,
                    limit
                );
            }
            return std::nullopt;
        },
        .truncateRequest =
            [](neograph::ToolCall& toolcall) {
                auto args          = utilxx_base::Json::parse(toolcall.arguments);
                args["text"]       = "[Outdated Message Truncated]";
                toolcall.arguments = args.dump();
            },
        .truncateResponse =
            [](neograph::ChatMessage& msg) {
                msg.content = "[Outdated Content truncated]";
                msg.flags
                    |= neograph::MessageFlag::ShareStoreTruncated | neograph::MessageFlag::Outdated;
            },
    };
}

neograph::ChatTool SessionShareStoreTool::get_definition() const {
    auto        agentPtr = agentContext.lock();
    const auto& prompt   = agentPtr->agentConfig->prompt.toolPrompt[get_name()];

    utilxx_base::Json params = utilxx_base::Json{
        {"type", "object"},
        {
         "properties", {
                {
                    "opt",
                    {
                        {"type", "string"},
                        {"enum",
                         utilxx_base::Json::array({
                             "get",
                             "new",
                             "update",
                         })},
                        {"description", prompt.getArg("opt")},
                    },
                },
                {
                    "text",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("text")},
                    },
                },
                {
                    "offset",
                    {
                        {"type", "integer"},
                        {"description", prompt.getArg("offset")},
                    },
                },
                {
                    "limit",
                    {
                        {"type", "integer"},
                        {"description", prompt.getArg("limit")},
                    },
                },
                {
                    "id",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("id")},
                    },
                },
            }, },
        {"required", utilxx_base::Json::array({"opt"})},
    };
    return {get_name(), prompt.depict, agentxx::util::toNeographJson(params)};
}

asio::awaitable<agentxx::util::ToolResult>
    SessionShareStoreTool::execute_async(const utilxx_base::Json& arguments
) {
    // 参数检查失败一律抛异常 (由 ToolcallWrapNode 统一转成工具错误结果),
    // 不再返回编码后的错误 JSON: 错误与正常结果不会混在同一形态里
    auto session_id = arguments.value("sessionId", std::string{});
    if (session_id.empty()) {
        throw std::invalid_argument{"Toolcall inner error, need `sessionId`"};
    }
    // 已改名的分页参数直接报错: 静默忽略会让调用方以为取到了指定行区间
    if (arguments.contains("line_offset") || arguments.contains("line_limit")) {
        throw std::invalid_argument{
            "Args `line_offset`/`line_limit` are renamed to `offset`/`limit`"
        };
    }
    auto   text_line_offset = arguments.value<int64_t>("offset", -1);
    auto   text_line_limit  = arguments.value<int64_t>("limit", -1);
    auto   text             = arguments.value("text", std::string{});
    auto   text_opt         = arguments.value("opt", std::string{});
    if (text_opt.empty()) {
        throw std::invalid_argument{"Arg `opt` is empty"};
    }

    // 分页切片: 只用于 `get` 取回的存储内容 —— 按行返回 [offset, offset+limit) 区间;
    // `new`/`update` 的入参文本原样存储, `offset`/`limit` 对它们无效 (与工具描述一致)
    auto sliceByLine = [&](std::string input) -> std::string {
        if (text_line_offset < 0 && text_line_limit <= 0) {
            return input;
        }
        const auto offset = (text_line_offset >= 0) ? static_cast<size_t>(text_line_offset) : 0;
        const auto limit  = (text_line_limit > 0) ? static_cast<size_t>(text_line_limit)
                                                  : std::numeric_limits<size_t>::max();
        std::stringstream result{};
        size_t            lineNum = 0;
        size_t            endLine = offset;
        if (offset < std::numeric_limits<size_t>::max() - limit) {
            // 防止相加溢出回绕
            endLine = offset + limit;
        } else {
            endLine = std::numeric_limits<size_t>::max();
        }

        auto stream = std::istringstream{std::move(input)};
        for (std::string buf; lineNum < endLine; lineNum++) {
            if (!std::getline(stream, buf)) {
                // EOF/错误: getline 会先清空 buf, 此处 buf 必为空, 无需再追加
                break;
            }

            if (lineNum >= offset) {
                result << buf << "\n";
            }
        }

        if (lineNum == 0 && offset == 0) {
            // 空文本: 第 0 行视为空行, 返回空串而非报错
            return "";
        }
        if (lineNum <= offset) {
            // offset 超出文本行数
            throw std::runtime_error{fmt::format(
                R"_(Arg `offset`({} lines) is out of range of text lines({} lines).)_",
                offset,
                lineNum
            )};
        }

        return result.str();
    };

    auto agentContextPtr = agentContext.lock();
    if (!agentContextPtr || !agentContextPtr->store) {
        throw std::runtime_error{"AgentContext not available"};
    }
    auto* storePtr = agentContextPtr->store.get();
    if (text_opt == std::string_view{"new"}) {
        // 手动存储只写当前会话的 `tool` 命名空间: 别的命名空间由写入方自己分配
        const auto scope = agentxx::store::sessionScope(session_id);
        const auto id
            = storePtr->put(scope, agentxx::store::StoreNamespace::Tool, std::move(text));
        const agentxx::store::StoreRef ref{
            .scope = scope,
            .ns    = agentxx::store::StoreNamespace::Tool,
            .id    = id,
        };
        co_return agentxx::util::ToolResult::ok(utilxx_base::Json{
            {"id", id},
            {"ref", ref.text()},
        }
                                                   .dump());
    }
    // get / update 按 `[作用域/]命名空间:id` 解析; 纯数字按旧的 Session/tool 理解
    const auto idText = shareStoreIdText(arguments);
    if (idText.empty()) {
        throw std::invalid_argument{"Arg `id` is empty"};
    }
    const auto ref = agentxx::store::StoreRef::parse(
        idText,
        session_id,
        agentContextPtr->agentId
    );
    if (!ref.has_value()) {
        throw std::invalid_argument{
            fmt::format("Arg `id` is not a valid share store reference: {}", idText)
        };
    }
    if (0 == ref->id) {
        throw std::invalid_argument{"Arg `id` is empty"};
    }
    if (text_opt == std::string_view{"get"}) {
        auto result = storePtr->get(ref->scope, ref->ns, ref->id);
        if (false == result.has_value()) {
            // id 存在但条目缺失 (例如只有高位 id 的旧数据): 与参数检查同样按错误抛出
            throw std::invalid_argument{
                fmt::format("Share store item not found: id={}", ref->text())
            };
        }
        // 分页: 对存储的完整内容按行切片返回
        co_return agentxx::util::ToolResult::ok(sliceByLine(std::move(result.value())));
    }
    if (text_opt == std::string_view{"update"}) {
        if (!storePtr->replace(ref->scope, ref->ns, ref->id, text)) {
            XX_LOGW(
                "Share store update kept in memory only: id={} bytes={}",
                ref->text(),
                text.size()
            );
        }
        co_return agentxx::util::ToolResult::ok("success");
    }
    throw std::invalid_argument{fmt::format("Arg `opt` is invalid: {}", text_opt)};
}

} // namespace tools
} // namespace agentxx
