#pragma once

#include "agentxx/middlewares/interrupt_handle_arg.h"
#include "agentxx/middlewares/middleware_handle.h"
#include "agentxx/agent/context.h"
#include "agentxx/ui_desc/interrupt_ui.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "asio/io_context.hpp"
#include "fmt/format.h"
#include "utilxx_base/container_util.h"
#include "utilxx_base/log.h"
#include "utilxx_base/lru_cache.h"
#include <any>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <neograph/llm/rate_limited_provider.h>
#include <neograph/llm/schema_provider.h>
#include <neograph/neograph.h>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <typeinfo>
#include <vector>

namespace asio = ::boost::asio;

namespace agentxx {
namespace tools {
class XXToolBase;
class XXToolWrap;
} // namespace tools

namespace middleware {

class SummarizationToolHandle {
public:

    /// 根据 tool call 参数生成去重 key。
    /// 返回 std::nullopt 表示该次调用不需要去重。
    std::function<std::optional<std::string>(const utilxx_base::Json& args)>
        generateDeduplicationKey;

    /// 当发现重复（旧数据已被新数据覆盖）时，截断旧的 toolcall request
    std::function<void(neograph::ToolCall&)> truncateRequest;

    /// 当发现重复（旧数据已被新数据覆盖）时，截断旧的 toolcall response
    std::function<void(neograph::ChatMessage&)> truncateResponse;
};

/// 中断处理参数 [InterruptHandleArg] 与它带的中断 UI 描述见
/// [interrupt_handle_arg.h] (单独成头, 客户端不用包含本文件)

/// graphData 的类型化键: `name` 是写入图状态检查点的字符串键, `T` 是值类型
/// - 读写函数的模板参数由键推导, 同一个键的类型在编译期固定
///   (不再手写模板参数与字符串, 写错类型直接编译失败)
/// - 底层仍按字符串键存 std::any: 图状态恢复先把值读成 Json, 读取时按 T 转换
///   (见 [MiddlewareContext::ensureAnyType])
template<typename T>
struct MiddlewareGraphDataKey {
    std::string_view name;
};

/// graphData 值类型的双向转换 (每个受支持类型一份特化)
/// - 新增类型: 写一份 GraphValueTraits 特化, 并加入 middleware.cpp 的转换表
/// - 序列化 (anyToJson) 与恢复 (jsonToValue / ensureAnyType) 都经这份实现
///   与按 typeid 登记的表, 不再在各处分别列一遍类型分支
template<typename T>
struct GraphValueTraits;

template<>
struct GraphValueTraits<utilxx_base::Json> {
    static utilxx_base::Json toJson(const utilxx_base::Json& v) {
        return v;
    }
    static utilxx_base::Json fromJson(const utilxx_base::Json& j) {
        return j;
    }
};

template<>
struct GraphValueTraits<neograph::json> {
    static utilxx_base::Json toJson(const neograph::json& v) {
        return agentxx::util::fromNeographJson(v);
    }
    static neograph::json fromJson(const utilxx_base::Json& j) {
        return agentxx::util::toNeographJson(j);
    }
};

template<>
struct GraphValueTraits<std::nullptr_t> {
    static utilxx_base::Json toJson(std::nullptr_t) {
        return nullptr;
    }
    static std::nullptr_t fromJson(const utilxx_base::Json&) {
        return nullptr;
    }
};

template<>
struct GraphValueTraits<bool> {
    static utilxx_base::Json toJson(bool v) {
        return v;
    }
    static bool fromJson(const utilxx_base::Json& j) {
        return j.is_boolean() ? j.get<bool>() : false;
    }
};

template<>
struct GraphValueTraits<int> {
    static utilxx_base::Json toJson(int v) {
        return v;
    }
    static int fromJson(const utilxx_base::Json& j) {
        return j.is_number_integer() ? j.get<int>() : 0;
    }
};

template<>
struct GraphValueTraits<int64_t> {
    static utilxx_base::Json toJson(int64_t v) {
        return v;
    }
    static int64_t fromJson(const utilxx_base::Json& j) {
        return j.is_number_integer() ? j.get<int64_t>() : 0;
    }
};

template<>
struct GraphValueTraits<uint64_t> {
    static utilxx_base::Json toJson(uint64_t v) {
        return v;
    }
    static uint64_t fromJson(const utilxx_base::Json& j) {
        return j.is_number_integer() ? j.get<uint64_t>() : 0;
    }
};

template<>
struct GraphValueTraits<float> {
    static utilxx_base::Json toJson(float v) {
        return static_cast<double>(v);
    }
    static float fromJson(const utilxx_base::Json& j) {
        return j.is_number() ? static_cast<float>(j.get<double>()) : 0.0F;
    }
};

template<>
struct GraphValueTraits<double> {
    static utilxx_base::Json toJson(double v) {
        return v;
    }
    static double fromJson(const utilxx_base::Json& j) {
        return j.is_number() ? j.get<double>() : 0.0;
    }
};

template<>
struct GraphValueTraits<std::string> {
    static utilxx_base::Json toJson(const std::string& v) {
        return v;
    }
    static std::string fromJson(const utilxx_base::Json& j) {
        if (j.is_string()) {
            return j.get<std::string>();
        }
        if (j.is_number()) {
            return j.dump();
        }
        return {};
    }
};

template<>
struct GraphValueTraits<const char*> {
    static utilxx_base::Json toJson(const char* v) {
        return v != nullptr ? std::string{v} : std::string{};
    }
    static const char* fromJson(const utilxx_base::Json&) {
        return "";
    }
};

template<>
struct GraphValueTraits<std::string_view> {
    static utilxx_base::Json toJson(std::string_view v) {
        return std::string{v};
    }
    static std::string_view fromJson(const utilxx_base::Json&) {
        return {};
    }
};

template<>
struct GraphValueTraits<std::vector<std::string>> {
    static utilxx_base::Json toJson(const std::vector<std::string>& v) {
        return v;
    }
    static std::vector<std::string> fromJson(const utilxx_base::Json& j) {
        return j.is_array() ? j.get<std::vector<std::string>>() : std::vector<std::string>{};
    }
};

template<>
struct GraphValueTraits<std::map<std::string, std::string, std::less<>>> {
    using Map = std::map<std::string, std::string, std::less<>>;
    static utilxx_base::Json toJson(const Map& sections) {
        auto saved = utilxx_base::Json::object();
        for (const auto& [key, text] : sections) {
            saved[key] = text;
        }
        return saved;
    }
    static Map fromJson(const utilxx_base::Json& j) {
        Map out;
        if (j.is_object()) {
            for (const auto& item : j.items()) {
                if (item.second.is_string()) {
                    out[item.first] = item.second.get<std::string>();
                }
            }
        }
        return out;
    }
};

template<>
struct GraphValueTraits<std::vector<neograph::ChatMessage>> {
    static utilxx_base::Json toJson(const std::vector<neograph::ChatMessage>& msgs) {
        auto arr = utilxx_base::Json::array();
        for (const auto& msg : msgs) {
            neograph::json nj;
            neograph::to_json(nj, msg);
            arr.push_back(agentxx::util::fromNeographJson(nj));
        }
        return arr;
    }
    static std::vector<neograph::ChatMessage> fromJson(const utilxx_base::Json& j) {
        std::vector<neograph::ChatMessage> msgs;
        if (j.is_array()) {
            for (const auto& item : j) {
                neograph::ChatMessage msg;
                neograph::from_json(agentxx::util::toNeographJson(item), msg);
                msgs.push_back(std::move(msg));
            }
        }
        return msgs;
    }
};

template<>
struct GraphValueTraits<std::vector<InterruptHandleArg>> {
    static utilxx_base::Json toJson(const std::vector<InterruptHandleArg>& msgs) {
        return InterruptHandleArg::listToJson(msgs);
    }
    static std::vector<InterruptHandleArg> fromJson(const utilxx_base::Json& j) {
        return j.is_array() ? InterruptHandleArg::listFromJson(j)
                            : std::vector<InterruptHandleArg>{};
    }
};

namespace detail {

/// 一个值类型的序列化 / 恢复入口 (按 typeid 登记)
struct GraphValueCodec {
    utilxx_base::Json (*toJson)(const std::any&) = nullptr;
    std::any (*fromJson)(const utilxx_base::Json&) = nullptr;
};

template<typename T>
struct GraphValueErased {
    static utilxx_base::Json toJsonAny(const std::any& val) {
        return GraphValueTraits<T>::toJson(std::any_cast<T>(val));
    }
    static std::any fromJsonAny(const utilxx_base::Json& j) {
        return std::any(GraphValueTraits<T>::fromJson(j));
    }
};

/// 按 typeid 查 graphData 值类型转换表 (未登记返回 nullptr)
const GraphValueCodec* graphValueCodec(const std::type_info& type);

} // namespace detail

class MiddlewareContext {
public:

    inline static const std::string interruptHandleName_default = "default";
    /// graphData 需要跨 checkpoint 存储时使用该 state channel key
    inline static const std::string channel_savedGraphData{"xx_savedGraphData"};

    /// 上下文影子信息 channel (只读): 条数 / 版本 / 末尾消息角色与 tool_calls 摘要
    /// - LLM 上下文由会话持有 (会话为唯一权威), 图状态不再保存消息内容;
    ///   该通道只提供与上下文大小无关的轻量元信息, 供插件图节点观察,
    ///   也是图条件 `xx_has_tool_calls` 的取值来源
    /// - 载荷: {"count": N, "version": V, "role_counts": {"user": N, ...},
    ///   "last_assistant_tool_calls": N (最后一条 assistant 的 tool_calls 条数),
    ///   "last_role": "...", "last_tool_calls": N, "last_tool_call_ids": ["..."]}
    inline static const std::string channel_messagesMeta{"xx_messagesMeta"};

    /// 上下文健康诊断信息 (值类型 `utilxx_base::Json`)
    /// - 记录上次看到的消息条数与 system 提示词哈希, 用于发现条数缩减与提示词被改;
    ///   写入方 `modelcall` 的消息修复路径 (每轮更新)
    /// - 运行时提示词段落不再经 graphData 中转, 改由 `PromptSourceRegistry` 按会话持有
    ///   (见 `agent/lib/include/agentxx/agent/prompt_sources.h`), 不要再在此加段落通道
    inline static constexpr MiddlewareGraphDataKey<utilxx_base::Json> graphDataKey_messageCheckInfo{
        "xx_messageCheckInfo"
    };
    inline static constexpr MiddlewareGraphDataKey<std::string> graphDataKey_tempLLMThinking{
        "xx_ModelCallWrap_tempLLMThinking"
    };
    inline static constexpr MiddlewareGraphDataKey<std::string> graphDataKey_tempLLMContent{
        "xx_ModelCallWrap_tempLLMContent"
    };
    /// 上一次模型调用回报的 token 用量, 同时是"开始下一次请求会带多大上下文"的判断依据
    /// - 写入: `modelcall` 每次**成功**调用写 `usage.total_tokens`; 上下文压缩 (自动/手动)
    ///   写完会话后改写为压缩后的 token 数
    /// - 压缩必须改写: 压缩换掉了整份请求载荷, 旧用量不再描述当前上下文, 而失败的重试与
    ///   中断恢复都不会刷新它 —— 不修改会让同一轮内的后续尝试继续按压缩前的旧值判断,
    ///   反复触发压缩
    /// - 读取: `SummarizationMiddlewareHandle::onModelcallRunFunc`
    inline static constexpr MiddlewareGraphDataKey<size_t> graphDataKey_LLMTokenUsage{
        "xx_ModelCallWrap_LLMTokenUsage"
    };
    /// LLM 压缩 (summarization) 连续失败计数
    /// - 每次 agent 轮执行清理; 同一轮内重试/多轮 modelcall 累积,
    ///   达到上限 (或超限严重) 时触发硬截断回退
    inline static constexpr MiddlewareGraphDataKey<size_t> graphDataKey_summarizationFailCount{
        "xx_summarizationFailCount"
    };
    /// 上次成功压缩后的消息数量
    /// - 用于自动压缩冷却: 若上次压缩后消息条数增长不足且当前仍超过上限, 避免反复派生
    /// subagent 做无效压缩
    inline static constexpr MiddlewareGraphDataKey<size_t> graphDataKey_summarizationLastMsgCount{
        "xx_summarizationLastMsgCount"
    };
    /// 本次压缩挂起中的提示消息 id ("Summarizing LLM Context..." 的 viewMessage id)
    /// - 自动压缩经 NodeInterrupt 派生压缩子代理, resume 后压缩中间件从头重新执行,
    ///   需据该 id 复用首次创建的提示消息 (更新而非再追加), 避免每次压缩遗留重复提示
    /// - 压缩完成 (摘要结果写回提示消息) 时清除
    inline static constexpr MiddlewareGraphDataKey<std::string> graphDataKey_summarizationTipMsgId{
        "xx_summarizationTipMsgId"
    };
    inline static constexpr MiddlewareGraphDataKey<std::vector<InterruptHandleArg>>
        graphDataKey_interruptArgs{"xx_interruptArgs"};
    inline static constexpr MiddlewareGraphDataKey<utilxx_base::Json> graphDataKey_interruptResult{
        "xx_interruptResult"
    };
    /// 中断发生的节点名 (供程序重启恢复中断时复用)
    inline static constexpr MiddlewareGraphDataKey<std::string> graphDataKey_interruptNode{
        "xx_interruptNode"
    };
    /// 中断携带的值 (供程序重启恢复中断时复用)
    inline static constexpr MiddlewareGraphDataKey<utilxx_base::Json> graphDataKey_interruptValue{
        "xx_interruptValue"
    };
    inline static constexpr MiddlewareGraphDataKey<utilxx_base::Json>
        graphDataKey_interruptToolcallCache{"xx_interruptToolcallCache"};

    /// 用基类声明类型，以便支持插入不同子类
    /// - 中间的指针是必要的，直接写 std::vector<BaseMiddlewareHandleInterface>
    /// 的话元素大小是 固定为基类大小，插入子类时内存会被截断，导致后续异常
    std::vector<std::shared_ptr<BaseMiddlewareHandleInterface>> handles{};

    MiddlewareContext() = default;

    /// 将 std::any 转为 utilxx_base::Json（用于序列化到 state）
    static utilxx_base::Json anyToJson(const std::any& val);

    /// 将 utilxx_base::Json 转为 T（用于从 state 恢复后按需转换）
    template<typename T>
    static T jsonToValue(const utilxx_base::Json& j) {
        return GraphValueTraits<T>::fromJson(j);
    }

    /// 确保 std::any 中的值类型为 T，支持双向自动转换:
    ///   - json → T  (从 state 恢复后按需转换回原始类型)
    ///   - 任意类型 → json  (读为 json 格式)
    template<typename T>
    static void ensureAnyType(std::any& val) {
        if (!val.has_value() || val.type() == typeid(T)) {
            return;
        }
        if (val.type() == typeid(utilxx_base::Json)) {
            auto j = std::any_cast<utilxx_base::Json>(std::move(val));
            val    = jsonToValue<T>(j);
            return;
        }
        // 兼容: 历史存入的 neograph::json 先桥接为业务 Json 再转换
        if (val.type() == typeid(neograph::json)) {
            auto j = agentxx::util::fromNeographJson(std::any_cast<neograph::json>(std::move(val)));
            if constexpr (std::is_same_v<T, utilxx_base::Json>) {
                val = std::move(j);
            } else {
                val = jsonToValue<T>(j);
            }
            return;
        }
        if constexpr (std::is_same_v<T, utilxx_base::Json>) {
            val = anyToJson(val);
        }
    }

    /// 清理指定 thread 的全部中间件状态 (graphData 与各 handle states)
    /// - 供一次性会话 (subagent、headless run) 结束后的资源回收, 防止按 thread 累积泄漏
    ///   (Session 由 SessionStore::remove 另行移除)
    /// - 共享存储只写会话库, 不按 thread 保留内存状态, 无需在这里清理
    /// - 须由 agent io 线程调用 (与状态读写同一线程)
    void cleanupSession(std::string_view sessionId);

    /// ---- 图状态临时数据 (graphData) 的类型化访问 ----
    /// [会话独立], 在 [AgentStartCall] 时刷新; 键用 [MiddlewareGraphDataKey]

    template<typename T>
    T& getGraphDataItemValue(std::string_view sessionId, const MiddlewareGraphDataKey<T>& key) {
        auto& itemGraphData = utilxx_base::getOrCreateHeterogeneous(graphData, sessionId);
        auto  it            = itemGraphData.find(key.name);
        if (it == itemGraphData.end()) {
            auto [insertIt, _]
                = utilxx_base::insertHeterogeneous(itemGraphData, std::string{key.name}, T{});
            it = insertIt;
        } else {
            ensureAnyType<T>(it->second);
        }
        return std::any_cast<T&>(it->second);
    }

    template<typename T>
    void setGraphDataItemValue(
        std::string_view                 sessionId,
        const MiddlewareGraphDataKey<T>& key,
        T                                value
    ) {
        auto& itemGraphData = utilxx_base::getOrCreateHeterogeneous(graphData, sessionId);
        utilxx_base::insertOrAssignHeterogeneous(itemGraphData, std::string{key.name}, std::move(value));
    }

    template<typename T>
    void modifyGraphDataItemValue(
        std::string_view                 sessionId,
        const MiddlewareGraphDataKey<T>& key,
        std::function<void(T&)>&&        modify
    ) {
        auto& itemGraphData = utilxx_base::getOrCreateHeterogeneous(graphData, sessionId);
        auto  it            = itemGraphData.find(key.name);
        if (it == itemGraphData.end()) {
            auto value = T{};
            modify(value);
            utilxx_base::insertHeterogeneous(itemGraphData, std::string{key.name}, std::move(value));
        } else {
            ensureAnyType<T>(it->second);
            modify(std::any_cast<T&>((it->second)));
        }
    }

    template<typename T>
    void removeGraphDataItem(std::string_view sessionId, const MiddlewareGraphDataKey<T>& key) {
        removeGraphDataItemByName(sessionId, key.name);
    }

    /// 该会话是否有 graphData 条目 (会话级资源检查 / 恢复判定)
    bool hasSessionGraphData(std::string_view sessionId) const;

    /// 清掉该会话的全部 graphData 条目 (AgentStartCall 每轮开始调; 不清 handle states)
    /// - 会话条目本身保留 (即使清空): 之后的 [hasSessionGraphData] 仍为真
    void clearSessionGraphData(std::string_view sessionId);

    /// 当前保留 graphData 的会话数 (内存统计)
    size_t graphDataSessionCount() const;

    /// 一般用于捕获到 NodeInterrupt 后重新抛出，而不能作为首次抛出使用
    /// - 上下文无需在此保存: LLM 上下文由会话持有 (唯一权威), 不随图状态回滚,
    ///   节点在抛出前已写入会话的消息依然保留
    void throwNodeInterruptBase(std::string_view sessionId);

    /// 工具请求中断：检查已有结果（resume 后）或存储参数并抛异常
    asio::awaitable<utilxx_base::Json> requestInterrupt(
        std::string_view                           sessionId,
        const std::function<InterruptHandleArg()>& onCreateArg
    );

    /// 将 graphData 中 JSON 兼容条目序列化到 state channel
    neograph::json
        getGraphDataToState(neograph::graph::GraphState& state, std::string_view sessionId);

    /// 从 state channel 恢复 graphData (用于中断 resume)
    void setGraphDataFromState(neograph::graph::GraphState& state, std::string_view sessionId);

    void setGraphDataFromState(utilxx_base::Json j, std::string_view sessionId);

private:

    /// 按名字删一条 graphData (不关心值类型; 类型化入口见 [removeGraphDataItem])
    void removeGraphDataItemByName(std::string_view sessionId, std::string_view key);

    /// <sessionId, itemData> [会话独立] 每次执行的临时数据
    /// - 只能用上面的类型化访问器读写 (键是 [MiddlewareGraphDataKey])
    /// - 图状态恢复 (setGraphDataFromState) 先把每条写成 Json, 读取时按键的 T 转换
    std::map<std::string, std::map<std::string, std::any, std::less<>>, std::less<>> graphData{};
};

} // namespace middleware
} // namespace agentxx
