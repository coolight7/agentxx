#pragma once

#include "agentxx/tools/tool.h"
#include "neograph/types.h"
#include "utilxx_base/json.h"
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx {
namespace plugin {

/// 动态工具注册表 (热插拔插件工具)
///
/// 设计要点:
/// - 统一以 shared_ptr 持有插件工具: 移除注册后, 执行中调用仍由局部
///   shared_ptr 引用计数保活, 代码段不会在执行中被卸载 (插件卸载须等
///   插件实例 inflight==0, 见 PluginManager)
/// - 仅 io 线程读写 (与 Session 无锁模型一致); 工具执行在主程序线程池,
///   经 find() 取 shared_ptr 后跨线程安全
/// - 内置工具 (engine->own_tools 的 unique_ptr 所有权) 不进入本表,
///   查找顺序: 本表优先 (动态) → ToolcallWrapNode 静态列表回退
/// - 名称冲突检测: 注册时与 [静态工具名集合] 比对, 冲突返回失败
///   (静态工具名由 BaseAgent::init 加载时注入)
/// - 查找忽略大小写: 先精确匹配, 未命中时忽略大小写找唯一一个 (模型把工具名
///   写成 `Read_File` 也能找到 `read_file`); 表里有两个只有大小写不同的名字时
///   不猜, 当作未找到
class ToolRegistry {
public:

    /// 注册工具; 名称冲突 (表内/静态工具) 返回 false
    bool registerTool(std::string name, std::shared_ptr<agentxx::tools::XXToolBase> tool);

    /// 移除工具 (按名称); 返回被移除的工具 (执行中调用靠返回的 shared_ptr 保活)
    std::shared_ptr<agentxx::tools::XXToolBase> unregisterTool(std::string_view name);

    /// 查找工具; 返回 shared_ptr (保持代码段存活, 可跨线程使用)
    /// - 先精确匹配, 未命中时忽略大小写找唯一一个 (见 [findByNameIgnoreCase])
    /// - 白名单按登记时的规范名判断 (子代理 `tools` 名单写的规范名, 模型写错大小写也能用)
    std::shared_ptr<agentxx::tools::XXToolBase> find(std::string_view name) const;

    /// 表内是否已注册 (含禁用移除前判断); 匹配规则与 [find] 相同
    bool contains(std::string_view name) const;

    /// 追加全部工具定义 (LLM 请求侧工具 schema; 供 ModelCallWrapNode 调用)
    void appendDefinitions(std::vector<neograph::ChatTool>& defs) const;

    /// 当前注册数量
    size_t size() const;

    /// 所有工具名 (供列表展示)
    std::vector<std::string> names() const;

    /// 加载静态工具名集合 (BaseAgent::init 调用; 用于注册冲突检测)
    /// - 传入 engine 已持有所有权的内置工具名; 仅作名称比对, 不持有对象
    void setStaticToolNames(std::vector<std::string> names);

    /// 设置动态工具名白名单 (子代理 `tools` 策略用)
    /// - 非空: 表内的工具只有在名单里才“存在”—— `find` / `contains` /
    ///   `appendDefinitions` / `names` 都按名单过滤, 模型既看不到也调不到
    /// - 空 (`std::nullopt`): 不过滤 (旧行为)
    /// - 只影响读取侧, 不影响注册/移除 (插件挂载时照常注册全部工具): 白名单在
    ///   挂载前就已知, 但插件工具是 mount 时注册的, 所以只能在读取侧过滤
    void setNameFilter(std::optional<std::vector<std::string>> names);

    /// 名称是否被白名单允许 (未设置白名单时恒为 true)
    bool nameAllowed(std::string_view name) const;

    /// 登记静态工具的参数 schema (BaseAgent::init 调用; 展示侧参数自愈用)
    /// - 只保存名字与参数 schema (`ChatTool::parameters`), 不持有工具对象;
    ///   与 [setStaticToolNames] 是两件事, 后者只用于插件工具注册冲突检测
    /// - 整体替换 (重复调用以最后一次为准)
    void setStaticToolSchemas(std::vector<std::pair<std::string, utilxx_base::Json>> schemas);

    /// 取工具参数 JSON Schema (静态登记表 → 动态插件工具定义)
    /// - 展示侧用它把工具行参数按声明类型自愈 (见
    ///   [agentxx::util::autoFixToolArgsTypes]), 使特化渲染器直接按类型读参数
    /// - 名字匹配规则与 [find] 相同 (静态表与插件表都忽略大小写)
    /// - 插件工具的定义按名字缓存 (注册/移除时失效), 避免每一行都构造一次
    ///   `ChatTool`; 仅 io 线程调用 (与表内其它查询一致)
    /// - 未登记返回 false (`out` 保持不变)
    bool parametersOf(std::string_view name, utilxx_base::Json& out) const;

private:

    /// 名字 -> 插件工具 (透明比较器: 查找可直接传 string_view)
    using ToolMap = std::map<std::string, std::shared_ptr<agentxx::tools::XXToolBase>, std::less<>>;
    /// 名字 -> 参数 schema
    using SchemaMap = std::map<std::string, utilxx_base::Json, std::less<>>;

    /// 按名字找登记项: 先精确匹配, 未命中时忽略大小写找唯一一个
    /// - 返回迭代器: 调用方既要值, 也要登记时的规范名
    ToolMap::const_iterator findEntry(std::string_view name) const;
    /// 同上, 用于静态工具参数 schema 表
    SchemaMap::const_iterator findSchemaEntry(std::string_view name) const;

    /// 动态工具名白名单 (空 = 不过滤; 子代理 `tools` 策略用)
    std::optional<std::vector<std::string>> nameFilter_{};

    /// 静态工具名 (内置/MCP/延迟加载工具), 冲突检测用
    std::vector<std::string> staticToolNames_{};
    /// 静态工具参数 schema (名字 → parameters; 展示侧参数自愈用)
    SchemaMap staticToolSchemas_{};
    /// 插件工具定义里的参数 schema 缓存 (get_definition 每次都会构造 ChatTool)
    /// - 注册/移除该名字时清掉, 因此不会读到旧定义
    mutable SchemaMap dynamicSchemaCache_{};
    /// 动态插件工具表
    ToolMap tools_{};
};

} // namespace plugin
} // namespace agentxx
