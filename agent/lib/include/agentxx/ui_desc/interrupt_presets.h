#pragma once

#include "agentxx/ui_desc/interrupt_ui.h"
#include "pluginxx/ui.h"
#include "utilxx_base/json.h"
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace agentxx {
namespace middleware {

/// 预设模板与块构造 helper (生产者侧使用; 客户端只处理生成出的描述)
///
/// 设计意图: 中断描述本身**不含** "参数类型" 概念 (控件形态即语义), 但很多
/// 询问只需要 "若干类型化输入 + 确认" 这种常见形态 —— 该形态由本命名空间内的
/// 预设模板生成, 类型 → 控件的映射只存在于此处; 自定义版式的生产者可直接用
/// 下面的块构造 helper 构造 [InterruptUi::blocks], 或直接构造 [InterruptUiBlock]。
///
/// 文案约定: 内置预设模板与固定文案只声明 **i18n 键** (labelKey/helpKey/textKey),
/// 字面文本留空 —— 文案由客户端词表提供, 避免同一文案在服务端与客户端两处
/// 重复维护; 调用方自定义的字面文本 (无对应键) 仍按字面渲染。
namespace preset {

/// 类型化输入项声明 (**仅生产者侧使用**, 不是协议字段)
struct InputSpec {
    /// 控件标签 (渲染在控件上方; 空 = 不渲染标签行)
    std::string label;
    /// 控件说明 (渲染在标签下方, 按宽度硬折行; 空 = 不渲染)
    std::string depict;
    /// 取值类型: bool / int / double / string / enum (空按 string 处理)
    std::string type;
    /// 默认值 (空 = 按类型取默认: bool=false, enum=首项, 数值=0, 文本=空)
    std::string defaultValue;
    /// type=enum 的候选值
    std::vector<std::string> enumValues;
};

// ---------------------------------------------------------------------------
// 块构造 helper (按需组合自定义描述)
// ---------------------------------------------------------------------------

/// 候选项构造 (value 为结果中的原始值)
InterruptUiOption
    option(std::string value, std::string label, std::string labelKey = {}, std::string color = {});

/// 组件树 → 中断块数组 (每个组件一项, 顺序保持)
///
/// 用途: 直接用描述层构建器 (`pluginxx::ui::build` / kit, 或程序化构造组件项)
/// 构造中断描述 —— 表格/树/横排/分组/键值/趋势图/进度等组件因此同样能用在中断里
/// (无需手写 JSON), 且与插件 UI 共享同一套渲染与测试。
///
/// - 结果块的 `raw` 为组件原始 JSON, 渲染/纯文本降级按描述层解释
/// - 需要控件 (带 i18n 键) 或中断层专有字段时, 直接构造 [InterruptUiBlock] 与本
///   函数产出的块混排即可
std::vector<InterruptUiBlock> blocksOf(const std::vector<pluginxx::ui::ItemPtr>& items);

/// 内容块 (任意组件项; 与 [blocksOf] 的单项等价)
InterruptUiBlock contentBlock(const pluginxx::ui::Item& item);

/// 表格块 (中断里的路径/候选项清单等; 表头为字面文本)
/// - `columns`: {标题, 对齐(left|center|right), 固定列宽(0 = 自动分配)}
/// - `rows`: 每行若干单元格字符串 (列数与 columns 一致)
InterruptUiBlock tableBlock(
    const std::vector<std::tuple<std::string, std::string, int>>& columns,
    const std::vector<std::vector<std::string>>&                  rows
);

/// 树块 (子代理任务/目录结构等层级数据; 节点 label 为字面文本)
/// - `nodes`: 顶层节点列表, 层级由 `children` 嵌套表达
InterruptUiBlock treeBlock(std::vector<pluginxx::ui::TreeNode> nodes);

/// 计量条块 (上下文占用/额度等; label/unit 为字面文本)
InterruptUiBlock meterBlock(
    std::string                                 label,
    double                                      value,
    double                                      total,
    std::vector<std::pair<double, std::string>> thresholds = {}
);

/// 文本行 (字面文本)
InterruptUiBlock textBlock(
    std::string text,
    std::string color  = {},
    int         indent = 0,
    bool        wrap   = false,
    bool        bold   = false,
    bool        dim    = false
);

/// 文本行 (i18n 键优先, 字面文本作回退)
InterruptUiBlock textBlockKey(
    std::string textKey,
    std::string text,
    std::string color  = {},
    int         indent = 0,
    bool        wrap   = false,
    bool        bold   = false,
    bool        dim    = false
);

/// markdown 富文本块 (客户端按 markdown 渲染; 行式前端打印原文)
InterruptUiBlock markdownBlock(std::string markdown, int indent = 0);

/// 差异对比块
InterruptUiBlock diffBlock(std::string path, std::string oldStr, std::string newStr);

/// 分隔线
InterruptUiBlock separatorBlock(int indent = 0);

/// 空行
InterruptUiBlock gapBlock(int lines = 1);

/// 图片块 (dataUrl 或 path 二选一; alt 与 maxHeight 可选)
InterruptUiBlock imageBlock(
    std::string pathOrDataUrl,
    std::string alt       = {},
    int         maxHeight = 0,
    bool        isDataUrl = false
);

/// 进度块 (progressTotal <= 0 表示不确定态)
InterruptUiBlock progressBlock(
    double      value,
    double      total    = 0.0,
    std::string label    = {},
    std::string labelKey = {}
);

/// 确认/取消行 (label/labelKey 空 = 客户端 i18n 默认 "确认"/"取消")
InterruptUiBlock submitBlock(
    std::string label          = {},
    std::string labelKey       = {},
    std::string cancelLabel    = {},
    std::string cancelLabelKey = {}
);

/// 权限分类的 i18n 键 (内置分类 -> 客户端词表键; 其它返回空)
///
/// - 内置分类: `filesystem_read` -> `interrupt.permission.read`,
///   `filesystem_write` -> `interrupt.permission.write`
/// - 插件自定义分类 (自由字符串) 返回空: 调用方只给它字面文本, 由客户端原样显示
std::string permissionCategoryLabelKey(std::string_view category);

/// 横排按钮控件 (commitOnPick = 点击即选中并提交; 一问一答形态)
InterruptUiBlock buttonControl(
    std::string                    id,
    std::vector<InterruptUiOption> options,
    std::string                    label        = {},
    std::string                    labelKey     = {},
    utilxx_base::Json              defaultValue = {},
    bool                           commitOnPick = true
);

/// 勾选控件 (布尔值)
InterruptUiBlock checkboxControl(
    std::string id,
    std::string label,
    std::string labelKey     = {},
    bool        defaultValue = false,
    std::string help         = {},
    std::string helpKey      = {}
);

/// 文本输入控件
InterruptUiBlock textControl(
    std::string id,
    std::string label        = {},
    std::string labelKey     = {},
    std::string defaultValue = {},
    bool        multiline    = false,
    std::string help         = {}
);

/// 数值控件 (- 输入 +; integer/min/max/step)
InterruptUiBlock numberControl(
    std::string id,
    std::string label        = {},
    std::string labelKey     = {},
    double      defaultValue = 0.0,
    bool        integer      = false,
    double      step         = 1.0
);

/// 竖排单选列表控件
InterruptUiBlock selectControl(
    std::string                    id,
    std::vector<InterruptUiOption> options,
    std::string                    label        = {},
    std::string                    labelKey     = {},
    utilxx_base::Json              defaultValue = {},
    std::string                    help         = {}
);

/// 路径选择控件 (mode = file / dir / multi, filter 为扩展名列表)
InterruptUiBlock pathControl(
    std::string              id,
    std::string              label        = {},
    std::string              labelKey     = {},
    std::string              mode         = "file",
    std::vector<std::string> filter       = {},
    utilxx_base::Json        defaultValue = {},
    std::string              help         = {},
    std::string              helpKey      = {}
);

// ---------------------------------------------------------------------------
// 预设模板
// ---------------------------------------------------------------------------

/// 类型化输入表单 (预设模板: 类型 → 控件形态的映射集中在此)
///
/// - 每个输入项: 标签行 (accent, bold) + 说明行 (hint, 硬折行) + 控件
///   (bool→buttons 是/否且点击即提交 / enum→select / int|double→number /
///    string→text) + 输入项间空行
/// - 控件 id: 单输入项为 `value`; 多输入项为 `value1`..`valueN`
/// - 结果形态: `{"values": {"value": "true"}}` / `{"values": {"value1": ..., "value2": ...}}`
/// - 输入项为空时只渲染确认/取消行 (仅确认类询问)
InterruptUi inputForm(const std::vector<InputSpec>& inputs);

/// 是/否确认卡片 (预设模板; 用于 repeat_toolcall 类 "是否继续" 询问)
struct ConfirmCardOptions {
    /// 标题行 (accent, bold; 空 = 不渲染)
    std::string title;
    /// 说明文本 (markdown 块; 空 = 不渲染)
    std::string text;
    /// "是"按钮标签 (字面文本; 与 [yesLabelKey] 同时给出时以键为准, 文本忽略)
    std::string yesLabel;
    /// "是"按钮标签的 i18n 键 (空且 [yesLabel] 也为空时取 i18n `interrupt.yes`)
    std::string yesLabelKey;
    /// "否"按钮标签 (字面文本; 与 [noLabelKey] 同时给出时以键为准, 文本忽略)
    std::string noLabel;
    /// "否"按钮标签的 i18n 键 (空且 [noLabel] 也为空时取 i18n `interrupt.no`)
    std::string noLabelKey;
    /// 结果控件 id (取值 "true"/"false"; 处理方按该 id 读结果)
    std::string controlId = "allow";
    /// 默认选中项 (false = 默认 "否", 安全语义)
    bool defaultValue = false;
    /// 是否附 "记住此选择" 勾选项 (id = "remember")
    bool remember = false;
};

InterruptUi confirmCard(const ConfirmCardOptions& opts);

/// 权限询问卡片 (预设模板; 由权限服务端构造, 客户端不关心 permission 语义)
///
/// - 头行三段 (客户端只按分段数据渲染):
///   - 权限标记 (i18n `interrupt.permissionBadge`, error + bold)
///   - 工具名 (accent + bold, `kind = "tool"`): 客户端用该工具的**特化显示名**
///     替换 (如 `agentxx_filesystem_write` -> `Write`), 显示名未就绪时该段留空
///   - 权限名 (内置分类给 i18n 键 `interrupt.permission.read|write`, 插件自定义
///     分类只给字面文本): **读/写只靠颜色区分** (`hint` / `thinking`), 不加粗
///     (加粗是界面统一的排版语义, 不能拿来表达业务分类)
/// - 折叠摘要: `summary.detail = target` (已处理的中断消息折叠成一行时显示目标)
/// - 目标描述 (hint, 硬折行); 目标为目录 (规范化路径带尾斜杠) 时紧随生效范围提示行
///   (textKey = `interrupt.rememberDir`, hint, 硬折行): 点击授权或完全授权均表示
///   同时授权子目录与文件
///   + 空行 + "记住此选择" 勾选 (id = "remember", i18n `interrupt.remember`)
///   + "完全授权所有权限" 勾选 (id = "allowAll", i18n `interrupt.allowAll`)
///   + 空行 + 允许/拒绝提交按钮
///   (控件 id = "decision", 点击即提交, i18n `interrupt.allow`/`interrupt.deny`)
/// - 文案只给 i18n 键, 不携带字面文本 (见命名空间说明)
/// - 结果形态: `{"values": {"decision": "true", "remember": false, "allowAll": false}}`
InterruptUi
    permissionCard(std::string_view toolName, std::string_view category, std::string_view target);

/// 权限询问卡片 (多目标: 把一批目标合并成一次询问)
/// - 用于一次工具调用枚举出多个待批准目标的场合 (如文件系统 list / glob / grep 的条目):
///   一次询问列出这批目标, 应答覆盖整批
/// - 目标行逐条列出 `• {target}`, 最多列前 20 条, 超出时末行写 `• … (+N)`
///   (只提示数量, 不逐条列出; 请求本身仍带全部目标)
/// - `summary.detail`: 单目标 = 该目标; 多目标 = `首个目标 (+N)`
/// - 有任一目标为目录 (规范化路径带尾斜杠) 时附 `interrupt.rememberDir` 提示行
/// - 头行与勾选/按钮与单目标版本一致
InterruptUi permissionCard(
    std::string_view                toolName,
    std::string_view                category,
    const std::vector<std::string>& targets
);

} // namespace preset
} // namespace middleware
} // namespace agentxx
