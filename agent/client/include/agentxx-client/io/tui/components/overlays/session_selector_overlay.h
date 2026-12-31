#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 会话选择弹窗组件 (F3 / 状态栏 [F3] Sessions 按钮)
/// - 列表顶部固定一项 "新会话" (选中确认后创建全新会话, 不切换历史)
/// - 列表项两行: 第一行会话名称 (title, 空时回退 sessionId), 第二行最近活动日期
/// - 当前会话高亮: 名称行标注 "( 当前 )" 并用强调色加粗显示 (选中时按选中配色);
///   首页列表到达后自动把选中项落到当前会话上 (用户未移动选择时), 便于确认
///   自己正在哪个会话里
/// - 交互: Up/Down 选择, Enter/鼠标点击切换会话, Esc 关闭
///   - Ctrl+R = 重命名选中会话 (编辑态: 输入标题, Enter 提交, Esc 取消)
///   - Tab = 切换会话种类筛选 (根会话 `agent` / 派生会话 `subagent`), 切换后重新取列表
/// - 列表项显示最近活动时间; 派生会话额外显示 agentType
/// - 列表分页加载: 打开弹窗先加载最新一页; 选择项下移接近已加载列表末尾时
///   经 ctx_.requestMoreSessions 自动预取下一页, 尾部显示加载进度提示行
/// - 首页未到达时显示 loading (sessionListLoaded == false)
class SessionSelectorOverlay : public OverlayComponent {
public:

    explicit SessionSelectorOverlay(TUICtx& ctx);

    /// 切换会话回调 (参数: 目标 sessionId)
    void onSelect(std::function<void(std::string)> fn) {
        onSelect_ = std::move(fn);
    }

    /// 新建会话回调 (选中顶部 "新会话" 项时触发)
    void onNewSession(std::function<void()> fn) {
        onNewSession_ = std::move(fn);
    }

    /// 改名回调 (编辑态确认时触发: sessionId + 新标题)
    void onRename(std::function<void(std::string, std::string)> fn) {
        onRename_ = std::move(fn);
    }

    /// 切换会话种类筛选回调 (参数: 目标种类 `agent` / `subagent`)
    void onKindChange(std::function<void(std::string)> fn) {
        onKindChange_ = std::move(fn);
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 选中项下标 (-1 = 无)
    int selectedIndex() const {
        return list_.selectedIndex();
    }

    /// 测试辅助: 是否处于改名编辑态
    bool renameMode() const {
        return renameMode_;
    }

    /// 测试辅助: 改名编辑框内容
    const std::string& renameText() const {
        return renameText_;
    }
#endif

private:

    /// 会话列表或界面语言 / 当前会话变化时才重建条目表 (其余帧复用已有条目)
    void ensureItems();
    /// 重建条目表 (0 = 新会话入口, 其后为持久化会话)
    void buildItems();
    /// 条目激活动作: 记录目标会话并请求关闭 (实际切换在关闭执行后由 closeFinished 完成)
    void requestActivate(std::string sessionId);
    /// 关闭后的切换动作: 只有激活过条目 (requestActivate) 才执行,
    /// Esc 等直接关闭只关弹窗 (空目标 = "新会话" 入口; 见 [requestActivate])
    void closeFinished() override;

    /// 进入改名编辑态 (取当前选中会话; 选中 "新会话" 入口时不进入)
    void beginRename();
    /// 提交改名 (编辑内容为空时按取消处理)
    void submitRename();

    TUICtx&       ctx_;
    UiActionList  list_;
    UiHitMap      hits_;
    UiActionStyle style_;

    /// 改名编辑态: 目标会话 id + 正在编辑的标题
    bool        renameMode_ = false;
    std::string renameSessionId_;
    std::string renameText_;

    /// 是否激活过条目 (requestActivate 置位): 未激活时关闭弹窗不新建也不切换会话
    bool activateRequested_ = false;
    /// 关闭后要切换到的会话 id (仅 activateRequested_ 为 true 时有意义; 空 = "新会话" 入口)
    std::string pendingSessionId_;

    std::function<void(std::string)>              onSelect_;
    std::function<void()>                         onNewSession_;
    std::function<void(std::string, std::string)> onRename_;
    std::function<void(std::string)>              onKindChange_;

    /// 是否已经为当前会话自动移动过选中项 (只做一次: 之后用户的选择不再被打断)
    bool currentSessionAutoSelected_ = false;

    /// 上次构建条目时的输入特征 (界面语言 + 当前会话 + 会话列表内容; 见 ensureItems)
    uint64_t builtSignature_ = 0;
    bool     built_          = false;

    /// 条目 id: "新会话" 入口固定为 [kNewSessionId], 会话项为 kSessionIdPrefix + sessionId
    static constexpr const char* kNewSessionId    = "new-session";
    static constexpr const char* kSessionIdPrefix = "session/";
    /// 选择项接近已加载列表末尾时的预取提前量 (项)
    static constexpr int kSessionPrefetchAhead = 3;
};

} // namespace agentxx::client
