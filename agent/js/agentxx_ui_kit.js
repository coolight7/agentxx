// 本文件由 tools/gen_ui.dart 生成，请勿手工修改。
// 定义来源：schema/ui.def.json / schema/kit.def.json；扩展 kit 定义：agent/schema/agentxx-ui-kit.def.json + agent/schema/agentxx-ui-blocks.def.json
// kit（JS 插件用）：随插件目录分发，脚本里直接用全局 pluginxx.ui.kit。
//   const kit = pluginxx.ui.kit;
//   const row = kit.listRow({ title: '切歌次数', trailing: '3' }, env);
(function (global) {
  'use strict';
  var root = global.pluginxx || (global.pluginxx = {});
  var ui = root.ui || (root.ui = {});
  var kit = ui.kit || (ui.kit = {});
  // 版本常量：由生成器从同一份定义写入（kit 定义 + ui.def.json）
  kit.kitVersion = 2;
  kit.apiVersion = 6;
  kit.defaultGap = 12;
  kit.cell = { width: 8, height: 20 };

  // 组件模板：变体数组 + 参数默认值（一个组件一行）
  var TEMPLATES = {
    "title": {"variants":[{"template":{"kind":"Text","text":"$text","type":"title"}}],"params":{"text":null}},
    "hint": {"variants":[{"template":{"kind":"Text","text":"$text","type":"caption","color":"hint"}}],"params":{"text":null}},
    "text": {"variants":[{"template":{"kind":"Text","text":"$text","color":"$color","mono":"$mono"}}],"params":{"text":null,"color":"normal","mono":false}},
    "badge": {"variants":[{"template":{"kind":"Badge","text":"$text","color":"$color"}}],"params":{"text":null,"color":"accent"}},
    "icon": {"variants":[{"requires":["Icon"],"template":{"kind":"Icon","name":"$name","glyph":"$glyph","size":"$size","color":"$color"}},{"template":{"kind":"Text","text":"$glyph","mono":true,"color":"$color"}}],"params":{"name":null,"glyph":null,"size":null,"color":"normal"}},
    "gap": {"variants":[{"template":{"kind":"Gap","size":"$size"}}],"params":{"size":null}},
    "divider": {"variants":[{"template":{"kind":"Divider"}}],"params":{}},
    "button": {"variants":[{"template":{"kind":"Button","label":"$label","variant":"$variant","highlight":"$highlight","icon":"$icon","glyph":"$glyph","color":"$color","size":"$size","disabled":"$disabled","action":"$action"}}],"params":{"label":null,"variant":"normal","highlight":false,"icon":null,"glyph":null,"color":null,"size":null,"disabled":false,"action":null}},
    "themeScope": {"variants":[{"requires":["ThemeScope"],"template":{"kind":"ThemeScope","data":"$data","child":"$child"}},{"template":"$child"}],"params":{"child":null,"data":null}},
    "actionsRow": {"variants":[{"template":{"kind":"Row","gap":12,"children":{"$map":"buttons","wrap":{"kind":"Expanded","child":"$item"}}}}],"params":{"buttons":null}},
    "card": {"variants":[{"template":{"kind":"Block","title":"$title","variant":"$variant","padding":"$padding","margin":"$margin","child":"$child"}}],"params":{"title":null,"variant":"card","padding":{"horizontal":8,"vertical":4},"margin":null,"child":null}},
    "listRow": {"variants":[{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"action":"$action","child":{"kind":"Row","gap":8,"cross":"center","children":[{"kind":"Expanded","child":{"kind":"Column","gap":4,"children":[{"kind":"Text","text":"$title"},{"$require":"subtitle","kind":"Text","text":"$subtitle","type":"caption","color":"hint"}]}},{"$require":"trailing","kind":"Text","text":"$trailing","color":"hint"}]}}}],"params":{"title":null,"subtitle":null,"trailing":null,"action":null}},
    "section": {"variants":[{"template":{"kind":"Column","gap":8,"children":[{"kind":"Text","text":"$title","type":"title"},{"kind":"Column","children":"$rows"}]}}],"params":{"title":null,"rows":null}},
    "kv": {"variants":[{"template":{"kind":"KV","pairs":"$pairs","sep":"$sep","keyWidth":"auto"}}],"params":{"pairs":null,"sep":null}},
    "table": {"variants":[{"template":{"kind":"Table","header":"$header","columns":"$columns","rows":"$rows"}}],"params":{"columns":null,"rows":null,"header":true}},
    "tree": {"variants":[{"template":{"kind":"Tree","connector":"$connector","nodes":"$nodes"}}],"params":{"nodes":null,"connector":true}},
    "listItem": {"variants":[{"template":{"id":"$id","title":"$title","subtitle":"$subtitle","trailing":"$trailing","image":"$image","icon":"$icon","color":"$color","selected":"$selected","action":"$action"}}],"params":{"id":null,"title":null,"subtitle":null,"trailing":null,"image":null,"icon":null,"color":"normal","selected":false,"action":null}},
    "menuItem": {"variants":[{"template":{"title":"$title","icon":"$icon","action":"$action"}}],"params":{"title":null,"icon":null,"action":null}},
    "sparkline": {"variants":[{"template":{"kind":"Sparkline","data":"$data","height":"$height","glyphStyle":"$glyphStyle","showLast":"$showLast","color":"$color"}}],"params":{"data":null,"height":1,"glyphStyle":"block","showLast":true,"color":"accent"}},
    "progressRow": {"variants":[{"template":{"kind":"Row","gap":8,"cross":"center","children":[{"$require":"label","kind":"Text","text":"$label"},{"kind":"Expanded","child":{"kind":"Progress","value":"$value","total":"$total","unit":"$unit"}}]}}],"params":{"label":null,"value":null,"total":100,"unit":"%"}},
    "slot": {"variants":[{"template":{"kind":"UISlot","slot":"$slot","args":"$args","fallback":"$fallback"}}],"params":{"slot":null,"args":null,"fallback":null}},
    "textVar": {"variants":[{"template":{"kind":"Text","text":"$text","color":"$color"}}],"params":{"text":null,"color":"normal"}},
    "varValue": {"variants":[{"template":{"var":"$name","default":"$fallback","unit":"$unit"}}],"params":{"name":null,"fallback":null,"unit":null}},
    "toolCallRow": {"variants":[{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"action":"$action","child":{"kind":"Row","gap":8,"cross":"center","children":[{"kind":"Expanded","child":{"kind":"Column","gap":4,"children":[{"kind":"Text","text":"$name"},{"$require":"depict","kind":"Text","text":"$depict","type":"caption","color":"hint"}]}},{"$require":"status","kind":"Badge","text":"$status","color":"$statusColor"}]}}}],"params":{"name":null,"depict":null,"status":null,"statusColor":"hint","action":null}},
    "thinkingBlock": {"variants":[{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"$require":"label","kind":"Text","text":"$label","type":"caption","color":"hint"},{"kind":"Text","text":"$content","color":"thinking"}]}}}],"params":{"content":null,"label":null}},
    "sessionStats": {"variants":[{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"$require":"title","kind":"Text","text":"$title","type":"title"},{"kind":"Table","header":true,"columns":"$columns","rows":"$rows"}]}}}],"params":{"title":null,"columns":null,"rows":null}},
    "pathDiffRow": {"variants":[{"requires":["agentxx.Diff"],"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"$require":"title","kind":"Text","text":"$title","type":"caption","color":"hint","mono":true},{"kind":"agentxx.Diff","path":"$path","oldStr":"$oldStr","newStr":"$newStr"}]}}},{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"kind":"Text","text":"$path","type":"caption","color":"hint","mono":true},{"kind":"Text","text":"${oldStr}\n${newStr}","mono":true}]}}}],"params":{"path":null,"oldStr":null,"newStr":null,"title":null}},
    "diagramBlock": {"variants":[{"requires":["agentxx.Diagram"],"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Column","gap":4,"children":[{"$require":"title","kind":"Text","text":"$title","type":"caption","color":"hint"},{"kind":"agentxx.Diagram","mermaid":"$mermaid"}]}}},{"template":{"kind":"Block","variant":"inset","padding":{"horizontal":8,"vertical":4},"child":{"kind":"Text","text":"$mermaid","mono":true,"color":"hint"}}}],"params":{"mermaid":null,"title":null}},
    "interruptRow": {"variants":[{"template":{"kind":"Row","gap":8,"main":"end","children":[{"kind":"Expanded","child":{"kind":"Button","label":"$confirmLabel","variant":"normal","action":"$confirmAction"}},{"kind":"Expanded","child":{"kind":"Button","label":"$cancelLabel","variant":"simple","action":"$cancelAction"}}]}}],"params":{"confirmLabel":null,"cancelLabel":null,"confirmAction":"__submit","cancelAction":"__cancel"}}
  };

  function present(v) {
    if (v === undefined || v === null) return false;
    if (typeof v === 'string') return v.length > 0;
    return true;
  }

  function isEmpty(v) {
    if (!present(v)) return true;
    return Array.isArray(v) && v.length === 0;
  }

  function pickVariant(name, env) {
    var t = TEMPLATES[name];
    if (!t) return null;
    var variants = t.variants;
    // 目标未知（没有 env）：用第一个变体（插件作者认为最合适的那一个）
    if (!env) return variants.length ? variants[0].template : null;
    var fallback = null;
    for (var i = 0; i < variants.length; i++) {
      var need = variants[i].requires || [];
      if (need.length === 0) {
        if (fallback === null) fallback = variants[i];
        continue;
      }
      var ok = true;
      for (var j = 0; j < need.length; j++) {
        if (!env.blocks || env.blocks.indexOf(need[j]) < 0) { ok = false; break; }
      }
      if (ok) return variants[i].template;
    }
    var chosen = fallback !== null ? fallback : variants[0];
    return chosen ? chosen.template : null;
  }

  function stringify(v) {
    if (v === undefined || v === null) return '';
    if (typeof v === 'string') return v;
    if (typeof v === 'number' || typeof v === 'boolean') return String(v);
    return JSON.stringify(v);
  }

  function interpolate(text, values) {
    return text.replace(/\$\{([A-Za-z0-9_]+)\}/g, function (_, name) {
      return stringify(values[name]);
    });
  }

  function expandMap(node, values) {
    var out = [];
    if (node === null || typeof node !== 'object' || Array.isArray(node) || node.$map === undefined) {
      var single = expandNode(node, values);
      if (single !== undefined) out.push(single);
      return out;
    }
    var list = values[node.$map];
    if (!Array.isArray(list)) return out;
    // 当前项默认叫 item；节点写 item 可以换名，嵌套时外层项仍然能读到
    var itemKey = typeof node.item === 'string' && isParamName(node.item) ? node.item : 'item';
    for (var i = 0; i < list.length; i++) {
      var scope = {};
      for (var key in values) scope[key] = values[key];
      scope[itemKey] = list[i];
      var item = expandNode(node.wrap, scope);
      if (item !== undefined) out.push(item);
    }
    return out;
  }

  // 变量名：字母或下划线开头，后面是字母、数字或下划线
  function isParamName(name) {
    return /^[A-Za-z_][A-Za-z0-9_]*$/.test(name);
  }

  function expandNode(node, values) {
    if (typeof node === 'string') {
      if (node.length > 1 && node.charAt(0) === '$' && node.indexOf('{') < 0) {
        var name = node.substring(1);
        // 只有合法变量名才算引用；`$100` 这类当成普通文本
        if (!isParamName(name)) return node;
        var value = values[name];
        return value === undefined ? null : value;
      }
      return node.indexOf('${') >= 0 ? interpolate(node, values) : node;
    }
    if (Array.isArray(node)) {
      var list = [];
      for (var i = 0; i < node.length; i++) list = list.concat(expandMap(node[i], values));
      return list;
    }
    if (node === null || typeof node !== 'object') return node;
    if (node.$map !== undefined) return expandMap(node, values);
    if (node.$require !== undefined && isEmpty(values[node.$require])) return undefined;
    var obj = {};
    for (var key in node) {
      if (key === '$require') continue;
      var child = expandNode(node[key], values);
      if (child === undefined || child === null) continue;
      obj[key] = child;
    }
    return obj;
  }

  function expand(name, params, env) {
    var template = pickVariant(name, env);
    if (template === null) return null;
    var declared = (TEMPLATES[name] || {}).params || {};
    var values = {};
    for (var key in declared) {
      values[key] = params[key] === undefined ? declared[key] : params[key];
    }
    for (var given in params) {
      if (values[given] === undefined) values[given] = params[given];
    }
    var result = expandNode(template, values);
    return result === undefined ? null : result;
  }

  kit.expand = expand;
  kit.expandTemplate = expandNode;


  // 按格换算成 u（n 列）
  kit.cols = function (count, env) {
    return count * ((env && env.cell && env.cell.width) || kit.cell.width);
  };
  // 按格换算成 u（n 行）
  kit.rows = function (count, env) {
    return count * ((env && env.cell && env.cell.height) || kit.cell.height);
  };

  // 标题行
  // 参数：text(text, 必填)
  kit.title = function (params, env) { return expand("title", params || {}, env); };

  // 次要说明行
  // 参数：text(text, 必填)
  kit.hint = function (params, env) { return expand("hint", params || {}, env); };

  // 正文行
  // 参数：text(text, 必填)、color(color, 默认 normal)、mono(bool, 默认 false)
  kit.text = function (params, env) { return expand("text", params || {}, env); };

  // 状态小标签
  // 参数：text(text, 必填)、color(color, 默认 accent)
  kit.badge = function (params, env) { return expand("badge", params || {}, env); };

  // 图标（目标不支持 Icon 时退化成 glyph 文本）
  // 参数：name(string)、glyph(string)、size(size)、color(color, 默认 normal)
  kit.icon = function (params, env) { return expand("icon", params || {}, env); };

  // 竖直留白（缺省用客户端默认行距）
  // 参数：size(size, 默认 gap)
  kit.gap = function (params, env) { return expand("gap", params || {}, env); };

  // 分隔线
  // 参数：
  kit.divider = function (params, env) { return expand("divider", params || {}, env); };

  // 按钮（不写 label 就是纯图标按钮，图标与文字都没有时用 glyph 当文字；color 定内容色，会盖住选中 / 禁用态）
  // 参数：label(text)、variant(enum:buttonVariant, 默认 normal)、highlight(bool, 默认 false)、icon(string)、glyph(string)、color(color)、size(size)、disabled(bool, 默认 false)、action(action)
  kit.button = function (params, env) { return expand("button", params || {}, env); };

  // 子树样式作用域：包住一块内容，data 由客户端定义（例如本客户端自己的配色规格：文本 / 背景 / 按钮 / 蒙版 / 占位五组颜色）；客户端不支持时只给内容，样式不生效
  // 参数：child(item, 必填)、data(json, 必填)
  kit.themeScope = function (params, env) { return expand("themeScope", params || {}, env); };

  // 一排等宽按钮（按钮列表里的每一项占一等份）
  // 参数：buttons(items, 必填)
  kit.actionsRow = function (params, env) { return expand("actionsRow", params || {}, env); };

  // 内容块（覆盖基础 kit：终端卡片的留白更紧）
  // 参数：title(text)、variant(string, 默认 card)、padding(edges, 默认 {horizontal: 8, vertical: 4})、margin(edges)、child(item)
  kit.card = function (params, env) { return expand("card", params || {}, env); };

  // 卡片里的一行（覆盖基础 kit：终端行更紧，右侧文字用说明色调）
  // 参数：title(text, 必填)、subtitle(text)、trailing(text)、action(action)
  kit.listRow = function (params, env) { return expand("listRow", params || {}, env); };

  // 小节标题 + 若干行
  // 参数：title(text, 必填)、rows(items, 必填)
  kit.section = function (params, env) { return expand("section", params || {}, env); };

  // 键值块（键列按最长键自适应）
  // 参数：pairs(pairs, 必填)、sep(string)
  kit.kv = function (params, env) { return expand("kv", params || {}, env); };

  // 表格（未指定的列宽由客户端自动分配）
  // 参数：columns(columns, 必填)、rows(rows)、header(bool, 默认 true)
  kit.table = function (params, env) { return expand("table", params || {}, env); };

  // 层级列表
  // 参数：nodes(nodes, 必填)、connector(bool, 默认 true)
  kit.tree = function (params, env) { return expand("tree", params || {}, env); };

  // 列表项（数据对象，给 ListViewBase / ListView 的 items 用）
  // 参数：id(string)、title(text, 必填)、subtitle(text)、trailing(text)、image(string)、icon(string)、color(color, 默认 normal)、selected(bool, 默认 false)、action(action)
  kit.listItem = function (params, env) { return expand("listItem", params || {}, env); };

  // 菜单项（数据对象，给 ListView 的 menu / itemMenu 用）
  // 参数：title(text, 必填)、icon(string)、action(action)
  kit.menuItem = function (params, env) { return expand("menuItem", params || {}, env); };

  // 迷你趋势图
  // 参数：data(numbers, 必填)、height(int, 默认 1)、glyphStyle(enum:sparkStyle, 默认 block)、showLast(bool, 默认 true)、color(color, 默认 accent)
  kit.sparkline = function (params, env) { return expand("sparkline", params || {}, env); };

  // 一行进度（覆盖基础 kit：agentxx 默认按百分比显示数值）
  // 参数：label(text)、value(float, 必填)、total(float, 默认 100)、unit(string, 默认 %)
  kit.progressRow = function (params, env) { return expand("progressRow", params || {}, env); };

  // 在这里渲染一个插槽的内容（应用预留的或插件声明的）；没写 fallback 时不占位
  // 参数：slot(string, 必填)、args(json)、fallback(item)
  kit.slot = function (params, env) { return expand("slot", params || {}, env); };

  // 一段带变量的文本（字符串里的 {变量 id} 由客户端绑定）
  // 参数：text(text, 必填)、color(color, 默认 normal)
  kit.textVar = function (params, env) { return expand("textVar", params || {}, env); };

  // 把某个变量绑定成值（`{"var": …}`），可用在尺寸 / 进度 / 开关等值位置
  // 参数：name(string, 必填)、fallback(json)、unit(string)
  kit.varValue = function (params, env) { return expand("varValue", params || {}, env); };

  // 工具调用行：工具名 + 一行摘要 + 可选状态标签
  // 参数：name(text, 必填)、depict(text)、status(text)、statusColor(color, 默认 hint)、action(action)
  kit.toolCallRow = function (params, env) { return expand("toolCallRow", params || {}, env); };

  // 思考 / 说明段落：可选小标题 + 次要色调的正文
  // 参数：content(text, 必填)、label(text)
  kit.thinkingBlock = function (params, env) { return expand("thinkingBlock", params || {}, env); };

  // 统计表：可选标题 + 表格（列宽由客户端自动分配）
  // 参数：title(text)、columns(columns, 必填)、rows(rows, 必填)
  kit.sessionStats = function (params, env) { return expand("sessionStats", params || {}, env); };

  // 路径差异：可选标题 + 差异对比（目标不支持 `agentxx.Diff` 时退化成等宽文本）
  // 参数：path(string, 必填)、oldStr(string, 必填)、newStr(string, 必填)、title(text)
  kit.pathDiffRow = function (params, env) { return expand("pathDiffRow", params || {}, env); };

  // 状态图：可选标题 + mermaid 描述（目标不支持 `agentxx.Diagram` 时退化成等宽源码）
  // 参数：mermaid(string, 必填)、title(text)
  kit.diagramBlock = function (params, env) { return expand("diagramBlock", params || {}, env); };

  // 确认 / 取消行（动作名缺省用中断域内约定：__submit / __cancel）
  // 参数：confirmLabel(text, 必填)、cancelLabel(text, 必填)、confirmAction(action, 默认 __submit)、cancelAction(action, 默认 __cancel)
  kit.interruptRow = function (params, env) { return expand("interruptRow", params || {}, env); };
})(
  typeof globalThis !== 'undefined' ? globalThis : this
);
