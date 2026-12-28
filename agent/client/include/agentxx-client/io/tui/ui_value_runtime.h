#pragma once

/// 每帧值在终端的求值
///
/// 文档里的值位置写成 `{"kind": …}` 节点时，解析结果只保留节点原文，放在
/// `pluginxx::ui::Item::valueNodes` 里，字段仍是声明的字面量。绘制前把这一帧的值
/// 算出来写回字段，再走既有渲染，因此渲染代码不需要知道节点。
///
/// 求值本身在共享库的 `pluginxx::ui::FrameValueRuntime` 里，见 pluginxx/ui/frame_runtime.h：
/// 节点缓存、时间基准、写回字段与淘汰规则都在那里；这里只给终端一份共用实例与时钟。
///
/// 终端特有的约定：
/// - `source` 节点在终端取不到值: 客户端没有广播缓存，广播变化由 agent 端重新求值
///   后把整份文档推下来。因此按节点自己的 `fallback` 求值，值不随时间变化；
/// - 只在界面线程调用，渲染与绘制都在界面线程。
#include "pluginxx/ui/frame_runtime.h"

#include <cstdint>

namespace agentxx {
namespace client {

/// 终端里所有界面共用一份：节点原文相同的两处写法取到相同的值，`smooth` 也就共用
/// 同一份上一次输出。文档结构变化后不再出现的节点在一段时间后丢掉。
using UiValueRuntime = pluginxx::ui::FrameValueRuntime;

/// 终端共用的求值状态
UiValueRuntime& uiValueRuntime();

/// 当前时刻，单位毫秒，从程序启动算起，只用于求每帧值
int64_t uiFrameNowMs();

} // namespace client
} // namespace agentxx
