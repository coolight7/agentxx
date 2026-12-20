#pragma once

/// 中断处理参数 [InterruptHandleArg]: 从消息里的 JSON 读出, 带着中断 UI 描述
///
/// 单独成头的原因: 客户端 (stdio / TUI 端点) 只解析这份参数, 不需要包含整个
/// middleware.h (会带进图、中间件链、工具等实现头)。
#include "agentxx/ui_desc/interrupt_ui.h"
#include "utilxx_base/json.h"
#include <optional>
#include <string>
#include <vector>

namespace agentxx {
namespace middleware {

class InterruptHandleArg {
public:

    std::string       name;
    utilxx_base::Json arg;
    std::string       resultId;
    /// 中断 UI 描述 (声明式; 客户端通用渲染, 见 [interrupt_ui.h])
    ///
    /// - 走客户端 HIL 的中断**必填**: 生产者用 `preset::*` 预设模板生成
    ///   ([interrupt_presets.h], 如 `preset::inputForm` / `preset::permissionCard`)
    ///   或自行构造 [InterruptUi::blocks] (内容块 + 控件块)
    /// - 经总线由主程序处理、不进入客户端渲染路径的中断 (如 subagent 委派) 可为空
    /// - 一条中断请求 = 一份表单 (客户端渲染为一条消息, 可含多个控件),
    ///   用户一次提交全部值
    /// - 结果约定 (客户端 → agent): `{"values": {"<控件 id>": 值}}`
    ///   (见 [makeInterruptResult]; 空对象 = 未应答/取消)
    InterruptUi ui;

    static bool isAccordingFormat(const utilxx_base::Json& data);

    static std::optional<InterruptHandleArg> fromJson(const utilxx_base::Json& data);

    utilxx_base::Json toJson() const;

    static std::vector<InterruptHandleArg> listFromJson(const utilxx_base::Json& data);

    static utilxx_base::Json listToJson(const std::vector<InterruptHandleArg>& data);
};

} // namespace middleware
} // namespace agentxx
