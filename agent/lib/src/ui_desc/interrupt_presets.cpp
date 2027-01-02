#include "agentxx/ui_desc/interrupt_presets.h"

#include "fmt/format.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <utility>

namespace agentxx {
namespace middleware {
namespace preset {

namespace {

/// 通用默认表单的控件 id (多项时追加序号: "value1".."valueN")
constexpr std::string_view kSingleInputId = "value";

/// 字符串 → 布尔 (空/非法按 defaultValue; "false"/"no"/"n"/"0" 为 false)
bool boolFromString(std::string_view s, bool defaultValue) {
    if (s.empty()) {
        return defaultValue;
    }
    auto v = utilxx_base::toLower(utilxx_base::removeBetweenSpace(s));
    if (v == "false" || v == "no" || v == "n" || v == "0" || v == "off") {
        return false;
    }
    return true;
}

/// 字符串 → 数值 (非法/空按 0)
double numberFromString(std::string_view s) {
    if (s.empty()) {
        return 0.0;
    }
    double v = 0.0;
    if (utilxx_base::parseNumberFromString(utilxx_base::removeBetweenSpace(s), v).ec
        != std::errc{}) {
        return 0.0;
    }
    return v;
}

/// 权限分类是否属于"写"类 (以内置命名约定 `_write` 结尾)
///
/// 只影响权限名的颜色 (写类 `thinking`, 其余 `hint`), 不参与任何权限判定;
/// 插件自定义分类没按约定命名时一律按"非写类"上色。
bool isWriteCategory(std::string_view category) {
    constexpr std::string_view kSuffix = "_write";
    return category.size() >= kSuffix.size()
           && category.substr(category.size() - kSuffix.size()) == kSuffix;
}

/// 候选项/按钮标签取值: **键与字面文本不同时给** (文案只在一处维护)
/// - 有 i18n 键: 只给键, 字面文本留空 (文案由客户端词表提供)
/// - 无键但有字面文本: 只给字面文本 (调用方自定义文案)
/// - 都没有: 给默认 i18n 键
///
/// - `args`:
///     - [label] 调用方给的字面文本
///     - [labelKey] 调用方给的 i18n 键
///     - [defaultKey] 两者都为空时使用的默认 i18n 键
///
/// - `return` 取值结果 (first = 字面文本, second = i18n 键)
std::pair<std::string, std::string> pickOptionLabel(
    const std::string& label,
    const std::string& labelKey,
    std::string_view   defaultKey
) {
    if (!labelKey.empty()) {
        return {std::string{}, labelKey};
    }
    if (!label.empty()) {
        return {label, std::string{}};
    }
    return {std::string{}, std::string{defaultKey}};
}

/// 缩进 (终端列数) 包装: 描述层没有"缩进"字段, 用 Padding (长度 u) 表达
pluginxx::ui::ItemPtr withIndent(pluginxx::ui::ItemPtr item, int indentCols) {
    if (indentCols <= 0) {
        return item;
    }
    auto padding       = std::make_unique<pluginxx::ui::PaddingItem>();
    padding->padding   = pluginxx::ui::Edges{
        static_cast<double>(indentCols) * pluginxx::ui::gen::kDefaultCellWidth,
        0.0,
        0.0,
        0.0,
    };
    padding->hasPadding = true;
    padding->children.push_back(std::move(item));
    return padding;
}

} // namespace

// ---------------------------------------------------------------------------
// 组件桥接 (用组件构建器拼中断块)
// ---------------------------------------------------------------------------

std::vector<InterruptUiBlock> blocksOf(const std::vector<pluginxx::ui::ItemPtr>& items) {
    std::vector<InterruptUiBlock> out;
    out.reserve(items.size());
    for (const auto& item : items) {
        if (item == nullptr) {
            continue;
        }
        // 组件项 → 中断块 (blockOf 以组件原始 JSON 作 `raw`, 扩展组件字段不丢)
        out.push_back(blockOf(*item));
    }
    return out;
}

InterruptUiBlock contentBlock(const pluginxx::ui::Item& item) {
    return blockOf(item);
}

InterruptUiBlock tableBlock(
    const std::vector<std::tuple<std::string, std::string, int>>& columns,
    const std::vector<std::vector<std::string>>&                  rows
) {
    using pluginxx::ui::SizeValue;
    using pluginxx::ui::TableCell;
    using pluginxx::ui::TableColumn;
    using pluginxx::ui::TextValue;

    pluginxx::ui::ItemPtr table = pluginxx::ui::build::node("Table");
    auto*              tableItem = pluginxx::ui::as<pluginxx::ui::TableItem>(*table);
    tableItem->header            = true;
    for (const auto& [title, align, width] : columns) {
        TableColumn col;
        col.title = TextValue::of(title);
        // 对齐方式: 描述层用 start/center/end (旧写法 left/right 在此转换)
        col.align = align.empty() || align == "left" ? std::string{"start"}
                    : align == "right"               ? std::string{"end"}
                                                     : align;
        if (width > 0) {
            col.width = SizeValue::of(static_cast<double>(width));
        }
        tableItem->columns.push_back(std::move(col));
    }
    for (const auto& row : rows) {
        std::vector<TableCell> cells;
        cells.reserve(row.size());
        for (const auto& cell : row) {
            TableCell c;
            c.text = TextValue::of(cell);
            cells.push_back(std::move(c));
        }
        tableItem->rows.push_back(std::move(cells));
    }
    return contentBlock(*table);
}

InterruptUiBlock treeBlock(std::vector<pluginxx::ui::TreeNode> nodes) {
    pluginxx::ui::ItemPtr tree     = pluginxx::ui::build::node("Tree");
    pluginxx::ui::as<pluginxx::ui::TreeItem>(*tree)->nodes = std::move(nodes);
    return contentBlock(*tree);
}

InterruptUiBlock meterBlock(
    std::string                                 label,
    double                                      value,
    double                                      total,
    std::vector<std::pair<double, std::string>> thresholds
) {
    pluginxx::ui::ItemPtr progress = pluginxx::ui::build::progress(value, total, "%");
    auto* progressItem = pluginxx::ui::as<pluginxx::ui::ProgressItem>(*progress);
    progressItem->label = pluginxx::ui::TextValue::of(label);
    for (auto& [at, color] : thresholds) {
        progressItem->thresholds.push_back(pluginxx::ui::Threshold{at, std::move(color)});
    }
    return contentBlock(*progress);
}

// ---------------------------------------------------------------------------
// 块构造 helper
// ---------------------------------------------------------------------------

InterruptUiOption
    option(std::string value, std::string label, std::string labelKey, std::string color) {
    InterruptUiOption o;
    o.value    = std::move(value);
    o.label    = std::move(label);
    o.labelKey = std::move(labelKey);
    o.color    = std::move(color);
    return o;
}

InterruptUiBlock
    textBlock(std::string text, std::string color, int indent, bool wrap, bool bold, bool dim) {
    // 内容块统一经组件项产出 (与插件 UI 同一套 schema): color/bold/dim/wrap/indent
    // 在描述层都有对应字段, 转换不丢信息
    pluginxx::ui::ItemPtr item = pluginxx::ui::build::text(text);
    auto* textItem = pluginxx::ui::as<pluginxx::ui::TextItem>(*item);
    textItem->color = color.empty() ? std::string{"normal"} : std::move(color);
    textItem->wrap  = wrap;
    textItem->bold  = bold;
    textItem->dim   = dim;
    auto padded     = withIndent(std::move(item), indent);
    return contentBlock(*padded);
}

InterruptUiBlock textBlockKey(
    std::string textKey,
    std::string text,
    std::string color,
    int         indent,
    bool        wrap,
    bool        bold,
    bool        dim
) {
    // 带 i18n 键的块直接构造: 组件层没有"文案键"概念 (键由客户端在转换前解析)
    InterruptUiBlock b;
    b.kind    = "text";
    b.textKey = std::move(textKey);
    b.text    = std::move(text);
    b.color   = std::move(color);
    b.indent  = indent;
    b.wrap    = wrap;
    b.bold    = bold;
    b.dim     = dim;
    return b;
}

InterruptUiBlock markdownBlock(std::string markdown, int indent) {
    pluginxx::ui::ItemPtr item = pluginxx::ui::build::markdown(markdown);
    auto padded = withIndent(std::move(item), indent);
    return contentBlock(*padded);
}

InterruptUiBlock diffBlock(std::string path, std::string oldStr, std::string newStr) {
    // 差异对比是客户端专属块（`agentxx.Diff`），字段写进 client 容器；
    // 直接建 ClientItem，不依赖进程里有没有装客户端定义
    auto item      = std::make_unique<pluginxx::ui::ClientItem>();
    item->kindText = "agentxx.Diff";
    item->setClientString("path", std::move(path));
    item->setClientString("oldStr", std::move(oldStr));
    item->setClientString("newStr", std::move(newStr));
    return contentBlock(*item);
}

InterruptUiBlock separatorBlock(int indent) {
    pluginxx::ui::ItemPtr item = pluginxx::ui::build::divider();
    auto padded = withIndent(std::move(item), indent);
    return contentBlock(*padded);
}

InterruptUiBlock gapBlock(int lines) {
    // 中断描述的空行数按终端行算, 换算成描述层的长度 u (一行 ≈ 格高)
    pluginxx::ui::ItemPtr item = pluginxx::ui::build::gap(
        static_cast<double>(std::max(0, lines)) * pluginxx::ui::gen::kDefaultCellHeight
    );
    return contentBlock(*item);
}

InterruptUiBlock
    imageBlock(std::string pathOrDataUrl, std::string alt, int maxHeight, bool isDataUrl) {
    InterruptUiBlock b;
    b.kind = "image";
    if (isDataUrl) {
        b.dataUrl = std::move(pathOrDataUrl);
    } else {
        b.path = std::move(pathOrDataUrl);
    }
    b.alt       = std::move(alt);
    b.maxHeight = maxHeight;
    return b;
}

InterruptUiBlock
    progressBlock(double value, double total, std::string label, std::string labelKey) {
    InterruptUiBlock b;
    b.kind          = "progress";
    b.progressValue = value;
    b.progressTotal = total;
    b.label         = std::move(label);
    b.labelKey      = std::move(labelKey);
    return b;
}

InterruptUiBlock submitBlock(
    std::string label,
    std::string labelKey,
    std::string cancelLabel,
    std::string cancelLabelKey
) {
    InterruptUiBlock b;
    b.kind           = "submit";
    b.label          = std::move(label);
    b.labelKey       = std::move(labelKey);
    b.cancelLabel    = std::move(cancelLabel);
    b.cancelLabelKey = std::move(cancelLabelKey);
    return b;
}

InterruptUiBlock buttonControl(
    std::string                    id,
    std::vector<InterruptUiOption> options,
    std::string                    label,
    std::string                    labelKey,
    utilxx_base::Json              defaultValue,
    bool                           commitOnPick
) {
    InterruptUiBlock b;
    b.kind         = "control";
    b.control      = "buttons";
    b.id           = std::move(id);
    b.options      = std::move(options);
    b.label        = std::move(label);
    b.labelKey     = std::move(labelKey);
    b.defaultValue = std::move(defaultValue);
    b.commitOnPick = commitOnPick;
    return b;
}

InterruptUiBlock checkboxControl(
    std::string id,
    std::string label,
    std::string labelKey,
    bool        defaultValue,
    std::string help,
    std::string helpKey
) {
    InterruptUiBlock b;
    b.kind         = "control";
    b.control      = "checkbox";
    b.id           = std::move(id);
    b.label        = std::move(label);
    b.labelKey     = std::move(labelKey);
    b.help         = std::move(help);
    b.helpKey      = std::move(helpKey);
    b.defaultValue = defaultValue;
    return b;
}

InterruptUiBlock textControl(
    std::string id,
    std::string label,
    std::string labelKey,
    std::string defaultValue,
    bool        multiline,
    std::string help
) {
    InterruptUiBlock b;
    b.kind         = "control";
    b.control      = "text";
    b.id           = std::move(id);
    b.label        = std::move(label);
    b.labelKey     = std::move(labelKey);
    b.help         = std::move(help);
    b.defaultValue = std::move(defaultValue);
    b.multiline    = multiline;
    return b;
}

InterruptUiBlock numberControl(
    std::string id,
    std::string label,
    std::string labelKey,
    double      defaultValue,
    bool        integer,
    double      step
) {
    InterruptUiBlock b;
    b.kind         = "control";
    b.control      = "number";
    b.id           = std::move(id);
    b.label        = std::move(label);
    b.labelKey     = std::move(labelKey);
    b.defaultValue = defaultValue;
    b.integer      = integer;
    b.step         = (step > 0) ? step : 1.0;
    return b;
}

InterruptUiBlock selectControl(
    std::string                    id,
    std::vector<InterruptUiOption> options,
    std::string                    label,
    std::string                    labelKey,
    utilxx_base::Json              defaultValue,
    std::string                    help
) {
    InterruptUiBlock b;
    b.kind         = "control";
    b.control      = "select";
    b.id           = std::move(id);
    b.options      = std::move(options);
    b.label        = std::move(label);
    b.labelKey     = std::move(labelKey);
    b.help         = std::move(help);
    b.defaultValue = std::move(defaultValue);
    return b;
}

InterruptUiBlock pathControl(
    std::string              id,
    std::string              label,
    std::string              labelKey,
    std::string              mode,
    std::vector<std::string> filter,
    utilxx_base::Json        defaultValue,
    std::string              help,
    std::string              helpKey
) {
    InterruptUiBlock b;
    b.kind         = "control";
    b.control      = "path";
    b.id           = std::move(id);
    b.label        = std::move(label);
    b.labelKey     = std::move(labelKey);
    b.pathMode     = std::move(mode);
    b.filter       = std::move(filter);
    b.defaultValue = std::move(defaultValue);
    b.help         = std::move(help);
    b.helpKey      = std::move(helpKey);
    return b;
}

// ---------------------------------------------------------------------------
// 预设模板
// ---------------------------------------------------------------------------

InterruptUi inputForm(const std::vector<InputSpec>& inputs) {
    InterruptUi ui;
    // 头行留空: 客户端渲染通用默认前缀 (i18n 键 interrupt.header)

    const size_t total   = inputs.size();
    bool         hasPrev = false;
    for (size_t k = 0; k < total; ++k) {
        const auto& spec = inputs[k];
        if (hasPrev) {
            ui.blocks.push_back(gapBlock(1));
        }

        // 控件标签 (accent, 如 "[read] Repeated identical call")
        if (!spec.label.empty()) {
            ui.blocks.push_back(textBlock(spec.label, "accent", 2, false, true));
        }
        // 控件说明 (hint, 硬折行; 如受约束路径/询问原因)
        if (!spec.depict.empty()) {
            ui.blocks.push_back(textBlock(spec.depict, "hint", 2, true));
        }

        // 控件 id: 单项 = "value"; 多项 = "value1".."valueN" (结果 values 的键)
        const std::string id = (total == 1) ? std::string{kSingleInputId}
                                            : fmt::format("{}{}", kSingleInputId, k + 1);

        if (spec.type == "bool") {
            // 是/否提交按钮 (点击即提交: 一问一答形态)
            // - 候选标签只声明 i18n 键, 字面文本留空 (文案由客户端词表提供,
            //   避免同一文案在服务端与客户端两处重复维护)
            ui.blocks.push_back(buttonControl(
                id,
                {option("true", {}, "interrupt.yes"), option("false", {}, "interrupt.no")},
                {},
                {},
                // 默认值须与候选项 value 同型 (字符串), 否则无法命中默认选中项
                utilxx_base::Json(boolFromString(spec.defaultValue, false) ? "true" : "false"),
                true
            ));
        } else if (spec.type == "enum") {
            std::vector<InterruptUiOption> options;
            options.reserve(spec.enumValues.size());
            for (const auto& v : spec.enumValues) {
                options.push_back(option(v, v));
            }
            utilxx_base::Json def;
            if (!spec.defaultValue.empty()) {
                def = spec.defaultValue;
            } else if (!options.empty()) {
                def = options.front().value;
            }
            ui.blocks.push_back(selectControl(id, std::move(options), {}, {}, std::move(def)));
        } else if (spec.type == "int" || spec.type == "double") {
            ui.blocks.push_back(numberControl(
                id,
                {},
                {},
                numberFromString(spec.defaultValue),
                spec.type == "int",
                1.0
            ));
        } else {
            // string (含未声明类型): 文本输入框
            ui.blocks.push_back(textControl(id, {}, {}, spec.defaultValue));
        }

        hasPrev = true;
    }

    // 确认/取消行: 无输入项时即"仅确认"表单 (空 values = 用户已阅)
    ui.blocks.push_back(submitBlock());
    return ui;
}

InterruptUi confirmCard(const ConfirmCardOptions& opts) {
    InterruptUi ui;
    if (!opts.title.empty()) {
        ui.blocks.push_back(textBlock(opts.title, "accent", 2, false, true));
    }
    if (!opts.text.empty()) {
        ui.blocks.push_back(markdownBlock(opts.text, 2));
    }
    ui.blocks.push_back(gapBlock(1));

    if (opts.remember) {
        ui.blocks.push_back(checkboxControl("remember", {}, "interrupt.remember"));
        ui.blocks.push_back(gapBlock(1));
    }

    // 是/否提交按钮 (点击即选中并提交整份表单)
    // - 标签: 有键只给键, 无键才用调用方给的字面文本, 都没有时用默认键
    //   (键优先, 字面文本由客户端词表提供; 调用方给文本时不补默认键,
    //    否则客户端按词表渲染会忽略调用方的文本)
    const auto [yesLabel, yesKey]
        = pickOptionLabel(opts.yesLabel, opts.yesLabelKey, "interrupt.yes");
    const auto [noLabel, noKey] = pickOptionLabel(opts.noLabel, opts.noLabelKey, "interrupt.no");
    ui.blocks.push_back(buttonControl(
        opts.controlId.empty() ? std::string{"allow"} : opts.controlId,
        {option("true", yesLabel, yesKey), option("false", noLabel, noKey)},
        {},
        {},
        // 默认值须与候选项 value 同型 (字符串): "false" 默认选中"否" (安全语义)
        utilxx_base::Json(opts.defaultValue ? "true" : "false"),
        true
    ));
    return ui;
}

InterruptUi
    permissionCard(std::string_view toolName, std::string_view category, std::string_view target) {
    std::vector<std::string> targets;
    if (!target.empty()) {
        targets.emplace_back(target);
    }
    return permissionCard(toolName, category, targets);
}

InterruptUi permissionCard(
    std::string_view                toolName,
    std::string_view                category,
    const std::vector<std::string>& targets
) {
    /// 多目标卡片最多逐条列出的目标数 (超出只写剩余数量)
    constexpr size_t kPermissionCardMaxTargets = 20;

    InterruptUi ui;
    // 头行三段: 权限标记 + 工具名 + 权限名 (客户端只按分段数据渲染)
    InterruptUiSegment badge;
    // 权限标记文案只声明 i18n 键, 字面文本留空 (由客户端词表提供); 行首的 "!"
    // 由客户端的标记列提供, 不进文案 (否则未处理态会画出两个标记)
    badge.labelKey = "interrupt.permissionBadge";
    badge.color    = "error";
    badge.bold     = true;
    ui.header.segments.push_back(std::move(badge));
    if (!toolName.empty()) {
        // 工具名标成 tool 分段: 客户端换成该工具的特化显示名 (如 Write),
        // 拿不到显示名时回退本段的字面文本
        InterruptUiSegment tool;
        tool.text  = std::string{toolName};
        tool.kind  = "tool";
        tool.color = "accent";
        tool.bold  = true;
        ui.header.segments.push_back(std::move(tool));
    }
    if (!category.empty()) {
        // 权限名: 内置分类给 i18n 键 (读/写), 插件自定义分类只给字面文本
        // - 读/写只靠颜色区分: 不加粗 (加粗是界面统一的排版语义, 不能当区分手段),
        //   也不加方括号/背景色 (会改变行内节奏, 窄终端更容易挤坏折行)
        InterruptUiSegment cat;
        cat.text     = std::string{category};
        cat.labelKey = permissionCategoryLabelKey(category);
        cat.color    = isWriteCategory(category) ? "thinking" : "hint";
        ui.header.segments.push_back(std::move(cat));
    }

    // 折叠摘要: 已处理的中断消息折叠成一行时, 分段沿用头行三段, 目标路径放 detail
    // (折叠行恒为一行, 客户端按剩余列宽截断)
    if (!targets.empty()) {
        ui.summary.detail = targets.size() == 1
                                ? targets.front()
                                : fmt::format("{} (+{})", targets.front(), targets.size() - 1);
    }

    // 目标描述 (受约束路径等): 硬折行, 避免无空格长路径不换行/被压为 0 宽
    // - 目录目标 (规范化路径带尾斜杠; 见 PermissionMiddlewareHandle::
    //   normalizePermissionPath): 规则按最长前缀匹配覆盖该目录及其全部子目录与文件;
    //   点击授权或完全授权均表示同时授权子目录, 紧随目标描述后提示生效范围
    // - 多目标时逐条列出 (最多列 kPermissionCardMaxTargets 条, 超出只在末行写剩余数量)
    // - 无目标 (例如目标为空): 不下发目标描述块
    const bool anyDirTarget = std::any_of(
        targets.begin(),
        targets.end(),
        [](const std::string& t) { return !t.empty() && t.back() == '/'; }
    );
    const size_t shown = std::min(targets.size(), kPermissionCardMaxTargets);
    for (size_t i = 0; i < shown; ++i) {
        ui.blocks.push_back(textBlock(fmt::format("• {}", targets[i]), "hint", 2, true));
    }
    if (targets.size() > shown) {
        ui.blocks.push_back(
            textBlock(fmt::format("• … (+{})", targets.size() - shown), "hint", 2, true)
        );
    }
    if (anyDirTarget) {
        ui.blocks.push_back(textBlockKey("interrupt.rememberDir", {}, "hint", 2, true));
    }
    ui.blocks.push_back(gapBlock(1));

    // 设置项: 记住此选择 (勾选后提交时按本次选择注册路径规则)
    ui.blocks.push_back(checkboxControl("remember", {}, "interrupt.remember", false));

    // 设置项: 完全授权所有权限 (勾选并确认后把根默认授权策略切成 allow:
    // 不再询问权限; 配置文件拒绝的路径与工作区隔离仍然保持拒绝)
    ui.blocks.push_back(checkboxControl("allowAll", {}, "interrupt.allowAll", false));
    ui.blocks.push_back(gapBlock(1));

    // 取值按钮: 允许 / 拒绝 (点击即提交; 默认选中"拒绝" = 安全语义)
    ui.blocks.push_back(buttonControl(
        "decision",
        {option("true", {}, "interrupt.allow"), option("false", {}, "interrupt.deny", "error")},
        {},
        {},
        // 默认选中"拒绝" (安全语义; 字符串型与候选项 value 一致)
        utilxx_base::Json("false"),
        true
    ));
    return ui;
}

std::string permissionCategoryLabelKey(std::string_view category) {
    // 内置权限分类 → 客户端词表键; 插件自定义分类 (自由字符串) 只给字面文本
    if (category == "filesystem_read") {
        return "interrupt.permission.read";
    }
    if (category == "filesystem_write") {
        return "interrupt.permission.write";
    }
    return {};
}

} // namespace preset
} // namespace middleware
} // namespace agentxx
