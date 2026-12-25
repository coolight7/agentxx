#pragma once

#include "pluginxx/ui.h"
#include "utilxx_base/json.h"
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace middleware {

/// 中断表单的提交/取消动作 id (**域内约定**, 不是描述层字段)
///
/// 描述层没有"表单 + 提交"这一层 (控件值变化即派发, 见 plan §3.4); 中断的
/// "一次提交整份表单"由客户端域内实现: 提交行由 [itemOf] 映射成两个按钮, 点击后
/// 经动作通道回传本 id, 由中断表单收集各控件当前值后提交。
inline constexpr std::string_view kInterruptSubmitActionId = "__submit";
inline constexpr std::string_view kInterruptCancelActionId = "__cancel";

/// 中断 UI 分段 (头行/摘要行的分段文本, 例如 "[Permission] " + 工具名 + 权限分类)
struct InterruptUiSegment {
    /// 字面文本 (labelKey 为空时使用; 客户端渲染语言不匹配时的回退)
    std::string text;
    /// 客户端 i18n 键 (客户端优先解析; 其他前端/缺键时回退 text)
    std::string labelKey;
    /// 分段用途提示 (客户端按它的含义特化渲染)
    /// - 空: 普通文本
    /// - "tool": 工具名 —— 客户端可用该工具的特化显示名替换
    ///   (如 `agentxx_filesystem_write` -> `Write`)。显示名由工具渲染器给出,
    ///   尚未就绪时客户端**该段留空** (不显示原始工具名, 避免下一帧跳变);
    ///   没有注册渲染器的工具才回退本段的字面文本
    std::string kind;
    /// 主题色名: error / accent / hint / normal / thinking / tool (空 = normal)
    std::string color;
    bool        bold = false;
    bool        dim  = false;

    static InterruptUiSegment fromJson(const utilxx_base::Json& j);
    utilxx_base::Json         toJson() const;
};

/// 中断头行描述
///
/// - `segments` 非空: 完全按分段渲染 (客户端不附加任何语义)
/// - `segments` 为空: 客户端渲染通用默认前缀 (i18n 键 `interrupt.header`)
struct InterruptUiHeader {
    /// 自定义分段 (空 = 客户端默认前缀)
    std::vector<InterruptUiSegment> segments;

    static InterruptUiHeader fromJson(const utilxx_base::Json& j);
    utilxx_base::Json        toJson() const;
};

/// 中断折叠摘要 (处理完成后的中断消息默认只渲染这一行)
///
/// 一条中断消息的处理状态落定后 (已确认/已取消/已过期) 客户端把它折叠成一行:
/// 标记 + 摘要分段 + 补充说明 + 处理结果。本结构只描述其中**补充信息**那一段;
/// 结果文案与列宽预算由客户端决定 (状态语义只有客户端知道)。
///
/// 整份为空时客户端按通用规则生成折叠行 (复用头行分段 + 首个内容块的首行)。
struct InterruptUiSummary {
    /// 摘要分段 (空 = 复用 header.segments; header 也为空时用客户端默认前缀)
    std::vector<InterruptUiSegment> segments;
    /// 目标 / 补充说明 (单行; 客户端按剩余列宽截断, 放不下时整段省略)
    std::string detail;
    /// detail 的 i18n 键 (客户端优先解析; 缺键回退 detail)
    std::string detailKey;

    bool empty() const {
        return segments.empty() && detail.empty() && detailKey.empty();
    }

    static InterruptUiSummary fromJson(const utilxx_base::Json& j);
    utilxx_base::Json          toJson() const;
};

/// 控件候选项 (kind=control 的 buttons / select 控件使用)
///
/// - `value` 为选中后写入结果的**原始值** (字符串/数值/布尔均可)
/// - `labelKey` 非空时客户端优先解析该 i18n 键, 缺键回退 `label`
struct InterruptUiOption {
    /// 选中时写入结果的原始值 (缺失按空字符串)
    utilxx_base::Json value;
    /// 字面标签
    std::string label;
    /// 客户端 i18n 键 (优先)
    std::string labelKey;
    /// 文本色覆盖 (空 = 按控件样式; 如 "error" 用于高危操作)
    std::string color;

    static InterruptUiOption fromJson(const utilxx_base::Json& j);
    utilxx_base::Json        toJson() const;
};

/// 中断描述块 (客户端按 blocks 顺序渲染; 内容块与控件块可任意混排)
///
/// kind (块类型):
/// - `text`      文本行 (`text`/`textKey` + color/bold/dim/wrap/indent)
/// - `markdown`  markdown 富文本块 (客户端按 markdown 渲染; 行式前端打印原文)
/// - `diff`      差异对比 (`path`/`oldStr`/`newStr`)
/// - `image`     图片 (`dataUrl` 或 `path` + `alt`/`maxHeight`; 无图主程序降级为一行文本)
/// - `progress`  进度 (`progressValue`/`progressTotal` + `label`/`labelKey` 或 `text`/`textKey`;
///               `progressTotal` 为 0 表示不确定态)
/// - `separator` 分隔线 (`indent`)
/// - `gap`       空行 (`lines` 行)
/// - `control`   交互控件 (值进入结果 `values[id]`, 见下)
/// - `submit`    确认/取消行 (`label`/`labelKey` = 确认, `cancelLabel`/`cancelLabelKey` = 取消)
/// - `custom`    扩展块 (`props.items` 为组件项数组, 直接展开成内容;
///               无 `props.items` 时输出 `fallback` 文本)
///
/// control (控件形态; 形态即语义, **没有** "参数类型" 概念):
/// - `buttons`  横排按钮 (`options`; `commitOnPick` = 点击即选中并提交整份表单)
/// - `select`   竖排单选列表 (`options`; 键盘 ↑↓ 选择, 提交行提交)
/// - `text`     文本输入框 (`multiline` 预留)
/// - `number`   数值控件 (`integer`/`min`/`max`/`step`)
/// - `checkbox` 勾选项 (布尔值)
/// - `path`     路径选择 (`pathMode` = file/dir/multi, `filter` = 扩展名白名单;
///               由主程序用自己的文件选择器取值, 无选择器的主程序按文本输入降级)
///
/// 未知 kind / 未知 control: 客户端渲染 fallback 文本或诊断行, 不使整份描述失效
/// (向前兼容, 且不静默丢内容)。
struct InterruptUiBlock {
    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节
    /// 缺省值 (checkbox = 布尔; number = 数值; 其余 = 候选项值/文本)
    utilxx_base::Json defaultValue;

    // ---- custom (扩展块: 组件项数组 + 降级文本) ----
    /// 组件项数组 (原样展开; 空/非法时用 `fallback`)
    utilxx_base::Json props;

    /// 解析时的原始 JSON (对象; 非对象输入为空)
    ///
    /// 用途: 内容块除本结构映射的字段外, 还可直接使用 `agentxx.ui.item` schema
    /// 的组件 (表格/树/横排/分组/趋势图等) —— 这些组件的字段不做逐个映射, 而是
    /// 由前端按原始 JSON 解析。程序化构造块时也可写入本字段来表达扩展组件。
    /// 序列化 (`toJson`) 以它为基础, 保证扩展字段往返不丢。
    utilxx_base::Json raw;
    /// 块类型 (见上)
    std::string kind;

    // ---- text / markdown: 文本内容 ----
    /// 字面文本 (markdown 块为 markdown 源码)
    std::string text;
    /// `text` 块的 i18n 键 (客户端优先解析, 缺键回退 `text`)
    std::string textKey;

    // ---- text 样式 ----
    /// 主题色名 (error/accent/hint/normal/thinking/tool; 空 = normal)
    std::string color;

    // ---- diff ----
    std::string path;
    std::string oldStr;
    std::string newStr;

    // ---- image ----
    /// 图片数据 (data:image/...;base64,... 或 http URL; 与 path 二选一)
    std::string dataUrl;
    /// 替代文本
    std::string alt;
    /// 最大高度 (0 = 不限)
    int maxHeight = 0;

    // ---- progress ----
    double progressValue = 0.0;
    double progressTotal = 0.0;

    // ---- control: path ----
    /// 路径模式 (file / dir / multi; 默认 file)
    std::string pathMode = "file";
    /// 文件扩展名白名单 (如 .png, .jpg)
    std::vector<std::string> filter;

    // ---- control: 标识与标签 ----
    /// 控件 id (结果 `values` 的键; 同一描述内必须唯一)
    std::string id;
    /// 控件形态 (buttons/select/text/number/checkbox; 见上)
    std::string control;
    /// 控件标签 (渲染在控件上方; 空 = 不渲染标签行)
    std::string label;
    /// 控件标签的 i18n 键 (优先)
    std::string labelKey;
    /// 控件说明 (渲染在标签下方, 按宽度硬折行; 空 = 不渲染)
    std::string help;
    /// 控件说明的 i18n 键 (优先)
    std::string helpKey;

    // ---- submit ----
    /// 取消标签 (空 = 客户端 i18n 默认 "取消")
    std::string cancelLabel;
    /// 取消标签的 i18n 键 (优先)
    std::string cancelLabelKey;
    /// 内容为空时的降级文本 (行式前端/未知内容时打印)
    std::string fallback;

    // ---- control: 取值 ----
    /// 候选项 (buttons/select)
    std::vector<InterruptUiOption> options;
    double                         minValue = 0.0;
    double                         maxValue = 0.0;
    /// 步进量 (<=0 按 1)
    double step = 1.0;
    /// 左侧缩进空格数
    int indent = 0;

    // ---- gap ----
    int  lines = 1;
    bool bold  = false;
    bool dim   = false;
    /// 按可用宽度硬折行 (false = 单行, 超宽右缘裁剪)
    bool wrap = false;
    /// buttons: 点击即选中并提交整份表单 (一问一答形态)
    bool commitOnPick = false;

    // ---- control: number ----
    /// 仅接受整数 (校验/步进规则)
    bool integer = false;
    /// 下界 (hasMin = false 表示不限)
    bool hasMin = false;
    /// 上界 (hasMax = false 表示不限)
    bool hasMax = false;

    // ---- control: text ----
    /// 多行输入框 (**预留字段, 当前按单行渲染**)
    bool multiline = false;

    static InterruptUiBlock fromJson(const utilxx_base::Json& j);
    utilxx_base::Json       toJson() const;
};

/// 中断 UI 描述 (整份下发; 服务端声明, 客户端通用渲染)
///
/// 一条中断请求对应**一份表单** (客户端渲染为一条消息): blocks 内可含多个
/// 控件块, 用户一次提交全部值。
///
/// 结果约定 (`{"values": {控件 id: 值}}`, 见 [makeInterruptResult]):
/// - 键 = 描述中 `control` 块的 id; 值 = 控件当前值
///   (checkbox = 布尔 / number = 数值 / buttons|select = 候选项 value / text = 字符串)
/// - 空对象 = 用户未提交 (取消/中断过期): 处理方按未应答处理
///
/// **无历史版本兼容**: 本结构即 schema 首版 (`version = 1`), 客户端不检测版本;
/// 描述缺失/非法按约定错误处理 (渲染诊断行, 不可交互)。
struct InterruptUi {
    /// schema 版本 (当前 1; 仅作后续破坏性变更的标记位, 客户端不做版本分支)
    int version = 1;
    /// 头行
    InterruptUiHeader header;
    /// 折叠摘要 (可选: 已处理的中断消息折叠成一行时使用)
    InterruptUiSummary summary;
    /// 描述块列表 (按顺序渲染)
    std::vector<InterruptUiBlock> blocks;

    bool empty() const {
        return blocks.empty() && header.segments.empty() && summary.empty();
    }

    static InterruptUi fromJson(const utilxx_base::Json& j);
    utilxx_base::Json  toJson() const;
};

/// 中断结果生成 (客户端提交后回传的 JSON 形态; 与 agent 侧解析规则一致)
///
/// 结果**恒为对象形态**: `{"values": {控件 id: 值}}`
/// - 非对象 values 统一为空对象 (取消/未提交时为空对象)
utilxx_base::Json makeInterruptResult(const utilxx_base::Json& values);

/// 中断处理结果展示文本 (服务端写入中断行的 `interruptResult` 字段)
///
/// 按描述里 `control` 块的顺序拼接 "标签: 值, ...": 标签取 `label`, 为空时用
/// 控件 id; 结果里没有的控件不参与。只用于界面展示, 不参与业务取值。
/// - `result`: 客户端应答的结果对象 (`{"values": {...}}`) 或纯 values 对象
/// - 返回空串: 结果不是对象 / 没有可展示的控件值 (如无控件表单)
std::string interruptResultText(const InterruptUi& ui, const utilxx_base::Json& result);

/// 结果值容错读取 (结果对象或其内层 `values` 对象均可传入)
///
/// - 对象含 `values` 对象时自动逐层展开 (兼容整体结果对象与纯 values 对象两种形式)
/// - 未命中 id / 类型不符时返回 defaultValue
/// - 布尔值规则: 布尔值直取; 字符串 "true"/"yes"/"y"/"1" 视为 true
///   (与 [preset::inputForm] 生成的 bool 控件取值规则一致)
bool interruptValueBool(
    const utilxx_base::Json& values,
    std::string_view         id,
    bool                     defaultValue = false
);
std::string interruptValueString(
    const utilxx_base::Json& values,
    std::string_view         id,
    std::string_view         defaultValue = {}
);
int64_t interruptValueInt(
    const utilxx_base::Json& values,
    std::string_view         id,
    int64_t                  defaultValue = 0
);
double interruptValueDouble(
    const utilxx_base::Json& values,
    std::string_view         id,
    double                   defaultValue = 0.0
);

/// 中断块 → 组件项 (`agentxx.ui.item` schema; 两个描述层之间的**唯一映射**)
///
/// 用途: TUI 渲染、纯文本降级与"用组件构建器拼中断描述"都走这一条路径 ——
/// 内容块与扩展组件 (表格/树/横排/分组/趋势图/计量条等) 只有一份转换实现。
///
/// - `text` / `markdown` / `diff` / `separator` / `gap` / `control` / `submit` /
///   `custom` 由本结构的具名字段映射 (i18n 键由调用方在此之前解析 —— 组件层
///   不含"文案键"概念, 见 [InterruptUiBlock])
/// - 其余 kind 按块 `raw` (即组件描述本身) 解析
/// - 无法映射 (未知 kind / 解析失败) 返回 `std::nullopt`, 调用方按 `fallback`
///   文本降级 (无 `fallback` 则跳过, 向前兼容)
std::optional<pluginxx::ui::Item> itemOf(const InterruptUiBlock& block);

/// 组件项 → 中断块 (反向映射)
///
/// 用途: 用 `pluginxx::ui::Items` 构建器构造中断描述 (`blocksOf` 的单项版本)。
/// 转换后的块以**组件原始 JSON** 作 `raw`, 因此表格/树/趋势图等扩展组件往返不丢
/// 内容; 需要控件/文案键等中断层字段时请直接构造 [InterruptUiBlock]。
InterruptUiBlock blockOf(const pluginxx::ui::Item& item);

/// 描述降级为纯文本 (行式前端/日志/FFI 文本主程序用)///
/// - text/markdown: 原文 (markdown 不解析, 保留源码)
/// - diff: 统一 diff 文本 (路径行 + 上下文/增删行)
/// - separator: "---"; gap: 空行
/// - control: "标签: 候选项/默认值 (控件形态)" 说明行
/// - submit: 不输出 (仅交互语义)
/// - custom: fallback 文本
/// - 其余 kind (表格/树/横排/分组/键值/趋势图/计量条等扩展组件): 按
///   `agentxx.ui.item` 同一份 schema 解析块描述, 复用 [pluginxx::ui::plainText]
///   输出 (未知 kind 走 `fallback`, 不静默丢内容)
///
/// - `args`:
///     - [width] 折行宽度 (<=0 不折行)
std::string interruptUiPlainText(const InterruptUi& ui, int width = 0);

} // namespace middleware
} // namespace agentxx
