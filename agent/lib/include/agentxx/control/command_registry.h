/// 命令表: 注册、查找、自描述
///
/// 内置命令在控制面构造时注册; 插件命令在插件 `mount` 回调里注册
/// (接口表 `agentxx.agent.control`)。两者放在同一张表里: 同参数检查、同安全级别、
/// 同答复信封。
///
/// 线程: 内部读写锁保护, HTTP 工作线程与 agent io 线程可以并发读写; 查找返回
/// 共享的不可变定义, 命令被注销后正在执行的调用仍能安全运行。
#pragma once

#include "agentxx/control/command.h"
#include "utilxx_base/json.h"
#include <map>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace control {

class CommandRegistry {
public:

    /// 注册一条命令
    /// - 重名直接失败 (内置命令不会被插件覆盖)
    /// - 名字为空、超过长度上限、含不允许的字符都失败
    bool add(CommandSpec spec, std::string* error = nullptr);

    /// 移除一条命令 (按全名)
    bool remove(std::string_view name);

    /// 移除某个来源注册的全部命令 (插件卸载时用)
    /// - `return` 实际移除的条数
    size_t removeBySource(std::string_view source);

    /// 按名字查 (为空返回空指针)
    /// - 返回的共享定义在持有期间保持有效; 调用底层的处理函数不需要再持锁
    std::shared_ptr<const CommandSpec> find(std::string_view name) const;

    /// 全部命令的自描述清单 (按名字升序, 便于比对与人工阅读)
    utilxx_base::Json describeAll() const;

    /// 命令名清单 (按名字升序)
    std::vector<std::string> names() const;

    size_t size() const;

    /// 命令名是否合法: 小写字母、数字、`_`、`.`; 首字符必须是字母
    static bool isValidCommandName(std::string_view name);

    /// 插件短名是否合法 (只允许小写字母、数字、`_`、`.`; 不能带 `plugin.` 前缀)
    static bool isValidPluginShortName(std::string_view shortName);

private:

    mutable std::shared_mutex                                    mutex_;
    std::map<std::string, std::shared_ptr<CommandSpec>, std::less<>> commands_;
};

} // namespace control
} // namespace agentxx
