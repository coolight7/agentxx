#pragma once

#include "agentxx/base/subagent_inherit.h"
#include "utilxx_base/json.h"
#include <optional>
#include <string>

namespace agentxx {
namespace base {

/// 一次子代理任务的参数 (委派请求与后台任务提交共用这一份字段定义)
///
/// - 委派请求: `events::SubagentBatchItem` 直接是它的别名, 带 `async` 标记是否后台提交;
/// - 后台任务: `agentxx::agent::AsyncWorkSpec` 继承它, 再加队列 / 时限 / 回调等提交参数;
/// - 两处旧结构的重名字段合并到这里, 新加字段只需改这一处
struct SubagentTask {
    /// 目标子代理名 (同时是任务显示名)
    std::string name;

    /// 系统提示词 (空 = 用子代理默认)
    std::string systemPrompt;

    /// 派给子代理的任务消息 (user role)
    std::string message;

    /// 结构化消息原样转发 (可选): 提供时作为子代理初始上下文 (可含 system),
    /// 与 message 二选一 (messages 优先); 用于同上下文压缩等需要完整消息前缀的场景
    std::optional<utilxx_base::Json> messages;

    /// 同上下文模式: 子代理运行在指定会话 (可选; 空 = 独立子代理会话)
    /// - 指定时与父会话共用模型与消息前缀 (三者共同保证命中 provider 缓存)
    std::string sessionId;

    /// 续跑已有子代理会话 (可选; 空 = 新建独立子代理会话)
    /// - 传上次结果里返回的子代理会话 id: 从会话存储恢复该会话的历史, 只追加本次 message
    /// - 仅创建者开启会话存储时可用; 目标会话不存在时返回错误
    std::string resumeSessionId;

    /// 工具策略 (可选 json 数组; 缺省 = 子代理默认全部工具):
    /// - `[]`: 无工具
    /// - `["*"]`: 全部继承父 agent 的工具 (派生时解析为父工具名白名单)
    /// - `["name1", ...]`: 仅保留列表中的工具
    std::optional<utilxx_base::Json> tools;

    /// 子代理上下文压缩 (summarization) 中间件开关 (可选)
    /// - 缺省: 继承派生配置的默认 (即父配置拷贝)
    /// - false: 显式禁用 (压缩子代理必须禁用, 避免对原样转发的前缀二次压缩)
    std::optional<bool> enableSummarization;

    /// 同上下文运行: 保留调用方给出的 system 消息 (不按子代理自身配置重建)
    /// - 用于"复用父会话可缓存前缀"的场景 (上下文压缩)
    bool keepProvidedSystemMessage = false;

    /// 同上下文运行: 继承父会话上一次请求的工具定义 (只用于保持请求前缀一致)
    bool inheritRequestTools = false;

    /// 本次运行不执行工具: 模型若仍返回 tool_calls, 先回一条"不可调用"的工具结果
    /// 再继续一轮 (工具定义仍在请求里, 只为前缀一致)
    bool toolExecutionDisabled = false;

    /// 从父配置继承哪些重量级资源 (插件 / MCP / Skill / Memory / RAG)
    /// - 缺省全关 = 轻量子代理 (只带内置 / 中间件工具)
    /// - `agentxx_agent_run` 建的 agent 会话写 full(): 与主会话同一套工具
    SubagentInherit inherit{};

    /// 任务结果标识: 写回到父 toolcall 的 tool_call_id 或自定义 id;
    /// 为空时按任务序号 (1-based) 默认编号
    std::string resultId;

    /// 后台任务标记 (委托请求的内部传输字段, 模型侧没有这个参数):
    /// - true: 提交为一个 async work, 立即返回 asyncId, 结果经事件回到父会话
    /// - false: 同步等待它跑完 (内部直调路径, 如上下文压缩)
    /// - 后台任务提交时这个字段不用 (能提交就一定是异步)
    bool async = false;

    /// 结果事件名 (可选; 空 = 固定 `agentxx.agent.async.done`)
    /// - 仅内部直调用法需要单独一份事件名时使用; 模型侧统一用固定名 + `asyncId` 区分
    std::string eventName;
};

} // namespace base

namespace agent {

using base::SubagentTask;

} // namespace agent
} // namespace agentxx
