#include "agentxx/ui_desc/interrupt_ui.h"

#include "fmt/format.h"
#include "pluginxx/ui.h"
#include "utilxx/diff_util.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <cmath>
#include <utility>

namespace agentxx {
namespace middleware {

namespace {

using utilxx_base::Json;

/// 读取数值字段 (缺失/类型不符时 has = false)
double jsonNumber(const Json& j, std::string_view key, bool& has) {
    has = false;
    if (!j.is_object()) {
        return 0.0;
    }
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) {
        return 0.0;
    }
    has = true;
    return it->get<double>();
}

/// 序列化辅助: 空字符串不写入 (描述尽量小, 且缺省语义明确)
void putIfNotEmpty(Json& j, std::string_view key, const std::string& v) {
    if (!v.empty()) {
        j[std::string{key}] = v;
    }
}

void putIfTrue(Json& j, std::string_view key, bool v) {
    if (v) {
        j[std::string{key}] = true;
    }
}

/// 读取候选项数组 (缺失/非数组返回空)
std::vector<InterruptUiOption> jsonOptions(const Json& j, std::string_view key) {
    std::vector<InterruptUiOption> out;
    if (!j.is_object()) {
        return out;
    }
    auto it = j.find(key);
    if (it == j.end() || !it->is_array()) {
        return out;
    }
    out.reserve(it->size());
    for (const auto& e : *it) {
        out.push_back(InterruptUiOption::fromJson(e));
    }
    return out;
}

/// 缩进 (按终端列数) → 描述层的 Padding (长度 u)
///
/// 描述层没有"缩进"字段 (终端专有概念, 见 plan §3.5): 缩进由容器表达,
/// 客户端渲染时按能力段把 u 换算成列/行。
pluginxx::ui::ItemPtr withIndentColumns(pluginxx::ui::ItemPtr item, int indentCols) {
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

/// 控件候选项/默认值的纯文本摘要 (值 → 字符串)
std::string jsonValueText(const Json& v) {
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_null()) {
        return {};
    }
    if (v.is_boolean()) {
        return v.get<bool>() ? "true" : "false";
    }
    return v.dump();
}

} // namespace

// ---------------------------------------------------------------------------
// 分段 / 头行 / 候选项 / 块 / 描述: JSON 双向
// ---------------------------------------------------------------------------

InterruptUiSegment InterruptUiSegment::fromJson(const Json& j) {
    InterruptUiSegment seg;
    seg.text     = j.value("text", "");
    seg.labelKey = j.value("labelKey", "");
    seg.kind     = j.value("kind", "");
    seg.color    = j.value("color", "");
    seg.bold     = j.value("bold", false);
    seg.dim      = j.value("dim", false);
    return seg;
}

Json InterruptUiSegment::toJson() const {
    auto j = Json::object();
    putIfNotEmpty(j, "text", text);
    putIfNotEmpty(j, "labelKey", labelKey);
    putIfNotEmpty(j, "kind", kind);
    putIfNotEmpty(j, "color", color);
    putIfTrue(j, "bold", bold);
    putIfTrue(j, "dim", dim);
    return j;
}

InterruptUiHeader InterruptUiHeader::fromJson(const Json& j) {
    InterruptUiHeader header;
    if (j.is_object()) {
        auto it = j.find("segments");
        if (it != j.end() && it->is_array()) {
            for (const auto& s : *it) {
                header.segments.push_back(InterruptUiSegment::fromJson(s));
            }
        }
    }
    return header;
}

Json InterruptUiHeader::toJson() const {
    auto j = Json::object();
    if (!segments.empty()) {
        auto arr = Json::array();
        for (const auto& s : segments) {
            arr.push_back(s.toJson());
        }
        j["segments"] = std::move(arr);
    }
    return j;
}

InterruptUiSummary InterruptUiSummary::fromJson(const Json& j) {
    InterruptUiSummary summary;
    if (!j.is_object()) {
        return summary;
    }
    auto it = j.find("segments");
    if (it != j.end() && it->is_array()) {
        for (const auto& s : *it) {
            summary.segments.push_back(InterruptUiSegment::fromJson(s));
        }
    }
    summary.detail    = j.value("detail", "");
    summary.detailKey = j.value("detailKey", "");
    return summary;
}

Json InterruptUiSummary::toJson() const {
    auto j = Json::object();
    if (!segments.empty()) {
        auto arr = Json::array();
        for (const auto& s : segments) {
            arr.push_back(s.toJson());
        }
        j["segments"] = std::move(arr);
    }
    putIfNotEmpty(j, "detail", detail);
    putIfNotEmpty(j, "detailKey", detailKey);
    return j;
}

InterruptUiOption InterruptUiOption::fromJson(const Json& j) {
    InterruptUiOption o;
    if (j.is_object()) {
        auto it = j.find("value");
        o.value = (it != j.end()) ? *it : Json{};
    }
    o.label    = j.value("label", "");
    o.labelKey = j.value("labelKey", "");
    o.color    = j.value("color", "");
    return o;
}

Json InterruptUiOption::toJson() const {
    auto j = Json::object();
    if (!value.is_null()) {
        j["value"] = value;
    }
    putIfNotEmpty(j, "label", label);
    putIfNotEmpty(j, "labelKey", labelKey);
    putIfNotEmpty(j, "color", color);
    return j;
}

InterruptUiBlock InterruptUiBlock::fromJson(const Json& j) {
    InterruptUiBlock b;
    b.kind = j.value("kind", "");
    // 原始 JSON 原样保留: 内容块支持扩展组件 (由前端按 `agentxx.ui.item` schema
    // 解析) 与自定义字段往返, 不经本结构的字段映射
    b.raw = j;

    b.text    = j.value("text", "");
    b.textKey = j.value("textKey", "");
    b.color   = j.value("color", "");
    b.bold    = j.value("bold", false);
    b.dim     = j.value("dim", false);
    b.wrap    = j.value("wrap", false);
    b.indent  = std::max(0, j.value("indent", 0));

    b.lines = std::max(0, j.value("lines", 1));

    b.path   = j.value("path", "");
    b.oldStr = j.value("oldStr", "");
    b.newStr = j.value("newStr", "");

    b.id       = j.value("id", "");
    b.control  = j.value("control", "");
    b.label    = j.value("label", "");
    b.labelKey = j.value("labelKey", "");
    b.help     = j.value("help", "");
    b.helpKey  = j.value("helpKey", "");

    b.options      = jsonOptions(j, "options");
    b.commitOnPick = j.value("commitOnPick", false);
    if (j.is_object()) {
        auto it = j.find("defaultValue");
        if (it != j.end()) {
            b.defaultValue = *it;
        }
    }

    b.integer = j.value("integer", false);
    {
        bool has   = false;
        b.minValue = jsonNumber(j, "min", has);
        b.hasMin   = has;
    }
    {
        bool has   = false;
        b.maxValue = jsonNumber(j, "max", has);
        b.hasMax   = has;
    }
    {
        bool has = false;
        auto v   = jsonNumber(j, "step", has);
        if (has && v > 0) {
            b.step = v;
        }
    }
    b.multiline = j.value("multiline", false);

    b.cancelLabel    = j.value("cancelLabel", "");
    b.cancelLabelKey = j.value("cancelLabelKey", "");

    // custom: 组件项数组 + 降级文本 (无内容时输出 fallback)
    b.fallback = j.value("fallback", "");
    if (j.is_object()) {
        auto it = j.find("props");
        if (it != j.end()) {
            b.props = *it;
        }
    }

    b.dataUrl   = j.value("dataUrl", j.value("data_url", ""));
    b.alt       = j.value("alt", "");
    b.maxHeight = static_cast<int>(j.value("maxHeight", j.value("max_height", 0)));

    {
        bool   has = false;
        double v   = jsonNumber(j, "value", has);
        if (has) {
            b.progressValue = v;
        }
        double t = jsonNumber(j, "total", has);
        if (has) {
            b.progressTotal = t;
        }
    }

    b.pathMode = j.value("mode", j.value("pathMode", "file"));
    if (j.contains("filter") && j["filter"].is_array()) {
        for (const auto& f : j["filter"]) {
            if (f.is_string()) {
                b.filter.push_back(f.get<std::string>());
            }
        }
    }

    return b;
}

Json InterruptUiBlock::toJson() const {
    // 以解析时的原始 JSON 为底: 未知 kind 的扩展字段 (如表格的 columns/rows)
    // 原样保留, 已知字段再用当前值覆盖
    auto j = raw.is_object() ? raw : Json::object();
    putIfNotEmpty(j, "kind", kind);

    putIfNotEmpty(j, "text", text);
    putIfNotEmpty(j, "textKey", textKey);
    putIfNotEmpty(j, "color", color);
    putIfTrue(j, "bold", bold);
    putIfTrue(j, "dim", dim);
    putIfTrue(j, "wrap", wrap);
    if (indent > 0) {
        j["indent"] = indent;
    }
    if (kind == "gap" && lines > 1) {
        j["lines"] = lines;
    }

    putIfNotEmpty(j, "path", path);
    putIfNotEmpty(j, "oldStr", oldStr);
    putIfNotEmpty(j, "newStr", newStr);

    putIfNotEmpty(j, "dataUrl", dataUrl);
    putIfNotEmpty(j, "alt", alt);
    if (maxHeight > 0) {
        j["maxHeight"] = maxHeight;
    }
    if (kind == "progress" || progressValue > 0 || progressTotal > 0) {
        j["value"] = progressValue;
        j["total"] = progressTotal;
    }
    if (control == "path") {
        putIfNotEmpty(j, "mode", pathMode);
        if (!filter.empty()) {
            j["filter"] = filter;
        }
    }

    putIfNotEmpty(j, "id", id);
    putIfNotEmpty(j, "control", control);
    putIfNotEmpty(j, "label", label);
    putIfNotEmpty(j, "labelKey", labelKey);
    putIfNotEmpty(j, "help", help);
    putIfNotEmpty(j, "helpKey", helpKey);

    if (!options.empty()) {
        auto arr = Json::array();
        for (const auto& o : options) {
            arr.push_back(o.toJson());
        }
        j["options"] = std::move(arr);
    }
    if (!defaultValue.is_null()) {
        j["defaultValue"] = defaultValue;
    }
    putIfTrue(j, "commitOnPick", commitOnPick);
    putIfTrue(j, "integer", integer);
    if (hasMin) {
        j["min"] = minValue;
    }
    if (hasMax) {
        j["max"] = maxValue;
    }
    if (step != 1.0) {
        j["step"] = step;
    }
    putIfTrue(j, "multiline", multiline);

    putIfNotEmpty(j, "cancelLabel", cancelLabel);
    putIfNotEmpty(j, "cancelLabelKey", cancelLabelKey);

    if (!props.is_null()) {
        j["props"] = props;
    }
    putIfNotEmpty(j, "fallback", fallback);
    return j;
}

InterruptUi InterruptUi::fromJson(const Json& j) {
    InterruptUi ui;
    if (!j.is_object()) {
        return ui;
    }
    ui.version = j.value("version", 1);
    auto hIt   = j.find("header");
    if (hIt != j.end() && hIt->is_object()) {
        ui.header = InterruptUiHeader::fromJson(*hIt);
    }
    auto sIt = j.find("summary");
    if (sIt != j.end() && sIt->is_object()) {
        ui.summary = InterruptUiSummary::fromJson(*sIt);
    }
    auto bIt = j.find("blocks");
    if (bIt != j.end() && bIt->is_array()) {
        ui.blocks.reserve(bIt->size());
        for (const auto& block : *bIt) {
            ui.blocks.push_back(InterruptUiBlock::fromJson(block));
        }
    }
    return ui;
}

Json InterruptUi::toJson() const {
    auto j       = Json::object();
    j["version"] = version;
    if (!header.segments.empty()) {
        j["header"] = header.toJson();
    }
    if (!summary.empty()) {
        j["summary"] = summary.toJson();
    }
    if (!blocks.empty()) {
        auto arr = Json::array();
        for (const auto& b : blocks) {
            arr.push_back(b.toJson());
        }
        j["blocks"] = std::move(arr);
    }
    return j;
}

// ---------------------------------------------------------------------------
// 结果约定与取值
// ---------------------------------------------------------------------------

Json makeInterruptResult(const Json& values) {
    // 结果恒为对象形态 {"values": {...}}; 非对象 values 统一为空对象
    // (空对象 = 用户未提交/取消, 处理方按未应答处理)
    return Json{
        {"values", values.is_object() ? values : Json::object()},
    };
}

namespace {

/// 取结果值对象: 传入整体结果对象时逐层展开其 `values`; 传入 values 对象时原样返回
const Json* valuesObjectOf(const Json& j) {
    if (!j.is_object()) {
        return nullptr;
    }
    auto it = j.find("values");
    if (it != j.end() && it->is_object()) {
        return &(*it);
    }
    return &j;
}

const Json* valueOf(const Json& values, std::string_view id) {
    const auto* obj = valuesObjectOf(values);
    if (!obj || id.empty()) {
        return nullptr;
    }
    auto it = obj->find(id);
    return (it == obj->end()) ? nullptr : &(*it);
}

/// 值 → 展示文本 (状态行 "标签: 值" 使用)
std::string valueTextOf(const Json& v) {
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_boolean()) {
        return v.get<bool>() ? "true" : "false";
    }
    if (v.is_null()) {
        return {};
    }
    return v.dump();
}

/// 字符串 → 数值 (整数/浮点)
bool parseNumberValue(std::string_view s, double& out) {
    auto trimmed = utilxx_base::removeBetweenSpace(s);
    if (trimmed.empty()) {
        return false;
    }
    double v = 0.0;
    if (utilxx_base::parseNumberFromString(trimmed, v).ec != std::errc{}) {
        return false;
    }
    out = v;
    return true;
}

} // namespace

std::string interruptResultText(const InterruptUi& ui, const Json& result) {
    const auto* values = valuesObjectOf(result);
    if (!values || !values->is_object()) {
        return {};
    }
    std::string display;
    for (const auto& block : ui.blocks) {
        if (block.kind != "control") {
            continue;
        }
        const std::string id = block.id.empty() ? std::string{"value"} : block.id;
        auto              it = values->find(id);
        if (it == values->end()) {
            continue; // 结果里没有这个控件 (未提交 / 未知控件)
        }
        const std::string label = block.label.empty() ? id : block.label;
        if (!display.empty()) {
            display += ", ";
        }
        display += fmt::format("{}: {}", label, valueTextOf(*it));
    }
    return display;
}

bool interruptValueBool(const Json& values, std::string_view id, bool defaultValue) {
    const auto* v = valueOf(values, id);
    if (!v) {
        return defaultValue;
    }
    if (v->is_boolean()) {
        return v->get<bool>();
    }
    if (v->is_number()) {
        return v->get<double>() != 0.0;
    }
    if (v->is_string()) {
        // 与 preset::inputForm 的 bool 控件取值规则一致 ("true"/"yes"/"y"/"1")
        auto s = utilxx_base::toLower(utilxx_base::removeBetweenSpace(v->get<std::string>()));
        if (s == "true" || s == "yes" || s == "y" || s == "1") {
            return true;
        }
        if (s == "false" || s == "no" || s == "n" || s == "0") {
            return false;
        }
    }
    return defaultValue;
}

std::string
    interruptValueString(const Json& values, std::string_view id, std::string_view defaultValue) {
    const auto* v = valueOf(values, id);
    if (!v || v->is_null()) {
        return std::string{defaultValue};
    }
    if (v->is_string()) {
        return v->get<std::string>();
    }
    return jsonValueText(*v);
}

int64_t interruptValueInt(const Json& values, std::string_view id, int64_t defaultValue) {
    const auto* v = valueOf(values, id);
    if (!v) {
        return defaultValue;
    }
    if (v->is_number_integer() || v->is_number_unsigned()) {
        return static_cast<int64_t>(v->get<long long>());
    }
    if (v->is_number()) {
        return static_cast<int64_t>(v->get<double>());
    }
    if (v->is_string()) {
        double num = 0.0;
        if (parseNumberValue(v->get<std::string>(), num)) {
            return static_cast<int64_t>(num);
        }
    }
    return defaultValue;
}

double interruptValueDouble(const Json& values, std::string_view id, double defaultValue) {
    const auto* v = valueOf(values, id);
    if (!v) {
        return defaultValue;
    }
    if (v->is_number()) {
        return v->get<double>();
    }
    if (v->is_string()) {
        double num = 0.0;
        if (parseNumberValue(v->get<std::string>(), num)) {
            return num;
        }
    }
    return defaultValue;
}

// ---------------------------------------------------------------------------
// 组件桥接 (中断块 ↔ 组件项)
// ---------------------------------------------------------------------------

/// 差异对比的纯文本形态（描述层不再认识这个块，所以由本端给一份文本降解）
///
/// 格式：`@@ 路径`（有路径时）+ `- 旧行` + `+ 新行`；日志、`--jsonl` 与别的客户端的降级都用它。
std::string diffPlainText(const std::string& path, const std::string& oldStr, const std::string& newStr) {
    std::string out;
    if (!path.empty()) {
        out += "@@ " + path;
    }
    const auto appendLines = [&out](const std::string& text, const char* prefix) {
        std::size_t begin = 0;
        while (begin <= text.size()) {
            const std::size_t end = text.find('\n', begin);
            const std::string line
                = text.substr(begin, (end == std::string::npos ? text.size() : end) - begin);
            if (!line.empty()) {
                if (!out.empty()) {
                    out += '\n';
                }
                out += prefix;
                out += line;
            }
            if (end == std::string::npos) {
                break;
            }
            begin = end + 1;
        }
    };
    appendLines(oldStr, "- ");
    appendLines(newStr, "+ ");
    return out;
}

pluginxx::ui::ItemPtr itemOf(const InterruptUiBlock& block) {
    using pluginxx::ui::TextValue;

    // 文案: i18n 键优先, 字面文本作回退 (描述层统一用 TextValue 表达)
    const auto textOf = [](const std::string& key, const std::string& text) {
        TextValue value;
        value.key      = key;
        value.fallback = text;
        return value;
    };
    // 空行数 (中断描述里按终端行算) → 长度 u: 一行 ≈ 能力段默认格高
    const auto gapSizeOf = [](int lines) {
        return pluginxx::ui::SizeValue::of(
            static_cast<double>(std::max(0, lines)) * pluginxx::ui::gen::kDefaultCellHeight
        );
    };

    const int indentCols = std::max(0, block.indent);

    if (block.kind == "text") {
        auto item    = std::make_unique<pluginxx::ui::TextItem>();
        item->text   = textOf(block.textKey, block.text);
        item->color  = block.color;
        item->bold   = block.bold;
        item->dim    = block.dim;
        item->wrap   = block.wrap;
        return withIndentColumns(std::move(item), indentCols);
    }
    if (block.kind == "markdown") {
        auto item  = std::make_unique<pluginxx::ui::MarkdownItem>();
        item->text = block.text;
        return withIndentColumns(std::move(item), indentCols);
    }
    if (block.kind == "diff") {
        // 差异对比是客户端的专属块（`agentxx.Diff`），字段按客户端定义写在 client 容器里；
        // 纯文本与别的客户端的降级靠 `fallback`（库不认识这个块的字段含义）。
        // 直接建 ClientItem，不依赖进程里有没有装客户端定义。
        auto item       = std::make_unique<pluginxx::ui::ClientItem>();
        item->kindText  = "agentxx.Diff";
        item->setClientString("path", block.path);
        item->setClientString("oldStr", block.oldStr);
        item->setClientString("newStr", block.newStr);
        item->fallback = diffPlainText(block.path, block.oldStr, block.newStr);
        return withIndentColumns(std::move(item), indentCols);
    }
    if (block.kind == "image") {
        // 组件层没有"图片"元素: 降级为一行文本 —— 优先替代文本, 其次路径, 最后数据源
        // (都没有时输出占位, 不静默丢内容)
        std::string detail = block.alt;
        if (detail.empty()) {
            detail = block.path;
        }
        if (detail.empty() && !block.dataUrl.empty()) {
            detail = "内嵌图片";
        }
        if (detail.empty() && !block.fallback.empty()) {
            detail = block.fallback;
        }
        auto item  = std::make_unique<pluginxx::ui::TextItem>();
        item->text = textOf(
            "",
            detail.empty() ? std::string{"[图片]"} : fmt::format("[图片: {}]", detail)
        );
        item->color = block.color;
        return withIndentColumns(std::move(item), indentCols);
    }
    if (block.kind == "progress") {
        std::string lbl
            = block.label.empty() ? (block.text.empty() ? "" : block.text) : block.label;
        std::string textStr;
        if (block.progressTotal > 0.0) {
            if (!lbl.empty()) {
                textStr = fmt::format(
                    "[进度: {}/{} {}]",
                    block.progressValue,
                    block.progressTotal,
                    lbl
                );
            } else {
                textStr = fmt::format("[进度: {}/{}]", block.progressValue, block.progressTotal);
            }
        } else {
            if (!lbl.empty()) {
                textStr = fmt::format("[进度: {} {}]", block.progressValue, lbl);
            } else {
                textStr = fmt::format("[进度: {}]", block.progressValue);
            }
        }
        auto item   = std::make_unique<pluginxx::ui::TextItem>();
        item->text  = textOf(block.labelKey.empty() ? block.textKey : block.labelKey, textStr);
        item->color = block.color;
        return withIndentColumns(std::move(item), indentCols);
    }
    if (block.kind == "separator") {
        return withIndentColumns(std::make_unique<pluginxx::ui::DividerItem>(), indentCols);
    }
    if (block.kind == "gap") {
        auto item  = std::make_unique<pluginxx::ui::GapItem>();
        item->size = gapSizeOf(block.lines);
        return withIndentColumns(std::move(item), indentCols);
    }
    if (block.kind == "control") {
        if (block.control == "path") {
            std::string prompt = block.label.empty() ? block.id : block.label;
            auto        item   = std::make_unique<pluginxx::ui::TextItem>();
            item->text         = textOf(
                "",
                fmt::format(
                    "{}: [路径输入 ({})]",
                    prompt,
                    block.pathMode.empty() ? "file" : block.pathMode
                )
            );
            item->color = block.color;
            return withIndentColumns(std::move(item), indentCols);
        }
        auto item      = std::make_unique<pluginxx::ui::ControlItem>();
        item->id        = block.id;
        item->control   = block.control;
        item->label     = textOf(block.labelKey, block.label);
        item->help      = textOf(block.helpKey, block.help);
        item->value     = block.defaultValue.is_null() ? std::string{} : block.defaultValue.dump();
        item->integer   = block.integer;
        item->multiline = block.multiline;
        item->hasMin    = block.hasMin;
        item->min       = block.minValue;
        item->hasMax    = block.hasMax;
        item->max       = block.maxValue;
        item->hasStep   = block.step > 0.0;
        item->step      = block.step;
        for (const auto& opt : block.options) {
            pluginxx::ui::ControlOption out;
            out.valueJson = opt.value.is_null() ? std::string{} : opt.value.dump();
            out.label
                = textOf(opt.labelKey, opt.label.empty() ? jsonValueText(opt.value) : opt.label);
            out.color = opt.color;
            item->options.push_back(std::move(out));
        }
        // 注: `commitOnPick` 不进描述层 —— 它是"点击候选项即提交整份表单"的
        // **域内约定** (中断表单提交整份表单; 描述层只表达"值变化即派发")
        return withIndentColumns(std::move(item), indentCols);
    }
    if (block.kind == "submit") {
        // 确认/取消行: 域内用两个按钮表达 —— 描述层没有"表单提交"这一层
        // (见 plan §3.4), 点击后经动作通道回传 __submit / __cancel, 由中断表单处理
        const auto makeButton =
            [](pluginxx::ui::TextValue label, std::string_view actionId, std::string_view variant) {
                auto out = pluginxx::ui::build::button(
                    std::string_view{},
                    pluginxx::ui::build::call(std::string{actionId}),
                    variant
                );
                pluginxx::ui::as<pluginxx::ui::ButtonItem>(*out)->label = std::move(label);
                return out;
            };
        auto confirm = makeButton(
            textOf(
                block.labelKey.empty() ? std::string{"interrupt.confirm"} : block.labelKey,
                block.label
            ),
            kInterruptSubmitActionId,
            "normal"
        );
        auto cancel = makeButton(
            textOf(
                block.cancelLabelKey.empty() ? std::string{"interrupt.cancel"}
                                             : block.cancelLabelKey,
                block.cancelLabel
            ),
            kInterruptCancelActionId,
            "simple"
        );
        auto row          = pluginxx::ui::build::row(std::move(confirm), std::move(cancel));
        auto* rowItem     = pluginxx::ui::as<pluginxx::ui::RowItem>(*row);
        rowItem->hasGap   = true;
        rowItem->gap      = pluginxx::ui::SizeValue::of(pluginxx::ui::gen::kDefaultCellWidth * 2.0);
        rowItem->main     = "start";
        return withIndentColumns(std::move(row), indentCols);
    }
    if (block.kind == "custom") {
        // 自定义块已并入描述层: `props.items` 作为块数组展开, 其余按 fallback 文本
        if (block.props.is_object() && block.props.contains("items")) {
            auto parsed = pluginxx::ui::parseBlocks(block.props["items"]);
            if (!parsed.empty()) {
                auto column      = std::make_unique<pluginxx::ui::ColumnItem>();
                column->children = std::move(parsed);
                return withIndentColumns(std::move(column), indentCols);
            }
        }
        if (!block.fallback.empty()) {
            return withIndentColumns(pluginxx::ui::build::caption(block.fallback), indentCols);
        }
        return nullptr;
    }
    // 扩展组件 (表格/树/横排/分组/趋势图等): 块描述即组件描述, 按原始 JSON 解析
    if (block.raw.is_object() && block.raw.contains("kind")) {
        auto parsed = pluginxx::ui::parseBlock(block.raw);
        if (parsed != nullptr && parsed->isKnown()) {
            return parsed;
        }
    }
    return nullptr;
}

InterruptUiBlock blockOf(const pluginxx::ui::Item& item) {
    using pluginxx::ui::TextValue;

    // 缩进在描述层没有字段, 用 Padding 容器表达 (itemOf 的 indent → Padding 是反向):
    // 这里解包还原成域的 `indent` 列数, 否则本函数会把带缩进的块当成"未知组件"
    // 原样放进 raw, 域的 text/color 等字段全部丢失 (往返与纯文本降级都会受影响)
    // - 只解包"纯左缩进"的容器 (withIndentColumns 的产物); 其余边有留白时按普通容器保留
    if (const auto* padding = pluginxx::ui::as<pluginxx::ui::PaddingItem>(item);
        padding != nullptr && item.children.size() == 1) {
        constexpr double kCellWidth = pluginxx::ui::gen::kDefaultCellWidth;
        const double     left       = padding->hasPadding ? padding->padding.left : 0.0;
        const bool pureIndent = left > 0.0 && padding->padding.top <= 0.0
                                && padding->padding.right <= 0.0
                                && padding->padding.bottom <= 0.0;
        if (pureIndent && kCellWidth > 0.0) {
            InterruptUiBlock out  = blockOf(*item.children.front());
            out.indent           += static_cast<int>(std::lround(left / kCellWidth));
            return out;
        }
    }

    // TextValue → (i18n 键, 字面文本)
    const auto splitText = [](const TextValue& value, std::string& key, std::string& text) {
        key  = value.key;
        text = value.fallback;
    };

    const std::string_view kindName = item.kindName();
    InterruptUiBlock       b;
    // 未识别的空 kind 按文本块处理 (与旧模型 "kind 为空 → 当 text" 一致)
    const bool blankKind = item.kind == pluginxx::ui::BlockKind::Unknown && kindName.empty();
    b.kind = blankKind ? std::string{"text"} : std::string{kindName};

    if (item.kind == pluginxx::ui::BlockKind::Text || blankKind) {
        b.kind = "text";
        if (const auto* text = pluginxx::ui::as<pluginxx::ui::TextItem>(item)) {
            splitText(text->text, b.textKey, b.text);
            b.color = text->color;
            b.bold  = text->bold;
            b.dim   = text->dim;
            b.wrap  = text->wrap;
        }
    } else if (item.kind == pluginxx::ui::BlockKind::Markdown) {
        b.kind = "markdown";
        if (const auto* markdown = pluginxx::ui::as<pluginxx::ui::MarkdownItem>(item)) {
            b.text = markdown->text;
        }
    } else if (item.kind == pluginxx::ui::BlockKind::Client && kindName == "agentxx.Diff") {
        b.kind = "diff";
        if (const auto* diff = pluginxx::ui::as<pluginxx::ui::ClientItem>(item)) {
            b.path   = std::string{diff->clientString("path")};
            b.oldStr = std::string{diff->clientString("oldStr")};
            b.newStr = std::string{diff->clientString("newStr")};
        }
    } else if (item.kind == pluginxx::ui::BlockKind::Divider) {
        b.kind = "separator";
    } else if (item.kind == pluginxx::ui::BlockKind::Gap) {
        b.kind = "gap";
        if (const auto* gap = pluginxx::ui::as<pluginxx::ui::GapItem>(item)) {
            b.lines = std::max(
                0,
                static_cast<int>(
                    std::lround(gap->size.value / pluginxx::ui::gen::kDefaultCellHeight)
                )
            );
        }
    } else if (const auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(item)) {
        b.kind    = "control";
        b.id      = item.id;
        b.control = control->control;
        splitText(control->label, b.labelKey, b.label);
        splitText(control->help, b.helpKey, b.help);
        b.defaultValue = control->value.empty() ? Json{} : Json::parse(control->value);
        b.integer      = control->integer;
        b.multiline    = control->multiline;
        b.hasMin       = control->hasMin;
        b.minValue     = control->min;
        b.hasMax       = control->hasMax;
        b.maxValue     = control->max;
        b.step         = (control->hasStep && control->step > 0.0) ? control->step : 1.0;
        b.commitOnPick = false; // 域内约定, 不写入描述
        for (const auto& opt : control->options) {
            InterruptUiOption out;
            out.value = opt.valueJson.empty() ? Json{} : Json::parse(opt.valueJson);
            splitText(opt.label, out.labelKey, out.label);
            out.color = opt.color;
            b.options.push_back(std::move(out));
        }
    } else {
        // 扩展组件: 整项按描述层的 JSON 形态原样带走 (渲染/纯文本按 raw 解释)
        b.raw = pluginxx::ui::dumpItem(item);
    }
    return b;
}

// ---------------------------------------------------------------------------
// 纯文本降级
// ---------------------------------------------------------------------------

std::string interruptUiPlainText(const InterruptUi& ui, int width) {
    // 统一走描述层的纯文本降级: 与 TUI 渲染同一套组件语义 (表格/树/图表不再被丢弃)
    std::vector<pluginxx::ui::ItemPtr> items;
    items.reserve(ui.blocks.size());
    for (const auto& block : ui.blocks) {
        if (block.kind == "submit") {
            continue; // 提交行只有交互语义, 纯文本不输出
        }
        if (auto item = itemOf(block)) {
            items.push_back(std::move(item));
            continue;
        }
        if (!block.fallback.empty()) {
            items.push_back(withIndentColumns(
                pluginxx::ui::build::caption(block.fallback),
                std::max(0, block.indent)
            ));
        }
    }
    return pluginxx::ui::plainText(items, width);
}

} // namespace middleware
} // namespace agentxx
