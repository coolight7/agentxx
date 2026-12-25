#pragma once

#include "agentxx-client/io/tui/components/banner_art.h"
#include "agentxx-client/io/tui/components/interrupt_view.h"
#include "agentxx-client/io/tui/components/spinner.h"
#include "agentxx-client/io/tui/framework/tui_context.h"
#include "agentxx-client/io/tui/framework/ui_hit.h"
#include "agentxx-client/io/tui/lazy_scrollable.h"
#include "ftxui/component/component_base.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/box.hpp"
#include "utilxx_base/json.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <markdown/dom_builder.hpp>
#include <markdown/incremental.hpp>
#include <memory>
#include <set>
#include <string_view>
#include <vector>

// 前置声明: ClientToolDecor 仅以 const 引用出现在方法签名中,
// 不直接包含重量级 client_plugin_manager.h (客户端经 agent_tui.h 传递引入,
// 测试等仅含本头文件的编译单元依赖此前置声明)
namespace agentxx::plugin {
struct ClientToolDecor;
}

namespace agentxx::client {

/// 消息列表组件 (Flutter ListView.builder 风格)
///
/// 渲染架构: 封装 LazyScrollable, 经 itemCount/itemKey/quickHeight/buildItem
/// 四个回调描述列表, 仅按需懒构建子项:
/// - 有界 LRU 缓存 (条数 + 源字节双预算): 窗口外旧消息的渲染缓存被淘汰释放,
///   内存占用与对话长度解耦
/// - 视口局部布局/绘制: 仅对可见消息做 markdown 解析与布局, 不可见消息零成本
/// - 高度估算: 未进入视口的消息使用按文本量估算的高度, 进入视口后实测修正
/// - itemKey 以消息指针 + 廉价特征构成 (内容变化必然伴随消息指针变化,
///   见 TUISharedState::mutableMessage), 避免对全部消息文本逐帧哈希
/// - 流式增量项 (currentToken) 标记为不可缓存, 每帧重建后即释放
///
/// 事件处理:
/// - 滚轮: 由内部 LazyScrollable 处理
/// - 左键点击右侧跳转按钮列 (自上而下 `▲ - + ▼`): 顶部 / 上一条用户消息 /
///   下一条用户消息 / 底部 (见 [NavButton])
/// - 左键点击 Think/Tool 消息: 折叠/展开
/// - 左键点击中断输入消息的控件: 由 InterruptView 按中断 UI 描述通用处理
///   (值按钮/枚举/数值步进/输入框/勾选项/确认/取消); 键盘 (字符/Backspace/
///   方向键/Enter/Esc) 作用于最近点击激活的中断消息
class MessageListComponent : public ftxui::ComponentBase {
public:

    /// 中断控件命中区域 (转发自 InterruptView; 见其 HitBox 说明)
    using InterruptHitBox = agentxx::client::InterruptView::HitBox;

    /// 中断输入项表单状态 (转发自 InterruptView::FormState)
    using InterruptUIState = agentxx::client::InterruptView::FormState;

    /// 消息列表右侧跳转按钮 (顺序即自上而下的排列顺序; 按钮之间空一行, 整组竖直居中)
    enum class NavButton : size_t {
        Top      = 0, ///< `▲`: 跳到消息列表顶部 (同时解除吸附底部)
        PrevUser = 1, ///< `-`: 跳到视口上方最近的一条用户消息
        NextUser = 2, ///< `+`: 跳到视口下方最近的一条用户消息
        Bottom   = 3, ///< `▼`: 跳到消息列表底部 (同时恢复吸附底部)
    };

    /// 跳转按钮数量 (`▲ - + ▼`)
    static constexpr size_t kNavButtonCount = 4;

    /// decor 按钮命中检测 (UI 线程独占; 与中断控件命中区域同生命期):
    /// - OnRender 开头清空, 本帧 scrollable_->Render() 中构建可见 Tool 消息的
    ///   decor 按钮时填充 (buildMessageBlock → appendDecorItems)
    /// - box 经 shared_ptr 持有 (reflect 在布局 SetBox 时写回, 与中断控件同机制;
    ///   构建阶段记录值为空 Box, 点击读最新布局位置)
    /// - 点击命中后拷贝 (plugin/ownerId/actionId/argsJson) 经 dispatchAction 投递
    struct DecorHitBox {
        std::string plugin;
        std::string ownerId;
        /// 整行只有一个可点区域时的动作 id (多区域时按 regions 定位)
        std::string actionId;
        /// 整行只有一个可点区域时的参数 JSON
        std::string argsJson;
        /// 渲染时快照中的实例代次 (点击派发时复查; 重载同名插件后旧点击被丢弃)
        uint64_t                    generation = 0;
        std::shared_ptr<ftxui::Box> box;
        /// 行内可命中区域 (局部坐标; 命中后按坐标定位具体区域, 如表格单元格)
        std::vector<UiHitRegion> regions;
    };

    /// 多模态附件行命中检测 (UI 线程独占; 与 decorHits_ 同生命期):
    /// - OnRender 开头清空, 构建可见 User 消息的附件行 (展开态的附件列表) 时填充
    /// - 点击命中后在文件管理器中定位显示对应文件 远端 dataUrl 先写入到临时目录
    /// - 折叠态不画附件行 (只在行最右侧给出附件数量), 因此也没有命中区
    struct AttachmentHitBox {
        size_t                      msgIndex = static_cast<size_t>(-1);
        size_t                      attIndex = 0;
        std::shared_ptr<ftxui::Box> box;
    };

    explicit MessageListComponent(TUICtx& ctx);

    ftxui::Element OnRender() override;
    bool           OnEvent(ftxui::Event event) override;

    void setStickToBottom(bool v) {
        scrollable_->setStickToBottom(v);
    }

    bool isStickToBottom() const {
        return scrollable_->isStickToBottom();
    }

    /// 历史分页前插通知 (client 线程经 UI 动作队列调用, 帧间执行):
    /// - 转发给 LazyScrollable::notifyPrepended: 并行数组头插 + 锚点索引同步平移,
    ///   视口顶行仍指向同一条内容 —— 前插对视口零影响 (不需要任何偏移校正)
    /// - 新增区高度下一次布局时按新快照补齐 (只影响滚动条长度)
    void onHistoryPrepended(size_t count) {
        if (count > 0) {
            scrollable_->notifyPrepended(count);
        }
    }

    /// 暂停 / 恢复滚轮滚动 (历史分页请求在飞期间由端点屏蔽滚动)
    /// - 转发给 LazyScrollable: 暂停期间滚轮被忽略, 已累积未落实的行数丢弃
    /// - 恢复后还有一小段时间忽略滚轮 (用户上滚触发分页后手指往往还在连续
    ///   上滑, 见 LazyScrollable::setWheelIgnoreAfterResume)
    /// - 暂停/忽略期间不再发起新的分页请求 (见 [maybeRequestMoreHistory])
    /// - 跳转按钮与吸附底部不受影响
    void setScrollSuspended(bool v) {
        scrollable_->setScrollSuspended(v);
    }

    bool isScrollSuspended() const {
        return scrollable_->scrollSuspended();
    }

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试/调参辅助: 恢复滚轮后忽略滚轮事件的时长 (0 = 关闭该行为)
    void setWheelIgnoreAfterResume(std::chrono::milliseconds d) {
        scrollable_->setWheelIgnoreAfterResume(d);
    }

    /// 测试辅助: 当前是否忽略滚轮事件 (分页屏遮中, 或恢复后的忽略时间内)
    bool wheelIgnored() const {
        return scrollable_->wheelIgnored();
    }

    /// 测试辅助: 立刻结束恢复后的滚轮忽略窗口 (不必等真实时间过去)
    void expireWheelIgnoreWindow() {
        scrollable_->expireWheelIgnoreWindow();
    }
#endif

    /// 本地消息条数上限清理: 头部被移除 count 条消息后的状态同步
    /// (client 线程经 UI 动作队列调用, 帧间执行)
    /// - LazyScrollable 并行数组与锚点前移 + 被删条目的渲染缓存立即释放:
    ///   视口顶行仍指向同一条消息 (被删条目全部在锚点之前时才允许调用)
    /// - 中断视图与上一帧登记的命中区下标同步前移
    void onHistoryTrimmed(size_t count);

    /// 头部可安全清理的条数 = 视口顶行所在消息下标 (该下标及其之后的都可能
    /// 显示在屏幕上, 一律不动)。消息之后的流式子项/生成占位子项属于列表末尾,
    /// 锚点落在其上时返回消息数 (即消息全都不可见)
    /// - `args`:
    ///     - [messageCount] 当前消息条数 (把子项下标夹到消息范围内)
    size_t trimSafeHeadCount(size_t messageCount) const;

    /// 复位滚动锚点 (消息列表整体替换/会话切换时调用: 内容已换, 旧锚点不再有意义)
    void resetHistoryPagination() {
        scrollable_->resetAnchorState();
    }

    int contentWidth() const {
        return scrollable_->contentWidth();
    }

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 内容总高度 (行; 未测量子项按估算高度) —— 用于断言
    /// 估算算法合理性 (估算严重高估/低估会反映在总高度与滚动定位上)
    int totalHeight() const {
        return scrollable_->totalHeight();
    }

    /// 测试辅助: 当前滚动偏移 (行)
    int scrollOffset() const {
        return scrollable_->scrollOffset();
    }
#endif

    /// 主题变化后清空缓存 (颜色已过时)
    void invalidateCache();

    /// 清除消息列表可见项的鼠标选中高亮 (拖选松开复制完成后调用;
    /// 转发给 scrollable_ 的 resetSelectionHighlight)
    void clearSelectionHighlight() {
        scrollable_->resetSelectionHighlight();
    }

    /// 处理可折叠消息的鼠标点击 (供外部 CatchEvent 调用); 返回是否处理了事件
    /// - 普通消息 (Think/Tool/System/Tip): 切换该消息的 collapsed
    /// - 流式末尾正在输出的 Think 子项: 切换流式折叠覆盖态
    ///   (TUIRenderState::streamThinkOverride, 流提交写入磁盘时据此保持用户选择)
    bool handleCollapsibleClick(const ftxui::Mouse& mouse);

    /// 处理右侧跳转按钮列点击 (`▲ - + ▼`; 供 OnEvent 与外部调用)
    ///
    /// 判定必须**先于** [handleCollapsibleClick]: 折叠判定只按行比较
    /// (命中区域为上一帧反推的整行), 放在其后会把按钮点击当成"折叠该行消息"。
    bool handleNavButtonClick(const ftxui::Mouse& mouse);

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 指定跳转按钮最近一次布局的命中区域
    /// (空 Box = 本帧未画出: 空列表 banner, 或消息区高度不足放不下该按钮)
    ftxui::Box navButtonBox(NavButton button) const;

    /// 测试辅助: 视口顶行所在子项下标
    /// (消息下标; 流式区/生成占位提示项的下标 >= 消息数)
    size_t anchorIndex() const {
        return scrollable_->anchorIndex();
    }

    /// 测试辅助: 中断消息块的高度估算 (行数; 含末尾附件列表, 不含消息尾部空行)
    size_t interruptEstimate(size_t msgIndex, int width) const;

    /// 测试辅助: 最近一次渲染的中断控件命中区域 (转发自 InterruptView)
    const std::vector<InterruptHitBox>& interruptHitBoxes() const {
        return interruptView_.hitBoxes();
    }

    /// 测试辅助: 上一帧可折叠消息 (Think/Tool/System) 的命中区域
    /// (按 collapsibleHits_ 顺序; 供测试模拟点击折叠/展开)
    std::vector<ftxui::Box> collapsibleBoxes() const {
        std::vector<ftxui::Box> boxes;
        boxes.reserve(collapsibleHits_.size());
        for (const auto& hit : collapsibleHits_) {
            boxes.push_back(hit.box);
        }
        return boxes;
    }

    /// 测试辅助: 指定命中区是否为流式末尾 Think 命中区
    /// (流式子项不属于 st.messages, 点击切换流式折叠覆盖态而非消息 collapsed)
    bool collapsibleIsStream(size_t k) const {
        return k < collapsibleHits_.size() && collapsibleHits_[k].isStream;
    }
#endif

    /// 加载 [重试] 按钮点击回调 (连接失败 banner; 点击重新发起连接)
    void setOnRetryClick(std::function<void()> fn) {
        onRetryClick_ = std::move(fn);
    }

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 上一帧 [重试] 按钮的命中区域 (未渲染时为空区域)
    ftxui::Box retryButtonBox() const;
#endif

    /// 处理 decor 按钮点击 (供 MessageListComponent::OnEvent 与外部调用):
    /// 命中 decorHits_ 后经 pluginManager->dispatchAction 投递 io 线程派发
    bool handleDecorButtonClick(const ftxui::Mouse& mouse);

    /// 处理连接失败 banner 的 [重试] 按钮点击 (命中 bannerHits_ 时触发 onRetryClick_)
    bool handleRetryClick(const ftxui::Mouse& mouse);

    /// 处理多模态附件行点击: 在文件管理器中定位显示对应文件
    bool handleAttachmentClick(const ftxui::Mouse& mouse);

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 最近一次渲染的 decor 按钮命中区域
    const std::vector<DecorHitBox>& decorHitBoxes() const {
        return decorHits_;
    }

    /// 测试辅助: 最近一次渲染的附件行命中区域
    const std::vector<AttachmentHitBox>& attachmentHitBoxes() const {
        return attachmentHits_;
    }

    /// 测试辅助: 当前激活的中断消息索引 (npos = 无)
    size_t activeInterruptMsg() const {
        return interruptView_.activeMsg();
    }
#endif

    // ---- 中断 UI 状态 (client 线程注入 / 组件内部维护) ----

    /// 注册中断请求结果回传通道 (client 线程经 enqueueUiAction 调用;
    /// 同请求的所有输入项共享同一通道)
    void attachInterruptChannel(int64_t wireId, std::shared_ptr<InterruptResultChannel> ch);

    /// 释放指定中断请求的通道映射与该请求全部 UI 状态 (中断流程结束时调用;
    /// 消息已固定状态, 状态行渲染不再需要编辑状态)
    void releaseInterruptChannel(int64_t wireId);

    /// 清空全部中断 UI 状态与通道映射 (消息整体替换/重连时调用)
    void clearInterruptUiState();

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 指定消息的中断表单状态副本 (必要时按描述惰性初始化;
    /// 非 Interrupt 消息或已处理的消息返回默认值)
    InterruptUIState interruptUiState(size_t msgIndex) {
        return interruptView_.formState(msgIndex);
    }
#endif

private:

    // ---- 右侧跳转按钮列 (`▲ - + ▼`) ----

    /// 跳转按钮列状态 (绘制节点布局时写回各按钮屏幕区域, 组件读取)
    ///
    /// 用 shared_ptr 共享: 元素 (节点) 在帧末析构, 而点击事件发生在其后 ——
    /// 命中区域必须活到下一次事件处理 (与 [DecorHitBox::box] / [OwnedReflect]
    /// 同一理由); 节点每次布局都会重填全部区域, 未画出的按钮留在 [kNoBox]。
    struct NavStripState {
        /// 各按钮本帧的屏幕区域 (下标即 [NavButton])
        std::array<ftxui::Box, kNavButtonCount> boxes;

        NavStripState() {
            // 不要用默认构造的 ftxui::Box{} 表示"未画出": 它的四个分量都是 0,
            // 会把屏幕左上角当成命中 (见 ui_hit.h 的 kNoBox 说明)
            boxes.fill(kNoBox);
        }
    };

    /// 跳转按钮列的绘制节点 (定义见 .cpp; 自绘 1 列按钮字符)
    class NavStripNode;

    /// 构建右侧跳转按钮列: 1 列宽, 自上而下绘制 `▲ - + ▼` (按钮之间空一行,
    /// 整组在消息区竖直居中); 空列表 banner 状态无可跳转目标, 不画也不登记命中
    ftxui::Element buildNavStrip();

    /// 执行跳转按钮动作
    void activateNavButton(NavButton button);

    /// 视口顶行上方最近的一条用户消息下标 (无则返回 npos)
    ///
    /// 视口顶行落在某条消息中间 (锚点行偏移 > 0) 时该条自身也是候选:
    /// 跳转 = 把它的首行对齐到视口顶 (等于把被裁掉的上半段滚回来), 再按一次
    /// 才继续往上找更早的用户消息。
    size_t prevUserMessageIndex() const;
    /// 视口顶行下方最近的一条用户消息下标 (无则返回 npos)
    size_t nextUserMessageIndex() const;

    std::vector<DecorHitBox> decorHits_;

    std::vector<AttachmentHitBox> attachmentHits_;

    /// 连接失败 banner 的 [重试] 按钮命中登记 (UI 线程独占)
    /// - banner 元素可能跨帧缓存 (itemKey 未变时不重建), 因此命中项也跨帧保留:
    ///   其 Box 由同一 Element 内的 reflect 每帧更新, 仍指向屏幕上的实际位置
    /// - 清空时机 (见 OnRender/buildBanner): banner 不在本帧列表中 (已有消息) 时,
    ///   或 banner 重建时 —— 因此 [重试] 按钮消失后不再占用该区域
    agentxx::client::UiHitMap bannerHits_;

    /// [重试] 按钮点击回调 (连接失败后重新发起连接; 由 TUIClientAgentIO 加载)
    std::function<void()> onRetryClick_;

    /// 中断输入项通用视图 (渲染/估算/交互/结果生成; 形态由中断 UI 描述数据决定,
    /// 本组件不再含任何具体询问 (含权限) 的特化分支)
    agentxx::client::InterruptView interruptView_;

    // ---- LazyScrollable 回调 ----
    size_t   itemCount();
    uint64_t itemKey(size_t index);
    /// 展开态附件列表占用的行数 (计数头行 + 每条附件一行; 折叠态不占额外行)
    static size_t attachmentListLinesOf(const TUIMessage& msg);
    /// 未进入视口条目的**粗略**高度估算 (行; O(1) 或轻量线性扫描, 不做渲染):
    /// 只服务总高度/滚动条长度, 进入视口后由布局实测修正。
    /// 不查插件语义渲染 (toolRenderCache)、不 measureItems、不做中断表单 layoutForm
    size_t        quickHeight(size_t index, int width);
    LazyBuiltItem buildItem(size_t index);
    bool          fillViewport(size_t index);

    /// 流式末尾正在输出的 Think 当前生效的折叠状态 (UI 线程独占):
    /// 用户点击覆盖态 (TUIRenderState::streamThinkOverride) 优先, 未点击时按
    /// TailThinkingMode 设置。
    /// 供 syncStream/itemKey/quickHeight/buildStreamingItem 统一判定渲染形态
    /// (折叠=单行预览子项, 展开=多行/增量子项)
    ///
    /// - `args`:
    ///     - [st] 本帧状态快照 (覆盖态随帧内一致, 点击写入后下一帧生效)
    bool streamThinkCollapsed(const TUIRenderState& st) const;
    /// 切换流式末尾 Think 折叠状态 (点击命中流式区时调用): 把切换结果写入
    /// 共享状态 (TUIRenderState::streamThinkOverride), 供 client 线程在流提交
    /// 写入磁盘时读取 —— 用户手动展开过的思考流结束后保持展开
    void toggleStreamThinkCollapsed();
    /// 清除流式末尾 Think 的用户点击覆盖态 (流结束/无流式内容时调用;
    /// 无覆盖态时不写状态)
    void clearStreamThinkOverride();

    // ---- 子项构建辅助 ----
    LazyBuiltItem  buildMessageItem(const TUIMessage& msg, size_t index);
    LazyBuiltItem  buildStreamingItem(const TUIRenderState& st);
    ftxui::Element buildBanner();

    bool hasStreamingToken(const TUIRenderState& st) const;

    /// 空状态 banner 判定 (无消息且无流式内容且无生成占位提示):
    /// itemCount/itemKey/quickHeight/buildItem/fillViewport/OnRender 共用同一判定,
    /// 任一渲染分支的判定不一致都会让子项下标错位
    bool showEmptyBanner(const TUIRenderState& st) const;

    /// 生成占位提示子项 (agent 侧 GenStatus 增量): 模型节点开始执行后, 首个
    /// 正文/思考 token 或工具消息到达前, 在列表末尾展示"等待响应/正在调用工具"
    /// - 位置固定在列表末尾 (消息与流式内容之后), 由 [genPlaceholderIndex] 给出
    bool hasGenPlaceholder(const TUIRenderState& st) const;
    /// 占位提示子项下标 (= 消息数 + 流式子项数; 无占位提示时无意义)
    size_t genPlaceholderIndex(const TUIRenderState& st) const;
    /// 占位提示中显示的工具名 (工具调用阶段): 查工具特化渲染注册表的显示名
    /// (如 agentxx_filesystem_read -> "Read")
    /// - 显示名在注册时确定、同步可读, 首帧就能显示
    /// - 未命中注册表时返回原始工具名 (结果不会再变)
    /// - 与工具消息头行共用同一条回退规则, 占位行被工具行取代时文字连续
    std::string   genPlaceholderToolDisplayName(const TUIRenderState& st) const;

    /// 工具显示名 (只按工具名查询; 与 [genPlaceholderToolDisplayName] 同一路径)
    ///
    /// 用途: 中断摘要/头行的 `kind == "tool"` 分段要把原始工具名换成显示名
    /// (如 agentxx_filesystem_write -> Write)。名字是注册时确定的静态信息,
    /// 同步查表即可, 不投递渲染请求。
    ///
    /// - 未命中注册表: 返回原始工具名 (结果不会再变)
    std::string toolDisplayNameOf(const TUIRenderState& st, std::string_view toolName) const;
    LazyBuiltItem buildGenPlaceholderItem(const TUIRenderState& st);

    ftxui::Element buildMessageBlock(
        const TUIMessage&                                   msg,
        size_t                                              msgIndex,
        int                                                 maxWidth,
        std::vector<std::unique_ptr<markdown::DomBuilder>>& mdBuilders
    );

    /// 展开态消息末尾的附件列表 (所有消息角色共用):
    /// - 首行 `|- n个附件（点击打开）`, 其下每条附件一行 `|- 类型: 文件名 大小`
    /// - 每行绑定自己的命中区 (`attachmentHits_`, 点击在文件管理器中定位)
    /// - 折叠态不画列表 (只在折叠头行最右侧给数量, 见 appendAttachmentCount)
    void appendAttachmentList(ftxui::Elements& out, const TUIMessage& msg, size_t msgIndex);

    /// 当前帧是否存在 "正在运行" 的条目 (runSpinner_ 的 isActive 判定):
    /// - 流式输出中且角色为 Think (流式区 [Think] 头部)
    /// - 存在未完成的 Tool 消息 (!toolFinished)
    /// - 存在运行中的提示消息 (Tip 且 tip->running, 如 "正在压缩上下文")
    /// 仅在 UI 线程调用 (渲染/OnAnimation), 直接读取本帧快照
    bool hasRunningMessage() const;

    /// 运行中条目头部的折叠标记字符 (原 "+/-" 静态标识的位置; 作用于 Think/
    /// Tool 头部与运行中的提示消息 Tip):
    /// - 动画等级 >= High: 返回 runSpinner_ 当前动画帧 (braille 点阵, 同输入框
    ///   前缀加载动画; 由调用方按消息角色着色并补后续文本)
    /// - 否则: 返回静态 +/- 字符 (expanded ? '-' : '+')
    /// 注意: 返回的 Element 需每帧重建 (见 buildMessageItem/buildStreamingHeader
    /// 的 cacheable 处理), 缓存的旧帧快照不会随动画推进更新
    ftxui::Element runningHeaderMark(bool expanded) const;

    /// 历史分页预取判定 (滚轮事件处理后调用): 滚动接近已加载窗口顶部且
    /// 还有更早历史时经 ctx_.requestMoreHistory 发起分页请求。
    /// - 只有上滚才触发: 下滚是在离开窗口顶部, 此时拉更早历史只会把用户刚
    ///   滑过的那一段又插回视口上方 (顶行停在列表开头时尤其明显)
    /// - 滚轮被忽略期间 (分页请求在飞 / 恢复后的忽略时间) 不触发: 这次滚轮
    ///   本身已被丢弃, 视口没动, 不应该因为停留在顶部而继续拉页
    /// - 请求去重由实现方 (TUIClientAgentIO::requestOlderHistory) 保证,
    ///   此处仅做廉价条件过滤
    /// - `args`:
    ///     - [scrollUp] 本次滚轮事件是否为上滚
    void maybeRequestMoreHistory(bool scrollUp);
    /// 触发预取的距顶阈值 (行): 距窗口顶部不足该行数即提前拉取下一页,
    /// 用户连续上滑时页面在到达顶部前已就位 (标准聊天应用体验)
    static constexpr int kHistoryPrefetchRows = 8;

    /// 插件装饰工具体通用渲染 (items: 组件项; 内容由插件定义)
    /// - button 走通用 action_id 派发: owner=tool_call_id (decor 按钮以 toolCallId
    ///   作 owner_id, 插件 bind 一次永久生效, 见方案 A fallback)
    /// - decor 按钮命中挂载到 decorHits_ (与 InterruptView 的控件命中区域/
    ///   collapsibleHits_ 同生命期:
    ///   OnRender 清空 + 构建期填充, OnEvent/命中检测读取); 全局 CatchEvent 侧经
    ///   pluginDecorHits() 读取 (MessageListComponent 有独立事件流, 不能只靠全局)
    /// - text/button 解析与配色走 plugin_ui_items 共享 helper; diff 走 renderPluginDiff
    void appendDecorItems(
        const utilxx_base::Json&                            items,
        const std::string&                                  plugin,
        const std::string&                                  ownerId,
        ftxui::Elements&                                    lines,
        int                                                 maxWidth,
        std::vector<std::unique_ptr<markdown::DomBuilder>>& mdBuilders
    );
    void appendDecorToolBody(
        const agentxx::plugin::ClientToolDecor&             decor,
        ftxui::Elements&                                    lines,
        int                                                 maxWidth,
        std::vector<std::unique_ptr<markdown::DomBuilder>>& mdBuilders
    );

    TUICtx&                         ctx_;
    std::shared_ptr<LazyScrollable> scrollable_;

    /// 右侧跳转按钮的命中区域 (`▲ - + ▼`; 见 [NavStripState])
    std::shared_ptr<NavStripState> navStrip_ = std::make_shared<NavStripState>();

    /// 运行中 tool/think 头部加载动画 (动画等级 >= High 时替代 "+/-" 静态标识):
    /// 复用输入框前缀的 SpinnerComponent (braille 旋转点阵), requiredLevel=High;
    /// 必须经 Add() 注册为本组件子项 —— FTXUI 的 OnAnimation 由根组件沿组件树
    /// 转发给已注册的子组件, 未入树的组件收不到动画回调, 帧循环无法推进。
    /// decorate 留空: 渲染处按消息角色 (tool/thinking 颜色) 在外部着色
    std::shared_ptr<SpinnerComponent> runSpinner_;

    /// 初始化加载提示的加载动画 (Connecting 状态 startupProgress 行首):
    /// - requiredLevel=High: 动画等级不足时降级为静态 "~" (与需求一致)
    /// - isActive 绑定 Connecting 且 startupProgress 非空 (仅启动阶段运行)
    /// - 注册为子项以接收 OnAnimation, 与 runSpinner_ 同款 braille 点阵
    std::shared_ptr<SpinnerComponent> startupSpinner_;

    /// 空消息列表 banner 艺术字 "AGENT++" 中 "++" 的变形动画
    /// (两个大字 "+" → 机器人图案; 见 [banner_art.h] 说明):
    /// - 启动后首次渲染 banner 时播放一次, 结束后静止在机器人图案
    /// - 注册为子项 (与两个 spinner 同款): 动画回调经组件树转发, 未入树收不到
    std::shared_ptr<BannerArtComponent> bannerArt_;

    // ---- 流式增量 markdown 渲染器 ----
    // 流式输出期间避免每帧对整段累积文本全部重解析 (O(n^2) -> 稳定块缓存 O(n)):
    // 已闭合的顶层块作为独立可缓存子项 (LazyScrollable 仅布局可见子项, 避免
    // 每帧对整篇内容全部布局), 每帧仅重建末尾仍在增长的块。
    std::unique_ptr<markdown::IncrementalRenderer> streamRenderer_;
    /// 当前流式渲染模式: true=增量 (稳定块拆分为多个可缓存子项);
    /// false=降级 (动画等级不足, 整段 paragraph 单子项)
    bool streamUseIncremental_ = false;
    /// 流式期间 (增量模式) 头部项数: thinking 时 1 (显示 "[Think] 时长"), 其余 0
    size_t streamHeaderCount_ = 0;
    /// 已 feed 到渲染器的 token 字节数 (检测增量追加/新流)
    size_t streamFedLen_ = 0;
    /// 流身份缓存 (= 尾部流式项的 msgId):
    /// 与当前流 id 联合判定 "同一流仅追加增量" (id 相同且长度增长)
    /// 或 "新流需重建渲染器" (id 变化), 替代逐帧前缀比较
    std::string streamId_;
    /// 流式代次: 每重建一次渲染器递增, 用于流式子项 key 防跨流串用缓存
    uint64_t streamGen_ = 0;

    /// 增量模式的流式区子项数 = 头部 + 稳定块 + (尾部块存在 ? 1 : 0)
    size_t streamItemCount() const;
    /// 同步渲染器与当前 flow 状态 (每帧由 itemCount 调用一次):
    /// 检测新流/流结束/动画降级, 增量 feed 新 token, harvest 稳定块
    void syncStream(const TUIRenderState& st);
    /// 构建 thinking 头部项 (缓存, key 稳定)
    LazyBuiltItem buildStreamingHeader();
    /// 构建第 bi 个稳定块项 (可缓存; 构建一次后由 LazyScrollable 缓存)
    LazyBuiltItem buildStreamingStable(const TUIRenderState& st, size_t bi);
    /// 构建尾部 (仍增长) 块项 (每帧重建)
    LazyBuiltItem buildStreamingFrontier(const TUIRenderState& st);

    /// 上报角度内"工具消息装饰区域"的可见性 (UI 线程; 每帧一次)
    ///
    /// 插件用 `tool_call_id` 作区域 id 注册 `pause_when_hidden` 定时器
    /// (装饰的按钮/控件也同样归到 tool_call_id) 时, 该区域是否可见由本函数上报;
    /// 只有**曾经登记过装饰**的 id 才参与上报 (否则主程序的可见性表会随会话长度
    /// 无界增长, 且绝大多数 tool_call_id 无人关心)。
    /// - `args`:
    ///     - [vboxes] 上一帧各子项可见区域 (LazyScrollable::visibleBoxes)
    void reportDecorVisibility(const std::vector<ftxui::Box>& vboxes);

    /// 上一帧上报为"可见"的装饰区域 id (值未变化时不做任何上报, 见上)
    std::set<std::string> decorVisibleOwners_;

    // ---- 折叠消息命中检测 (由上一帧 visibleBoxes 反推) ----

    /// 可折叠消息的点击命中区
    struct CollapsibleHit {
        ftxui::Box box;
        /// 子项下标: 消息下标, 或流式区子项下标 (>= st.messages.size())
        size_t index = 0;
        /// true = 流式末尾 Think 子项 (点击切换 TUIRenderState::streamThinkOverride;
        /// false = 普通消息, 点击切换 msg.collapsed)
        bool isStream = false;
    };

    std::vector<CollapsibleHit> collapsibleHits_;
    ftxui::Box                  areaBox_;
};

} // namespace agentxx::client
