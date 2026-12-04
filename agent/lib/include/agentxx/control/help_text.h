/// `/help`: 分类的使用说明
///
/// 三种读法:
/// - `GET /help` 先给一页目录 (应用、进程、可用主题);
/// - `GET /help?topic=<名字>` 只给那一节;
/// - `GET /help?topic=all` 全部输出, 便于一次抓下来存成笔记。
///
/// 文本是纯 ASCII 布局 + 中文说明: 终端、浏览器、curl 都能直接读。首几行是
/// `key: value`, 程序可以先读这几行判断"这是什么、什么版本", 再决定读哪一节。
#pragma once

#include "agentxx/control/command_registry.h"
#include "agentxx/control/info.h"
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace control {

/// `/help` 的输入: `/info` 的字段 + 命令表 (命令表为空时只输出固定说明)
struct HelpInputs {
    InfoInputs             info;
    const CommandRegistry* commands = nullptr;
};

/// 主题名 (顺序即目录顺序):
/// `http` / `info` / `cli` / `mcp` / `deeplink` / `commands`
/// - `http` 里有「HTTP /cli 接口」一段; `cli` 讲命令行程序本身
std::vector<std::string_view> helpTopics();

/// 主题是否存在 (`all` 也算存在)
bool isHelpTopic(std::string_view topic);

/// 目录页
std::string helpOverview(const HelpInputs& inputs);

/// 某一节 (`http` / `info` / `cli` / `mcp` / `deeplink` / `commands` / `all`)
/// - 未知主题返回空串, 调用方据此回 404 并列出 helpTopics()
std::string helpTopic(const HelpInputs& inputs, std::string_view topic);

} // namespace control
} // namespace agentxx
