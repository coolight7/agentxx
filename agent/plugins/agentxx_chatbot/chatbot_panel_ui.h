#pragma once

/// 侧边栏「机器人」栏的渲染 (快照 → 界面描述层组件)
///
/// 只做组件生成, 不碰主程序接口: client 插件入口 (chatbot_client.cpp) 解析出
/// [PanelSnapshot] 后调 [panelItemsOf], 再把结果当成面板内容推给主程序。
/// 因此本文件可以编进测试直接断言组件树 (见 `chatbot_core` 模块)。
#include "chatbot_panel.h"

#include <pluginxx/ui/item.h>

#include <vector>

namespace agentxx {
namespace chatbot {

/// 面板组件树
///
/// 内容顺序: 会话列表 (主体) → 人设信息 → 账号状态 / 收发计数。
/// 没有收到过任何快照 (agent 侧插件没加载 / 还没连上) 时给一行提示。
std::vector<pluginxx::ui::ItemPtr> panelItemsOf(const PanelSnapshot& snapshot);

} // namespace chatbot
} // namespace agentxx
