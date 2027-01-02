# TUI 实现与架构 (FTXUI)

> 相关文档: [index.md](index.md) (整体设计) · [plugins.md](plugins.md) (插件系统, 含插件 UI 扩展)

本文整理 client 端 TUI 的实现与分层: 先说明 FTXUI 的机制 (事件/渲染/坐标/命中),
再说明本项目在其上的分层与约定, 最后给出交互框架 (命中登记表 / 声明式条目列表)
的使用方法, 以及必须遵守的约束 (每帧重建、reflect 生命周期、模态阻塞)。

代码位置:
- 入口与主循环: [agent_tui.cpp](/agent/client/src/io/tui/agent_tui.cpp), [agent_tui.h](/agent/client/include/agentxx-client/io/tui/agent_tui.h)
- 交互框架: [framework/ui_hit.h](/agent/client/include/agentxx-client/io/tui/framework/ui_hit.h),
  [framework/ui_action_list.h](/agent/client/include/agentxx-client/io/tui/framework/ui_action_list.h)
- 组件: [components/](/agent/client/include/agentxx-client/io/tui/components/), 面性外框 [surface.h](/agent/client/include/agentxx-client/io/tui/surface.h)
- 组件描述渲染 (面板/Info/装饰/overlay/中断共用): [ui_components.h](/agent/client/include/agentxx-client/io/tui/ui_components.h)
- 更新检查: [update_check.h](/agent/client/include/agentxx-client/update_check.h); 打开链接 [util/open_url.h](/agent/client/include/agentxx-client/util/open_url.h)

---

## 1. FTXUI 机制摘要

### 1.1 两层结构: Element (DOM) 与 Component

| 层 | 类型 | 职责 |
|----|------|------|
| DOM | `ftxui::Element` (= `std::shared_ptr<Node>`) | 布局与绘制; 每帧重建 |
| 组件 | `ftxui::Component` (= `std::shared_ptr<ComponentBase>`) | 事件处理 + 焦点; 跨帧存活 |

关键点:

- **Element 是"每帧重建"的一次性对象**: 数据变化 -> 重建 Element 树 -> 布局 (`ComputeRequirement`/`SetBox`) -> 绘制 (`Render`)。
- **Component 的 `Render()` 每帧产出**新 Element, 事件经 `OnEvent()` 从根节点递归下发。
- `ComponentBase::Render()` 会把子元素包裹一层 `Wrapper` 节点, 用于把 `Active()`/`Focused()`
  (焦点态) 传给绘制层 (见 `src/ftxui/component/component.cpp`)。
- 组件树仅用于**事件路由与焦点**, 与渲染树是分开的: 用 `Renderer(child, lambda)` 时
  渲染完全由 `lambda` 决定, `child` 只负责事件 (本项目主界面即如此)。

### 1.2 事件路由

- `ComponentBase::OnEvent(event)`: 依次询问每个子组件, 某个子组件返回 `true` 即停止;
  全部返回 `false` 则事件未被处理。
- `Container::Vertical/Horizontal`: 键盘事件只给 `ActiveChild()`, 鼠标事件广播给所有子组件;
  容器自身处理 Up/Down (或 Left/Right) 切换选中子组件。
- `Container::Tab`: **只**把事件给当前选中的子组件 (隐藏页签收不到事件)。
- `Container::Stacked`: 渲染时 `dbox` 叠加, 事件按子组件顺序询问, 先处理者优先。
  本项目用它做"主界面事件路由器" (`messageList_ / sidebar_ / inputBar_ / statusBar_`)。
- `CatchEvent(child, fn)`: **先**调用 `fn`, 返回 `false` 时才继续给 `child`。
  本项目用它在组件树之前接管全局快捷键 (Ctrl+C / F2-F4 / F12)、鼠标拖选复制与
  shell 级按钮点击。
- `App::HandleTask` 在事件分发前把鼠标坐标从"终端绝对坐标"换算为"屏幕坐标"
  (减去 `cursor_x_/cursor_y_`), 并在 `handled == false` 时把左键事件转入**文本选择**
  (`HandleSelection`): 因此"未被任何组件处理的左键拖动"会成为屏幕选中;
  反之, 组件一旦返回 `true` 表示处理事件, 该次拖动不会产生选择。
  弹窗内容同样能拖选复制: 弹窗组件对鼠标事件多数一律返回 `true`, 所以
  [ModalContainer](/agent/client/include/agentxx-client/io/tui/framework/modal_container.h)
  对左键按下/移动固定对外报 `false` (事件本身仍先交给弹窗处理, 交互不变),
  松开才回报弹窗的处理结果; 拖选松开由外层 `CatchEvent` 先行复制并拦截事件。

### 1.3 坐标与命中检测

- `ftxui::Box{x_min, x_max, y_min, y_max}` 为**闭区间**的屏幕绝对坐标。
- `reflect(Box&)`: 一个装饰器; 布局 (`SetBox`) 时把该元素的区域写回 `Box`, 绘制时再与
  `screen.stencil` 求交 (`Box::Intersection`)。注意求交发生在**绘制**阶段: 只有本帧真正
  `Render()` 到的元素才会被收缩为空区域 —— 本项目自实现的滚动容器
  ([Scrollable](/agent/client/include/agentxx-client/io/tui/scrollable.h) /
  [LazyScrollable](/agent/client/include/agentxx-client/io/tui/lazy_scrollable.h))
  只为视口内的子项做定位与绘制, 视口外子项的 Box 会停在测量阶段写入的"测量用临时大框"
  (局部坐标, 与屏幕坐标部分重叠, 见 3.1)。
  因此**滚动容器内的子项命中不要用 `reflect`, 用容器输出的 `visibleBoxes()`**。
- 命中检测的常规写法是"组件持有 `Box` 成员 + `reflect(box_)` + `OnEvent` 里 `box_.Contain(x,y)`"
  (FTXUI 内置的 Button/Hoverable/Window 都是这样)。
  **局限**: `reflect` 只在元素参与布局时写回坐标 ——
  - 元素**未渲染**(条件分支跳过)时 Box 保留上一帧的值, 于是"已经不显示的按钮"仍在原位置命中;
  - 默认构造的 `ftxui::Box{}` 四个分量都是 0, `Contain(0, 0)` 为真, 它是**屏幕左上角**而不是"空区域"。
- `screen.CellAt(x, y)` 可读取单元格 (字符/前景/背景), 离屏测试用它断言配色与布局。
- **Box 生命周期**: `reflect(Box&)` 只保存引用 (`reflect.cpp`: `Box& reflected_box_`), Box
  必须比元素活得久。行模型与命中登记的元素常被搬进滚动容器/缓存跨帧存活, 而生成它的
  `UiRow::box` / 登记项往往随局部结果析构 —— 只搬元素时元素后续布局就会写已释放内存
  (ASan: heap-use-after-free, 栈顶 `ftxui::Reflect::SetBox`)。这类"元素 + 命中框"的绑定
  一律用 [OwnedReflect](/agent/client/include/agentxx-client/io/tui/framework/owned_reflect.h)
  (元素自持 Box, 语义与 `reflect` 相同, 命中仍读同一个 Box):
  - 行渲染 [ui_components.cpp](/agent/client/src/io/tui/ui_components.cpp) 的 `renderItem`
    与 `mergeTextButton` (后者直接产出 `UiRow`, 不走 `renderItem`)
  - 命中登记 [ui_hit.h](/agent/client/include/agentxx-client/io/tui/framework/ui_hit.h) 的
    `UiHitRegistry::add/addRegions` (登记表每帧清空, 元素可能被缓存到下一帧)
  消息列表的 decor/附件命中框另走 `LazyBuiltItem::attachments`
  (`shared_ptr<void>`, 随缓存元素一起释放), 见 [message_list.cpp]。

### 1.4 动画与帧

- 组件在 `OnAnimation(Params&)` 中推进动画, 并调用 `animation::RequestAnimationFrame()` 请求下一帧
  (由根组件沿组件树转发, 未 `Add()` 进树的组件收不到回调)。
- `App::RunOnce()` 无任务时不重绘; 本项目用 `Loop::RunOnceBlocking()` + `Event::Custom`
  显式请求重绘 (贴日志、delta 到达、状态变化等), 空闲时不烧 CPU。
- 插件内容里的加载动画 (`Spinner` / `Collapse.loading`) 由渲染层按墙上时间取帧,
  侧边栏平时只在内容变化时重绘; `startUiAnimationTicker()` 每 90ms 看一眼内容快照的
  `hasAnimation` 标记, 有动画才投一次重绘 (动画等级关闭时不投), 没有动画就只睡不画。
- 插件声明里的**每帧值** (`{"kind": "tween"}` 这类节点) 在绘制前求值:
  [renderItems](/agent/client/src/io/tui/ui_components.cpp) 先按能力适配一份副本,
  再用共享库的 `pluginxx::ui::FrameValueRuntime` (`pluginxx/ui/frame_runtime.h`) 把这一帧的值写回
  字段 (终端在 [ui_value_runtime.cpp](/agent/client/src/io/tui/ui_value_runtime.cpp) 只给一份共用实例
  与时钟; 属性表 `value/text/color/visible/width/height/size/gap/opacity/blur`)。
  - 节点原文只解析一次, 时间基准按节点第一次出现算, 因此界面重画不会让动画从头开始;
  - `source` 节点在终端取不到值 (客户端没有广播缓存, 广播变化由 agent 端重算后整份推下来),
    按节点自己的 `fallback` 求值;
  - 侧边栏内容有渲染缓存: 出现每帧值的内容每帧重建一次 (`UiContentKey::frame`),
    否则值会定格在第一帧; 弹窗、状态栏、消息装饰本来就每次重画都重新求值。

### 1.5 弹窗与滚动

- 内置 `Modal(main, modal, bool*)` 只是 `dbox` 叠加, 不阻塞事件; 本项目使用自实现的
  [ModalContainer](/agent/client/include/agentxx-client/io/tui/framework/modal_container.h):
  打开弹窗时**只**把事件给弹窗 (不再下发给被遮挡的主界面), 渲染时也只渲染弹窗;
  左键按下/移动对外报"未处理"以便 FTXUI 记录拖选 (见 1.2), 其余事件维持阻塞语义。
- 滚动容器为项目自实现 (FTXUI 的 `frame` 是"焦点跟随"式滚动, 不适用于会话记录):
  - [Scrollable](/agent/client/include/agentxx-client/io/tui/scrollable.h): 一次性构建子项 + 视口局部布局/绘制
  - [LazyScrollable](/agent/client/include/agentxx-client/io/tui/lazy_scrollable.h): 懒构建 + LRU 缓存 (消息列表用),
    支持字节预算淘汰、`stickToBottom` 吸附、头部插入; 滚动状态为**锚点**
    (视口顶行所在条目 + 条目内行偏移), 每帧只处理"锚点到视口底部"这一段,
    成本与列表长度无关 (见 3.3.2)

---

## 2. 本项目 TUI 分层架构

```
        client io 线程                                  UI 线程 (FTXUI Loop)
  ┌──────────────────────────┐               ┌───────────────────────────────────────────┐
  │ onDelta / onSync / ...   │  sharedState  │  CatchEvent (全局快捷键/拖选/shell 按钮)   │
  │  → TUISharedState (COW)  │ ───────────▶  │      ↓                                    │
  │  → enqueueUiAction(...)  │  每帧快照      │  ModalContainer                           │
  └──────────────────────────┘               │      ├─ 无弹窗: Renderer(Stacked) 主界面   │
                                             │      └─ 有弹窗: 弹窗组件 (全屏遮挡)         │
                                             └───────────────────────────────────────────┘
```

### 2.1 线程模型与状态

- **client io 线程**: 处理 wire 消息 (`onDelta/onSync/onPeerMessage`), 写 `TUISharedState` (COW:
  短锁 + `mutableState()` 深拷贝), 需要触碰组件树时经 `enqueueUiAction()` 投递到 UI 线程执行。
- **UI 线程**: 独占组件树; 每帧开头
  1. `ctx_.frameState = sharedState_.readSnapshot()` (本帧快照),
  2. `ctx_.refreshFrameSize()` (本帧终端尺寸, 同帧内所有组件读同一份, 且每帧只查一次终端),
  3. 执行待处理 UI 动作队列,
  4. `Loop::RunOnceBlocking()` (事件 + 渲染),
  5. 释放快照 (让 client 线程回到无拷贝的原地写路径)。
- 组件渲染只读 `ctx_.frameState`; 组件状态 (折叠集合、输入文本、弹窗选中项) 由组件自身持有。
- 渲染回调不写状态: 弹窗的条目表按输入特征缓存 (`ensureItems`; 模型名列表、会话列表、设置值、
  注册表快照、文档内容没变时复用已构建的 `ScrollItem`), `CustomOverlay` 的描述解析与表单状态
  初始化只在文档换过之后的下一帧做 (折叠分组的描述缺省值也在那时收集, 渲染与点击只读)。

### 2.2 组件清单

| 组件 | 文件 | 说明 |
|------|------|------|
| `MessageListComponent` | [components/message_list.h](/agent/client/include/agentxx-client/io/tui/components/message_list.h) | 消息列表 (LazyScrollable), 折叠/中断状态提示行/附件/decor 按钮/右侧跳转按钮列 (`▲ - + ▼`, 见 §2.15) |
| `InputComponent` | [components/input_bar.h](/agent/client/include/agentxx-client/io/tui/components/input_bar.h) | 输入框 + 附件托盘 + 待发队列行 + 待处理中断行 (输入框上方) |
| `StatusBarComponent` | [components/status_bar.h](/agent/client/include/agentxx-client/io/tui/components/status_bar.h) | 状态栏 (模型/上下文/插件项/会话/设置) |
| `SidebarComponent` | [components/sidebar.h](/agent/client/include/agentxx-client/io/tui/components/sidebar.h) | 侧边栏 (内容区 + tabs 列表 + 宽度拖拽) |
| 弹窗 | [components/overlays.h](/agent/client/include/agentxx-client/io/tui/components/overlays.h) | 模型/会话/设置/关于/更新提示/待发队列/上下文/mermaid/text/diff/custom/文件选择 (含跨设备标签页, 见 §2.10) |
| `InterruptOverlay` | [components/overlays/interrupt_overlay.h](/agent/client/include/agentxx-client/io/tui/components/overlays/interrupt_overlay.h) | 待处理中断弹窗: 先列出全部会话的待处理中断, 选中一条进入表单 (形态完全由描述数据决定; 控件与提交行复用 `ui_components`) |
| `SpinnerComponent` | [components/spinner.h](/agent/client/include/agentxx-client/io/tui/components/spinner.h) | 帧序列加载动画 (动画等级低于门槛时静态降级) |
| `BannerArtComponent` | [components/banner_art.h](/agent/client/include/agentxx-client/io/tui/components/banner_art.h) | 空列表 banner 艺术字 (`AGENT++`): 右侧 `++` 由两个大字 `+` 变形为机器人图案 (见 §2.11) |
| `ui_components` | [ui_components.h](/agent/client/include/agentxx-client/io/tui/ui_components.h) | **组件渲染唯一实现**: 把界面描述层 (`cxx_pluginxx_ui`) 的组件项渲染为行模型 (元素 + 行数 + 元素内可命中区域) |

`ui_components` 是全部展示描述的唯一渲染实现: 侧边栏面板、Info 段落、工具消息装饰、
通用 overlay、中断描述**全部块** (内容块 + 扩展组件 + 控件块 + 提交行) 都经它渲染
(此前面板/Info/装饰各有一份 switch, 中断另有自己的控件布局, 均已合并到一处)。
渲染前先按客户端能力适配 (`adaptItems`, 能力见 `tuiUiCapabilities`), 因此渲染层只处理
本端声明支持的组件; 新增一种组件要改三处: 描述层库的 `schema/ui.def.json`
(字段与适配规则) → 本端 `ui_components.cpp` (渲染 + 测量) → 能力表 `kTuiBlockNames`;
行数估算走同一条渲染路径 (`measureItem`), 与真实布局高度一致 (见 3.1)。
列表块 (`ListViewBase` / `ListView`) 在终端按项渲染 (`list` / `grid` / `multiList` 三种布局,
封面与图标不画, 菜单与编辑动作排成按钮行, `height` 超限时补一行"还有 N 项"); 控件 `password`
与文本框共用输入与取值, 只是显示打码。两处的终端取舍与其余细节都记在
[ui-layer.md](ui-layer.md) §2 / §7。

- 行元素内的 `reflect` 反射框由元素的**自有节点** `OwnedReflect` 持有: 元素被搬进
  滚动容器/消息块缓存 (可能跨帧存活) 时 Box 不会随局部渲染结果析构而悬空;
  命中判定仍读同一个 Box (两级判定 = 行元素框 + 行内区域)。
- `tree` 的折叠态: 上下文提供 `collapseExpanded` (TUI 侧就是主程序维护的展开表) 时,
  有子节点的行可点击展开/收起, 状态键为"从根到该节点的路径"(如 `src/io/`);
  未提供时按全展开渲染 (行式前端行为不变)。
- 工具消息头部格式固定 (见 `message_list.cpp`): 折叠 `+ [工具] <显示名> · <内容>`、
  展开 `- [工具] <显示名> <耗时>`。显示名与两部分内容都来自插件注册的工具行内容
  (显示名在声明项注册时确定, 折叠头取内容纯文本首行、展开体取 `blocks`, 见
  [plugins.md](plugins.md) 的"工具特化渲染架构"); ` · ` 由本组件统一加, 内容只给正文。
  折叠内容按 `失败结果首行 > 自定义折叠内容 > 未就绪留空 > 默认 (运行中提示 / 结果首行)`
  选择; 展开体同理 (失败 → 默认参数+结果, 自定义块 → 未就绪留空 → 默认)。

弹窗统一用 [surface.h](/agent/client/include/agentxx-client/io/tui/surface.h) 的面性风格外框
(圆角 + 标题栏/内容区/底栏分区, 不画边框与分割线); 文案统一走
[tui_i18n.h](/agent/client/include/agentxx-client/io/tui/framework/tui_i18n.h) 的 `tr()/trf()`。
可滚动弹窗 (文本/补丁/自定义/上下文/快捷键/关于/失败组件/模型配置/mermaid) 的宽高与外框由
[overlays_internal.h](/agent/client/src/io/tui/components/overlays_internal.h) 的
`overlayPopupFrame()` 按 `OverlayPopupRule` 算, 滚动键统一走 `overlayScrollByKey()`
(Up/Down 一行、PageUp/PageDown 一页、Home/End 首尾, 滚到底恢复吸附)。

### 2.3 命中检测: 命中登记表

[framework/ui_hit.h](/agent/client/include/agentxx-client/io/tui/framework/ui_hit.h) 提供:

```c++
namespace agentxx::client {
/// 空命中区域 (x_min > x_max 且 y_min > y_max): 不要用 ftxui::Box{} 表示"无命中"
inline constexpr ftxui::Box kNoBox{0, -1, 0, -1};

/// 通用命中登记表: 帧首清空 + 渲染时登记 + 事件时查询
template <class Payload>
class UiHitRegistry {
    struct Entry { Payload payload; std::shared_ptr<ftxui::Box> box; };
    void            beginFrame();                       // 帧首清空 (必需)
    ftxui::Element  add(ftxui::Element, Args&&...);     // 登记并 reflect
    const Entry*    find(int x, int y) const;           // 坐标查询 (拖拽等)
    const Entry*    findClick(const ftxui::Mouse&) const; // 左键释放命中
    const std::vector<Entry>& entries() const;          // 遍历 (测试/调试)
};
using UiHitMap = UiHitRegistry<UiHitInfo>;              // payload = {id, arg}
}
```

**一条规则解决两类问题**: 每帧开头清空, **只有真正渲染出来的元素才登记**。
于是"未显示的按钮"既不占用点击区域, 也不需要清空成员 Box; 每个按钮也不必各占一个成员变量。

用法:

```c++
ftxui::Element XxxComponent::OnRender() {
    hits_.beginFrame();                                     // 帧首
    return ftxui::hbox({
        hits_.add(ftxui::text("设置"), std::string{kSettingsHitId}),   // 登记 + reflect
        hits_.add(ftxui::text("退出"), std::string{kQuitHitId}),
    });
}

bool XxxComponent::OnEvent(ftxui::Event event) {
    if (!event.is_mouse()) {
        return false;
    }
    const auto* hit = hits_.findClick(event.mouse());
    if (hit == nullptr) {
        return false;                                       // 未命中 -> 让其它组件处理
    }
    if (hit->payload == kSettingsHitId) {
        config_.onSettings();
    }
    return true;
}
```

载荷可以是任意类型 (如插件按钮归属 `UiHitTarget`、消息下标 `size_t`、条目归属 `TabHit`),
用 `UiHitRegistry<Payload>` 表达, 避免为每种按钮再造一个"命中向量 + 成员 Box"。

需要注意: **同一组件的多个命中表各自 `beginFrame()`**, 混用时要保证"清空 -> 渲染登记 ->
事件查询"的顺序 (查询必须发生在下一帧渲染前)。

### 2.4 声明式条目列表

[framework/ui_action_list.h](/agent/client/include/agentxx-client/io/tui/framework/ui_action_list.h) 把
"若干可选项 + 上下键 + Enter + 鼠标点击 + 选中高亮" 统一为一张数据表:

```c++
struct UiActionItem {
    std::string           id;          // 命中标识 (唯一, 选中项按它保持)
    std::string           label;       // 主文本
    std::string           hint;        // 次级说明 / 当前值 (可选, 见下)
    std::string           group;       // 所属分组标题 (可选, 变化处插一行标题)
    bool                  enabled;     // 不可用时弱化且不可激活
    std::function<void()> onActivate;  // Enter / 点击命中时执行的动作
};
```

`UiActionList` 负责: 选中项维护 (`setItems` 后按 id 保持)、键盘导航 (Up/Down/Home/End,
跳过 disabled)、Enter 激活、鼠标点击命中后"先置选中再激活"、渲染时逐项登记命中、整行高亮;
默认版式把 `hint` 显示在主文本之后, 需要多行版式时传 `rowBuilder`
(会话弹窗的名称行 + 时间行就是这样实现的: `label` 占一行, `hint` 占另一行)。

分组标题 ([UiActionItem::group]): 相邻条目分组标题相同时视为同一组, 变化处插入一行
标题 (标题行不登记命中, 不可点击, 也不占条目下标), 标题色取 [UiActionStyle::groupFg]。
设置弹窗用它把条目分成 界面 / 显示 / 更新 / 其他 四组 (见 §2.5)。

用法见 `SettingsOverlay` / `LogMenuOverlay` / `ModelSelectorOverlay` /
`SessionSelectorOverlay` 的实现: 新增一个设置项只需往条目表里加一行,
不必再改成员变量、渲染分支、键盘分支或鼠标分支。

### 2.5 模态 (弹窗)

- [ModalContainer](/agent/client/include/agentxx-client/io/tui/framework/modal_container.h) 持有
  `main` 与至多一个 `activeModal`:
  - `pushModal()/popModal()` 开关; 打开时渲染只渲染弹窗 (全屏蒙版色 + 居中), 主界面整棵树不参与该帧;
  - 事件只给弹窗: **未处理的事件也不再下发**给被遮挡的主界面
    (否则字符会落进被遮挡的输入框、滚轮会滚动被遮挡的消息列表);
  - 全局快捷键由外层 `CatchEvent` 在弹窗之前处理 (Ctrl+C 退出等), 不受影响。
- 弹窗内的按钮同样走命中登记表。关闭统一走"请求关闭"约定
  ([OverlayComponent](/agent/client/include/agentxx-client/io/tui/framework/overlay_component.h)):
  弹窗组件都继承它, 在自己的事件处理里只调用 `requestClose()` (可同时 `ctx_.postRedraw()`),
  不在 OnEvent 或动作回调里直接执行 `onClose`; 真正的关闭由
  `TUIClientAgentIO::flushClosedModal()` 在本次事件处理返回后 (`OverlayCloseFlusher` 包在
  根组件外层) 或 UI 动作执行完后调用 `flushClose()` 执行 (先执行 `onClose` 移除模态并
  清状态, 再执行 `closeFinished` 做后续动作, 如 `SessionSelectorOverlay::closeFinished`
  切换会话)。需要"动作成功后才关闭"时同样置标志, 由事件循环统一执行 (如
  `TUIClientAgentIO::openUpdateNotice` 的"前往下载"由外部 `enqueueUiAction` 延后)。
- **toast 提示叠在模态层之上**: 提示由根的 `Renderer(modal_, ...)` 经
  `TUIClientAgentIO::applyToastOverlay` 叠加, 不在主界面树里 —— 弹窗打开时主界面整棵树
  不参与渲染, 提示画在主界面里会被弹窗盖住 (例如在设置弹窗里点"检查更新"的进行中提示
  与结果提示)。提示超过 `kToastDuration` (3 秒) 后由渲染帧清除。
- **设置弹窗** ([SettingsOverlay](/agent/client/include/agentxx-client/io/tui/components/overlays.h))
  的条目按分组显示 (界面 / 显示 / 更新 / 其他, 见 §2.4), 交互与高亮仍由 `UiActionList`
  统一实现; 内容超出终端可用高度时**内容区限高并可滚动**, 弹窗本身不会超出终端
  (条目被裁掉就再也看不到、点不到):
  - 条目版式为一行 (整行色带, 即命中区域), 条目之间留一空行, 内容区 = `vscroll_indicator |
    yframe | size(HEIGHT, LESS_THAN, 终端高度 - 外框 6 行)`;
  - 条目文字取 `settings.*Value` (条目名称 + 当前值 / 动作文案已含在整句里, 如
    `主题: Dark` / `立即检查`), 不再另起一行重复显示条目名称;
  - 分组标题行不登记命中 (点了不生效), 只用来分组;
  - 选中项带 `focus`, 由 `yframe` 自动滚入视口 (与模型选择弹窗同机制), 因此
    Up/Down/Home/End 选的条目一定可见;
  - 滚轮 = 上/下移动选中项 (与文件选择弹窗一致), 内容区随之滚动;
  - 装不下时内容区右侧画滚动条, 装得下时不画。

### 2.6 插件 UI

- **注册入口只在 client 侧**: 面板/Info 段落/状态栏项/装饰/overlay 都由 client 侧插件
  经 `agentxx.client.ui_content` (声明式界面) 与 `agentxx.client.ui` (命令 / toast / 装饰 / overlay) 表注册
  (插件在 client 进程内, 描述不经网络); agent 侧插件要把
  数据交给同名 client 插件时走 `plugin_data` 转发, 自己不产生 UI 描述。唯一由 agent 侧
  产出、client 侧渲染的 UI 结构是**中断描述** (`interrupt_ui.h`)。
- 描述形态是**界面描述层 `cxx_pluginxx_ui`** 的组件项 JSON (组件树, 见 [plugins.md](plugins.md) §9.1
  与 [ui-layer.md](ui-layer.md)); client 侧由
  [ui_components.h](/agent/client/include/agentxx-client/io/tui/ui_components.h)
  按本端能力适配后统一渲染为 Element, 并把元素内可点位置登记为可命中区域 (按钮/表格单元格/折叠标题/控件)。
- 行内排布：`Row` 里的 `Button` 按自身显示宽度 `buttonWidth` 占一列，剩下的宽度给同一
  行的文字；`SizedBox` 按声明宽度、`Expanded` / `Spacer` 按权重，其余列平分。
- 命中与派发: 侧边栏内容经 `Scrollable::hitTestItem` 定位子项 + 局部坐标后判定区域
  (不用子项内的 `reflect`, 见 3.1); 命中后经 `ClientPluginManager::dispatchAction`
  派发到插件执行线程 (默认 = client io 线程), 二次校验插件存在/启用/实例代次后调用插件回调。
- **渲染结果按内容缓存** (`content_cache.h` 的 `UiContentCache`, 入口
  `TUIClientAgentIO::pluginContentRender`): 面板与 Info 等插件内容可能有几十到几百行,
  每帧重新解析描述 + 建元素 + 重新测量整份高度会让每一帧的开销 ∝ 内容量 (流式输出、
  加载动画、插件定时刷新时每秒几十帧) —— 面板一打开就明显卡顿。缓存键见 §3.3.3。
- 加载动画 (`Spinner` / `Collapse.loading`) 的帧在**绘制阶段**取 (`SpinnerGlyphNode`),
  不在建元素时取: 元素会被上面的内容缓存跨帧复用, 建元素时取帧会让动画定格。
- 表单: 控件 (checkbox/select/buttons/number/text) 与提交行的状态由主程序维护, 提交经
  动作通道回传 `__submit` (参数 `{"values":{控件 id: 值}}`), 取消回传 `__cancel`,
  `commitOnPick` 的候选项点击即提交。插件不接触 UI 线程, 只收结果。
- 输入类控件 (`text` / `number`) 渲染为**整行输入框** (与主消息输入框同一套形态):
  整行铺 `inputBgColor` 底色、左右各 1 格内边距、**整行可点** (命中区域延伸到行右边界),
  点击行内任意位置即聚焦该控件; 控件描述的 `help` 作为输入框的**占位文本**
  (值为空时用弱化色显示, 一输入就隐藏), 不再单起一行说明; `number` 两端保留
  `[ - ]` / `[ + ]` 步进按钮, 中间值区域撑满其余宽度 (点击即聚焦)。
- 中断应答不再在消息列表里放表单: 服务端把全部会话的待处理中断汇总到主程序待处理中断表,
  向所有连接推全量列表 (`WirePendingInterrupts`, 含修订号)。客户端收到后整份替换
  `TUIRenderState::pendingInterrupts`, 界面分两处展示:
  - 输入框上方一行 `· 待处理中断 (n个)   处理` (n=0 不画): 点 [处理] 打开
    `InterruptOverlay` 弹窗。弹窗先列出全部会话的待处理中断 (源会话标题优先, 无标题用
    会话 id; 带 agent 类型与 `node/handle` 与描述摘要), ↑/↓ 或点击选中, Enter 或点击进入
    表单; 表单里 Esc 退回列表, 列表里 Esc 关闭弹窗; 正在查看的那条从列表消失 (已处理 /
    超时 / 源会话终止) 时自动退回列表
  - 表单与插件表单共用同一实现 (`ui_components` 的控件渲染 + `UiFormState` + 点击/键盘/
    校验/取值函数): Enter 提交 (先校验), Esc 取消 (回传 `canceled`); 结果对象由弹窗经
    `WireInterruptResponse` (按 `agentId` + `sessionId` + `interruptId` 定位) 发回服务端,
    界面刷新只等服务端重推的全量列表与源会话提示行的 update_message
  - 等待提示由服务端写入: 中断建立时服务端在源会话展示历史里插入一条 `Role::Tip` 行
    (`TipData::interrupt`, 见 §2.16), 只显示状态、不可点击、不可折叠
- 中断描述里的工具名分段 (`kind: "tool"`) 由客户端换成该工具的**特化显示名**
  (`agentxx_filesystem_write` → `Write`): 显示名由渲染器**注册时**给出, UI 线程同步查表
  (`toolDisplayNameFor`: 实例装饰 > 注册名 > 原始工具名), 所以建行那一帧就有名字,
  不存在"先留空后跳变"或预取。权限名不再上屏原始分类标识:
  agent 侧 `preset::permissionCard` 为内置分类给 i18n 键 (`读取文件`/`写入文件`),
  **读/写只靠颜色区分** (`hint` / `thinking`), 不加粗、不加括号或背景色
- **定时器与快捷键**: 插件不能自己起线程/定时器, 需要"按时间刷新"或"响应按键"时经
  `agentxx.client.timer` / `agentxx.client.keybind` 两张表注册 (回调都在插件执行线程
  执行 —— 默认就是 client io 线程, 插件代码永不进 UI 线程):
  - 定时器: `pause_when_hidden` 关联的面板/Info 段落不可见时顺延不触发; 主程序动画等级
    `Disabled` 时拒绝注册; 插件禁用/卸载时主程序全部取消
  - 快捷键: UI 线程按 `keybindOfEvent(event)` 得到的规范化键位查表
    (`ClientPluginManager::hasKeybind`) 命中后拦截事件, 经 `postKeybindInvocation`
    派发到插件执行线程执行插件回调; 优先级为"全局快捷键 > 表单控件焦点 > 普通按键",
    模态弹窗打开时不触发; 无修饰键的可打印字符不参与匹配 (不影响输入框打字)
  - 快捷键列表 (只读): 设置弹窗的「快捷键」条目显示插件已注册的条数, 激活后打开
    `KeybindListOverlay` (键位 + 说明 + 归属插件; 抢不到键位的尝试列在"键位冲突"段,
    见 `ClientKeybindConflict`)。数据来自 UI 注册表快照 (`keybinds` /
    `keybindConflicts`), UI 线程读取, 不触发任何插件回调; 插件禁用/卸载后条目与
    冲突记录一起从快照消失
  - 可见性快照由 UI 每帧上报 (`reportSidebarRegionVisibility`: 面板 = 当前激活 tab,
    Info 段落 = Info tab 激活), 经 `is_visible` 查询
- 尺寸通知: 主程序布局后把面板/Info 段落的可用宽高记入快照, 值变化时发布
  `agentxx.client.regions` 广播 (载荷 `{"regions":[{id,w,h,visible}]}`), 并可经
  `get_client_state().regions` 查询; 插件据此按可用宽度重排内容, 或直接在界面里
  绑定它 (见 [ui-layer.md](ui-layer.md) §8)。
- 相关 schema 与约束见 [plugins.md](plugins.md) §9.1~§9.6 与
  [ui_components.h](/agent/client/include/agentxx-client/io/tui/ui_components.h)。

### 2.7 Info 面板: 会话标题段 / Context 段 / 后台任务段

Info tab 内容区 (`renderInfoSidebar()`, 见
[tui_sidebar_content.cpp](/agent/client/src/io/tui/tui_sidebar_content.cpp)) 自上而下是:
**会话标题段** → 插件 Info 段落 → Context 段 → 后台任务段 → Append 段。

会话标题段显示当前会话的名称:

```
会话
|- 修复 TUI 弹窗拖选复制
```

- 标题来自会话库的 `meta.title`: 首条用户消息的单行预览 (自动标题) 或用户改名
  (`sessionTitlePreview` 是两处共用的截断规则)。
- 下发通道:
  - 关注会话的应答 `reply` 带 `data.title` (`session_focus` 的应答; 客户端在
    `requestSessionFocus` 里登记待应答条目, `onReply` 按 requestId 命中后写入, 已切走
    会话的迟到应答丢弃);
  - 之后标题变化走 `session_title` 推送 (按会话, 只发关注该会话的连接; 改名与自动标题
    都会推, 空串不发); 自动标题在首条用户消息写入时立即推 (先于这条消息的插入增量),
    不等轮次结束; 关注应答已带的标题记入已推值, 之后不重复推同一标题;
  - 会话加载时从库里恢复进 `ContextStats::title` (`LoadedSession::title`), 自动标题在
    首条用户消息写入磁盘时同步 (`onAppendViewMessage` 回调), 用户改名在
    `handleRenameSession` 里写入并推 `session_title`。
- 客户端 `onSessionTitle` **只接受非空标题**; 切换会话时先清空, 避免短暂显示上一个
  会话的标题。
- 尚未有标题 (全新会话还没发过消息 / 服务端未提供) 时显示 `( 未命名 )`
  (`info.sessionUntitled`), 不留空白首行。

Context 段显示本会话累计消耗的 token 用量:

```
Context
|- 已消耗: 12K
|- 缓存: 9K
|- 输入: 10K
|- 输出: 2K
|- 缓存命中率: 90.0%
```

- **"已消耗"与状态栏的上下文占用不是一回事**: 状态栏的 `ctx/max` 是"当前装了多少"
  (压缩后回落), Context 段是"累计花掉多少", 只增不减。两者数据源同一条线消息
  (`WireContextStats`), 但字段不同。
- **状态栏的生成速度** (`123t/s`) 同样来自 `WireContextStats.tps`: 服务端在模型调用期间
  每次统计推送都带上当前值, 流结束 (节点结束/出错/换轮) 报 0; 客户端只在
  `isStreaming && tps > 0` 时显示。客户端不做"保留上一次速度"的处理 —— 不闪由服务端
  保证 (后台任务每秒刷新这类推送也带同一个值)。
- 数字按 `utilxx_base::formatSize` 折算 (`12K` / `1.5M`): token 数普遍到万级, 完整数字
  会把侧边栏撑宽。
- 缓存命中率 = 命中缓存的输入 / 输入 (`cachedPromptTokens / promptTokens`); **输入为 0 时
  不渲染该行** (0/0 没有意义)。
- "缓存"数字来自上游 `usage` 里回报的命中缓存输入量, 各家用不同字段名, provider 逐个候选
  取值: `prompt_tokens_details.cached_tokens` (OpenAI Chat Completions 与多数兼容网关)、
  `input_tokens_details.cached_tokens` (Responses API)、`prompt_cache_hit_tokens` (DeepSeek
  官方)、`cache_read_input_tokens` / `cache_creation_input_tokens` (Anthropic 形态经网关
  转发), 详见 [openai_provider.cpp](/agent/lib/src/protocol/openai_provider.cpp) 的
  `parseCachedUsage` 与 [anthropic_provider.h](/agent/lib/include/agentxx/protocol/anthropic_provider.h)。
  **上游不回报这些字段时缓存量恒为 0** —— 界面显示 `缓存: 0` 与 `缓存命中率: 0.0%` 时,
  先确认该上游是否支持 prompt 缓存并回报命中量, 而不是怀疑本地统计。
- 服务端尚未推送过用量 (老服务端 / 全新会话) 时只显示一行 `( 无数据 )` (`info.contextEmpty`),
  而不是一串 0 —— 0 看起来像"统计归零", 无数据与真的没有消耗是两回事。
- 数据来源与刷新: 服务端每次推送 `WireContextStats` 都带上当前累计值
  (`promptTokens`/`completionTokens`/`totalTokens`/`cachedPromptTokens`), 客户端
  `onContextStats` 直接**覆盖**(不是累加) `TUIRenderState` 的
  `sessionPromptTokens`/`sessionCompletionTokens`/`sessionTotalTokens`/
  `sessionCachedPromptTokens` + `sessionUsageKnown`。推送时机与上下文占用相同:
  模型节点结束 (`EventBridge::handleNodeEnd`)、流式期间的 tps 定时推送、
  关注会话时 (`SessionRuntime::sendFocusState` 推一次)、压缩完成。
- agent 侧的累计值由 `Session::contextStats->usage` (`SessionUsageTotals`) 持有,
  与用量记录 (`SessionStore` 的 `usage` 表) 在**同一处结算** (见
  [modelcall.cpp](/agent/lib/src/nodes/modelcall.cpp) 的 `recordUsage`), 因此界面数字与
  数据库里的记录按同一套规则统计; 会话第一次加载时该累计值由用量记录聚合恢复
  (`SessionsManager::getOrCreate*` 里的 `loaded.usage`), 进程重启后继续累计。
- 文案键: `info.context` / `info.usedTokens` / `info.cacheTokens` / `info.inputTokens` /
  `info.outputTokens` / `info.cacheHitRate` / `info.contextEmpty`。
- 回归测试: `agentxx_test tui_widget` 的 `test_info_sidebar_context_section`
  (无数据形态 / 各项数字与命中率 / Context 段在 Append 之上 / 输入为 0 时不显示命中率);
  跨进程恢复与统计规则见 `agentxx_test usage_ledger`。

#### 后台任务段

显示本会话创建的后台任务 (`async work`, 见 [events.md](events.md) 第 8 节):

```
后台任务
|- 运行 1
|- async-7 research 00:42
|- 排队 1
|- async-9 translate
|- 完成 2
|- # async-5 worker 00:31
|- x async-3 worker 00:02
```

- 数据通道 `async_works` (独立消息, 按会话推; 字段 `items[]`): 最多 10 条, 服务端取
  `AgentHost` 任务表里"本会话创建的"条目 (`SessionRuntime::asyncWorksSnapshot()`);
  挑选顺序为 **运行 → 排队 → 完成** (完成按结束时间倒序), 已完成的 linger 条目
  不会把运行中的挤掉;
- 条目字段 `{id, kind, name, state, elapsedMs, queueAhead}`: `state` 为
  `queued` / `running` / `done` / `failed` / `canceled`; 状态由**分组**表达, 条目前不带
  标记; 只有「完成」段的条目带一个单字符 (完成 `#` / 失败 `x` / 取消 `-`, ASCII,
  侧边栏窄时不会被截成半个字符);
- 颜色: 三个分组头 (`|- 运行 n` 等) 用 `normalColor`, 所有 `|- xxx` 列表项统一
  `hintColor` (不分状态);
- 时长按 `mm:ss` (超过一小时 `h:mm:ss`) 显示; 排队中的条目不显示时长, 也**不显示
  排队位** (`queueAhead` 仍随线消息下发, 但界面不展示 —— 排队段的条目顺序就是先后);
- **刷新时机**: 任务表状态变化 (提交 / 起跑 / 终态 / 排队中被取消) 时 `AsyncWorkManager`
  通知创建者会话的驱动端点 (`SessionInputSink::onAsyncWorksChanged`), 端点合并后重推一次
  统计; 只要还有排队/运行中的条目就按秒续推 (已跑时长跟着走), 全部终态后推一次即停;
  无存活客户端时不推也不轮询;
- **只展示, 不提供取消入口**: 取消走模型工具 `agentxx_async_manager {opt:"cancel", id}`
  (或 chatbot 自己的面板), 界面不做动作按钮, 避免两个入口两套状态;
- 每次推送都是当前快照, 客户端**直接覆盖**本地列表; 去掉时间限制后完成态一直留在表里
  (进程退出才清), 直到任务被取消或进程结束;
- Info 侧只读状态与名称, 结果正文不进线消息 (要正文用 `agentxx_async_query` /
  `agentxx_async_await`, 结果正文留在任务项里, 条目只带 `resultPreview` / `resultBytes`);
- 文案键: `info.asyncWorks` / `info.asyncWorksEmpty` / `info.asyncWorkRunning` /
  `info.asyncWorkQueued` / `info.asyncWorkDone`;
- 回归测试: `agentxx_test tui_widget` 的 `test_info_sidebar_async_works`
  (无任务 / 三段计数与顺序 / 条目颜色 / 完成段单字符标记 / 无排队位 / 清空回到 `( 无 )`),
  通知流程见 `agentxx_test async_work` 的 `test_works_changed_notification`,
  线消息往返见 `agentxx_test wire_roundtrip`。

### 2.8 Info 侧边栏底部 (工作目录 / 授权按钮 / 版本信息)

[agent_tui.cpp](/agent/client/src/io/tui/agent_tui.cpp) 的 `renderInfoSidebarFooter()` 渲染
Info tab 底部三行: 工作目录行、`Agentxx <版本> · 连接方式` 行, 以及 (发现新版本时) 更新提示行。

工作目录行的形态为 `{目录名}  [ 授权按钮 ]  {绝对路径}`:

- 授权按钮显示**当前根默认授权策略**并支持点击切换 (文案随语言表):
  - `ask`: `[ 询问授权 ]` (`info.authAsk`) —— 点击切换为 `allow`;
  - `allow`: `[ 完全授权 ]` (`info.authFull`) —— 点击切回 `ask`;
  - `deny`: `[ 拒绝授权 ]` (`info.authDeny`) —— 来自创建参数、控制命令或 FFI, 点击切换为 `allow`。
- 状态本身属于 **agent 侧**权限组 (`PermissionGroupState::rootAccessPolicy`),
  客户端只持有镜像: 首次关注该根时服务端随状态推 `permission_state` (`{agentId, accessPolicy}`)
  取初值, 之后状态变更经 `permission_state` 广播 (含用户在权限询问卡片勾选
  "完全授权所有权限" `allowAll`, 即把根默认切成 `allow`), 点击切换经 `permission_set` 请求
  (本地先乐观更新, 服务端广播回来校准)。界面只显示与切换根默认, 会话级覆盖通过
  创建参数、控制命令或 FFI 设置。
- 按钮的可点区域登记到 shell 级命中表 (`shellHits_`), 点击经 `handleShellHit` →
  `toggleAccessPolicy()` 处理; 未渲染该行 (Info tab 未激活) 时不会占用点击区域 (见 §2.3)。
- 路径一律以 **UTF-8** 显示 (`utilxx_base::pathToUtf8Generic`): Windows 下
  `std::filesystem::path::string()` 返回本地代码页, 中文目录会显示为乱码。

### 2.9 更新检查 (GitHub Release)

可选地查询项目最新发布版本, 有更新才提示:

- 实现在 [update_check.h](/agent/client/include/agentxx-client/update_check.h) /
  `update_check.cpp`: 对 `https://github.com/coolight7/agentxx/releases/latest` 发一次
  GET, **不跟随重定向**并读 302 的 `Location` (即 `.../releases/tag/<tag>`) 取出最新
  版本标签与发布页链接; 对端直接返回 JSON (GitHub API 形态) 时回退读 `tag_name` /
  `html_url`。连接与读块超时各 8 秒; 任何失败都返回 `ok=false` + `error`, 不抛异常。
- 版本比较只按三段数字 (`major.minor.patch`), 忽略 `-rc1` 之类后缀; 仅当最新版本
  **大于**当前编译版本 (`agentxx::kVersion`) 才算"有更新" (两侧任一解析失败都按无更新
  处理, 宁可漏报不误报)。
- 触发方式两种, 共用上面的探测实现:
  1. **启动检查**: `TUIClientAgentIO::start()` → `startUpdateCheck()` (client io 线程
     协程, 启动后延迟 3 秒再请求, 不阻塞 UI 线程); 受设置弹窗"更新"组的
     `启动时检查更新` 开关条目 (`settings.updateValue`, 文案为 `启动时检查更新: 开/关`,
     持久化键 `tui.checkUpdateOnStartup`, default 开) 控制,
     关闭时不发起; 属**附加提示**, 失败只记日志 (不打扰用户); 结果经
     `applyUpdateCheckResult` 写入共享状态 `availableUpdateTag/Url` 并 toast。
  2. **即时检查**: 设置弹窗"更新"组内的"立即检查"条目 (`settings.checkUpdateValue`;
     同组还有上面的启动检查开关, 两者各占一条条目) →
     `TUIClientAgentIO::requestUpdateCheckNow()`
     (UI 线程): 先 toast "正在检查更新" 作为点击反馈, 再在 client io 线程
     `co_spawn` 一次探测 (不受启动开关影响; 已有检查在跑时按 `updateChecking_`
     原子标志去重, 不重复发请求)。结果是**用户要求的动作**, 因此必须有反馈:
     `applyManualUpdateCheckResult` (io 线程, 顺带写共享状态) →
     `enqueueUiAction` → `showUpdateCheckResult` (UI 线程):
        - 有新版本 -> 打开更新提示弹窗 `UpdateNoticeOverlay`;
        - 无更新 -> toast "已经是最新版本" (`toast.updateLatest`);
        - 检查失败 -> toast 失败原因 (`toast.updateCheckFailed`)。
- 展示 (启动检查): Info 侧边栏底部多一行 `[ 新版本 {tag} ]` + 点击提示
  (`info.updateNotice` / `info.updateHint`), 点击复制发布页链接 (经 shell 级命中表
  `kUpdateNoticeHitId`); 无更新时不渲染该行。即时检查发现新版本时同样写入该状态,
  因此两个触发方式在 Info 栏共用同一提示行。
- 更新提示弹窗 (`UpdateNoticeOverlay`, 内容短, 不需要滚动容器): 版式为
  `新版本 {当前} -> {新版本}` / `· {发布页链接}` / `[ 前往下载 ]` (链接行用
  `paragraph` 按可用宽度换行, 长链接不截断, 可拖选复制); 内容行的文案键为
  `update.title` / `update.versionLine` / `update.download` / `update.hint`。
  点击按钮或 Enter 触发主程序的 `onDownload`: 经
  [open_url.h](/agent/client/include/agentxx-client/util/open_url.h) 的
  `openUrlInBrowser` 交给系统默认程序打开浏览器 (Windows `ShellExecuteW` /
  macOS `open` / Android `termux-open-url` 回退 `xdg-open` / 其它 `xdg-open`;
  其它平台只把启动器进程启动起来就返回, 不等它退出, 不卡住界面线程);
  启动成功则弹窗关闭
  (关闭经 UI 动作队列延后到事件处理返回后, 避免在弹窗自己的事件处理里析构弹窗),
  链接未通过校验或启动器没启动起来时保留弹窗并 toast。
  与"关于"弹窗一样是**替换**当前模态 (打开时设置弹窗关闭, 关闭后回到主界面)。
- 测试: 版本解析/比较、失败路径与链接校验 `agentxx_test update_check`; 本地 HTTP
  服务端全流程 (302 / JSON / 404 / 旧版本) 在 `agentxx_test http`; 设置条目、更新提示
  弹窗 (版式/点击/Enter/Esc/窄终端换行) 与结果状态在 `agentxx_test tui_settings`。

### 2.10 文件选择弹窗 (跨设备附件)

[FilePickerOverlay](/agent/client/include/agentxx-client/io/tui/components/overlays.h) (类声明在
`overlays.h`, 实现单独在
[file_picker_overlay.cpp](/agent/client/src/io/tui/components/file_picker_overlay.cpp))
由输入栏右侧 [ @︎ ] 按钮打开 (仅当前模型支持任一多模态输入时渲染该按钮), 按模型能力过滤
可选类型 (非媒体文件不展示, 当前模型不支持的类型灰显不可选)。

- **同一设备** (内置直连模式, 或远程但两端 deviceId 相同): 只有一份目录列表 (客户端本地),
  选中的文件由客户端读取、按大小预检并 Base64 编码为 Data URL 挂到附件托盘。
- **跨设备** (远程模式且 `ctx_.isServerDifferentDevice()` 为真): 顶部多出「本地 / 服务端」
  两个标签页 (Tab 键或点击切换), 两个标签页各自持有目录、选中项、加载中与错误状态;
  服务端页经 `ctx_.requestServerListDir` 请求列举 (`list_dir` → 服务端线程池扫描目录 →
  `reply.data = {currentDir, parentDir, entries[]}`), 初始目录为服务端会话工作目录
  (由 `session_focus` 应答的 `data.workDir` 给出)。选中服务端文件时
  只构造 `pathOrUrl` 附件 (`dataUrl` 留空), 由服务端自行读取并编码, 大文件不经客户端中转。
- 命中登记仍走 `UiHitMap`: 标签页按钮只在跨设备时渲染并登记 (同设备下不会被误点);
  条目命中 id 带标签页归属 (`item/local/<i>` / `item/server/<i>`), 两个标签页的同名条目
  互不干扰。
- 路径字符串在界面、wire 与文件系统访问之间一律 UTF-8 (`utilxx_base::pathToUtf8Generic` /
  `utilxx_base::utf8ToPath`), Windows 下中文目录不会显示为乱码。
- 模态行为与其它弹窗一致: 未命中的鼠标事件同样忽略 (滚轮不会滚动被遮挡的消息列表)。

### 2.11 空状态艺术字动画 (`AGENT++`)

消息列表为空时展示的 banner 艺术字由
[components/banner_art.h](/agent/client/include/agentxx-client/io/tui/components/banner_art.h)
提供: 左侧 "AGENT" 固定不变, 右侧 "++" 在启动阶段先画成两个与 AGENT 同风格的大字 "+",
再通过动画变形为机器人图案 (机器人眼睛里的 `++` 就是这两个加号)。

- 帧序列在首次访问时生成一次
  ([banner_art.cpp](/agent/client/src/io/tui/components/banner_art.cpp)):
  5 帧加号保持 + 16 帧变形 = 21 帧 (每帧 70ms, 合计约 1.5 秒)。
  每帧 6 行、每行补齐到 68 列 (44 列 "AGENT" + 24 列图案框), 各帧块宽一致 —— FTXUI
  的多行 `text()` 按最宽行定块宽, 各帧等宽才能保证居中的艺术字不左右跳动。
- 变形规则 (`p` = 变形进度, `dn` = 该格到最近一个加号中心的归一化距离):
  加号格在 `p >= 0.45 * (1 - dn)` 时清空 (由外端向中心收回),
  机器人格在 `p >= 0.45 + 0.55 * dn` 时写入 (由中间两只眼睛向外长出);
  两阶段不重叠, 不会出现两种图案挤在同一处。末帧与改动前的静态艺术字逐字符一致。
- 播放由 `BannerArtComponent` 完成 (与 `SpinnerComponent` 同一套 FTXUI 动画机制):
  首次渲染时经 `RequestAnimationFrame()` 启动帧循环, 每次动画回调按累计时长推进一帧,
  到末帧停止并停止续约 —— 一次性播放, 不重播 (banner 再次出现时直接展示机器人图案)。
- 动画等级门槛为 `High` (与 banner 内的启动加载点阵、运行中的旋转点阵一致);
  等级不足时组件内部直接渲染末帧, 不进入动画。
- 播放期间 banner 子项**不可跨帧缓存** (`MessageListComponent::buildItem` 置
  `cacheable = false`): 缓存命中的旧 Element 会停在动画中的某一帧, 不再随帧推进。
- 测试: `agentxx_test banner_art` (帧结构/前缀不变/末帧一致/逐帧稳定 + 播放与空列表接入)。

### 2.12 添加模型配置 (选择模型弹窗 → 表单 → 线消息 → 服务端写入磁盘)

模型列表来自服务端 (`model_list` 推送, 含各模型能力), 会话当前模型来自 `model_info` 推送,
模型本身是服务端配置 (`model.list`), 因此
"添加模型" 由 **界面收集输入 + 服务端写入磁盘并注册** 两段组成, 界面侧不写任何配置文件。

- 入口: **选择模型弹窗 (F2 / 状态栏模型名) 顶部固定条目「+ 添加模型配置」**
  (`ModelSelectorOverlay::kAddModelId`)。条目表 = 该固定条目 + 服务端模型列表
  (§2.4 的 `UiActionList`); 激活它只调用 `onAddModel` 回调, 不调用 `requestClose()`
  (弹窗保持选中当前位置, 便于取消后回到列表)。
- 表单弹窗
  [ModelConfigOverlay](/agent/client/include/agentxx-client/io/tui/components/overlays.h)
  (模态只有一个, 因此它**替换**选择模型弹窗, 取消/提交后由
  `TUIClientAgentIO::openModelConfigForm` 经 `enqueueUiAction` 重新打开列表):
  - 字段: `name`(必填, 唯一) / `type`(openai / openai-responses / anthropic) /
    `base_url` / `api_path` / `api_key` / `model_name` +
    高级项 (`model_context_max_token` / 连接与读取超时 / 最大并发连接 /
    `send_thinking` / `request_reasoning_summary` / 三态 `ssl_verify` /
    图片·音频·视频输入 / `extra_headers` / `extra_api_config`);
  - 输入框为整行形态 (见 §2.6): 整行底色 + 整行可点聚焦, 字段的 `help` 作为占位文本
    (空值时显示, 一输入就隐藏, 与主消息输入框一致);
  - 控件树用组件描述层的构建器 (`pluginxx::ui::build::control`) 拼出, 渲染/命中/键盘
    输入全部走 §2.6 的同一套表单实现 (`renderItems` + `handleFormControlHit` +
    `handleFormKeyInput`), 提交行是 `__submit` / `__cancel` 两个按钮;
  - 字段级校验 (必填、JSON 对象文本、数值范围) 在
    `ModelConfigOverlay::configOfValues` 完成, 失败时把错误文本显示在表单底部并保持打开;
  - 取值 → `agentxx::agent::ModelConfig` 由 `configOfValues` 负责 (空 API Key 统一为
    `EMPTY`, `ssl_verify` 三态映射为 `std::nullopt`/`true`/`false`)。
- 提交路径: `model_add` (客户端 → 服务端, `WireModelAdd`, 见 wire_protocol.h) →
  `AgentEndpoint::handleModelAdd`:
  1. 校验 (`agentxx::agent::validateNewModelConfig`, 与客户端同一份规则 → 重名/类型/
     地址/数值范围);
  2. 写入 `{data_dir}/agentxx-config.yaml` 的 `model.list`
     (`agentxx::agent::appendModelConfigToYamlFile`, 文件不存在则创建;
     按行文本插入, **保留原文件注释与写法**; 写入前先在内存里回读校验, 失败不写入磁盘);
  3. 注册到 `ModelProviderRegistry` 与 `AgentConfig::availableModels`
     (立即出现在模型列表里, 可切换; 无需重启);
  4. 先把配置写入磁盘再注册: 写盘失败则不注册, 避免"本次能用、重启后消失"的半生效状态;
  5. 应答 `reply`（成功 `data = {name}`, 失败带 `reason`/`error`）+ 按根重推 `model_list`
     刷新列表，当前模型变化时另推 `model_info`。
- 保存成功即生效: 应答成功时客户端 `setPendingModel`(状态栏显示新模型, 下一条消息携带);
  重新打开的列表会选中它 (应答先到时按 `cachedModelName`, 后到时按
  `ModelSelectorOverlay::selectModelAfterLoad`)。失败时 toast 显示服务端原因,
  列表与当前模型不变。
- 测试: `agentxx_test config_loader` (写回/校验规则/CRLF/重名与不支持结构)、
  `tui_settings` (顶部条目与表单取值映射)、`util_misc` (线消息往返)、
  `remote_agent` (全流程: 校验 → 写入磁盘 → 注册 → 立即切换 + 非法/重名分支)。

### 2.13 客户端模型层 (历史窗口 / 本地上限 / 队列镜像) 与输入栏光标

**模型层**: 与"数据从哪来、怎么画"无关的三块状态抽成独立模型, 放在
`agentxx-client/io/tui/model/` 下, **不依赖 FTXUI / 端点 / 网络 / 插件管理器**, 因此可脱离
终端直接单测 (`agentxx_test tui_model`, 边界条件全部在无终端环境跑):

| 模型 | 文件 | 负责 |
|------|------|------|
| `HistoryWindow` | [model/history_window.h](/agent/client/include/agentxx-client/io/tui/model/history_window.h) | 展示历史的已加载区间 `[windowStart, +loadedCount)`, "上方是否还有更早历史", 分页请求的去重与进行中标记; 页响应判定 (接受 / 空页 / 迟到会话 / 不连续页); 断线增量补拉的尾部**序号连续性** (首个/连续/断号/重复); 本地清理头部消息后的窗口记账 (`noteTrimmedHead`) |
| 本地上限判定 | [model/message_window.h](/agent/client/include/agentxx-client/io/tui/model/message_window.h) | `kLocalMessageLimit` (视口在末尾时保留的展示消息条数, 默认 100)、`kLocalMessageViewportMargin` (视口上方额外保留的条数, 3) 与纯函数 `planLocalMessageTrim` (保留窗口 = max(末尾上限, 视口及其上方几条), 返回可清理的头部条数) |
| `MessageQueueMirror` | [model/queue_mirror.h](/agent/client/include/agentxx-client/io/tui/model/queue_mirror.h) | 服务端排队输入的镜像 (整体快照 = 唯一权威, 客户端不自己增删条目), 按 id 查找, 队列状态 (idle/running/paused/draining, 未知文本按 idle), **投递应答记账** (同一 requestId 只记一次, 容量上限按最旧淘汰) |

它们都是**可拷贝的值类型**, 随渲染快照 (`TUIRenderState`) 一起复制, 因此 UI 线程读到的
是本帧一致的一份状态; 端点只负责"发请求 / 渲染 / 提示"。

- 历史窗口: 页响应必须紧贴当前窗口首条 (`startIndex + count == windowStart`) 才被接受,
  否则视为窗口已被整体替换后的过期响应; `windowStart == 0` 表示上方没有更早历史
  (完整同步、或已拉到会话开头)。切换会话时 `resetForSession` 使旧会话的迟到响应失效。
- 本地条数上限: 见 §3.5 (只限条数不限字节; 末尾追加消息与增量补拉后判定, 头部插入
  (历史分页) 不触发清理; 分页请求进行中推迟清理, 请求结束后补做)。
- 队列镜像: 快照应用时保留**界面展开态** (按条目 id/文本为键), 队列整体刷新不会把用户
  正展开的条目折回; 投递应答的重复/迟到不会重复提示用户。队列的展示列表
  (`TUIRenderState::pendingInputs`) 由 `applyQueueSnapshot` 从镜像重建, `queue_update`、
  `sync` 与增量补拉都走这一个入口; 弹窗的删除/清空只发请求, 本地列表等服务端推送更新,
  发送消息也不往本地队列插入内容 (多客户端看到同一份队列)。
- 边界纪律: 模型层不得包含 FTXUI/组件/端点头 (`boundaries` 测试模块有专门规则, 目录为空
  也判失败), 需要镜像的协议结构直接依赖 `agentxx/agent/io/*` 的数据定义。

**输入栏光标**: 输入元素聚焦时使用**可见光标形状** (竖条/方块), 终端据此把
系统光标画在光标格上 —— 中文/日文输入法的候选框因此跟随真实光标位置, 而不是跑到屏幕角落。
终端对光标处理有已知问题 (FTXUI 的终端特性检测 `Quirks::CursorHiding()` 为假, 例如部分老
终端会把光标下的字符擦掉) 时, 本端**不请求**硬件光标, 由输入栏自绘的光标格 (反色空格)
承担指示作用: 功能不受影响, 只是看不到系统光标。该判定是能力段
`terminal.hardware_cursor` 的唯一来源 (`tuiHardwareCursorSupported()`), 插件读到的值与
本端实际行为不会出现差异。

### 2.14 生成占位提示 (等待响应 / 正在调用工具)

模型节点开始执行到首个可见输出之间常有一段空档 (请求排队、上游 prefill、推理模型出思考前),
期间界面若没有任何提示, 用户无法区分"正在生成"与"卡住了"。占位提示就是填这段空档,
并在真实内容到达时让位:

- 来源: agent 侧 `WireDelta::Type::GenStatus` (`genPhase` = Waiting / ToolCall / Done)
  - `Waiting`: 模型调用节点发出请求后下发 (见
    [provider_common.h](/agent/lib/include/agentxx/protocol/provider_common.h) 的
    `chunk_type::kGenerationStart`)
  - `ToolCall`: Provider 收到工具调用的**首个分片**后下发 (`chunk_type::kToolCallStart`),
    `toolName` 为已解析出的工具名 (可能为空)。工具调用参数按增量分片传输, 接收完成前
    JSON 不完整、无法展示, 因此该阶段只提示"正在调用工具"; agent 侧先定稿当前段,
    随后随 `messages` 通道到达的工具行 (`insert_message` 一条 role=tool 的行) 接替该提示
  - `Done`: 节点结束/出错时下发 (补充清除)
- 渲染: [MessageListComponent::buildGenPlaceholderItem](/agent/client/include/agentxx-client/io/tui/components/message_list.h)
  在列表末尾渲染单行占位项 (`- [思考] 等待响应...` / `- [工具] Read · 正在调用工具...`),
  位置 = 消息与流式内容之后 (`genPlaceholderIndex`); 生成中头部用加载动画, 该子项不跨帧缓存
  - 工具名同步换成特化显示名 (`genPlaceholderToolDisplayName`, 经
    `toolDisplayNameFor`, 如 `agentxx_filesystem_list` -> `List`): 显示名在渲染器注册时
    就确定了, 占位阶段无需等 client io 算内容; 没有注册渲染器的工具用原始工具名。
    名字还没解析出来时 (`genToolName` 为空) **不画 ` · `**, 只留
    `[工具] 正在调用工具...` (` · ` 是"名字 + 内容"两段之间的分隔符)
  - 占位行被工具消息取代时不会多出一帧默认内容: 工具消息的折叠内容未就绪
    (`pending`) 且没有上一份可沿用时, 折叠分头只画名字、**不画 ` · `** —— 也不用
    占位行那句提示顶替 (首列从加载点阵变为可折叠标记 `+`, 名字右側固定为空);
    内容算出后直接在 ` · ` 后出现 (同一规则的完整说明见 [plugins.md](plugins.md)
    的"工具特化渲染架构"第 6 条)。没有这份工具行内容的工具仍走默认渲染,
    运行中就在 ` · ` 后显示同一句 `正在调用工具...`
- 子项间距的统一约定: 列表内**所有**子项都自带尾部空行 (消息块 `buildMessageItem`、
  增量稳定块 `buildStreamingStable`、流式区末尾项 `buildStreamingFrontier`/降级
  `buildStreamingItem`、占位项本身), 因此下一项直接接排即可, 渲染与高度估算都不必
  再判断"上方是哪类子项"。两个例外都不带尾部空行: 流式 thinking 的头部行
  (`buildStreamingHeader` 的 `[Think]` 行, 它是紧随其后的正文的标题行, 加了空行会把
  标签与正文分开) 与**视觉为空的消息** (`isBlankMessage`: 该消息渲染后整块只有一行
  空白, 即 Assistant/User 且正文不含任何可见字符、也没有附件) —— 后者本身已是一行
  空白, 再补一行就让相邻消息之间多出一整行
- `isBlankMessage` 的判据是"这一块渲染出来有没有可见内容", 因此 Think/System/Tip/Event
  恒为 false (它们的头部行总会渲染): 早期这几种角色一度按正文判空白, 结果是只有耗时
  的空思考消息头部行不跟尾部空行, 和下一条消息贴在一起 (看起来像"边距为 0"),
  直到该消息被缓存淘汰/重拉历史后才变正常
- 视觉为空的消息 (模型把 U+200B 之类的零宽占位符当正文输出) 一并从源头处理:
  `EventBridge` 不把这样的正文当成一条 assistant/思考消息写进展示历史, `SessionStore`
  加载/翻页时也不返回它; 渲染层的 `isBlankMessage` 是对已加载内存消息的额外保护。
  判据统一在消息模型上 ([ViewMessage::hasVisibleContent](/agent/lib/include/agentxx/agent/conversation_types.h)):
  服务端写入 (事件桥)、会话库加载、客户端插入 (`isBlankContentMessage`) 与渲染层用
  同一份规则, 不会出现"实况里看得到、重拉历史后消失"的差异。思考消息的"有内容"
  = 正文含可见字符, 或带加密思考/token 统计; **只有耗时的空思考不算** (它渲染出来
  只剩一个 `[思考]` 头部行, 就是一条空消息)
- `quickHeight` 的流式估算必须与实测一致: 上述尾部空行都要计入 (尾部块 +1、降级整段 +1),
  漏掉一项就会总高度偏低 -> 吸附底部的偏移偏小 -> 底部最新内容被推出视口
- 加载动画的帧循环由 `hasRunningToolOrThink()` 维持, 占位提示出现时它必然为真 ——
  该时刻既没有流式思考输出也没有未完成的工具消息, 漏掉占位判定会让点阵停在首帧
  (该判定现名 `hasRunningMessage()`, 同时覆盖运行中的提示消息, 见 §2.16, 与正在接收
  文本增量的已定稿思考行, 见 §2.19)
- 清除: 首个正文/思考 token、工具消息 (`insert_message` 的工具行)、NodeEnd、TurnEnd
  到达时由 client 线程清除 (`TUIClientAgentIO::onDelta` 的 `clearGenPlaceholder`), 占位
  位置由真实内容接替 ——
  因此占位是**瞬态渲染态** (`TUIRenderState::genPhase` / `genToolName`), 不进消息列表、
  不落历史、不参与上下文统计
- 空状态 banner 判定 (`showEmptyBanner`) 把占位提示也算作"有内容":
  itemCount/itemKey/quickHeight/buildItem/fillViewport/OnRender 必须用同一判定, 否则
  子项下标错位
- 占位项的判定必须排在"流式区"各分支之前 (四个回调一致): 占位提示出现时流式区
  还没有 token (流式文本为空, 且 `streamUseIncremental_` 可能为假), 若先走
  流式降级分支, 占位项下标会落到流式子项分支上解引空的流式文本 (崩溃)
- 流结束 (无 token) 的帧里 `OnRender` 要把流式区子项数归零
  (`streamUseIncremental_` / `streamHeaderCount_`): 无 token 时 `itemCount` 不会调用
  `syncStream`, 这两个值会停留在上一流的状态 (增量模式的思考流留下头部项),
  使占位项的下标被推到列表末尾之外 —— 占位提示不显示, 该位置留下上一流的空头部行

### 2.15 消息列表右侧跳转按钮列 (`▲ - + ▼`)

长对话里"回到顶部 / 找到自己上一条消息"原先只能连续滚轮, 消息列表右侧因此有一条常驻的
跳转按钮列 ([MessageListComponent](/agent/client/include/agentxx-client/io/tui/components/message_list.h)
的 `NavButton`), 自上而下四个按钮, **相邻按钮之间空一行, 整组在消息区竖直居中**:

| 按钮 | 含义 | 实现 |
|------|------|------|
| `▲` | 跳到列表顶部 | `LazyScrollable::scrollToIndex(0)` (同时解除吸附底部) |
| `-` | 跳到**视口上方**最近的一条用户消息 | 视口顶行所在子项被裁掉上半段时 (锚点行偏移 > 0) 它自身也参与候选; 上方没有用户消息时退化为跳到顶部 |
| `+` | 跳到**视口下方**最近的一条用户消息 | 视口顶行那一条自身不重复跳; 下方没有用户消息时退化为跳到底部 |
| `▼` | 跳到列表底部 | `LazyScrollable::scrollToBottom()` (恢复吸附底部: 之后到达的新内容继续跟随) |

- 字形选择: `▲`/`▼` 与中间的 `-`/`+` 一眼能区分, 二者都是单列宽符号
  (见 `markdown::codepoint_width`) 且常见终端字体都有对应字形; 换 `↑`/`↓` 或 `⇑`/`⇓`
  只需改 `kNavButtonGlyphs` 一处
- 位置: 消息列表右侧留白中的中间那一列 (布局 `[留白 3][列表][留白 1][按钮列][留白 1]`),
  固定列数合计仍是 6 列 —— 消息内容宽度与加这列之前完全一致, 已缓存的换行/高度结果不失效
- 按钮列用**自绘节点** (`MessageListComponent::NavStripNode`), 不是 `vbox` 里放 4 个
  `text`: 消息区高度可能小于按钮组 (终端很矮 / 输入框与状态栏占位大), vbox 会把放不下的
  按钮排在盒子之外 —— 那些坐标落在相邻组件 (输入框/状态栏) 上, 屏幕出现"幽灵按钮";
  自绘只画落在自己盒子内的按钮, 消息区放不下"按钮 + 间隔"时先退化为紧凑排列 (4 个都在),
  再不够时从下往上少画 (同时不登记其命中区域)
- 命中区域与绘制在同一次布局里写回 (`NavStripState`, 节点与组件共享; 元素帧末析构而
  点击发生在后, 故用 shared_ptr 持有): 点中的一定就是屏幕上画出来的那一个。
  每个按钮的命中区域含它下方的那一行间隔 (点空白行也算点这个按钮, 相邻区域不重叠) ——
  避免"点在按钮旁边的空行上"落到消息列表的折叠判定里。
  排版上按钮列必须**先于折叠判定**处理 —— 折叠判定只按行比较, 排在它之后会把按钮点击
  当成"折叠该行消息"
- 点击只记"要跳到哪一条" (`scrollToIndex` 待落实标记), 定位在下一次布局落实 (与滚轮
  累积行数同一条路径): 事件期不做跨条目实测/构建 (那会丢命中登记, 见 §3.3.2)
- 只按**内存里已有的消息**计算: 历史分页未加载完时 `-`/`+` 得到的就是当前窗口里的
  上/下一条 (找不到时分别退化为顶部/底部), 不会为跳转去请求更早的历史; 分页仍由滚动
  接近窗口顶部时的预取驱动 (见 §3.3.2)
- 空列表 (banner) 不画按钮也不登记命中 (没有可跳转的目标); 列本身照旧占位, 有无内容时
  消息内容宽度一致
- 相关测试: `agentxx_test tui_scroll` 的跳转按钮场景 (布局与字符顺序、居中与间隔、
  四类点击、两条退化路径、同行折叠消息不被误折叠、空列表、消息区高度不足的两种退化)

### 2.16 提示消息 (Tip)

提示消息 ([ViewMessage::Role::Tip](/agent/lib/include/agentxx/agent/conversation_types.h)) 是
agent 线程插入会话历史的展示条目: 轮次统计、错误/取消提示, 以及"正在压缩上下文"这类过程
提示。渲染在
[MessageListComponent::buildMessageBlock](/agent/client/src/io/tui/components/message_list.cpp)
的 `Role::Tip` 分支:

- 头部形态与 Think/System 一致: 角色标签 + 可折叠标记, 折叠态其后接 `· ` 与单行预览,
  展开态下一行显示正文; 级别文本只对 Warning/Error 附加 (`[提示] 警告` / `[提示] 错误`),
  Info 不附加 (i18n 键 `msg.tipPrefix`, 旧格式里的 `#` 分隔符已去掉)
- 轮次统计提示带结构化数据 (`TipData::turnStats`: 模型名、平均速度、本轮 token 用量、
  上下文压缩次数): 折叠态预览由 [viewMessageTurnStatsSummary](/agent/lib/include/agentxx/agent/conversation_types.h)
  按数据拼成 `模型 · 154.1t/s · 1m23s · 03:41:44` (与旧文本一致); 展开态不读 `text`,
  改成多行纯文本 (`renderPlainText`, 每项一行): 模型、速度、耗时、时间、总量、缓存、输入、
  输出、缓存命中率、上下文压缩次数 (i18n 键 `msg.turn*`)。高度估算对应地用 `estimateLines`。
  没有 `turnStats` 的旧提示消息仍走下面的普通分支
- 展开态正文按 **markdown** 渲染 (与 Assistant/Think 同一套 `renderMarkdown`: cmark-gfm 解析 +
  DomBuilder, DomBuilder 由 `mdBuilders` 持有到该块销毁): 压缩提示的 `[Result]` 段就是摘要
  原文, 里面是 `## Goal` 这类标题与列表, 按纯文本画会露出 `##` / `**` 标记
  - markdown 语义下相邻单换行 (softbreak) 合并为一个空格, 所以压缩提示在 `[Result]`
    **前后各留一个空行** (段落分隔): 标记单独成行, 摘要正文从下一段开始
    (标题/列表可打断段落); 其它用单换行的提示仍会把这些行接在同一行里。
    高度估算用 `estimateMarkdownLines`, 与渲染同一套语义
  - 想改回纯文本只需把该分支的 `renderMarkdown` 换成 `renderPlainText`
- 颜色: 折叠标记、级别文本与正文都按级别着色 (Info = `hintColor`, Warning =
  `thinkingColor`, Error = `errorColor`); 折叠态的单行预览 (含分隔符 `· `) 再叠加 `theme.dim()`
  弱化, 展开态全文不加 dim
- 运行中动画: 提示可带 `tip->running` 标记 (如压缩开始时插入的那条), 此时折叠标记位置显示
  加载点阵 (`runningHeaderMark`, 门槛动画等级 >= High; 等级不足退回静态 `+`/`-`),
  该消息块不跨帧缓存 (缓存命中的旧元素是静止帧快照), 帧循环由 `hasRunningMessage()` 维持
- 运行标记由发起方在**同一条消息** (同一 id) 的两次写入上置位/清除: 压缩开始插入时
  `running = true`, 结果文本写回时 `running = false` 并写 `durationMs`; 中断续跑复用同一 id,
  不会多出第二条提示
- 带中断信息的提示 (`TipData::interrupt`: `TipInterrupt{interruptId, status, node, handle,
  resultText}`) 是中断的等待提示: 只画 `!` + 头行 + 状态文案 (等待 / 已处理 / 已取消 /
  已超时 / 已失效), **不可点击、不可折叠**; 状态变化由服务端 update_message 覆盖同一条行
- 从会话库读回的展示历史一律清掉该标记 (`SessionStore` 的 `clearRunningTipFlag`):
  进程在工作结束前退出时库里留下的是带标记的副本, 重启后没有对应工作在跑, 不该一直转
- 相关测试: `agentxx_test tui_scroll` 的场景 9 / 9b / 9c / 9d / 9e (前缀与级别文本、
  不再带 `#`、运行中点阵推进、结束后回到静态标记、展开态正文按 markdown 渲染、
  轮次统计折叠单行摘要与展开多行的 token / 压缩次数)

### 2.17 事件输入的展示角色 (`Role::Event`)

事件中心投递进会话的输入, 在 LLM 上下文里必须是 `user` 消息 (模型只认 user/assistant/tool),
但展示历史里它有专属角色 `ViewMessage::Role::Event`: 正文是事件中心渲染好的三段文本
(`[Event]` 事件名 / `[Info]` 元信息 / `[Content]` 内容), 一次投递常常十几行,
借用户消息展示会把屏幕占满, 而且用户消息当时不可折叠。

- 角色推导: `ViewMessage::roleOfInputSource(source)` (`event:<事件名>` → `Event`,
  其余 → `User`)。只在服务端的两个写入点判定 (`BaseAgent::runTurnAsync`、
  `nodes/session_context.cpp` 的 `appendUserViewMessage`)。客户端不自行推导,
  行就是带 `role` 的 `insert_message` 下发的; `source` 随消息保留 (事件名从这里取,
  不解析正文), 空来源不写进 JSON
- 默认折叠: `ViewMessage::makeText(Role::Event, ...)` 自动 `collapsed = true`
- 渲染 ([MessageListComponent::buildMessageBlock](/agent/client/src/io/tui/components/message_list.cpp)
  的 `Role::Event` 分支): 头部 `+ [事件] <事件名> · <内容预览>`
  (i18n 键 `msg.eventPrefix` = `[事件]`, 两侧空格由头部拼接处添加, 事件名单独渲染); 折叠态其后接 ` · ` 与
  单行预览, 展开态下一行显示全文
  - 配色: 折叠标记与 `[事件]` 前缀用高亮色 `theme.accentColor`; 事件名折叠态叠加
    `theme.dim()` (展开态保持高亮), 分隔符与内容预览同样 dim; 正文用 `theme.toolColor`
  - 预览取正文 `[Content]` 段的第一行 (`eventContentPreview`, 标记常量见
    `agentxx/event/text_sections.h`): 跳过空行与 `[Store: ...]` 转存提示行,
    正文首行 `[Event] <名字>` 与头部重复、`[Info]` 只是元信息, 都不适合当预览;
    正文是 `[Content: empty]` (本次没值) 时不画 ` · ` 与预览; 找不到段标记时退回正文首行
  - 正文按纯文本渲染 (`renderPlainText`, 保留硬换行)
- 折叠交互: 点击消息块任意位置切换 (与 Think/Tool/System/Tip/User 同一套命中登记,
  见 §3.2)
- **不解析正文**: 事件名取自结构化来源字段; 正文是给模型看的稳定文本, 会随
  [events.md](events.md) 第 5 节调整, 从正文里再扒一次等于把展示绑在文本格式上
  (例外仅是折叠预览: 按固定分段标记 `[Content]` 切一行给用户看, 不影响交互)
- 只认 `Role::Event`: 早期把事件输入记成 `role=user` + `source=event:*` 的写法**不再做角色
  规范化** (`ViewMessage::fromJson` 按 JSON 里的角色原样解析), 展示端也不再给 user 行
  画事件头 —— 这类历史消息就按普通用户消息展示
- 历史消息经 Sync (`ViewMessage` JSON) 与会话库重载后角色与来源都保留
- 相关测试: `agentxx_test tui_scroll` 的事件折叠头场景 (默认折叠、点击展开/折回、
  事件名只出现一次、` · ` 列距、折叠态逐格 dim/高亮色)、`agentxx_test tui_stream`
  的 TurnStart 场景 (角色推导、JSON 往返、user + source 不再规范化)、
  `agentxx_test event_delivery` (展示角色与来源、默认折叠)

### 2.18 用户消息的展开/折叠与附件段 (所有消息共用)

用户自己输入的消息 (`Role::User`) 与其它可折叠消息统一: 开头标记 `-` (展开)/ `+` (折叠),
点击消息块切换; 折叠态只显示标记 + 单行预览 (与正文同色, 不叠加 `theme.dim()`),
展开态按纯文本折行显示全文 (`renderPlainText`, 不解析 markdown)。

**初始折叠状态由 TUI 收到消息时判定一次** (`tui_state.h` 的
`shouldCollapseUserMessage`, 阈值 `kUserMessageFoldMaxNewlines` = 5 /
`kUserMessageFoldMaxChars` = 200):

- 正文含**超过 5 个**换行符 (6 行及以上), 或按 unicode 码点计**超过 200 字**
  (中文按 1 字计, 不按字节/显示列) → 初始折叠 (长输入展开后一屏放不下, 先给预览)
- 其余 → 初始展开 (agent 下发的 `collapsed` 保持为 `false`, 与早期行为一致)
- 判定时机 = 行**刚由副本创建**的那一刻: `onDelta` 的 `insert_message`、`onSync` 的
  整体替换、增量补拉、历史分页前插
- 只决定**初始**状态: 用户点开/收起后的状态不会被后续增量覆盖 (`onSync` 重建副本这一
  路径除外); 这是客户端唯一替 agent 决定折叠默认值的地方, 其余角色 (思考/工具/提示/
  事件) 的默认折叠仍由 agent 端给定

**附件段 (所有消息角色共用)**: 附件列表与计数不绑定角色 —— 任何带 `attachments`
的消息都用同一段渲染 (`appendAttachmentList` / `appendAttachmentCount`,
`message_list.cpp`):

- 展开态: 列表放在消息**末尾** (正文/参数/结果之后), 首行
  `|- n个附件（点击打开）` (`msg.attachCount` / `msg.attachCountOne` + `msg.attachOpen`),
  其下每条附件一行 `|- 类型: 文件名 大小`
- 折叠态: 消息折叠头行**最右侧** (`filler()` 撑开) 显示 `n个附件`, 列表不展示;
  各角色折叠预览的列宽预算都扣掉这段计数 (`attachmentCountColumnsOf`)
- 不可折叠的角色 (`Assistant`, 以及带中断信息的提示行) 没有折叠形态, 带附件时总是展示列表;
  可折叠角色名单的唯一来源是 `isCollapsibleRole` (渲染分支、折叠命中登记、
  附件排版与高度估算共用)
- 点击某条附件行在文件管理器中定位对应文件 (`attachmentHits_` 命中区, 与早期卡片
  相同); 折叠态的计数不单独响应点击 (整行点击只是展开/收起), 因此也没有命中区
- 高度估算 (`quickHeight`) 统一加 `attachmentListLinesOf(msg)`: 展开态 `1 + 附件数`
  行, 折叠态 0 行 (计数画在头行上)
- 前缀从早期的 `> ` 改为 `- `: 与 Think/Tool/System/Tip/Event 的折叠标记一致,
  一眼能看出这一块可以点开/收起
- 右侧跳转按钮列 (`-` / `+`, 见 §2.15) 仍只认 `Role::User`: 事件投递的输入不算
  "用户消息", 跳转不会停在它们上面
- 拖选复制不受影响: 全局拖选在松开时先拦截事件 (`agent_tui.cpp` 的拖选跟踪分支),
  不会误触发折叠
- 正文视觉为空且无附件的消息仍按空消息过滤 (`isBlankMessage`, 判据见 §2.14)
- 相关测试: `agentxx_test tui_scroll` 的用户消息折叠场景 (标记切换、折叠态只留首行)、
  附件显示场景 (展开态列表顺序/大小、折叠态右侧计数、单数文案、工具消息折叠贴右 /
  正文消息末尾列表) 与初始折叠阈值 (5 个换行 / 200 字边界、`insert_message` 与
  `onSync` 两条接收路径)

### 2.19 流式输出的分段 (思考/正文交错) 与消息成型

一次模型调用里, 上游可能把思考与正文分成**多段交替**送出 (思考 → 正文 → 思考 → 正文,
gpt-oss / harmony 形态的模型以及部分网关转发的 `reasoning_content` 就是这样)。

**归组只在一处决定: agent 端 `EventBridge`** (`agent/lib/src/agent/stream/event_bridge.cpp`):

- **按模型步骤归组**: 一次模型调用 (一个模型节点) 里思考/正文**各至多一条行**。类型切回
  已出现过的角色时, 文字并回那条行 (追加到已定稿的行上, 只下发该 id 的 token 增量), 不新起一段。
  一条行只有一个正文槽, 所以"思考 + 正文"仍是两条行 (思考在前、正文在后), 与
  "一个 assistant 消息 = reasoning_content + content"的 LLM 上下文对得上。
- 正在输出的那一段存在会话的**直播槽** (`ViewHistory::streamingView`, 经 `Session::viewHistory()` 访问): 不进 viewMessages、
  不占持久化序号、不写入磁盘、不参与分页; 定稿 (`flushOpenStream`) 时用预留
  的 id 走正常 `appendViewMessage`, 并发一条 `insert_message` 让客户端把流式项合并成行。
- 客户端副本 (`ViewReplica`) 的 token 追加按 id 定位: 直播槽 id 优先, 否则找已落定的同 id
  行 (换成新对象再追加, 渲染缓存以指针失效), 不新开流式项。
- **正在接收文本的已定稿行 (`TUIRenderState::liveRowId`)**: 网络失败重试时
  `message_tip` / `messages` 通道写入会先把流式段定稿成行, 重试的 token 就按 id 追加到
  那一行。客户端在 `onDelta` 的 `text_token` / `thinking_token` 分支记下这一行 (目标不是
  直播槽且副本里有这个 id), 界面把它当作运行中的条目: 头部用加载动画 (动画等级 >= High
  是点阵)、不显示耗时 (本次输出还没完, 耗时定稿后才有最终值)、折叠预览取末行 (文本还在
  往后长), 并计入 `hasRunningMessage` (点阵的帧循环才推进)。新流开始 (`stream_begin`)、
  进入生成等待 (`gen_status`)、节点或轮次结束 (以及 `onTurnResult`) 清空。
  - 正文 (展开态) 走与流式区同一套增量 markdown 渲染器 (`liveRowStream`, 按行 id 复用,
    只喂新增的字节): 已闭合的块用缓存的 Element, 每帧只重建末尾那一块 —— 否则每条 token
    都要对整行重新解析一次。这类行因此不缓存 (`buildMessageItem` 的 `cacheable`)。
  - 为什么需要: 加载状态只绑在直播槽上, 流式段一定稿就消失。表现为网络错误提示行
    出现后思考行的加载状态没了、文本却还在往上加 (直播槽是空的, 界面没有可转的条目)。
  - 失败发生在首个 token 之前时本步骤还没有行, 重试输出走 `beginStream` 开新直播槽,
    加载状态本来就正常 —— 所以只有"已产出思考后中断"的那种错误会看到这个现象。
- `messages` 通道写入时的定稿对账 (`reconcileSegment`): 本步骤内该角色没有行就新建一行
  (非流式/网关缓冲的情形); 只有一条时对齐定稿文本/耗时/思考元数据到同一 id
  —— **只增不减**: 定稿文本完整包含行文本 (上游补发尾部) 才整条替换,
  其它不一致保留行文本 (流式中断后重试时定稿文本只有最后一次尝试的内容,
  覆盖等于把用户已看到的内容抹掉; LLM 上下文丢弃还是保留那次半截输出都一样),
  文本一致不发增量 (幂等); 多条时文本保持原样, 只把元数据合并到第一条。
- 折叠默认值也在 agent 端定义 (思考/工具/提示/事件默认折叠), 客户端只维护用户的点击;
  唯一的例外是用户自己的消息: TUI 收到时按正文长短定初始折叠状态 (§2.18),
  也只影响展示, 不写回会话数据。
- 取消/出错时已产出的半截内容照常定稿成行并写入磁盘 (用户看到过就进历史)。

客户端 (`agent/client/src/io/tui/agent_tui.cpp` 的 `onDelta`) 只做两件事: 消息级 op
交给 `ViewReplica` (按 id 追加文本 / 整条 upsert / 丢弃流式项), 界面状态类增量
(生成占位/吸附底部/折叠覆盖) 自己处理 —— 没有归组与写回启发式。

- 实时观感: 思考行与正文行各一条, 中间段到达时文字长在各自的行上 (思考行在上)。
- 已知差异: 若某一步骤的思考段出现在正文段**之后**才开始 (先正文后思考), 落行顺序是
  正文在前、思考在后, 而 LLM 上下文里思考在正文之前 —— 文字内容一致, 只是块顺序不同。
- 相关测试: `agentxx_test tui_stream` (场景 17 交错 → 一条 Think + 一条 Assistant; 场景 21
  重试后的 token 追加到已定稿行 → `liveRowId`), `tui_scroll` (场景 19e live 行的头部加载
  动画与耗时隐藏; 19f 展开的 live 行走增量渲染), `view_replica` (token 落到已定稿行的语义)、
  `event_bridge` (归组、定稿对账、`test_eventbridge_interleaved_segments`、定稿后再追加
  另起一段), `markdown_block` (软换行并回一行、空行才是新段)。

---

## 3. 必须遵守的约束

### 3.1 命中区域与元素生命周期

- 命中表 `beginFrame()` 会释放上一帧的 `Box`。**若持有旧 Element 的容器跨帧缓存该元素**,
  其 `reflect` 节点仍引用已释放的 `Box` (悬空引用), 再次布局即非法访问。
  因此:
  - 登记了命中的元素**不要**放进跨帧缓存 (消息列表把"含 decor 按钮"的消息标记为
    `cacheable = false` 正是为此);
  - 或者像 banner 的 [重试] 按钮那样**不每帧清空** (`MessageListComponent::bannerHits_`):
    缓存命中时命中项与元素一起跨帧存活 (Box 由同一 Element 的 `reflect` 每帧更新),
    仅在"元素重建"或"元素离开列表"时清空;
  - 清空登记表后, 旧元素必须在本帧**重新渲染前**被替换 (本项目各组件都是
    "OnRender 帧首清空 -> 同帧重新构建元素", 次序天然满足)。
- 组件"消失"的判定以**是否渲染**为准, 不要再用 `Box{}` 之类的"清零"表达
  (它等于屏幕左上角, 会造成 (0,0) 处误触)。
- **滚动容器内的可点击子项用 `Scrollable::hitTestItem` (或 `visibleBoxes()`), 不要用子项
  元素内的 `reflect`**: [Scrollable](/agent/client/include/agentxx-client/io/tui/scrollable.h) /
  [LazyScrollable](/agent/client/include/agentxx-client/io/tui/lazy_scrollable.h)
  测量子项高度时会以"测量用临时大框" (局部坐标: x = 0..内容宽, y = 0..很大) 调用 `SetBox`,
  之后只有视口内的子项会被重新定位到真实屏幕坐标, 视口外 (上方/下方) 的子项会残留该大框。
  大框的局部 `x` 与屏幕坐标的左侧区域重叠, 于是按 `reflect` 框命中的点击会命中到
  **看不见的子项** (通常是列表中靠前的那条), 且横向点击位置不同命中结果还不同。
  正确做法 (侧边栏面板/Info 段落/overlay 已按此实现):
  - 渲染子项时把可点位置写入 `ScrollItem::hits` (`UiHitRegion`: 相对子项左上角的局部矩形
    + 类型 + 标识 + 参数; `w <= 0` 表示延伸到子项右边界);
  - 事件里用 `hitTestItem(x, y, itemIndex, localX, localY)` 定位到**可见**子项并取局部坐标
    (子项被视口上边缘裁剪时仍按子项顶边换算), 再与 `hits` 比对;
  - `Scrollable` 会在子项离开视口时清空它的布局框, 避免残留命中区。
  [ContextOverlay](/agent/client/src/io/tui/components/overlays.cpp) 的 `headerMessageAt`
  与 `MessageListComponent` 的可见区域命中登记是同一做法的其它形态。
- **测量与渲染必须同源**: 组件描述的行数由 `ui_components.cpp` 的 `measureItem` 得出
  (内部渲染一次统计行数), 不要另写一套"估算行数"的判定 —— 两套判定不一致会让滚动位置与
  高度计算错位。回归保护见 `agentxx_test tui_ui_items` (估算行数 == 元素真实布局高度)。
- 滚动定位一律以**实测高度**为准 (`layoutAndMeasure`): 未进入视口的条目用
  `MessageListComponent::quickHeight` 的粗略值 (O(1) 或轻量文本扫描, 不做任何渲染/
  插件查询), 进入视口后由布局实测修正; 因此估算偏差只影响滚动条长度, 不影响
  视口内内容 (见 3.3.2)。

### 3.2 事件处理

- 组件只在**真正处理**了事件时返回 `true`; 鼠标事件未命中任何登记项时应返回 `false`,
  让其它组件或全局处理继续 (否则会忽略别人/全局的点击)。
- 弹窗组件例外: 作为遮挡层, 未处理的事件也应 `return true` 忽略 (见 2.5)。
- **拖选复制与高亮**: 左键拖动由 FTXUI 的 `Selection` 处理 (`App` 只在没有任何组件
  处理事件时把它转入选择); 每个文本节点在 `Select(selection)` 里既取走选中文本, 也
  记录"哪些单元格被选中"用于绘制高亮 —— 自绘节点 (`FlowText`/`FlowCodeBlock`) 必须
  两者都做, 否则表现为"能复制但拖动时没有反色高亮"。`Select` 只在选择非空时被调用,
  所以高亮状态由 `ComputeRequirement` 复位; 懒构建列表跳过每帧 `ComputeRequirement`,
  拖选松开复制完成后须显式调 `resetSelectionHighlight()` 清掉残留反色。
  自绘节点的列有两种含义: 字形位置是**行内列** (相对自身盒左缘, 从 0 起算),
  而 `Selection` 给的是**屏幕列**; 取文本与画高亮都要先换算成屏幕列
  (`盒左缘 + 行内列`, 见 `FlowText::Render`/`FlowText::Select` 的 `cellX`)。
  两者混用不会报错, 只会让复制结果每行开头少掉"盒左缘列数"个字符
  (消息列表正文左侧有 3 列留白, 表现为拖选复制每行都缺头几个字符)。
- **逐行区间按"文本流"算, 且用根选择的原始端点**: `SaturateHorizontal`/
  `SaturateVertical` 会把端点夹到容器边缘, 夹取后的端点落在**行内空白列** (列表项
  续行的悬挂缩进、面板留白 —— 没有任何节点绘制的列) 上时会被当成"整行都被选中":
  复制与高亮都会多出没选中的整行文本, 同时行首的缩进又取不出来 (表现为"复制结果
  缺开头、多出末尾之后的字符")。取文本的节点 (`ftxui::Text` / `FlowText` /
  `FlowCodeBlock`) 因此不用 `GetBox()`, 而是经 `Selection::Root()` 取**用户拖出的
  原始端点**, 按 [Selection::RowRange] 得到每行的选中列区间:
  - 起点行: 从起点列到行尾; 终点行: 从行首到终点列; 两者之间的行: 整行
  - 反向拖选 (自下而上) 时方向相反
  再与自身列范围求交 —— 端点落在行内空白列上时该行自然取不到本节点的列, 不会把整行
  带出来。参与判定同样用根选择的原始矩形 (夹取后的矩形可能被收窄, 会漏掉同一行里
  其它节点的文本), 懒列表的 `Select` 覆写也按此判断。
- **行内空白列按空白格取出**: 列表项内容节点左缘在项目符号之后, 续行左端若干列
  (项目符号所占的列) 是空白格 —— 构建时给内容节点记下**悬挂缩进列数**
  (markdown 列表见 `FlowText::setHangIndent`), 选中范围内的这些列按空格进复制结果
  并补画高亮, 复制结果与所见一致 (续行保留与正文对齐的缩进)。
  纯版面留白 (消息列表左右各 3 列) 相反: 它们用 `filler()` 而不是 `text("   ")`
  表达 —— 留白不是内容, 用文本节点会让它进入复制结果, 且只有一个节点行的高度
  (即消息在视口内的位置) 会让结果随滚动变化。

### 3.3 渲染性能

#### 3.3.1 渲染基元 (消息正文)

- **紧凑文本节点** (`ftxui::text`): FTXUI 的 `Text` 节点保存**原文 + 各行起始字节
  偏移**, 渲染时按行解码直写单元格 (全角占两格且第二格为占位空串, 组合字符并入
  前一格, 控制字符不占列)。旧实现为每个字素保存一个 `std::string`, 渲染树是所
  显示文本的 30~60 倍; 现在纯文本节点约 ×1.4 (实测: 100 条 1KB 文本节点 137KB)。
- **自绘折行节点** [markdown::FlowText](/agent/third_party/markdown_ftxui/markdown/include/markdown/flow.hpp):
  markdown 段落/行内内容不再"每词一个元素", 而是**一个节点包含整段文本**:
  - 折行规则: 空格为词边界 (行首空格丢弃), 超宽单词按列硬拆 (不丢字符), `'\n'`
    为硬换行; 词间空格与该词合并写入同一片段, 通常一行只剩 1 个片段
  - **折行结果按宽度缓存**: 宽度不变时 `SetBox` 只更新盒位置 (流式输出/滚动时
    盒位置每帧都在动, 但宽度不变 -> 重排成本接近 0)
  - 行内样式 (`CellStyle`) 逐单元格应用, 未设置的通道保留外层装饰器颜色
  - 实现 `Select` (拖选复制) 与链接点击区段登记 (`linkBoxes()`); 选中高亮与
    `ftxui::Text` 同一套协议: `Select` 记录行/列区间, 绘制时对区间内单元格执行
    `Screen::GetSelectionStyle()` (默认反色), `ComputeRequirement` 清空该状态 ——
    自绘节点不会自己复位, 跳过每帧 `ComputeRequirement` 的懒列表在"拖选复制完成"
    后须调 [LazyScrollable::resetSelectionHighlight] 显式清除残留高亮
  - 列区间取文本与高亮都按屏幕列判定 (行内列 + 盒左缘), 每行的选中列区间由
    `Selection::RowRange` 给出 (见 3.2); 列表项内容节点另记悬挂缩进列数
    (`setHangIndent`), 续行左端的空白列按空白格取出并补画高亮
  - 迭代布局与 `ftxui::flexbox` 同一套做法 (`asked_` + `need_iteration`), 上报高度
    即该盒宽下的实测高度
- **自绘代码块** (`markdown::FlowCodeBlock`): 语言标签行 + 上下内边距 + 按盒宽
  折行的代码行 (一个节点); 背景/文字色仍由外层 `theme.code_block` 装饰器铺满。
- 行内样式来自主题的**逐格样式字段** (`Theme::link_style` / `link_focus_style` /
  `code_inline_style`), 与装饰器字段并存: 装饰器只能整块套用, 一条折行文本内
  需要按片段区分样式 (两处应保持一致, 见 `TUITheme::markdownTheme`)。
- 内存标定: 渲染树存活字节 ≈ 每条消息固定 2KB + 源字节 × 24 (实测用例见
  `agentxx_test ftxui_text` 的 "markdown render tree": 929B 源 -> 32KB, ×35;
  基线旧实现 ×112), `LazyScrollable` 的缓存预算按此折算
  (`MessageListComponent::buildMessageItem`)。

#### 3.3.2 懒构建列表 (`LazyScrollable`) 的每帧成本

**滚动模型: 锚点即主状态**

- **唯一滚动状态是锚点** `(anchorIndex_, anchorRow_)`: 视口顶行所在条目与其条目内
  行偏移 (0 <= 行偏移 < 该条目高度)。`scrollOffset()` 是由锚点**派生**的值
  (锚点以上条目高度和 + 行偏移, 夹取到 `[0, 总高 - 视口高]`), 只服务滚动条长度/
  位置与历史分页预取判定 —— 它不代表视口内容对应的高度 (视口上方未实测条目在其中
  按粗略估算计入)。
- **窗口发现**: 吸附底部 (默认) 时从尾部向前累计到一屏 (边走边实测); 内容不足一屏
  时顶部对齐。非吸附 (用户上滚后) 时锚点就是视口顶行, 只从锚点向后逐条实测定位 ——
  锚点以上条目本帧**完全不参与计算** (不构建/不测量/不读高度)。
- **定位只用实测高度**: 每个条目先测量 (key 变化则重建重测) 再落到屏幕坐标, 不存在
  "先按估算定位、下一帧再修正"的抖动窗口; 锚点以上未实测条目的估算再离谱也不会把
  内容推出视口或让视口空白 (实测用例: 估算少报 4 倍时顶行/末行仍严格正确, 只有总高
  与滚动条长度不同)。
- **高度和增量维护**: `totalHeight_` 与锚点以上高度和由 `setItemHeight` 增量更新,
  不做每帧全部求和; 宽度变化时按 O(1) 粗略值全部重算 (不触发渲染), 锚点条目保持不变
  (行偏移按新高度夹取)。
- **key 惰性校验**: 条目内容变化经 `itemKey` 体现; 每帧只校验窗口 + 下方预取带内
  的条目 (按帧标记), 视口外条目的失效延迟到它重新进入窗口时 —— 避免每帧对全列表
  计算 key (含插件缓存加锁查字符串)。
- **滚轮 (每次 1 行)**: 事件只累积行数 (`pendingScrollRows_`), 下一帧布局时落实为
  "视口顶行上/下移 N 行": 上滚跨条目时先实测目标条目 (它即将进入视口), 顶行落在它
  的最后一行; 内容底部已进入视口时下滚恢复吸附底部, 上滚即解除吸附。
  **不在事件里构建元素**: 构建会登记命中区 (decor 按钮), 而每帧 `OnRender`
  会清空登记表, 事件期构建的元素其命中区会丢 (同一元素不再重建) -> 按钮点击失效。
- **滚轮到顶拉取历史分页**: 上滚且距已加载窗口顶部不足 `kHistoryPrefetchRows` 行时
  预取更早一页 (`MessageListComponent::maybeRequestMoreHistory`)。两条例外:
  - **下滚不拉页**: 下滚是在离开窗口顶部, 此时前插只会把用户刚甩开的那一段填回
    视口上方 (顶行停在列表开头时尤其明显);
  - **请求在飞期间与结束后的一小段时间忽略滚轮**: `setScrollSuspended` 覆盖"请求
    在飞", `setWheelIgnoreAfterResume` (默认 300ms) 覆盖结束后还剩的那一点惯性 ——
    这两段时间里攒的行数都是按"新增区高度尚未补齐"的列表算的, 落实下来会一路穿过
    刚加载出来的那一段; 忽略期间滚轮事件仍由列表接下 (不冒给别的组件), 但不累积
    行数, 也不发起新的分页请求。两者都只影响滚轮, 跳转与吸附底部不受影响。
- **跳转 (顶部 / 底部 / 指定条目)**: 外部按钮 (消息列表右侧的 `▲ - + ▼`, 见 §2.15) 走
  `scrollToIndex` / `scrollToBottom` —— 与滚轮同一套落实路径 (事件期只记标记, 下一次
  布局改锚点), 区别是锚点**整条对齐目标首行**, 不逐行移动、不在事件期实测目标高度;
  目标上方未实测条目按粗略估算计入锚点以上高度和, 只影响滚动条长度。
- **前插 (历史分页)**: `notifyPrepended` 把并行数组与锚点索引一起平移, 视口内容零
  跳变, 不需要任何"偏移校正"状态; 新增区高度在下一帧按新快照补齐 (位于锚点上方,
  只影响滚动条长度)。平移条数必须是 `ViewReplica::prependRows` 返回的**实际前插
  条数** (不是"有没有改动"): 一页多条却只平移一条时, 视口会跳到刚加载出来的那一段
  开头。
- **内容收缩后回夹到底部窗口**: 内容变短 (典型: 展开的长消息被折叠) 后可能出现
  "从视口顶行到内容末尾不足一屏" —— 屏幕下半全是空白。定位阶段发现该情形时按尾部
  窗口重取锚点 (= 把滚动位置夹到 `totalHeight - viewportHeight`), 保证视口被内容
  填满; 回夹不改动吸附开关 (用户上滚的意图保留, 内容继续增长时不自动跟随底部),
  下一次下滚因"内容末尾已在视口内"恢复吸附。锚点已在内容开头时无需重算 (短内容
  每帧零成本)。回归保护: `tui_lazy_view` 的"内容收缩后回夹"用例 (折叠末条长消息
  后逐行都是内容, 末行是折叠条目的最后一行)。
- **高度估算 (`quickHeight`) 必须廉价**: 不得解析 markdown 之外的内容、不得查
  插件工具渲染内容 (`queryToolCollapsed` / `queryToolExpanded`)、不得 `measureItems`/`layoutForm` 真渲染 ——
  这些成本只发生在条目真正进入视口被构建时 (布局即测量)。估算值只服务滚动条长度。
- 回归保护: `agentxx_test tui_lazy_view` (每帧构建/校验次数有界且与条数无关、顶行
  严格由锚点决定、定位只用实测高度、前插零校正、宽度变化锚点不变、估算只影响滚动条、
  内容收缩后回夹不留白) 与 `tui_scroll` (历史回归场景 1~17, 含到顶拉页时屏遮与恢复后
  忽略滚轮、停在开头时下滚不拉页)。

#### 3.3.3 其它

- 只渲染需要渲染的内容: 主界面在弹窗打开时不渲染 (ModalContainer 已处理);
  侧边栏 tab 未激活时不渲染其内容; 日志 tab 未激活时日志更新不触发重绘,
  并释放已构建的日志渲染树 (重新打开按需重建)。
- **插件内容 (侧边栏面板 / Info 段落) 按内容缓存渲染结果** (`UiContentCache`, 见
  [content_cache.h](/agent/client/include/agentxx-client/io/tui/content_cache.h)):

  | 缓存键 | 变化来源 |
  |---|---|
  | 内容版本 `ClientUiContentView::rev` | 插件推送新内容 / 内容生成结果到达 |
  | 可用宽度 | 侧边栏宽度拖拽、终端 resize |
  | 表单状态版本 `UiFormState::version` | 控件值、勾选态、选中项、焦点移动、校验提示 |
  | 界面版本 `TuiPluginUiState::contentVersion` | 主题切换、界面语言切换 |
  | 归属局部版本 `TuiPluginUiState::ownerVersionOf(内容 id)` | 该内容的折叠展开状态切换 (只让这一份重建) |
  | 注册表版本号 `ClientUiRegistry::version` | 插件注册/卸载/重载 (快照每次替换 +1; 不记快照指针) |

  键不变时每帧只把子项列表拷一份 (元素指针相同), `Scrollable` 的高度缓存因此保持
  有效 —— 每帧成本从"整份内容"降到"视口内子项"。内容变化 (新版本) 才重建一次。
  重建后由调用方统一做两件事: 记下这份内容有没有每帧值 (`UiContentRender::hasPerFrameValues`)
  与上报区域尺寸 (`UiContentRender::lines`)。
  缓存项同时持有该批元素与 markdown 渲染器 (`UiContentRender::builders`): 元素内部的
  容器/链接 Box 指向渲染器, 两者必须同寿命; 面板 tab 关闭时 (`removePluginPanelTab`)
  一并释放。
- 加载动画的帧在绘制阶段取 (`ui_components.cpp` 的 `SpinnerGlyphNode`): 缓存会跨帧
  复用元素, 建元素时取帧会让 `Spinner` / `Collapse.loading` 定格在第一帧。
  动画的逐帧重绘仍由内容快照的 `hasAnimation` 驱动 (`startUiAnimationTicker`)。
- 日志环只保留最近 512 行, 超出后淘汰最旧的行; 同一上限用于日志视图 (`TUILogSink`)、
  诊断包日志捕获与 FFI 日志环。
- 大列表使用 `LazyScrollable`, 让不可见项零成本, 并把"渲染结果的内存估算"用于缓存预算。
- 流式增量渲染 (`markdown::IncrementalRenderer`) 的稳定块元素按预算 LRU 保留
  (`setElementBudget`, 默认 16 块 / 256KB 源字节): 超预算按最久未上屏释放
  element+builder (源码文本保留, 需要时按块重建), 渲染树内存与流长解耦。
- 每帧只查一次终端尺寸 (`ctx_.terminalSize()`), 不直接调用 `ftxui::Terminal::Size()`
  (Linux 上是 `ioctl` 系统调用), 同时保证同帧内布局方式一致。

#### 3.3.4 控制台状态自检 (Windows)

FTXUI 的帧首定位是**相对**的 (`Screen::ResetPosition`: `\r` + 光标上移 `dimy-1` 行),
它假设终端按 FTXUI 算出的列宽换行。控制台输出代码页一旦被外部改掉 (子进程执行
`chcp` / 调用 `SetConsoleOutputCP`; 控制台是**共享**状态, 子进程退出后不恢复),
UTF-8 字节按旧代码页解码 —— 中文整屏乱码, 且一个中文字从 2 列变成约 3 列,
行宽溢出触发终端折行, 相对定位逐帧落错行: 画面持续下移并在底部累积空白
(看起来像"最新消息间距异常"), 表现成界面卡住, 重启才恢复。

因此:
- `agentxx-client/util/console_state.h` 的 `ConsoleStateGuard::check()` (实现在
  `client/src/util/console_state.cpp`) 每帧开头自检 (一次 `GetConsoleOutputCP`):
  代码页不是 UTF-8 就改回; 控制台模式只检查 TUI 正常工作**必需的位** ——
  输出 `ENABLE_VIRTUAL_TERMINAL_PROCESSING`, 输入
  `ENABLE_VIRTUAL_TERMINAL_INPUT|ENABLE_WINDOW_INPUT`, 缺了就补。
  **不要**把 `ENABLE_LINE_INPUT`/`ENABLE_ECHO_INPUT`/`ENABLE_WRAP_AT_EOL_OUTPUT`
  当判据: conhost 在开启 VT 输入后仍保持前两位为 1 并自行维护 WRAP 位, 当判据会每帧
  误报 -> 每帧清屏 -> 画面持续闪烁 (启动动画期间尤其明显)。
  写回失败时记"放弃重试"标记, 避免反复清屏。
- 成功写回 (`needResync`) 时先写 `consoleRealignSequence()` (清屏 + 回原点) 再画本帧,
  否则错位后的相对定位自己回不来。`cli` (stdio) 模式在每次输出前做同一自检
  (行式输出无需重新对齐)。
- 从源头避免: 工具子进程 (`agentxx_execute_command`) 与 MCP server 在 Windows 用
  `CREATE_NO_WINDOW` 启动, 不共享 agent 进程的控制台 (输出仍走管道)。
- 进程内第三方库的默认日志回调也是直接写 stderr (`ggml_log_callback_default` 就是
  `fputs(stderr)`)。插件必须在第一次调用它们之前把回调换成自己的日志出口
  (参考 `agentxx_ggml/runtime/ggml_log.h` 与 `AudioEngine` 里的 `audiocpp_log_set`),
  否则后端注册、模型加载这类单行输出会在界面底部留一行, 下一帧重画才消失。
- 回归保护: 测试模块 `console_state` (含"行输入/回显位变化不算被改动"的用例); 详见
  [fix-tui-console-codepage/index.md](../../../resource/history/fix-tui-console-codepage/index.md)。

### 3.4 文案与样式

- 界面文案一律经 `tr()/trf()` 取; 技术字段 (color/args 等) 不翻译。
- 翻译表条目只写文字本身, 不带首尾空格; 缩进与相邻文字之间的分隔空格由使用处添加。
- 弹窗一律用 `tuiSurfacePopup/tuiSurfaceFrame/tuiSurfaceToast` 创建; 不要自行拼边框。
- `bgcolor(ftxui::Color::Default)` 会把单元格背景重置为终端默认色 (抹掉父级背景),
  需要"不着色"时用 `UiActionStyle` 的默认值语义 (框架内部已跳过 Default)。
- **工具终态只看 `ViewMessage::ToolData::status`**: 折叠头在失败 (`failed`) 时显示
  `动词 · <失败结果首行>` 并用 `errorColor`, 展开时装饰/特化体回退为参数 + 结果
  (结果用 `errorColor`); 中断 (`interrupted`) 与取消 (`canceled`) 分别是警告色与
  普通色 (占位文本 `[Interrupt]` 是界面标记, 不是失败)。结果文本里出现 `[Error]`
  字样但状态是 `ok` 时不变色
  ([message_list.cpp](/agent/client/src/io/tui/components/message_list.cpp) 的
  `isToolResultError`, 回归测试 `agentxx_test tui_tool_header`)。

### 3.5 客户端本地消息条数上限

客户端只保留最近的一段展示消息 (默认末尾 100 条), 避免长会话把整段历史一直留在
内存里 (服务端自己的内存窗口也有条数上限 `session.view_window_messages` (默认 400),
更早的行留在会话库、按页回库读, 客户端不必镜像全部)。

- **只限条数, 不限字节**: 单条消息本体的体积不参与判定, 渲染结果的内存仍由
  `LazyScrollable` 的缓存预算 (条数 + 字节双预算) 约束 —— 两者管的是不同的内存。
- **保留窗口 = max(末尾上限, 视口及其上方几条)** (`model/message_window.h` 的
  `planLocalMessageTrim`):
  - 跟随最新内容 (视口在末尾) 时就是末尾 `kLocalMessageLimit` (100) 条;
  - 上滚查看历史时按**视口位置**保留: 视口顶行在倒数第 N 条就保留末尾
    N + `kLocalMessageViewportMargin` (3) 条 (视口顶行及其后的全部 + 上方 3 条),
    更旧的头部消息照样清理。例: 视口从倒数第 160 条开始 -> 保留末尾 163 条。
  - **不再判断是否吸附底部**: 上滚时也清理一部分 (以前只要用户上滚就完全不清理,
    内存会跟着新消息一直涨)。
  - 视口内的消息与上方 margin 条一律不动, 所以视口很靠前 (距会话开头很近) 时
    清理量自然很小甚至为 0。
- **只在末尾追加时判定**: 历史分页前插 (`onViewMessagesPage`) 与整体替换
  (`onSync`, 如会话切换/尾窗同步) 都不触发清理; 后者本身就把列表换成尾窗。
  触发点 = agent 下发的历史行 (`insert_message`, 含提示行)、增量补拉
  (`onIncrementalSync`)。
- **分页请求进行中推迟清理**: 头部清理会把历史窗口起点右移, 正在等的那一页响应
  随即贴不上新起点 (被当成不连续页丢弃)。判定时 `HistoryWindow::loading()` 为真
  就先记下推迟 (帧首动作直接返回), 请求结束后补做一次检查: 页被丢弃 / 空页 /
  请求失败 / 看门狗超时都会补做; 页已应用 (头部前插) 时不补做, 刚拉回的一页留在
  视口上方供上滚查看。
- **判定在 UI 线程**: "哪些消息可以安全清理"取决于消息列表当前的滚动位置 (视口顶行
  所在消息) —— 只有 UI 线程独占的组件知道。client 线程在追加消息时只投递一次检查
  (原子去重, 一帧内多次 push 共用一次), 实际清理在帧首动作队列里执行
  (`TUIClientAgentIO::applyLocalTrimCheck`), 同帧布局/渲染随即按新列表进行。
- **清理内容**: 消息数据 (`TUIRenderState::messages` 头部若干条) + 该条目的渲染缓存
  (`LazyScrollable::notifyTrimmedHead`: 并行数组头删、被删条目的 Element 释放、锚点随索引
  前移 —— 视口顶行仍指向同一条消息, 画面零跳变) + 附件行/折叠行/decor 按钮等上一帧命中区
  的消息下标同步前移 (它们在下一帧重建之前仍参与点击判定)。
- **可重新拉回**: 清理同时把历史窗口起点右移 (`HistoryWindow::noteTrimmedHead`), 于是
  `hasMore()` 重新为真 —— 用户上滚到窗口顶部时按页拉回这一段 (服务端展示历史为
  append-only, 绝对下标 (`seq - 1`) 不变, 内存里没有时回库读那一页)。因此清理只影响
  "当前驻留的条数", 不丢历史。
  - 右移量就是被删条数: 客户端副本里的行全部来自服务端 (提示也是服务端
    `insert_message` 下发的行), 不存在不计入窗口起点的本地行; 空白消息在副本里被
    过滤带来的偏差方向是起点偏小 (最多重复拉回少量已删消息, 前插时按 id 去重)。
- 回归测试: `agentxx_test tui_model` (判定函数 + 窗口记账)、`tui_lazy_view` (头删后的锚点/
  缓存平移)、`tui_scroll` 场景 D (组件级: 视口稳定 + 窗口可重新拉回)、
  `tui_interrupt` (命中区下标随清理前移)。

---

## 4. 曾出现的交互问题与现在的做法 (回归测试见 `agentxx_test tui_widget`)

| 问题 | 位置 | 处理 |
|------|------|------|
| "未显示的按钮仍能点中" | 各弹窗/状态栏/输入栏的成员 `Box` | 改为命中登记表: 帧首清空 + 渲染时登记 |
| `Box{}` 被当成"无命中区域" | 输入栏"待发队列"、banner 重试按钮等 | 空区域统一用 `kNoBox`/`IsEmpty()`, 并加回归测试 |
| 每个按钮一个成员变量 + `OnEvent` 里逐项 `Contain` | 设置/日志菜单/模型/会话/待发队列/文件选择弹窗 | 统一到 `UiActionList` (条目表) 与 `UiHitMap` |
| 条目索引魔法数字 (`selectedIndex_ == 2` 之类) 与 4 处同步修改 | 设置弹窗等 | 条目即数据 (`id/label/value/onActivate`), 新增条目只改一处 |
| 模态打开时事件漏到被遮挡的主界面 (字符落进输入框、滚轮滚动消息列表) | `ModalContainer` + `FilePickerOverlay` | 模态阻塞事件; 弹窗自身也忽略未处理事件 |
| 模态打开时仍每帧渲染主界面整棵树 | `ModalContainer` | 弹窗打开时不渲染主界面 |
| 每帧多次 `Terminal::Size()` (ioctl), 帧中途 resize 可能造成组件间尺寸不一致 | 各组件 | `TUICtx::refreshFrameSize()` 帧首刷新 + `terminalSize()` |
| 侧边栏 tab 列表维护"可见下标 -> tab 下标"映射表 | `SidebarComponent` | 命中载荷直接携带条目归属 |
| 状态栏/输入栏/消息列表的按钮点击散落在全局事件处理里 | `agent_tui.cpp` | 各组件自行处理自身区域内点击 (回调在加载时注入) |
| 插件注册的侧边栏 tab 点击只展开、再点不关闭 (与内置 Info/Logs 行为不一致) | `SidebarComponent::handleListMouse` 的动态 tab 分支缺少"已激活则取消" | 动态 tab 与常驻标签统一: 已激活再点一次取消激活 (内容区隐藏, 按钮保留); 回归测试见 `agentxx_test tui_sidebar` 场景 5b |
| 打开插件面板后界面明显卡顿: 每帧按整份内容重建 (解析描述 + 建元素 + 重新测量全部子项高度) | `renderPluginPanel` / `renderInfoSidebar` + `Scrollable` 的高度缓存 (元素指针每帧都变) | 插件内容按 `UiContentKey` 缓存渲染结果, 键不变时复用同一批元素 (见 §3.3.3); 加载动画改为绘制阶段取帧; 回归测试见 `agentxx_test tui_widget` 的 `test_panel_content_render_cache` / `tui_ui_items` 的缓存与动画场景 |
| 弹窗每帧重建条目表, 渲染回调里还顺带写状态 (主题代次写进成员、折叠缺省值 emplace 进状态表、每帧重解析描述并初始化表单) | `ModelSelectorOverlay` / `SessionSelectorOverlay` / `SettingsOverlay` / `KeybindListOverlay` / `AboutOverlay` / `CustomOverlay` | 条目表按输入特征缓存 (`ensureItems`, 输入不变时复用同一批条目); 描述解析与表单初始化只在 `setDocument` 换过内容后进行 (`documentDirty_`); 折叠缺省值在解析时收集 (`collapseDefaults_`), 插件实例代次与 `keybindCount()` 现取 |
| 上下文弹窗点击消息, 展开/折叠的是"别的消息" (消息多、滚动后尤其明显) | `ContextOverlay` 折叠头命中框 (子项元素内的 `reflect`: 视口外子项残留测量大框) | 改为按 `Scrollable::visibleBoxes()` + 子项->消息下标映射命中 (回归测试见 `agentxx_test tui_context_overlay`) |
| 设置条目变多或终端过矮时, 末尾条目被裁掉 (看不到也点不到); 之前靠压缩条目间距回避 | `SettingsOverlay` | 条目改为分组显示 (标题只占一行), 内容区限高 + `vscroll_indicator \| yframe` 滚动 (选中项带 `focus` 自动滚入视口, 滚轮 = 上/下移动选中项); 回归测试见 `agentxx_test tui_settings` |
| 工具消息刚出现时会闪一下非特化内容 (占位提示显示 `[工具] Read · 正在调用工具...`, 工具消息却先显示 `agentxx_filesystem_read · {"path":...}`, 下一帧才"变回来"); 结果到达 (输入特征变化) 时再闪一次原始结果首行 | 折叠头/占位行的工具内容查询 (`queryToolCollapsed` / `queryToolExpanded` + `renderClientToolCollapsed` / `renderClientToolExpanded`) | 两部分内容只在 client io 线程生成, 结果写入语义缓存前是 `pending` 帧。该帧不画 ` · ` (折叠只画名字)、展开体留空, **不拿默认内容顶替**; 同一调用同一部分的上一份内容在输入特征变化的那一帧继续用 —— 因此不会出现"比上一帧信息更少"或"内容消失一帧再回来"; 见 plugins.md §工具特化渲染架构第 6 条; 回归测试见 `agentxx_test tui_tool_header` 的 `testTuiToolHeaderPendingContent` |
