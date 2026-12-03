#pragma once

#include "agentxx/agent/io/agent_io_transport.h"
#include "utilxx_base/json.h"
#include <expected>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

/// 输入 JSON 解析失败的原因
///
/// 分开"JSON 语法错误"与其他参数问题: 调用方通常把前者映射成"格式错误"类错误码,
/// 后者映射成"参数非法"类错误码; 只看错误文本猜是哪一类不可靠。
struct UserInputError {
    /// true = JSON 语法错误; false = 结构/取值不合法
    bool        badJson = false;
    /// 给人看的说明 (含具体字段与限额, 可直接转给调用方)
    std::string message;
};

/// 把一条输入 JSON 解析成 wire 输入 (`WireUserInput`) 的正文部分
///
/// 输入形态 (CLI / FFI / 插件共用同一份):
/// ```json
/// {
///   "text": "……",
///   "attachments": [{"type":"image","displayName":"a.png","pathOrUrl":"D:/a.png"}],
///   "model": "gpt-4o",
///   "delivery": "next-turn"
/// }
/// ```
///
/// 只填 `text` / `attachments` / `model` / `delivery` 四项: 会话、请求序号、等待
/// 应答这类"这条输入属于谁"的信息由调用方补齐 —— 同一条输入 JSON 在不同通道里
/// 属于不同会话, 不该由解析函数决定。
///
/// 校验顺序 (与历史 FFI 行为一致):
/// 1. 必须是合法 JSON 对象;
/// 2. `attachments` 若非空必须是数组;
/// 3. `text` 与 `attachments` 至少一个非空;
/// 4. 附件条数不超过 [kMaxAttachmentsPerMessage];
/// 5. 单个附件不超过该类型的大小上限。
///
/// - `args`:
///     - [inputJson] 输入 JSON 文本 (空串按"缺少内容"处理)
///
/// - `return` 成功给 wire 输入; 失败给可读原因
std::expected<WireUserInput, UserInputError> parseUserInputJson(std::string_view inputJson);

/// 同上, 直接接受已解析的 JSON 对象
///
/// 调用方本来就拿着 Json 时用它, 免得为了复用校验再 dump 一次 (大附件时
/// 多一份完整拷贝)。校验顺序与语义与 [parseUserInputJson] 完全一致
/// (标量赋值是拷贝, 不改动传入的对象)。
std::expected<WireUserInput, UserInputError>
    parseUserInputJsonValue(const utilxx_base::Json& inputJson);

/// 由已分开的字段组装 wire 输入 (具名 FFI 入口用, 完全不经过 JSON)
///
/// 校验与 [parseUserInputJson] 同一份实现: 第 3~5 步 (内容非空 / 附件条数 / 单附件
/// 大小) 一样不少; 只是 JSON 那两步由调用方负责 (typed 入口的字段来自结构体,
/// 附件仍是 JSON 数组文本, 因为它本身是可变形状)。
///
/// - `args`:
///     - [text] / [model] / [delivery] 直接写给 wire 输入 (空 = 不填)
///     - [attachments] 已解析好的附件列表
/// - `return` 成功给 wire 输入的正文; 失败给可读原因
std::expected<WireUserInput, UserInputError> buildUserInput(
    std::string_view              text,
    std::string_view              model,
    std::string_view              delivery,
    std::vector<MediaAttachment>  attachments
);

} // namespace agent
} // namespace agentxx
