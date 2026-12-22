#pragma once

/// 插件命令接口表的转交端口
///
/// 插件接口表 `agentxx.agent.control` 只经本接口访问命令表: 插件模块的 control
/// 表实现不直接依赖控制面头文件。控制面启用时把自己的实现装到 [PluginManager] 上;
/// 没装时三个入口按"本 agent 没有控制面"失败。
#include "utilxx_base/asio_error.h"
#include "agentxx/plugin/api/plugin_api.h"
#include "asio/awaitable.hpp"
#include <functional>
#include <string>
#include <string_view>

namespace agentxx {
namespace plugin {

class PluginInstance;
class PluginManager;
class PluginMount;

/// 一次命令调用的请求 (字符串均为调用方拷贝下来的自有值)
struct PluginCommandRequest {
    std::string cmd;
    std::string argsJson;
    std::string uri;
    std::string argvJson;
    std::string sessionId;
    /// 超时毫秒 (0 = 用命令自己的默认; <0 = 不限)
    int64_t timeoutMs = 0;
};

/// 一次命令调用的预处理结果
struct PluginCommandCallStart {
    enum class Kind {
        Started,        ///< 已交给命令表: `run` 在控制面 IO 线程上等待信封 JSON 文本
        Failed,         ///< 预处理失败: `text` 是原因 (插件回调按 FAILED + 原因文本收到)
        InvalidRequest, ///< 请求形态非法: `text` 是错误信封 JSON 文本 (插件回调按 FAILED 收到)
    };

    Kind                                         kind = Kind::Failed;
    std::string                                  text;
    std::function<asio::awaitable<std::string>()> run;
};

/// 插件命令在控制面里的转交端口
///
/// 实现由控制面提供 (`control/plugin_control_port.cpp`), 经
/// [PluginManager::setCommandPort] 装入。三个方法都在主程序 IO 线程里调用,
/// 调用方已完成作用域与挂载解析。
class PluginCommandPort {
public:

    virtual ~PluginCommandPort() = default;

    /// 注册一条插件命令; 返回空串 = 成功, 否则是失败说明
    virtual std::string registerCommand(
        PluginMount&                    mount,
        PluginInstance&                 inst,
        const AgentxxPluginCommandSpec& spec
    ) = 0;

    /// 注销一条插件命令 (短名或带 `plugin.<插件名>.` 前缀的全名); 返回空串 = 成功
    virtual std::string unregisterCommand(
        PluginMount&    mount,
        PluginInstance& inst,
        std::string_view name
    ) = 0;

    /// 注销该实例在本挂载所属控制面注册的全部命令 (停用 / 卸载 / 拆挂载时)
    virtual void unregisterInstanceCommands(
        PluginMount&    mount,
        PluginInstance& inst
    ) = 0;

    /// 调用一条命令: 完成预处理并按结果决定是否开始执行
    virtual PluginCommandCallStart callCommand(
        PluginMount&                mount,
        PluginInstance&             inst,
        PluginManager&              mgr,
        const PluginCommandRequest& request
    ) = 0;
};

} // namespace plugin
} // namespace agentxx
