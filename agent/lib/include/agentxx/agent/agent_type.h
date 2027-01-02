#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// 内置默认 agent 类型名 (`agentxx_agent_run` 的 `agent_type` 缺省值)
inline constexpr std::string_view kDefaultAgentType = "agentxx.agent_task";

/// agent 模板: `agentxx_agent_run` 的 `agent_type` 取值
/// - 名字分两族: 内置/代码注册 `agentxx.<名字>`, 插件注册 `plugin.<段>.<名字>`
/// - 插件注册只要求 `plugin.` 根, 不要求第二段是本插件名; 名字由插件写全,
///   框架只校验不补前缀 (与事件名同一套规则)
struct AgentTypeSpec {
    std::string name;         ///< 全名
    std::string depict;       ///< 一行说明 (写在工具参数的 enum 描述里)
    std::string systemPrompt; ///< 新会话的系统提示词; 空 = 沿用调用会话的系统提示词
    std::string owner;        ///< 空 = 内置/代码注册; 非空 = 插件名 (撤销时按它删)
};

/// agent 类型名校验
/// - `fromPlugin == false`: 必须 `agentxx.<名字>`
/// - `fromPlugin == true`: 必须落在 `plugin.` 段里 (至少 `plugin.<段>.<名字>`)
/// - `err` 非空时写入不合格的原因
bool validateAgentTypeName(std::string_view name, bool fromPlugin, std::string* err = nullptr);

/// agent 类型模板注册表 (每个 agent 一份)
/// - 构造时登记内置 `agentxx.agent_task`
/// - 代码经 [registerType] 登记; 插件经 `agentxx.agent.agent_type` 表登记 (带 owner)
class AgentTypeRegistry {
public:

    AgentTypeRegistry();

    /// 登记一个模板
    /// - 名字不合法、同名已存在时失败 (注册表不变), `err` 非空时写原因
    /// - `spec.owner` 为空时按内置/代码注册校验名字 (`agentxx.*`)
    bool registerType(AgentTypeSpec spec, std::string* err = nullptr);

    /// 注销一个模板
    /// - 只能注销 `owner` 相同的项 (`owner` 空 = 内置/代码注册的项)
    bool unregisterType(std::string_view name, std::string_view owner, std::string* err = nullptr);

    /// 按名字查模板 (不存在返回空)
    const AgentTypeSpec* find(std::string_view name) const;

    /// 全部模板 (按名字排序)
    std::vector<AgentTypeSpec> list() const;

    /// 全部类型名 (按名字排序)
    std::vector<std::string> names() const;

    /// 注册表的显示文本: 每行 `` `名字`: 说明 ``
    std::string depicts() const;

    /// 删除 `owner` 名下的全部模板 (插件挂载撤销用); 返回删除条数
    size_t removeByOwner(std::string_view owner);

    /// 当前登记数
    size_t size() const;

private:

    std::map<std::string, AgentTypeSpec, std::less<>> types_;
};

} // namespace agent
} // namespace agentxx
