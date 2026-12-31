// 本文件由 tools/gen_ui.dart 生成，请勿手工修改。
// 定义来源：schema/ui.def.json / schema/kit.def.json；扩展 kit 定义：agent/schema/agentxx-ui-kit.def.json + agent/schema/agentxx-ui-blocks.def.json
#pragma once

// kit：共享便捷组件。只加载、不含逻辑；客户端专属块的模板在展开时会解析成块。
// 参数用 utilxx_base::Json 传（对象），键即组件参数名：
//   agentxx::ui::kit::listRow({{"title", "切歌次数"}, {"trailing", "3"}})
// 传 env（客户端能力摘要）时按目标选择更合适的变体；不传 env 时产出中立描述，
// 由客户端的 adapt() 决定最终形态。

#include <pluginxx/ui/item.h>
#include <pluginxx/ui/kit_runtime.h>

#include <utilxx_base/json.h>

#include <cstddef>
#include <map>
#include <string>
#include <string_view>

// 客户端专属块的定义与安装（本文件里的模板要用到它们）
#include "agentxx_ui_blocks.g.h"

namespace agentxx {
namespace ui {
namespace kit {

/// kit 版本
inline constexpr int kKitVersion = 2;

/// 组件模板（键 = 组件名，值是 {variants, params} 的 JSON 文本）
inline pluginxx::ui::Json kitTemplate(const std::string_view name) {
    static const std::map<std::string_view, std::string_view> kTable = {
        {"title",
         R"KIT({"variants":[{"template":{"kind":"Text","text":"$text","type":"title"}}],"params":{"text":null}})KIT"},
        {"hint",
         R"KIT({"variants":[{"template":{"kind":"Text","text":"$text","type":"caption","color":"hint"}}],"params":{"text":null}})KIT"},
        {"text",
         R"KIT({"variants":[{"template":{"kind":"Text","text":"$text","color":"$color","mono":"$mono"}}],"params":{"text":null,"color":"normal","mono":false}})KIT"},
        {"badge",
         R"KIT({"variants":[{"template":{"kind":"Badge","text":"$text","color":"$color"}}],"params":{"text":null,"color":"accent"}})KIT"},
        {"icon",
         R"KIT({"variants":[{"requires":["Icon"],"template":{"kind":"Icon","name":"$name","glyph":"$glyph","size":"$size","color":"$color"}},{"template":{"kind":"Text","text":"$glyph","mono":true,"color":"$color"}}],"params":{"name":null,"glyph":null,"size":null,"color":"normal"}})KIT"},
        {"gap",
         R"KIT({"variants":[{"template":{"kind":"Gap","size":"$size"}}],"params":{"size":null}})KIT"},
        {"divider",
         R"KIT({"variants":[{"template":{"kind":"Divider"}}],"params":{}})KIT"},
        {"button",
         R"KIT({"variants":[{"template":{"kind":"Button","label":"$label","variant":"$variant","highlight":"$highlight","icon":"$icon","glyph":"$glyph","color":"$color","size":"$size","disabled":"$disabled","action":"$action"}}],"params":{"label":null,"variant":"normal","highlight":false,"icon":null,"glyph":null,"color":null,"size":null,"disabled":false,"action":null}})KIT"},
        {"themeScope",
         R"KIT({"variants":[{"requires":["ThemeScope"],"template":{"kind":"ThemeScope","data":"$data","child":"$child"}},{"template":"$child"}],"params":{"child":null,"data":null}})KIT"},
        {"actionsRow",
         R"KIT({"variants":[{"template":{"kind":"Row","gap":12,"children":{"$map":"buttons","wrap":{"kind":"Expanded","child":"$item"}}}}],"params":{"buttons":null}})KIT"},
        {"card",
         R"KIT({"variants":[{"template":{"kind":"Block","title":"$title","variant":"$variant","padding":"$padding","margin":"$margin","child":"$child"}}],"params":{"title":null,"variant":"card","padding":{"horizontal":8,"vertical":4},"margin":null,"child":null}})KIT"},
        {"listRow",
         R"KIT({"variants":[{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"action":"$action","child":{"kind":"Row","gap":8,"cross":"center","children":[{"kind":"Expanded","child":{"kind":"Column","gap":4,"children":[{"kind":"Text","text":"$title"},{"$require":"subtitle","kind":"Text","text":"$subtitle","type":"caption","color":"hint"}]}},{"$require":"trailing","kind":"Text","text":"$trailing","color":"hint"}]}}}],"params":{"title":null,"subtitle":null,"trailing":null,"action":null}})KIT"},
        {"section",
         R"KIT({"variants":[{"template":{"kind":"Column","gap":8,"children":[{"kind":"Text","text":"$title","type":"title"},{"kind":"Column","children":"$rows"}]}}],"params":{"title":null,"rows":null}})KIT"},
        {"kv",
         R"KIT({"variants":[{"template":{"kind":"KV","pairs":"$pairs","sep":"$sep","keyWidth":"auto"}}],"params":{"pairs":null,"sep":null}})KIT"},
        {"table",
         R"KIT({"variants":[{"template":{"kind":"Table","header":"$header","columns":"$columns","rows":"$rows"}}],"params":{"columns":null,"rows":null,"header":true}})KIT"},
        {"tree",
         R"KIT({"variants":[{"template":{"kind":"Tree","connector":"$connector","nodes":"$nodes"}}],"params":{"nodes":null,"connector":true}})KIT"},
        {"listItem",
         R"KIT({"variants":[{"template":{"id":"$id","title":"$title","subtitle":"$subtitle","trailing":"$trailing","image":"$image","icon":"$icon","color":"$color","selected":"$selected","action":"$action"}}],"params":{"id":null,"title":null,"subtitle":null,"trailing":null,"image":null,"icon":null,"color":"normal","selected":false,"action":null}})KIT"},
        {"menuItem",
         R"KIT({"variants":[{"template":{"title":"$title","icon":"$icon","action":"$action"}}],"params":{"title":null,"icon":null,"action":null}})KIT"},
        {"sparkline",
         R"KIT({"variants":[{"template":{"kind":"Sparkline","data":"$data","height":"$height","glyphStyle":"$glyphStyle","showLast":"$showLast","color":"$color"}}],"params":{"data":null,"height":1,"glyphStyle":"block","showLast":true,"color":"accent"}})KIT"},
        {"progressRow",
         R"KIT({"variants":[{"template":{"kind":"Row","gap":8,"cross":"center","children":[{"$require":"label","kind":"Text","text":"$label"},{"kind":"Expanded","child":{"kind":"Progress","value":"$value","total":"$total","unit":"$unit"}}]}}],"params":{"label":null,"value":null,"total":100,"unit":"%"}})KIT"},
        {"slot",
         R"KIT({"variants":[{"template":{"kind":"UISlot","slot":"$slot","args":"$args","fallback":"$fallback"}}],"params":{"slot":null,"args":null,"fallback":null}})KIT"},
        {"textVar",
         R"KIT({"variants":[{"template":{"kind":"Text","text":"$text","color":"$color"}}],"params":{"text":null,"color":"normal"}})KIT"},
        {"varValue",
         R"KIT({"variants":[{"template":{"var":"$name","default":"$fallback","unit":"$unit"}}],"params":{"name":null,"fallback":null,"unit":null}})KIT"},
        {"toolCallRow",
         R"KIT({"variants":[{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"action":"$action","child":{"kind":"Row","gap":8,"cross":"center","children":[{"kind":"Expanded","child":{"kind":"Column","gap":4,"children":[{"kind":"Text","text":"$name"},{"$require":"depict","kind":"Text","text":"$depict","type":"caption","color":"hint"}]}},{"$require":"status","kind":"Badge","text":"$status","color":"$statusColor"}]}}}],"params":{"name":null,"depict":null,"status":null,"statusColor":"hint","action":null}})KIT"},
        {"thinkingBlock",
         R"KIT({"variants":[{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"$require":"label","kind":"Text","text":"$label","type":"caption","color":"hint"},{"kind":"Text","text":"$content","color":"thinking"}]}}}],"params":{"content":null,"label":null}})KIT"},
        {"sessionStats",
         R"KIT({"variants":[{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"$require":"title","kind":"Text","text":"$title","type":"title"},{"kind":"Table","header":true,"columns":"$columns","rows":"$rows"}]}}}],"params":{"title":null,"columns":null,"rows":null}})KIT"},
        {"pathDiffRow",
         R"KIT({"variants":[{"requires":["agentxx.Diff"],"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"$require":"title","kind":"Text","text":"$title","type":"caption","color":"hint","mono":true},{"kind":"agentxx.Diff","path":"$path","oldStr":"$oldStr","newStr":"$newStr"}]}}},{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"kind":"Text","text":"$path","type":"caption","color":"hint","mono":true},{"kind":"Text","text":"${oldStr}\n${newStr}","mono":true}]}}}],"params":{"path":null,"oldStr":null,"newStr":null,"title":null}})KIT"},
        {"diagramBlock",
         R"KIT({"variants":[{"requires":["agentxx.Diagram"],"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"$require":"title","kind":"Text","text":"$title","type":"caption","color":"hint"},{"kind":"agentxx.Diagram","mermaid":"$mermaid"}]}}},{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Text","text":"$mermaid","mono":true,"color":"hint"}}}],"params":{"mermaid":null,"title":null}})KIT"},
        {"interruptRow",
         R"KIT({"variants":[{"template":{"kind":"Row","gap":8,"main":"end","children":[{"kind":"Expanded","child":{"kind":"Button","label":"$confirmLabel","variant":"normal","action":"$confirmAction"}},{"kind":"Expanded","child":{"kind":"Button","label":"$cancelLabel","variant":"simple","action":"$cancelAction"}}]}}],"params":{"confirmLabel":null,"cancelLabel":null,"confirmAction":"__submit","cancelAction":"__cancel"}})KIT"},
    };
    const auto it = kTable.find(name);
    if (it == kTable.end()) {
        return pluginxx::ui::Json::object();
    }
    return pluginxx::ui::Json::parse(it->second);
}

/// 按格换算成 u（count 列），env 为空时用库默认格大小
inline double cols(const int count, const pluginxx::ui::Capabilities* env = nullptr) {
    return static_cast<double>(count) *
           (env != nullptr ? env->cell.width : pluginxx::ui::gen::kDefaultCellWidth);
}
/// 按格换算成 u（count 行），env 为空时用库默认格大小
inline double rows(const int count, const pluginxx::ui::Capabilities* env = nullptr) {
    return static_cast<double>(count) *
           (env != nullptr ? env->cell.height : pluginxx::ui::gen::kDefaultCellHeight);
}

/// kit 组件（参数说明见生成的 docs/kit.md）

/// 标题行
/// 参数：text(text, 必填)
inline pluginxx::ui::ItemPtr title(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("title", params, env, &kitTemplate);
}

/// 次要说明行
/// 参数：text(text, 必填)
inline pluginxx::ui::ItemPtr hint(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("hint", params, env, &kitTemplate);
}

/// 正文行
/// 参数：text(text, 必填)、color(color, 默认 normal)、mono(bool, 默认 false)
inline pluginxx::ui::ItemPtr text(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("text", params, env, &kitTemplate);
}

/// 状态小标签
/// 参数：text(text, 必填)、color(color, 默认 accent)
inline pluginxx::ui::ItemPtr badge(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("badge", params, env, &kitTemplate);
}

/// 图标（目标不支持 Icon 时退化成 glyph 文本）
/// 参数：name(string)、glyph(string)、size(size)、color(color, 默认 normal)
inline pluginxx::ui::ItemPtr icon(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("icon", params, env, &kitTemplate);
}

/// 竖直留白（缺省用客户端默认行距）
/// 参数：size(size, 默认 gap)
inline pluginxx::ui::ItemPtr gap(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("gap", params, env, &kitTemplate);
}

/// 分隔线
/// 参数：
inline pluginxx::ui::ItemPtr divider(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("divider", params, env, &kitTemplate);
}

/// 按钮（不写 label 就是纯图标按钮，图标与文字都没有时用 glyph 当文字；color 定内容色，会盖住选中 / 禁用态）
/// 参数：label(text)、variant(enum:buttonVariant, 默认 normal)、highlight(bool, 默认 false)、icon(string)、glyph(string)、color(color)、size(size)、disabled(bool, 默认 false)、action(action)
inline pluginxx::ui::ItemPtr button(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("button", params, env, &kitTemplate);
}

/// 子树样式作用域：包住一块内容，data 由客户端定义（例如本客户端自己的配色规格：文本 / 背景 / 按钮 / 蒙版 / 占位五组颜色）；客户端不支持时只给内容，样式不生效
/// 参数：child(item, 必填)、data(json, 必填)
inline pluginxx::ui::ItemPtr themeScope(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("themeScope", params, env, &kitTemplate);
}

/// 一排等宽按钮（按钮列表里的每一项占一等份）
/// 参数：buttons(items, 必填)
inline pluginxx::ui::ItemPtr actionsRow(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("actionsRow", params, env, &kitTemplate);
}

/// 内容块，覆盖基础 kit：终端卡片的留白更紧
/// 参数：title(text)、variant(string, 默认 card)、padding(edges, 默认 {horizontal: 8, vertical: 4})、margin(edges)、child(item)
inline pluginxx::ui::ItemPtr card(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("card", params, env, &kitTemplate);
}

/// 卡片里的一行，覆盖基础 kit：终端行更紧，右侧文字用说明色调
/// 参数：title(text, 必填)、subtitle(text)、trailing(text)、action(action)
inline pluginxx::ui::ItemPtr listRow(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("listRow", params, env, &kitTemplate);
}

/// 小节标题 + 若干行
/// 参数：title(text, 必填)、rows(items, 必填)
inline pluginxx::ui::ItemPtr section(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("section", params, env, &kitTemplate);
}

/// 键值块（键列按最长键自适应）
/// 参数：pairs(pairs, 必填)、sep(string)
inline pluginxx::ui::ItemPtr kv(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("kv", params, env, &kitTemplate);
}

/// 表格（未指定的列宽由客户端自动分配）
/// 参数：columns(columns, 必填)、rows(rows)、header(bool, 默认 true)
inline pluginxx::ui::ItemPtr table(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("table", params, env, &kitTemplate);
}

/// 层级列表
/// 参数：nodes(nodes, 必填)、connector(bool, 默认 true)
inline pluginxx::ui::ItemPtr tree(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("tree", params, env, &kitTemplate);
}

/// 列表项（数据对象，给 ListViewBase / ListView 的 items 用）
/// 参数：id(string)、title(text, 必填)、subtitle(text)、trailing(text)、image(string)、icon(string)、color(color, 默认 normal)、selected(bool, 默认 false)、action(action)
inline utilxx_base::Json listItem(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKitJson("listItem", params, env, &kitTemplate);
}

/// 菜单项（数据对象，给 ListView 的 menu / itemMenu 用）
/// 参数：title(text, 必填)、icon(string)、action(action)
inline utilxx_base::Json menuItem(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKitJson("menuItem", params, env, &kitTemplate);
}

/// 迷你趋势图
/// 参数：data(numbers, 必填)、height(int, 默认 1)、glyphStyle(enum:sparkStyle, 默认 block)、showLast(bool, 默认 true)、color(color, 默认 accent)
inline pluginxx::ui::ItemPtr sparkline(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("sparkline", params, env, &kitTemplate);
}

/// 一行进度，覆盖基础 kit：agentxx 默认按百分比显示数值
/// 参数：label(text)、value(float, 必填)、total(float, 默认 100)、unit(string, 默认 %)
inline pluginxx::ui::ItemPtr progressRow(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("progressRow", params, env, &kitTemplate);
}

/// 在这里渲染一个插槽的内容（应用预留的或插件声明的）；没写 fallback 时不占位
/// 参数：slot(string, 必填)、args(json)、fallback(item)
inline pluginxx::ui::ItemPtr slot(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("slot", params, env, &kitTemplate);
}

/// 一段带变量的文本（字符串里的 {变量 id} 由客户端绑定）
/// 参数：text(text, 必填)、color(color, 默认 normal)
inline pluginxx::ui::ItemPtr textVar(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("textVar", params, env, &kitTemplate);
}

/// 把某个变量绑定成值（`{"var": …}`），可用在尺寸 / 进度 / 开关等值位置
/// 参数：name(string, 必填)、fallback(json)、unit(string)
inline pluginxx::ui::ItemPtr varValue(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("varValue", params, env, &kitTemplate);
}

/// 工具调用行：工具名 + 一行摘要 + 可选状态标签
/// 参数：name(text, 必填)、depict(text)、status(text)、statusColor(color, 默认 hint)、action(action)
inline pluginxx::ui::ItemPtr toolCallRow(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("toolCallRow", params, env, &kitTemplate);
}

/// 思考 / 说明段落：可选小标题 + 次要色调的正文
/// 参数：content(text, 必填)、label(text)
inline pluginxx::ui::ItemPtr thinkingBlock(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("thinkingBlock", params, env, &kitTemplate);
}

/// 统计表：可选标题 + 表格，列宽由客户端自动分配
/// 参数：title(text)、columns(columns, 必填)、rows(rows, 必填)
inline pluginxx::ui::ItemPtr sessionStats(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("sessionStats", params, env, &kitTemplate);
}

/// 路径差异：可选标题 + 差异对比，目标不支持 `agentxx.Diff` 时退化成等宽文本
/// 参数：path(string, 必填)、oldStr(string, 必填)、newStr(string, 必填)、title(text)
inline pluginxx::ui::ItemPtr pathDiffRow(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("pathDiffRow", params, env, &kitTemplate);
}

/// 状态图：可选标题 + mermaid 描述，目标不支持 `agentxx.Diagram` 时退化成等宽源码
/// 参数：mermaid(string, 必填)、title(text)
inline pluginxx::ui::ItemPtr diagramBlock(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("diagramBlock", params, env, &kitTemplate);
}

/// 确认 / 取消行，动作名缺省用中断域内约定：__submit / __cancel
/// 参数：confirmLabel(text, 必填)、cancelLabel(text, 必填)、confirmAction(action, 默认 __submit)、cancelAction(action, 默认 __cancel)
inline pluginxx::ui::ItemPtr interruptRow(
    const pluginxx::ui::Json& params = pluginxx::ui::Json::object(),
    const pluginxx::ui::Capabilities* env = nullptr
) {
    return pluginxx::ui::detail::expandKit("interruptRow", params, env, &kitTemplate);
}

} // namespace kit
} // namespace ui
} // namespace agentxx
