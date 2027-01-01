/// 提示词接口表 (agentxx.agent.prompt)
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

static PluginxxOperatorHandle* PLUGINXX_CALL
    xx_get_prompt(const PluginxxHost*      host,
                  const PluginxxScopeRef*  agent,
                  PluginxxOperatorCallback cb,
                  void*                    ud,
                  PluginxxString*          error_out) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return asyncQueryCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "prompt.get_prompt",
            [](PluginInstance*, PluginManager* mgr, const PluginxxScopeRef& ref) -> std::string {
                return mountCall(
                    mgr,
                    &ref,
                    [] { return std::string{}; },
                    [](PluginMount& mount) { return mount.getPromptJson(); }
                );
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_set_prompt(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* prompt_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(prompt_json)) {
            setTableOpError(error_out, "set_prompt: prompt_json is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto pJson = svToStr(prompt_json);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "prompt.set_prompt",
            [pJson](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                const PluginxxStringView view{
                    pJson.data(), static_cast<uint64_t>(pJson.size())
                };
                auto rc = mountCall(mgr, &ref, noAgent, [inst, view](PluginMount& mount) {
                    return mount.setPromptJson(inst, view);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_prompt_tool(
    const PluginxxHost*       host,
    const PluginxxStringView* tool_name,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(tool_name)) {
            setTableOpError(error_out, "get_tool_prompt: tool name is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 工具提示词是主程序级配置 (与具体 agent 无关), 不取作用域引用
        auto name = svToStr(tool_name);
        return asyncTableCall</*AllowClosing=*/true>(
            host,
            cb,
            ud,
            error_out,
            "prompt.get_tool_prompt",
            [name](PluginInstance*, PluginManager* mgr) -> std::string {
                auto text = mgr->toolPromptJson(name);
                if (text.empty()) {
                    throw TableOpError("tool prompt is not configured");
                }
                return text;
            }
        );
    });
}


static const AgentxxPluginPromptInterface g_interfacePrompt = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_VERSION,
    /* struct_size */ sizeof(AgentxxPluginPromptInterface),
    /* get_prompt */ xx_get_prompt,
    /* set_prompt */ xx_set_prompt,
    /* get_tool_prompt */ xx_prompt_tool,
};

const AgentxxPluginPromptInterface* vtablePromptInterface() {
    return &g_interfacePrompt;
}

} // namespace plugin
} // namespace agentxx
