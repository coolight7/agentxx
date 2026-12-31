#pragma once

/// 通用 UI 组件渲染 (唯一实现: 插件面板 / Info 段落 / 工具消息装饰 / 通用 overlay /
/// 中断描述内容块全部经此渲染)
///
/// 组件描述由**界面描述层** [pluginxx::ui] 定义 (模型/解析/降级适配/纯文本降级,
/// 独立库 cxx_pluginxx_ui, 见 `pluginxx/ui.h`), 与渲染器无关: TUI 与将来的 GUI
/// 客户端共用同一份描述, 各自只实现渲染。本模块是它在本终端的**唯一渲染实现**:
/// - 解析: `pluginxx::ui::parseBlocks` (未知块不使整份描述失效)
/// - 适配: `adaptItems` 按本客户端能力 (`tuiUiCapabilities`) 降级, 保证渲染层
///   只会收到本客户端声明支持的组件 (渲染层不再写"我不支持谁"的分支)
/// - 渲染产出"行模型" ([UiRow]): 元素 + 行数 + 元素内可命中区域
/// - 高度估算 = 各行行数之和; 由 [measureItem] 走同一条渲染路径得出, 不存在两套判定
///
/// 尺寸定义: 描述里的长度一律是 u (GUI 1u = 1 逻辑像素), 终端按能力段的
/// `cell` (每个字符格相当于多少 u) 换算成列/行 (见 [tuiUiCapabilities]), 换算只
/// 发生在渲染时; 留白换算成 0 时该留白消失, 固定尺寸给正数时至少占 1 格。
///
/// 命中判定说明:
/// - 行模型里的 [UiHitRegion] 使用**行元素局部坐标**; 顶层组件行在
///   [renderItem] 中附加 `reflect`, 命中时先定位到行, 再按局部坐标判定具体区域
/// - 滚动容器内的命中不要用 `reflect`, 应经 [Scrollable::hitTestItem] 定位子项
///   (滚动容器测量子项时会用临时大框布局, 视口外子项的反射框会残留)
///
/// 相关: 插件按钮样式见 [plugin_ui_items.h]; 主题色见 [tui_theme.h]
#include "agentxx-client/io/tui/framework/ui_hit.h"
#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "agentxx/ui_desc/interrupt_ui.h"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "markdown/dom_builder.hpp"
#include "pluginxx/ui.h"
#include "utilxx_base/json.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace client {

/// 表单提交动作 id (插件面板/overlay 表单经动作通道回传; **域内约定**, 不是描述层字段)
/// - 提交: `actionId = "__submit"`, 参数 `{"values":{控件id:值}}`
/// - 取消: `actionId = "__cancel"`
/// - "点击即提交"的控件 (中断一问一答) 点击后回传: `actionId = 控件 id`, 参数同上
///
/// 取值与中断表单的域内约定同源 (见 `middleware::kInterruptSubmitActionId`)
inline constexpr std::string_view kFormSubmitActionId = middleware::kInterruptSubmitActionId;
inline constexpr std::string_view kFormCancelActionId = middleware::kInterruptCancelActionId;

/// 本客户端 (TUI) 的界面能力段
///
/// 内容即"如实上报": 实际支持的组件/控件、每个字符格相当于多少 u、默认行距。
/// 插件经主程序能力通道读到同一份内容 (`agentxx.client.ui`), 据此选择用什么组件;
/// `adaptItems` 也按它做降级。
/// - 不支持的组件: `Stack` (叠放, 降级为最后一个子节点)、`Image` (图片, 降级为
///   `alt` 文本)；别的客户端的块 (`<客户端>.<名字>`) 整块忽略，本客户端命名空间里
///   不认识的块按未知组件处理 (有 `fallback` 就画它)
/// - 支持的控件形态: buttons / select / checkbox / switch / text / number / password
///   (password 与 text 同一套输入与派发, 只是显示文本打码)
/// - 列表块 `ListViewBase` / `ListView` 按终端形式渲染 (项、菜单与列表动作排成可点
///   行/按钮; 封面与图标不画, 详见 `renderListBlock`)
const pluginxx::ui::Capabilities& tuiUiCapabilities();

/// 输入栏是否使用终端自身的光标显示输入位置
///
/// - 输入元素在聚焦时使用**可见光标形状** (竖条/方块), 终端据此把系统光标画在
///   光标格上; 中文/日文输入法的候选框因此出现在正确位置 (否则会跑到屏幕角落);
/// - 终端对光标处理有已知问题时 (FTXUI 的终端特性检测 CursorHiding 为假, 例如
///   部分老终端会把光标下的字符擦掉), 本端不请求硬件光标: 输入栏自己绘制的
///   光标格 (反色空格) 承担指示作用, 功能不受影响, 只是看不到系统光标;
/// - 结果同时是能力段 `terminal.hardware_cursor` 的取值来源 (单一来源, 插件读到
///   的值与本端实际行为不会出现差异)。
bool tuiHardwareCursorSupported();

/// 按本客户端能力适配组件 (渲染前调用; 结果只含本客户端支持的组件)
///
/// 不适配也能渲染 (渲染层对不认识的组件走 `fallback`), 但"降级成什么"只应由描述层
/// 的规则决定 —— 所以除了 [renderItemJson] 这类直接吃 JSON 的入口, 主程序自己构造的
/// 组件树也应当先经这里 (或 [adaptItem]) 再渲染。
std::vector<pluginxx::ui::ItemPtr> adaptItems(const std::vector<pluginxx::ui::ItemPtr>& items);
pluginxx::ui::ItemPtr              adaptItem(const pluginxx::ui::ItemPtr& item);

/// 单个控件的表单状态 (UI 线程独占; 非界面描述的一部分)
struct UiFormControlState {
    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节
    /// 文本/数值输入框当前文本 (初始为描述声明的默认值)
    std::string editText;
    /// 校验失败提示 (显示在控件下方; 下次编辑时清除)
    std::string tip;
    /// buttons/select 的选中下标
    int selected = 0;
    /// 是否已按描述初始化 (未初始化时渲染按描述缺省值, 忽略下面的字段)
    bool initialized = false;
    /// 输入框是否已被编辑 (首次输入替换默认值)
    bool edited = false;
    /// checkbox / switch 的勾选状态
    bool checked = false;
};

/// 一份表单的状态 (按控件 id 索引; 中断表单与插件表单共用同一结构与渲染)
struct UiFormState {
    /// 各控件状态 (key = 控件 id)
    std::map<std::string, UiFormControlState, std::less<>> controls;
    /// 键盘作用的控件 id (点击控件时更新; 无控件时为空)
    std::string focusedId;
    /// 修改计数 (驱动缓存失效与高度重估)
    uint64_t version = 0;

    /// 取控件状态 (不存在返回 nullptr)
    const UiFormControlState* find(std::string_view id) const {
        auto it = controls.find(id);
        return (it == controls.end()) ? nullptr : &it->second;
    }

    /// 取控件状态 (不存在则创建)
    UiFormControlState& ensure(std::string_view id) {
        return controls[std::string{id}];
    }
};

/// 分隔线风格 (面性弹窗与普通列表的视觉语言不同)
enum class UiSeparatorStyle : uint8_t {
    /// 细横线 "─" (默认; 消息列表 / 侧边栏等有边框的界面)
    Line = 0,
    /// 整行浅色背景区块 (面性风格弹窗: 不使用任何框线)
    Block = 1,
};

/// 渲染上下文
struct UiRenderCtx {
    /// 主题 (必填; 为空时不渲染)
    const TUITheme* theme = nullptr;
    /// 可用显示宽度 (含缩进; <=0 = 不限宽, 由元素自身 flex 决定)
    int width = 0;
    /// 基础缩进列数 (插件装饰 items 为 4; 中断块为 0, 缩进由块自身声明)
    int indent = 0;
    /// 归属插件名 (按钮可点性判断与命中归属)
    std::string plugin;
    /// 归属 owner id (插件动作派发用; 中断块为空)
    std::string ownerId;
    /// 客户端插件 UI 注册表快照 (判断按钮是否有绑定回调; 可为空)
    const agentxx::plugin::ClientUiRegistry* registry = nullptr;
    /// 折叠状态查询: 键 = 组件 id (或树节点路径), 返回是否展开; 为空时用描述里的
    /// `expanded` 字段
    std::function<bool(const std::string& id, bool defaultValue)> collapseExpanded;
    /// 文案键查询 (返回空串 = 缺键, 用描述里的 fallback); 为空时用本客户端语言表
    /// ([tr], 缺键同样回退 fallback)
    std::function<std::string(std::string_view key)> translate;
    /// 控件"点击即提交"查询 (中断的一问一答形态: 点击候选项即提交整份表单)
    /// 描述层不表达提交语义 (控件值变化即派发), 该行为属中断表单的域内约定
    std::function<bool(const std::string& id)> commitOnPick;
    /// 表单状态 (控件渲染; 为空时按描述缺省值渲染静态形态, 不可交互)
    const UiFormState* form = nullptr;
    /// 分隔线风格 (面性弹窗传 Block)
    UiSeparatorStyle separatorStyle = UiSeparatorStyle::Line;
};

/// 渲染行: 一行元素 + 该行占用的显示行数 + 元素内的可命中区域
///
/// - `lines` 通常为 1; markdown/diff/表格/容器等整体渲染的块可为多行
/// - `regions` 使用本行元素的局部坐标; `box` 由 [renderItem] 附加 reflect 后
///   在布局阶段填充为屏幕区域 (无命中区域时为空指针)
struct UiRow {
    ftxui::Element              element;
    size_t                      lines = 1;
    std::shared_ptr<ftxui::Box> box;
    std::vector<UiHitRegion>    regions;
};

/// 渲染产物 (行序列 + 生命周期附件)
struct UiRenderResult {
    std::vector<UiRow> rows;
    /// markdown DomBuilder 生命周期 (Element 内部容器/链接 Box 指向它;
    /// 须由调用方随 Element 一同持有, 否则悬空)
    std::vector<std::unique_ptr<markdown::DomBuilder>> builders;
};

/// 渲染一组组件项 (每一项可能产出多行; 含可点内容的行附加 reflect 命中框)
void renderItems(
    const std::vector<pluginxx::ui::ItemPtr>& items,
    const UiRenderCtx&                        ctx,
    UiRenderResult&                           out
);

/// 渲染单个组件项 (追加到 out.rows)
void renderItem(const pluginxx::ui::ItemPtr& item, const UiRenderCtx& ctx, UiRenderResult& out);

/// 渲染描述 JSON (块数组 / `{"blocks":[…]}` / `{title,subtitle,blocks}`)
/// - 内部完成解析 + 按本客户端能力适配 (主程序不必自己适配)
void renderItemJson(const utilxx_base::Json& json, const UiRenderCtx& ctx, UiRenderResult& out);

/// 单个组件项的行数 (与 [renderItem] 同一实现: 内部渲染一次后取行数之和)
/// - 供高度估算使用 (不可见子项的高度), 不会少算或多算容器类组件
size_t measureItem(const pluginxx::ui::ItemPtr& item, const UiRenderCtx& ctx);

/// 一组组件项的行数
size_t measureItems(const std::vector<pluginxx::ui::ItemPtr>& items, const UiRenderCtx& ctx);

/// 取组件项使用的语义色 (与 [uiRoleColor] 同一映射)
ftxui::Color itemColor(std::string_view color, const TUITheme& theme);

/// 组件描述文案 → 显示文本 (TextValue: 先按键查语言表, 缺键用 fallback, 最后按 `args`)
std::string resolveText(const pluginxx::ui::TextValue& text, const UiRenderCtx& ctx);

// ---------------------------------------------------------------------------
// 表单交互 (面板/Info 段落/overlay 的表单共用; 中断表单沿用自身状态结构)
// ---------------------------------------------------------------------------

/// 表单交互结果
enum class UiFormAction : uint8_t {
    None    = 0, ///< 未产生变化
    Changed = 1, ///< 状态已变化 (调用方应重绘)
    Submit  = 2, ///< 请求提交 (调用方生成值并经动作通道回传)
    Cancel  = 3, ///< 请求取消
};

/// 处理控件区域命中 (更新表单状态)
/// - checkbox/switch: 翻转勾选态; buttons/select: 选中 `sub` 指定的候选项;
///   number: sub 0/1 为减/加, sub 2 为聚焦输入框; text: 聚焦输入框
/// - "点击即提交"的控件 (上下文提供 `commitOnPick`) 点击候选项后返回 `Submit`
/// - 未命中 (控件不存在 / sub 越界) 返回 `None`
UiFormAction handleFormControlHit(
    const std::vector<pluginxx::ui::ItemPtr>& items,
    UiFormState&                              form,
    std::string_view                          controlId,
    int                                       sub,
    const UiRenderCtx&                        ctx = {}
);

/// 处理提交行命中 (id 为 `__submit` / `__cancel`)
UiFormAction handleFormSubmitHit(std::string_view actionId);

/// 键盘输入作用于当前焦点控件 (返回 true 表示已处理该事件)
/// - 可打印字符追加到输入框 (首次输入替换缺省值); Backspace 删除一个字符;
///   Delete 清空输入框; Tab / Shift+Tab 在控件间移动焦点; Escape 释放焦点
/// - checkbox/switch 空格翻转; buttons 左右切换选中项; select 上下切换; number 上下步进
///   (受 min/max 约束); text / number 的左右方向键被处理 (单行输入无光标定位)
/// - 回车与提交由调用方处理 (本方法不处理回车)
bool handleFormKeyInput(
    const std::vector<pluginxx::ui::ItemPtr>& items,
    UiFormState&                              form,
    const ftxui::Event&                       event
);

/// 校验全部控件 (number 的范围/步进; buttons/select 无候选项; 失败时写各控件
/// `tip` 并返回 false)
bool validateForm(const std::vector<pluginxx::ui::ItemPtr>& items, UiFormState& form);

/// 生成提交值: `{"values": {控件 id: 值}}`
/// - checkbox/switch → 布尔; buttons/select → 候选项原值; number → 数值; text → 字符串
/// - 未初始化的控件按描述缺省值取值
utilxx_base::Json formValues(const std::vector<pluginxx::ui::ItemPtr>& items, UiFormState& form);

/// 按组件描述初始化表单状态 (缺省值/选中项/勾选态/编辑文本)
/// - 已初始化的控件不会被覆盖 (保留用户输入); 递归处理容器内的控件
/// - 主程序在创建或刷新一份表单时调用一次 (之后用户交互只改状态表)
void initFormState(UiFormState& form, const std::vector<pluginxx::ui::ItemPtr>& items);

/// 收集组件树中的全部控件 id (含容器内; 供表单状态清理使用)
std::vector<std::string> collectControlIds(const std::vector<pluginxx::ui::ItemPtr>& items);

/// 中断描述块 → 组件项 (转发 lib 的 [agentxx::middleware::itemOf])
///
/// 映射的唯一实现在 lib: TUI 渲染、纯文本降级与"用组件构建器拼中断描述"共用
/// 同一份转换, 各接入点不再各写一份。语义见该函数的说明。
pluginxx::ui::ItemPtr itemFromInterruptBlock(const middleware::InterruptUiBlock& block);

} // namespace client
} // namespace agentxx
