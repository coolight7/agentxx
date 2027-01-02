#pragma once

/// 谨以此作迎接AI的到来

#include "utilxx_base/json.h"

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

class ToolPrompt {
public:

    /// 工具描述 (非 const: 训练过程中允许修改)
    std::string depict;
    /// 工具参数描述 (非 const: 训练过程中允许修改)
    std::map<std::string, std::string, std::less<>> args;

    const std::string& getArg(std::string_view name) const;
};

/// 会话级提示词取值 (供 [AgentPrompt::renderVars] 替换占位符)
struct PromptSessionVars {
    /// 会话工作目录 (会话工作目录覆写 > agent 配置 / 进程 cwd)
    /// - 不含 worktree 绑定: 进出 worktree 由工具在会话内切换, 系统提示词不随之变化
    /// - 取不到时为空串, 替换时按 [AgentPrompt::renderVars] 的约定处理
    std::string workDir;
    /// 会话临时目录 ({系统临时目录}/agentxx/{会话 ID}/)
    std::string tempDir;
    /// 会话 ID (原文; 临时目录路径里的目录段已按文件系统规则清洗)
    std::string sessionId;
    /// 主程序操作系统平台 (如 "Windows", "Linux", "macOS", "Android", "iOS")
    std::string platform;
};

/// 附加段的元数据
///
/// - `order`: 排序号 (小的在前; 同值按键名字典序稳定排序), 替代原先的硬编码键顺序
/// - `source`: 来源标识 (内置 / 插件名), 供诊断与"同名裁决"展示; 不参与拼接
struct PromptSectionMeta {
    int         order = 0;
    std::string source;
};

/// 附加段的只读视图 (拼接与诊断用; 引用随提示词对象有效)
struct AppendSectionView {
    std::string_view key;
    std::string_view text;
    int              order = 0;
    std::string_view source;
};

/// 提示词注册表
/// - 聚合系统提示词与各工具提示词, 便于定制、自更新与训练序列化
/// - 提示词文本全部定义在 [prompt.cpp]: 本头文件只声明成员与取值方式,
///   改文本不会牵连所有包含本头文件的编译单元
class AgentPrompt {
public:

    AgentPrompt();

    /// 系统提示词主体 —— **只放人设** (文本见 prompt.cpp)
    /// - 出厂内容 = 身份两行 + `## Working on Code` (代码任务的工作方式) + `## Response Style`
    /// - 主程序约定 (上下文状态标记说明 / 会话路径) 与通用作业准则不在这里: 它们是
    ///   [appendSystemPrompts] 的内置段, 自定义人设时不必再补一遍
    /// - 其中可写会话级占位符 (`${work_dir}` / `${temp_dir}` / `${session_id}`),
    ///   拼接系统消息时按会话替换 (见 [renderVars] 与 AgentContext::buildSystemPrompt)
    /// - `${work_dir}` 取会话工作目录 (不含 worktree 绑定), `${temp_dir}` 取会话临时目录
    std::string systemPrompt;

    /// 附加系统提示词表 (通用扩展点)
    /// - 键以 `agentxx.` 开头的是内置段, 插件写的键以 `plugin.` 开头
    /// - 出厂内置段 (见 [isBuiltinSectionKey]):
    ///   `agentxx.runtime` / `agentxx.workdir` / `agentxx.behavior` —— 主程序约定与通用准则,
    ///   自定义 `systemPrompt` 时照样拼接 (未设 order: 与插件段一起按键名排序)
    /// - 插件通过 prompt iface 的 `appendSystemPrompts` 对象以键值形式注入/更新，卸载时按备份恢复
    /// - 最终 system 消息由 `systemPrompt` + 按键字典序拼接的附加段 + `appendSystemMessage`
    /// (skill/memory 动态) 组成
    /// - 为空时不占位，避免无对应工具时误导模型
    /// - 取值同样可写会话级占位符, 与 `systemPrompt` 一起替换
    /// - 段落的元数据 (order/source) 见 [appendSystemPromptMeta]; 未登记的键按
    ///   order=0 处理
    std::map<std::string, std::string, std::less<>> appendSystemPrompts;

    /// 附加段元数据表 (键与 [appendSystemPrompts] 一致)
    std::map<std::string, PromptSectionMeta, std::less<>> appendSystemPromptMeta;

    /// 附加段键的命名约定
    /// - 内置段 (主程序写): 以 `agentxx.` 开头
    /// - 插件段 (插件经 prompt 接口表或插件根配置写): 以 `plugin.` 开头
    /// - `agentxx.protect.*` 是框架保留段, 两种都不是
    inline static constexpr std::string_view kBuiltinSectionPrefix = "agentxx.";
    inline static constexpr std::string_view kPluginSectionPrefix  = "plugin.";

    /// 内置附加段的键
    /// - 键名以 `agentxx.` 开头是内置段的保留前缀 (见 [isBuiltinSectionKey])
    /// - 出厂时就写在 [appendSystemPrompts] 里, 不单独设 order/source
    /// - `agentxx.runtime`: 主程序运行时、上下文上限与上下文状态标记说明 (`Agent Runtime` +
    ///   `Context Markers`)
    /// - `agentxx.workdir`: 会话工作目录与临时目录约定 (含路径占位符)
    /// - `agentxx.behavior`: 通用作业准则 (与具体代码任务无关的条目)
    inline static constexpr std::string_view kSectionRuntime  = "agentxx.runtime";
    inline static constexpr std::string_view kSectionWorkDir  = "agentxx.workdir";
    inline static constexpr std::string_view kSectionBehavior = "agentxx.behavior";

    /// 该附加段键是否为内置段 (键名以 `agentxx.` 开头, 且不在 `agentxx.protect.*` 保留段)
    /// - 只判断键名约定, 不限制谁能写: 配置与训练补丁走自己的入口
    /// - 插件不能写内置段, 键不是 `plugin.` 开头时插件写入入口会拒绝
    /// - 训练补丁与字符级变异按它跳过内置段: 约定文本被改写就没有意义了
    ///
    /// - `args`:
    ///     - [key] 附加段键
    ///
    /// - `return` true = 内置段保留键
    static bool isBuiltinSectionKey(std::string_view key) noexcept;

    /// 该附加段键是否为插件段 (键名以 `plugin.` 开头)
    /// - 插件写入附加段时只接受这类键: prompt 接口表与插件根配置的 `prompt.append` 都查它
    ///
    /// - `args`:
    ///     - [key] 附加段键
    ///
    /// - `return` true = 插件段键
    static bool isPluginSectionKey(std::string_view key) noexcept;

    /// 写入/更新一个附加段 (正文 + 元数据; 同键覆盖)
    /// - `args`: [key] 段落键 / [text] 正文 / [order] 排序号 / [source] 来源标识
    void setAppendSection(
        std::string_view key,
        std::string      text,
        int              order  = 0,
        std::string_view source = {}
    );

    /// 删除一个附加段 (正文与元数据一起删除; 不存在时返回 false)
    bool removeAppendSection(std::string_view key);

    /// 已存在的附加段键列表 (按键名升序; 供诊断/测试)
    std::vector<std::string> appendSectionKeys() const;

    /// 按 order 升序 (同 order 按键名) 返回非空段落视图
    std::vector<AppendSectionView> orderedAppendSections() const;

    /// git worktree 模式的系统提示词段
    /// - CodeAgent 初始化时 (配置启用 worktree 时) 追加到 `appendSystemPrompts["agentxx.git_worktree"]`
    std::string kGitWorktreePrompt;

    /// 上下文压缩总结模板 (供上下文压缩中间件使用, 不拼入常规系统提示词)
    std::string summarizePrompt;

    /// 工具提示词表: key 为工具名, 值为该工具的 depict/args 提示词覆写
    std::map<std::string, ToolPrompt, std::less<>> toolPrompt;

    /// 会话级占位符 token (写在提示词文本中, 由 [renderVars] 替换)
    /// - 用 `${...}` 形式与本项目配置变量展开风格保持一致
    inline static constexpr std::string_view kVarWorkDir   = "${work_dir}";
    inline static constexpr std::string_view kVarTempDir   = "${temp_dir}";
    inline static constexpr std::string_view kVarSessionId = "${session_id}";
    inline static constexpr std::string_view kVarPlatform  = "${platform}";

    /// 替换提示词文本中的会话级占位符
    /// - 只做固定 token 的纯文本替换, 不按 fmt 模板解析: 自定义提示词里出现
    ///   未配对的 `{` `}` (如 JSON 片段/路径) 时不会抛异常
    /// - 取值取不到 (空串) 时替换为 `unknown`, 不留 token: 让模型看到信息缺失,
    ///   也不会把空目录名写进提示词
    ///
    /// - `args`:
    ///     - [text] 待替换的提示词文本 (可含多个 token)
    ///     - [vars] 会话级取值
    ///
    /// - `return` 替换后的文本 (无 token 时内容不变)
    static std::string renderVars(std::string_view text, const PromptSessionVars& vars);

    // ----- 训练序列化辅助 -----
    // 将整个 AgentPrompt (含 toolPrompt) 序列化为 JSON, 供训练保存/加载。

    utilxx_base::Json toJson() const;

    /// 用 JSON 整体覆写当前提示词 (JSON 中缺失的字段保持不变)
    void fromJson(const utilxx_base::Json& j);

    /// 按补丁合并: 仅覆写 JSON 中出现的字段, 未出现的字段保持原样
    /// - toolPrompt 中已有工具: 仅覆写 JSON 中出现的 depict/args 子字段
    /// - toolPrompt 中尚无的工具: 插入新条目
    void mergeFromJson(const utilxx_base::Json& j);

    /// 计算整个提示词的哈希, 用于训练种群去重
    size_t promptHash() const;
};

} // namespace agent
} // namespace agentxx
