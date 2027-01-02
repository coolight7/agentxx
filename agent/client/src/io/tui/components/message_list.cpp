#include "agentxx-client/io/tui/components/message_list.h"
#include "agentxx-client/io/tui/agent_tui.h" // formatDurationMilliseconds / oneLinePreview
#include "agentxx-client/io/tui/framework/trim_index.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/markdown_block.h"
#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/text_layout.h"
#include "agentxx-client/io/tui/ui_components.h"
#include "agentxx/agent/share_store_offload.h"
#include "agentxx/event/text_sections.h"
#include "agentxx/plugin/client/client_plugin_manager.h" // ClientToolDecor 完整定义 (头文件中仅前置声明)
#include "agentxx/util/exception.h"
#include "agentxx/util/invisible_text.h"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/terminal.hpp"
#include "markdown/dom_builder.hpp"
#include "markdown/parser.hpp"
#include "markdown/state_diagram.hpp"
#include "markdown/text_utils.hpp"
#include "utilxx/diff_util.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#if XX_IS_WIN_D
// ShellExecuteW 在 shellapi.h: string_util.h 已按 WIN32_LEAN_AND_MEAN 引入 windows.h,
// 该头不会被 windows.h 自动包含, 必须显式包含
#include <shellapi.h>
#if XX_IS_MSVC_D || XX_IS_MINGW_D
#pragma comment(lib, "shell32.lib")
#endif
#endif

namespace agentxx::client {

using namespace ftxui;

namespace {

/// 插件装饰 items 的基础缩进列数 (与历史渲染 "    " 一致)
constexpr int kDecorItemIndent = 4;

/// 消息正文是否"只有空白" (不含任何可见字符)
///
/// 用途: 决定该消息是否还追加尾部空行。模型偶尔把 U+200B 之类的零宽占位符
/// 当成正文输出并独占一条消息 —— 这种消息渲染出来只有一行空白, 再补一行尾部空行
/// 就让相邻两条消息之间多出一整行 (表现为消息间距异常变大)。
///
/// 判据 = "该消息渲染后有没有可见内容":
/// - Assistant/User: 正文无可见字符且无附件 (纯附件消息的附件列表本身可见) 时为空白
/// - Think/System/Tip/Event: 头部行 (折叠标记 + 角色标签/事件名 + 可能的耗时/预览)
///   始终渲染, 所以恒为 false —— 否则头部行不跟随尾部空行, 会和下一条消息贴在一起
/// - Tool: 工具头部始终可见
bool isBlankMessage(const TUIMessage& msg) {
    switch (msg.role) {
        case TUIMessage::Role::Assistant:
        case TUIMessage::Role::User:
            // 附件列表本身始终有可见内容
            return msg.attachments.empty() && agentxx::util::isVisuallyBlank(msg.text);
        case TUIMessage::Role::Think:
        case TUIMessage::Role::System:
        case TUIMessage::Role::Tip:
        case TUIMessage::Role::Event:
            // 头部行始终存在 (见上), 不再按正文判空白
            return false;
        case TUIMessage::Role::Tool:
            return false;
    }
    return false;
}

/// 该行是否正在接收文本增量 (已定稿但 token 还在往它里面追加)
/// - 中断/重试等场景下流式段先定稿成行, 后续 token 按 id 追加到那一行
///   (见 ViewReplica::appendToken 与 TUIRenderState::liveRowId)
/// - 界面据此在行头部继续显示加载动画, 而不是变回静止的已定稿行
bool isLiveRow(const TUIRenderState& st, const TUIMessage& msg) {
    return !st.liveRowId.empty() && st.liveRowId == msg.id;
}

/// 查找工具调用装饰 (client 插件经 update_tool_decor 推送的语义层渲染声明;
/// 每帧快照 pluginRegistry, 无锁读取; 无插件管理器/无装饰返回空)
/// - TUI 不关心任何具体工具: 装饰内容 (显示名/摘要/items) 完全由插件定义
const agentxx::plugin::ClientToolDecor*
    findToolDecor(const TUIRenderState& st, std::string_view toolCallId) {
    if (!st.pluginRegistry || toolCallId.empty()) {
        return nullptr;
    }
    for (const auto& d : st.pluginRegistry->toolDecors) {
        if (d.toolCallId == toolCallId) {
            return &d;
        }
    }
    return nullptr;
}

/// 折叠内容查询 (UI 线程):
/// - 只读 [ClientToolRenderCache] 的语义快照; 未命中时提交一次后台渲染请求,
///   本帧用现有内容 (没有就留空) 渲染, 结果写入缓存后 adapter 触发重绘
/// - 不在 UI 线程执行插件回调 (见 plugins.md §9)
agentxx::plugin::ClientToolCollapsedResult queryToolCollapsed(
    const TUICtx&         ctx,
    const TUIRenderState& st,
    std::string_view      toolCallId,
    std::string_view      toolName,
    std::string_view      argsJson,
    std::string_view      resultText,
    bool                  isFinished,
    bool                  isError,
    int                   maxWidth
) {
    namespace plugin = agentxx::plugin;
    auto cache       = ctx.pluginManager ? ctx.pluginManager->toolRenderCache() : nullptr;
    auto res         = plugin::renderClientToolCollapsed(
        st.pluginRegistry.get(),
        cache.get(),
        toolCallId,
        toolName,
        argsJson,
        resultText,
        isFinished,
        isError,
        maxWidth
    );
    if (!res.pending || !ctx.pluginManager) {
        return res;
    }
    // 投递前零拷贝判断: 同键同输入特征已有请求在执行时, 本帧直接用现有内容,
    // 不为投递拷贝 args/result 大文本 (未命中期间 UI 每帧都会走到这里)
    const std::string key = plugin::ClientToolRenderRequest::keyFor(
        toolCallId,
        toolName,
        plugin::ClientToolRenderPart::Collapsed
    );
    const uint64_t inputHash = plugin::ClientToolRenderRequest::hashInputs(
        toolName,
        argsJson,
        resultText,
        isFinished,
        isError,
        maxWidth
    );
    if (ctx.pluginManager->toolRenderInFlight(key, inputHash)) {
        return res;
    }
    plugin::ClientToolRenderRequest req;
    req.toolCallId = std::string{toolCallId};
    req.toolName   = std::string{toolName};
    req.argsJson   = std::string{argsJson};
    req.resultText = std::string{resultText};
    req.part       = plugin::ClientToolRenderPart::Collapsed;
    req.isFinished = isFinished;
    req.isError    = isError;
    req.maxWidth   = maxWidth;
    // 同一输入特征的重复请求在缓存内去重; UI 线程与 client io 线程为同一线程时
    // 请求会内联执行完成, 此时直接使用刚写入的结果
    if (auto entry = ctx.pluginManager->requestToolRender(req); entry && entry->matched) {
        res.text    = entry->text;
        res.pending = false;
    }
    return res;
}

/// 展开内容查询 (UI 线程; 只在展开态调用)
/// - 与折叠内容同一个缓存、但按部分分条 (`#e`), 两边互不影响
/// - 折叠行不会走到这里: Edit 的逐段差异、Plan 的状态图只在展开时计算
agentxx::plugin::ClientToolExpandedResult queryToolExpanded(
    const TUICtx&         ctx,
    const TUIRenderState& st,
    std::string_view      toolCallId,
    std::string_view      toolName,
    std::string_view      argsJson,
    std::string_view      resultText,
    bool                  isFinished,
    bool                  isError,
    int                   maxWidth
) {
    namespace plugin = agentxx::plugin;
    auto cache       = ctx.pluginManager ? ctx.pluginManager->toolRenderCache() : nullptr;
    auto res         = plugin::renderClientToolExpanded(
        st.pluginRegistry.get(),
        cache.get(),
        toolCallId,
        toolName,
        argsJson,
        resultText,
        isFinished,
        isError,
        maxWidth
    );
    if (!res.pending || !ctx.pluginManager) {
        return res;
    }
    const std::string key = plugin::ClientToolRenderRequest::keyFor(
        toolCallId,
        toolName,
        plugin::ClientToolRenderPart::Expanded
    );
    const uint64_t inputHash = plugin::ClientToolRenderRequest::hashInputs(
        toolName,
        argsJson,
        resultText,
        isFinished,
        isError,
        maxWidth
    );
    if (ctx.pluginManager->toolRenderInFlight(key, inputHash)) {
        return res;
    }
    plugin::ClientToolRenderRequest req;
    req.toolCallId = std::string{toolCallId};
    req.toolName   = std::string{toolName};
    req.argsJson   = std::string{argsJson};
    req.resultText = std::string{resultText};
    req.part       = plugin::ClientToolRenderPart::Expanded;
    req.isFinished = isFinished;
    req.isError    = isError;
    req.maxWidth   = maxWidth;
    if (auto entry = ctx.pluginManager->requestToolRender(req); entry && entry->matched) {
        res.items   = entry->items;
        res.pending = false;
    }
    return res;
}

// markdown 渲染与行数估算已抽取到共享实现 (message_list 与中断视图共用):
// 见 agentxx-client/io/tui/markdown_block.h (renderMarkdown / estimateMarkdownLines)

/// 将工具调用参数 JSON 缩进格式化 (2 空格) 便于展开阅读, 例如:
/// {
///   "path": "/a/b",
///   "offset": 0
/// }
/// 参数解析失败或非对象时回退返回原始文本 (截断/异常参数)
std::string formatToolArgs(std::string_view argsText) {
    return agentxx::util::catchError<std::string>(
        [&]() -> std::string {
            auto j = utilxx_base::Json::parse(argsText);
            if (!j.is_object()) {
                return std::string{argsText};
            }
            return j.dump(2);
        },
        [&](std::string) -> std::string {
            return std::string{argsText};
        }
    );
}

/// 工具结果的状态分类 (仅供渲染使用)
/// - 完全取自 [agentxx::util::ToolStatus], **不看结果文本**
/// - 不认识的取值由 `toolStatusFromName` 统一当成 `Ok` (向前兼容)
enum class ToolVisual {
    Normal,  ///< `Ok` / `Canceled`: 普通样式 (占位文本自己已经说明)
    Error,   ///< `Failed`: 错误样式
    Warning, ///< `Interrupted`: 警告样式 (含 `[Interrupt]` 占位)
};

static ToolVisual toolVisualOf(const agentxx::agent::ViewMessage& msg) {
    if (!msg.tool) {
        return ToolVisual::Normal;
    }
    switch (msg.tool->status) {
        case agentxx::util::ToolStatus::Failed:
            return ToolVisual::Error;
        case agentxx::util::ToolStatus::Interrupted:
            return ToolVisual::Warning;
        case agentxx::util::ToolStatus::Ok:
        case agentxx::util::ToolStatus::Canceled:
        default:
            return ToolVisual::Normal;
    }
}

/// 多模态附件大小文本 (文件顶部匿名命名空间内，供 buildMessageBlock 的附件列表使用)
/// - 提前声明：定义在文件尾部匿名命名空间，与写入磁盘/打开辅助同处
std::string attachmentSizeText(uint64_t bytes);

/// 附件数量文本 ("3个附件" / "3 attachments"; 单数单独一条文案)
std::string attachmentCountText(size_t count) {
    if (count == 1) {
        return std::string(tr("msg.attachCountOne"));
    }
    return trf("msg.attachCount", count);
}

/// 折叠头行右端显示的附件数量文本 (无附件时为空串)
std::string attachmentCountTextOf(const TUIMessage& msg) {
    if (msg.attachments.empty()) {
        return {};
    }
    return attachmentCountText(msg.attachments.size());
}

/// 折叠预览的列宽预算要扣掉的额外列数 (右侧附件数量 + 1 列间隔; 无附件为 0)
int attachmentCountColumnsOf(const TUIMessage& msg) {
    const std::string countText = attachmentCountTextOf(msg);
    if (countText.empty()) {
        return 0;
    }
    return static_cast<int>(markdown::utf8_display_width(countText)) + 1;
}

/// 折叠头行右端追加附件数量 (`filler` 把计数顶到本行最右; 无附件时不做事)
///
/// 所有角色的折叠头共用: 折叠行只有一行, 行的右端就是消息列表项的最右侧
/// (附件列表只在展开态画, 见 MessageListComponent::appendAttachmentList)
void appendAttachmentCount(Elements& header, const TUIMessage& msg, const TUITheme& theme) {
    const std::string countText = attachmentCountTextOf(msg);
    if (countText.empty()) {
        return;
    }
    header.push_back(filler());
    header.push_back(text(countText) | color(theme.accentColor));
}

/// 事件折叠头的单行预览
///
/// 事件正文是事件中心渲染好的三段文本 (`[Event] <名字>` / `[Info]` 元信息 /
/// `[Content]` 内容): 头部已经显示了事件名, 元信息也不是内容, 所以预览取
/// `[Content]` 段里第一行实际内容 (跳过空行与 share store 转存提示行)。
/// - 本次投递没有值时正文以 `[Content: empty]` 结尾: 本来就没内容, 不画预览
/// - 正文里找不到 `[Content]` 段标记 (旧格式正文 / 手工构造的测试文本): 退回正文首行
std::string eventContentPreview(std::string_view text, size_t maxWidth) {
    using namespace agentxx::events;
    // 无值投递的 `[Content: empty]` 就是最后一段, 后面没有内容
    if (text.ends_with(kEventContentEmptySection)) {
        return {};
    }
    std::string_view body = text;
    if (const auto pos = text.find(kEventContentSection); pos != std::string_view::npos) {
        body = text.substr(pos + kEventContentSection.size());
        // 跳过紧跟分段标记的空行与转存提示行 (提示行不是内容)
        while (!body.empty()) {
            const auto nl   = body.find('\n');
            const auto line = body.substr(0, nl);
            if (!line.empty() && line != "\r"
                && !line.starts_with(agentxx::util::kOffloadHintPrefix)) {
                break;
            }
            if (nl == std::string_view::npos) {
                body = std::string_view{};
                break;
            }
            body = body.substr(nl + 1);
        }
    }
    return oneLinePreview(body, maxWidth);
}

/// 该角色的消息块是否支持点击折叠
/// - 与 OnRender 的折叠命中登记、附件排版判定共用同一份角色名单
/// - Assistant 没有折叠形态 (永远展开), 带附件时总是列出附件列表
/// - 带中断信息的提示消息 (Role::Tip + TipInterrupt) 也不能折叠: 它只显示状态
bool isCollapsibleRole(TUIMessage::Role role) {
    switch (role) {
        case TUIMessage::Role::User:
        case TUIMessage::Role::Event:
        case TUIMessage::Role::Think:
        case TUIMessage::Role::Tool:
        case TUIMessage::Role::System:
        case TUIMessage::Role::Tip:
            return true;
        case TUIMessage::Role::Assistant:
            return false;
    }
    return false;
}

/// 带中断信息的提示消息 (中断状态提示行): 不参与折叠
bool isInterruptTip(const TUIMessage& msg) {
    return msg.role == TUIMessage::Role::Tip && msg.tip && msg.tip->interrupt.has_value();
}

/// 带结构化轮次统计的提示消息 (轮次结束时插入)
bool hasTurnStatsTip(const TUIMessage& msg) {
    return msg.role == TUIMessage::Role::Tip && msg.tip && msg.tip->turnStats.has_value();
}

/// 轮次统计提示折叠态的单行摘要 (模型 · 速度 · 耗时 · 时间)
std::string turnStatsSummaryOf(const TUIMessage& msg) {
    if (!hasTurnStatsTip(msg)) {
        return {};
    }
    return agentxx::agent::viewMessageTurnStatsSummary(
        *msg.tip->turnStats,
        msg.startTimeMs,
        msg.durationMs
    );
}

/// 轮次统计提示展开态的多行文本: 每项一行 (行首两格缩进), 含本轮 token 用量与
/// 上下文压缩次数
std::string turnStatsExpandedTextOf(const TUIMessage& msg) {
    if (!hasTurnStatsTip(msg)) {
        return {};
    }
    const auto& stats    = *msg.tip->turnStats;
    auto        sizeText = [](int64_t value) -> std::string {
        return utilxx_base::formatSize(static_cast<size_t>(std::max<int64_t>(0, value)));
    };
    std::vector<std::string> lines;
    lines.reserve(10);
    lines.push_back(trf(
        "msg.turnModel",
        stats.modelName.empty() ? std::string{"-"} : stats.modelName
    ));
    lines.push_back(trf(
        "msg.turnTps",
        stats.tps > 0.0 ? fmt::format("{:.1f}t/s", stats.tps) : std::string{"-"}
    ));
    lines.push_back(
        trf("msg.turnDuration", utilxx_base::formatDurationMilliseconds(msg.durationMs))
    );
    lines.push_back(trf(
        "msg.turnTime",
        utilxx_base::formatTimestampMilliseconds(msg.startTimeMs + msg.durationMs)
    ));
    lines.push_back(trf("msg.turnTotalTokens", sizeText(stats.totalTokens)));
    lines.push_back(trf("msg.turnCachedTokens", sizeText(stats.cachedPromptTokens)));
    lines.push_back(trf("msg.turnInputTokens", sizeText(stats.promptTokens)));
    lines.push_back(trf("msg.turnOutputTokens", sizeText(stats.completionTokens)));
    const std::string hitRate
        = stats.promptTokens > 0
              ? fmt::format(
                    "{:.1f}%",
                    100.0 * static_cast<double>(stats.cachedPromptTokens)
                        / static_cast<double>(stats.promptTokens)
                )
              : std::string{"-"};
    lines.push_back(trf("msg.turnCacheHitRate", hitRate));
    lines.push_back(trf("msg.turnCompactions", stats.compactionCount));
    std::string out;
    for (const auto& line : lines) {
        if (!out.empty()) {
            out.push_back('\n');
        }
        // 缩进由这里添加: 两格与工具展开体的字段行对齐
        out += "  ";
        out += line;
    }
    return out;
}

} // namespace

size_t MessageListComponent::attachmentListLinesOf(const TUIMessage& msg) {
    if (msg.attachments.empty()) {
        return 0;
    }
    if (msg.collapsed && isCollapsibleRole(msg.role)) {
        return 0;
    }
    return 1 + msg.attachments.size();
}

MessageListComponent::MessageListComponent(TUICtx& ctx) :
    ctx_(ctx) {
    LazyScrollable::CacheBudget budget;
    // 渲染树内存放大: FTXUI text()/paragraph() 按 glyph/词拆对象, 实测渲染树
    // 为源文本 30~70 倍 (memprof 实测: 1MB 英文 -> text() 30.7MB, markdown
    // 整篇渲染 173MB)。因此 sourceBytes 按"渲染树估算字节"(源 × 64 系数) 上报
    // (见 buildMessageItem), 使 maxBytes 直接约束真实驻留内存 —— 实测 100K/200K
    // 上下文时消息列表渲染树缓存即占 10+ MB。
    budget.maxItems = 64; // 条数预算: 可见 ~30 条 + 少量滚动余量
    // 渲染树估算字节预算: 2MiB。sourceBytes 已按实测标定 (固定 2KB + 源×24),
    // 典型消息 5~30KB, 64 条 × ~30KB ≈ 2MB —— 预算与真实驻留一致 (见
    // buildMessageItem 的 sourceBytes 注释)
    budget.maxBytes = 2 * 1024 * 1024;
    // 字节预算豁免: sourceBytes ≤32KB (即源 ≤1KB 的短消息) 不计入字节预算,
    // 只受 maxItems 条数约束 (64 条 × ~32KB ≈ 2MB 封顶) —— 短消息渲染树
    // 重建成本低, 无需挤占长消息的字节预算; 若连条数预算都不设, 短消息会
    // 无限堆叠
    budget.byteExemptThreshold = 32 * 1024;
    scrollable_                = std::make_shared<LazyScrollable>(
        [this] {
            return itemCount();
        },
        [this](size_t index) {
            return itemKey(index);
        },
        [this](size_t index, int width) {
            return quickHeight(index, width);
        },
        [this](size_t index) {
            return buildItem(index);
        },
        budget,
        [this](size_t index) {
            return fillViewport(index);
        }
    );
    Add(scrollable_);

    // 运行中 tool/think 头部加载动画 (动画等级 >= High 时替代 "+/-" 静态标识,
    // 与输入框前缀同款 braille 旋转点阵):
    // - requiredLevel=High: 等级不足时组件内部自动降级, 渲染分支同步回退静态标识
    // - isActive 查询本帧快照: 是否存在运行中条目 (无运行中条目时帧循环自然终止)
    // - 注册为子项: OnAnimation 经组件树转发至此, 帧循环才能持续推进
    SpinnerComponent::Config spinnerCfg;
    spinnerCfg.requiredLevel = AnimationLevel::High;
    spinnerCfg.isActive      = [this] {
        return ctx_.frameState && hasRunningMessage();
    };
    runSpinner_ = std::make_shared<SpinnerComponent>(std::move(spinnerCfg));
    Add(runSpinner_);

    // 初始化加载提示的加载动画 (startupProgress 行首 "~" → 旋转点阵):
    // - 与 runSpinner_/输入框前缀同款 braille 帧, 门槛同为 High;
    //   等级不足时 buildBanner 回退静态 "~"
    // - isActive 仅在 Connecting 且存在启动进度文本时为真, 避免空转
    SpinnerComponent::Config startupCfg;
    startupCfg.requiredLevel = AnimationLevel::High;
    startupCfg.isActive      = [this] {
        return ctx_.frameState && ctx_.frameState->connState == ConnState::Connecting
               && !ctx_.frameState->startupProgress.empty();
    };
    // decorate 留空: buildBanner 按 theme.accentColor 在外部着色 (与原 "~" 一致)
    startupSpinner_ = std::make_shared<SpinnerComponent>(std::move(startupCfg));
    Add(startupSpinner_);

    // 空列表 banner 艺术字动画 ("AGENT++" 的 "++" 由两个大字 "+" 变形为机器人图案):
    // - 门槛 High (与两个 spinner 一致); 等级不足时组件内部直接渲染末帧
    // - 注册为子项: 与两个 spinner 同款, 播放中的动画回调经组件树转发
    bannerArt_ = std::make_shared<BannerArtComponent>();
    Add(bannerArt_);
}

void MessageListComponent::invalidateCache() {
    scrollable_->clearCache();
    // 主题/宽度变化: 稳定块的着色/布局已过时, 令增量渲染器重建缓存
    if (streamRenderer_) {
        streamRenderer_->invalidateCache();
    }
    if (liveRowRenderer_) {
        liveRowRenderer_->invalidateCache();
    }
}

Element MessageListComponent::OnRender() {
    // 流式已结束 (无流式 token): 及时释放增量渲染器缓存的稳定块/文本, 避免常驻内存。
    // 同时重置流身份缓存 (streamId_/streamFedLen_): 使下一流强制走重建分支。
    // 为什么必须重置: onSync/重连可能把尾部流式项换成一个新 id, 若保留旧身份,
    // syncStream 会误判为"同一流"而走增量分支, 而 fedLen 仍是旧流长度 —— 首 token
    // 内容被整体跳过 (渲染缺字), 直到 token 超过旧 fedLen 才从错误偏移开始显示。
    // (须在构建/布局前判断; 流式进行中时 hasStreamingToken 为真, 不会重置)
    if (ctx_.frameState && !hasStreamingToken(*ctx_.frameState)) {
        if (streamRenderer_ && !streamRenderer_->text().empty()) {
            streamRenderer_->reset();
        }
        streamFedLen_ = 0;
        streamId_.clear();
        // 流式区子项数一并归零: 无 token 时 itemCount 不会调用 syncStream, 这两个值
        // 会停留在上一流的值 (增量模式的 Think 流留下头部项), 使生成占位提示的下标
        // 被推到列表末尾之外 —— 占位提示不显示, 该位置留下上一流的空头部行
        streamUseIncremental_ = false;
        streamHeaderCount_    = 0;
        // 流结束: 清除流式折叠的用户点击覆盖态 (已提交的 Think 消息由
        // msg.collapsed 管理 —— 用户手动展开过的流已在提交时写入磁盘为展开),
        // 下一次思考回到设置模式的默认展示。
        // 必须在此处重置: 无 token 时 itemCount 不调用 syncStream,
        // OnRender 是每帧必经路径
        clearStreamThinkOverride();
    }

    // live 行 (正在接收文本的已定稿行) 没了: 释放它的增量渲染器缓存,
    // 下一次 live 行从头开始
    if (ctx_.frameState && ctx_.frameState->liveRowId.empty()) {
        if (liveRowRenderer_ && !liveRowRenderer_->text().empty()) {
            liveRowRenderer_->reset();
        }
        liveRowRendererId_.clear();
        liveRowFedLen_ = 0;
    }

    // 由上一帧 viewport 可见区域反推可折叠消息的鼠标命中区域。
    // 必须在 scrollable_->Render() 之前计算: 此时 visibleBoxes() 为上一帧数据,
    // 与用户当前看到的屏幕内容一致。
    // (注意: 本组件采用懒构建, OnRender 阶段不构建任何子项, 仅产出布局节点)
    collapsibleHits_.clear();
    if (ctx_.frameState) {
        const auto& vboxes = scrollable_->visibleBoxes();
        const auto& msgs   = ctx_.frameState->messages();
        for (size_t i = 0; i < vboxes.size() && i < msgs.size(); ++i) {
            const auto& msg = *msgs[i];
            // 可折叠集合: 带中断信息的提示只显示状态, 不可折叠(不登记命中区)
            // (角色名单与附件排版共用 isCollapsibleRole)
            const bool collapsible = isCollapsibleRole(msg.role) && !isInterruptTip(msg);
            if (!collapsible || vboxes[i].IsEmpty()) {
                continue;
            }
            collapsibleHits_.push_back(CollapsibleHit{vboxes[i], i, false});
        }
        // 末尾正在输出的流式 Think 子项同样支持点击折叠/展开:
        // 流式区子项索引 >= msgs.size(), 登记其上一帧可见区域并以 isStream
        // 标记区分 (点击切换 streamThinkOverride 而非消息 collapsed)。
        // 非 Think 流式内容 (Assistant 正文) 不可折叠, 不登记。
        if (hasStreamingToken(*ctx_.frameState)
            && ctx_.frameState->stream().role == TUIMessage::Role::Think) {
            for (size_t i = msgs.size(); i < vboxes.size(); ++i) {
                if (vboxes[i].IsEmpty()) {
                    continue;
                }
                collapsibleHits_.push_back(CollapsibleHit{vboxes[i], i, true});
            }
        }
    }

    // 插件定时器的可见性门控: 上报角度内工具消息装饰区域的可见性
    // (区域 id = tool_call_id; 仅对登记过装饰的 id 上报, 见函数说明)
    if (ctx_.frameState) {
        reportDecorVisibility(scrollable_->visibleBoxes());
    }

    // 连接失败 banner 的 [重试] 按钮命中: banner (空状态) 不在本帧列表中时清空 ——
    // 按钮消失后不再占用该区域。
    // 注意: 不能每帧无条件清空 —— banner 元素跨帧缓存时不重建, 若每帧清空则会
    // 丢失登记 (按钮变成点不动); 缓存期间命中项连同其 Box 由 reflect 每帧更新。
    // 判定规则与 itemCount/fillViewport 一致: 无消息、无流式内容且无生成占位提示
    // 才渲染 banner
    if (ctx_.frameState && !showEmptyBanner(*ctx_.frameState)) {
        bannerHits_.beginFrame();
    }

    // decor 按钮命中: 同中断控件命中区域生命期 (OnRender 清空 + 构建期填充)
    decorHits_.clear();

    // 附件行命中: 同 decorHits_ 生命期
    attachmentHits_.clear();

    return hbox({
               // 左右留白用不可选择的空白 (filler): 它们是版面留白, 不是内容 ——
               // 用 text("   ") 时拖选复制会把留白当空白格取出 (且只有它所在的那一行,
               // 结果随消息在视口内的位置变化), 见 docs/zh-cn/design/tui.md §3.2
               filler() | size(WIDTH, EQUAL, 3),
               scrollable_->Render() | bold | flex,
               // 右侧: 1 列间隔 + 1 列跳转按钮列 (▲ - + ▼) + 1 列留白。
               // 固定列数合计仍是 6 列 (原为左右各 3 列留白) —— 按钮列占用右侧
               // 留白中的 1 列, 消息内容宽度不变 (高度缓存/换行结果不受影响)
               filler() | size(WIDTH, EQUAL, 1),
               buildNavStrip(),
               filler() | size(WIDTH, EQUAL, 1),
           })
           | reflect(areaBox_);
}

/// 上报角度内工具消息装饰区域的可见性 (见头文件说明)
void MessageListComponent::reportDecorVisibility(const std::vector<Box>& vboxes) {
    auto mgr = ctx_.pluginManager;
    if (!mgr || !ctx_.frameState) {
        return;
    }
    const auto&           st = *ctx_.frameState;
    std::set<std::string> visible;
    const auto&           msgs = st.messages();
    for (size_t i = 0; i < vboxes.size() && i < msgs.size(); ++i) {
        if (vboxes[i].IsEmpty()) {
            continue; // 子项不在视口内
        }
        const auto& msg = *msgs[i];
        if (msg.role != TUIMessage::Role::Tool || !msg.tool || msg.tool->toolCallId.empty()) {
            continue;
        }
        // 只上报"确实登记过装饰"的 id: 否则主程序的可见性表会被每个 tool_call_id 撑大
        if (!findToolDecor(st, msg.tool->toolCallId)) {
            continue;
        }
        visible.insert(msg.tool->toolCallId);
    }
    if (visible == decorVisibleOwners_) {
        return; // 值未变化: 不上报 (管理器侧亦按值去重, 这里再省一次锁与查找)
    }
    for (const auto& id : visible) {
        if (!decorVisibleOwners_.contains(id)) {
            mgr->reportRegionVisible(id, true);
        }
    }
    for (const auto& id : decorVisibleOwners_) {
        if (!visible.contains(id)) {
            mgr->reportRegionVisible(id, false);
        }
    }
    decorVisibleOwners_ = std::move(visible);
}

bool MessageListComponent::OnEvent(Event event) {
    if (event.is_mouse()) {
        const auto& mouse = event.mouse();
        // 右侧跳转按钮列最先判定: 折叠消息的命中判定只按行比较 (见
        // handleCollapsibleClick), 放到它后面会被"同行点击 = 折叠该消息"拦截
        if (handleNavButtonClick(mouse)) {
            return true;
        }
        if (handleRetryClick(mouse)) {
            return true;
        }
        if (handleDecorButtonClick(mouse)) {
            return true;
        }
        if (handleAttachmentClick(mouse)) {
            return true;
        }
        if (handleCollapsibleClick(mouse)) {
            return true;
        }
        const bool handled = scrollable_->OnEvent(event);
        // 历史分页: 上滚接近窗口顶部时预取更早历史 (只有上滚才拉, 判定见实现)。
        // 只在列表实际接下滚轮时检查: 指针不在消息区时事件会冒给别的组件,
        // 视口没动, 不应该因为"停留在顶部"就拉页
        if (handled && (mouse.button == Mouse::WheelUp || mouse.button == Mouse::WheelDown)) {
            maybeRequestMoreHistory(mouse.button == Mouse::WheelUp);
        }
        return handled;
    }
    return false;
}

bool MessageListComponent::handleCollapsibleClick(const Mouse& mouse) {
    if (mouse.button != Mouse::Left || mouse.motion != Mouse::Released) {
        return false;
    }
    if (areaBox_.x_max < areaBox_.x_min) {
        return false; // 尚未布局
    }
    if (mouse.x < areaBox_.x_min || mouse.x > areaBox_.x_max) {
        return false;
    }
    for (const auto& hit : collapsibleHits_) {
        if (mouse.y < hit.box.y_min || mouse.y > hit.box.y_max) {
            continue;
        }
        // 流式末尾 Think 子项: 切换流式折叠覆盖态。
        // 命中区域为上一帧数据, 若期间流已提交为正式消息 (索引落入当前
        // messages 范围), 回落按普通消息处理 (切换 msg.collapsed), 避免
        // 提交瞬间的点击被忽略
        if (hit.isStream) {
            const size_t si = hit.index;
            const bool   committedToMessage
                = ctx_.frameState && si < ctx_.frameState->messages().size();
            if (!committedToMessage) {
                toggleStreamThinkCollapsed();
                return true;
            }
        }
        const size_t mi      = hit.index;
        bool         handled = false;
        ctx_.state->mutate([&](TUIRenderState& st) {
            if (mi < st.messages().size()) {
                auto& msg     = ctx_.state->mutableMessage(st, mi);
                msg.collapsed = !msg.collapsed;
                handled       = true;
            }
        });
        if (handled) {
            ctx_.postRedraw();
        }
        return handled;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 右侧跳转按钮列 (`▲ - + ▼`)
// ---------------------------------------------------------------------------

namespace {

/// 跳转按钮字符 (下标即 [MessageListComponent::NavButton], 自上而下):
/// `▲`/`▼` 用实心三角表示"到顶部/到底部" (与中间的 `-`/`+` 区分), 二者都是
/// 单列宽符号 (见 markdown::codepoint_width) 且常见终端字体均有对应字形
constexpr const char* kNavButtonGlyphs[MessageListComponent::kNavButtonCount]
    = {"▲", "-", "+", "▼"};

/// "没有目标消息"下标 (与有效消息下标区分); 见 [MessageListComponent::prevUserMessageIndex]
constexpr size_t kNoMessageIndex = static_cast<size_t>(-1);

} // namespace

/// 跳转按钮列的绘制节点 (自上而下 `▲ - + ▼`, 按钮之间空一行, 整组竖直居中)
///
/// 自绘节点, 而不是 `vbox` 里放 4 个 `text` 元素:
/// - 消息区高度可能小于按钮组 (终端很矮 / 输入框与状态栏占位大): vbox 会把放不下的
///   按钮排在盒子之外, 那些坐标落在相邻组件 (输入框/状态栏) 的区域上 —— 屏幕上会
///   出现"幽灵按钮"; 自绘只画落在本节点盒子内的按钮
/// - 每个按钮的命中区域与绘制在同一次布局里写回, 不会出现"画在一处、点中另一处"
class MessageListComponent::NavStripNode : public ftxui::Node {
public:

    /// - `args`:
    ///     - [hasContent] 消息列表是否有内容 (空列表 banner 无跳转目标: 不画不登记)
    ///     - [state] 命中区域写回目标 (与组件共享)
    ///     - [color] 按钮字符前景色 (主题的弱化提示色)
    NavStripNode(bool hasContent, std::shared_ptr<NavStripState> state, ftxui::Color color) :
        hasContent_(hasContent),
        state_(std::move(state)),
        color_(color) {}

    void ComputeRequirement() override {
        requirement_       = ftxui::Requirement{};
        requirement_.min_x = 1; // 单列
        // 高度需求按"紧凑排列"(= 按钮数) 报: 有间隔的 7 行是理想值, 报最小值可
        // 避免矮终端下把它当成硬需求而多压缩消息区; 盒子够高时才用间隔排列
        requirement_.min_y = static_cast<int>(kNavButtonCount);
    }

    void SetBox(ftxui::Box box) override {
        ftxui::Node::SetBox(box);
        // 帧首复位: 本帧未画出的按钮 (空列表 / 盒子放不下) 不参与命中
        state_->boxes.fill(kNoBox);
        if (!hasContent_ || box.IsEmpty()) {
            return;
        }
        const int rows  = box.y_max - box.y_min + 1;
        const int count = static_cast<int>(kNavButtonCount);
        // 按钮之间空一行 (逐个点击时不易误点, 也让每个字形独立可辨); 消息区
        // 放不下这些空行时退化为紧凑排列 (4 个按钮贴在一起), 优先保证四个都在
        const int stride = (rows >= count * 2 - 1) ? 2 : 1;
        const int span   = stride * (count - 1) + 1; // 首尾按钮之间的行数跨度
        // 整组竖直居中; 居中位置放不下时贴顶, 放不下的按钮从下往上一律不画
        const int start = box.y_min + std::max(0, (rows - span) / 2);
        for (int i = 0; i < count; ++i) {
            const int y = start + i * stride;
            if (y > box.y_max) {
                break; // 消息区高度不足: 该按钮本帧不画也不登记
            }
            // 命中区域含按钮下方的那一行 (按钮之间的空行); 组内相邻区域不重叠,
            // 空行上的点击不会落到消息列表的折叠判定上
            const int yMax   = std::min(y + stride - 1, box.y_max);
            state_->boxes[i] = ftxui::Box{box.x_min, box.x_min, y, yMax};
        }
    }

    void Render(ftxui::Screen& screen) override {
        // 本节点无子元素, 直接写单元格; 只画本帧登记了命中区域的按钮
        // (各命中区域的首行就是它的字形行, 空行部分不写任何字符)
        for (size_t i = 0; i < kNavButtonCount; ++i) {
            const auto& box = state_->boxes[i];
            if (box.IsEmpty()) {
                continue;
            }
            auto& cell            = screen.CellAt(box.x_min, box.y_min);
            cell.character        = kNavButtonGlyphs[i];
            cell.foreground_color = color_;
        }
    }

private:

    bool                           hasContent_ = false;
    std::shared_ptr<NavStripState> state_;
    ftxui::Color                   color_ = ftxui::Color::Default;
};

Element MessageListComponent::buildNavStrip() {
    // 有内容 (消息/流式输出/生成占位提示) 才画按钮: 空列表 banner 没有可跳转的目标
    const bool hasContent = ctx_.frameState && !showEmptyBanner(*ctx_.frameState);
    return std::make_shared<NavStripNode>(
               hasContent,
               navStrip_,
               ctx_.theme ? ctx_.theme->hintColor : ftxui::Color::Default
           )
           | size(WIDTH, EQUAL, 1);
}

bool MessageListComponent::handleNavButtonClick(const Mouse& mouse) {
    if (mouse.button != Mouse::Left || mouse.motion != Mouse::Released) {
        return false;
    }
    for (size_t i = 0; i < kNavButtonCount; ++i) {
        if (navStrip_->boxes[i].Contain(mouse.x, mouse.y)) {
            activateNavButton(static_cast<NavButton>(i));
            return true;
        }
    }
    return false;
}

void MessageListComponent::activateNavButton(NavButton button) {
    switch (button) {
        case NavButton::Top:
            scrollable_->scrollToIndex(0);
            break;
        case NavButton::Bottom:
            scrollable_->scrollToBottom();
            break;
        case NavButton::PrevUser: {
            // 上方没有用户消息时退化为跳到顶部: 按钮不空点 —— 停在已加载窗口的
            // 顶部即"内存里最早的位置"(更早历史未加载, 上滑一行即触发分页预取)
            const size_t index = prevUserMessageIndex();
            scrollable_->scrollToIndex(index != kNoMessageIndex ? index : 0);
            break;
        }
        case NavButton::NextUser: {
            // 下方没有用户消息时退化为跳到底部 (最新内容)
            const size_t index = nextUserMessageIndex();
            if (index != kNoMessageIndex) {
                scrollable_->scrollToIndex(index);
            } else {
                scrollable_->scrollToBottom();
            }
            break;
        }
    }
    if (ctx_.postRedraw) {
        ctx_.postRedraw();
    }
}

size_t MessageListComponent::prevUserMessageIndex() const {
    if (!ctx_.frameState) {
        return kNoMessageIndex;
    }
    const auto& st = *ctx_.frameState;
    if (st.messages().empty()) {
        return kNoMessageIndex;
    }
    // 视口顶行落在锚点子项中间 (行偏移 > 0) 时该子项自身也是候选: 跳转把它的首行
    // 对齐到视口顶 (等于把被裁掉的上半段滚回来)
    const size_t anchor = scrollable_->anchorIndex();
    size_t       cursor = std::min(
        anchor + (scrollable_->anchorRow() > 0 ? size_t{1} : size_t{0}),
        st.messages().size()
    );
    while (cursor > 0) {
        --cursor;
        const auto& msg = st.messages()[cursor];
        if (msg && msg->role == TUIMessage::Role::User) {
            return cursor;
        }
    }
    return kNoMessageIndex;
}

size_t MessageListComponent::nextUserMessageIndex() const {
    if (!ctx_.frameState) {
        return kNoMessageIndex;
    }
    const auto& st = *ctx_.frameState;
    // 从视口顶行所在子项的**下一条**开始找: 顶行那一条已经对齐/可见, 不重复跳
    for (size_t i = scrollable_->anchorIndex() + 1; i < st.messages().size(); ++i) {
        const auto& msg = st.messages()[i];
        if (msg && msg->role == TUIMessage::Role::User) {
            return i;
        }
    }
    return kNoMessageIndex;
}

// ---------------------------------------------------------------------------
// 流式末尾 Think 折叠/展开
// ---------------------------------------------------------------------------

bool MessageListComponent::streamThinkCollapsed(const TUIRenderState& st) const {
    // 用户点击覆盖优先 (仅对当前流生效); 未点击时跟随全局末尾思考模式设置
    if (st.streamThinkOverride >= 0) {
        return st.streamThinkOverride == 0;
    }
    return TUISettings::instance().tailThinkingMode() == TailThinkingMode::SingleLine;
}

void MessageListComponent::toggleStreamThinkCollapsed() {
    if (!ctx_.frameState || !ctx_.state) {
        return;
    }
    // 当前生效状态取自本帧快照 (与屏幕上看到的形态一致: 点击命中区域同样
    // 来自上一帧), 切换结果写入共享状态供渲染与 client 线程提交写入磁盘读取
    const bool collapsed = streamThinkCollapsed(*ctx_.frameState);
    ctx_.state->mutate([&](TUIRenderState& st) {
        st.streamThinkOverride = collapsed ? 1 : 0;
    });
    ctx_.postRedraw();
}

void MessageListComponent::clearStreamThinkOverride() {
    if (!ctx_.state || !ctx_.frameState || ctx_.frameState->streamThinkOverride < 0) {
        return;
    }
    ctx_.state->mutate([](TUIRenderState& st) {
        st.streamThinkOverride = -1;
    });
}

// ---------------------------------------------------------------------------
// LazyScrollable 回调
// ---------------------------------------------------------------------------

bool MessageListComponent::hasStreamingToken(const TUIRenderState& st) const {
    return st.isStreaming && st.replica.hasStream() && !st.stream().text->empty();
}

bool MessageListComponent::showEmptyBanner(const TUIRenderState& st) const {
    return st.messages().empty() && !hasStreamingToken(st) && !hasGenPlaceholder(st);
}

bool MessageListComponent::hasGenPlaceholder(const TUIRenderState& st) const {
    return st.genPhase != agentxx::agent::WireDelta::GenPhase::Done;
}

size_t MessageListComponent::genPlaceholderIndex(const TUIRenderState& st) const {
    // 占位提示排在列表最后 (消息与流式内容之后): 流式区子项数随渲染是否降级变化
    size_t n = st.messages().size();
    if (hasStreamingToken(st)) {
        n += streamUseIncremental_ ? streamItemCount() : 1;
    }
    return n;
}

bool MessageListComponent::hasRunningMessage() const {
    if (!ctx_.frameState) {
        return false;
    }
    const auto& st = *ctx_.frameState;
    // 生成占位提示显示中 (等待响应 / 正在调用工具): 头部同样是运行中的加载动画。
    // 缺此判定时占位行的点阵停在首帧不动 —— 该提示出现时既无流式 token 也无
    // 未完成的工具消息, 上面的两条判定都为假, spinner 收不到动画帧
    if (hasGenPlaceholder(st)) {
        return true;
    }
    // 流式 think 输出中 (流式区 "[Think]" 头部正在推进)
    if (hasStreamingToken(st) && st.stream().role == TUIMessage::Role::Think) {
        return true;
    }
    // 存在未完成的 Tool 消息 (串行执行下即当前运行的工具; 全部扫描仅读标志位,
    // 每帧一次成本可忽略) 或运行中的提示消息 (如正在压缩上下文)
    for (const auto& m : st.messages()) {
        if (!m) {
            continue;
        }
        if (m->role == TUIMessage::Role::Tool && m->tool && !m->tool->toolFinished) {
            return true;
        }
        if (m->role == TUIMessage::Role::Tip && m->tip && m->tip->running) {
            return true;
        }
        // 正在接收文本增量的已定稿思考行 (重试后 token 继续追加到那一行):
        // 头部同样是加载动画, 点阵需要帧循环推进
        if (m->role == TUIMessage::Role::Think && isLiveRow(st, *m)) {
            return true;
        }
    }
    return false;
}

Element MessageListComponent::runningHeaderMark(bool expanded) const {
    // 动画等级 >= High: spinner 当前帧 (decorate 留空, 由调用方按角色着色)
    if (runSpinner_->animationEnabled()) {
        return runSpinner_->Render();
    }
    // 等级不足: 回退原静态 +/- 标识
    return text(expanded ? "-" : "+");
}

size_t MessageListComponent::itemCount() {
    const auto& st = *ctx_.frameState;
    if (showEmptyBanner(st)) {
        return 1; // 空状态 banner (fillViewport)
    }
    size_t n = st.messages().size();
    if (hasStreamingToken(st)) {
        syncStream(st); // 每帧同步流式增量状态 (feed 新 token / harvest 稳定块)
        if (streamUseIncremental_) {
            n += streamItemCount();
        } else {
            n += 1; // 降级: 整段 paragraph 单子项
        }
    }
    // 生成占位提示 (等待响应/正在调用工具): 排在消息与流式内容之后
    if (hasGenPlaceholder(st)) {
        ++n;
    }
    return n;
}

size_t MessageListComponent::streamItemCount() const {
    size_t n = streamHeaderCount_;
    if (streamRenderer_) {
        n += streamRenderer_->stableBlockCount();
        if (streamRenderer_->frontierStart() < streamRenderer_->text().size()) {
            ++n; // 尾部 (仍增长) 块
        }
    }
    return n;
}

uint64_t MessageListComponent::itemKey(size_t index) {
    const auto& st      = *ctx_.frameState;
    auto        combine = [](uint64_t seed, uint64_t v) -> uint64_t {
        return seed ^ (v + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
    };
    if (st.messages().empty() && !hasStreamingToken(st)) {
        // banner 内容随连接状态 + 启动进度 (startupProgress) 变化:
        // 两者计入 key 使 LazyScrollable 缓存失效重建 —— 若 key 恒定,
        // 缓存的是首次渲染的 banner 文本, 连接状态切换/启动步骤更新
        // 都不会反映到屏幕 (启动进度永远停在第一步)
        uint64_t h = 1;
        h          = combine(h, static_cast<uint64_t>(st.connState));
        for (const char c : st.startupProgress) {
            h = combine(h, static_cast<uint64_t>(static_cast<uint8_t>(c)));
        }
        // 动画等级切换 (High 阈值) 影响 banner 首字符形态 ("~" ↔ spinner 帧):
        // 计入 key 使缓存失效重建, 避免等级热切换后仍显示旧形态的缓存快照
        h = combine(h, (startupSpinner_ && startupSpinner_->animationEnabled()) ? 1ULL : 0ULL);
        return h;
    }
    if (index < st.messages().size()) {
        // 消息内容变化必然伴随消息指针变化 (见 TUISharedState::mutableMessage /
        // onSync 整体替换), 故以指针为主 key; 附加廉价 O(1) 特征 (长度/标志)
        // 防止地址重用 (ABA) —— 内容变则指针变, 长度几乎必然同步变化
        uint64_t    h = reinterpret_cast<uint64_t>(st.messages()[index].get());
        const auto& m = *st.messages()[index];
        h             = combine(h, static_cast<uint64_t>(m.role));
        h             = combine(h, m.collapsed);
        h             = combine(h, m.tool ? m.tool->toolFinished : false);
        // 提示消息的运行中标记: 影响头部形态 (加载动画 ↔ 静态 +/-, 动画等级不足时降级),
        // 指针变更之外再计一次, 降低地址重用 (ABA) 带来的误命中风险
        h = combine(h, m.tip ? m.tip->running : false);
        h = combine(h, static_cast<uint64_t>(m.durationMs));
        h = combine(h, static_cast<uint64_t>(m.startTimeMs));
        h = combine(h, m.text.size());
        h = combine(h, m.tool ? m.tool->toolResult.size() : size_t{0});
        h = combine(h, m.tool ? m.tool->toolName.size() : size_t{0});
        // 带中断信息的提示消息: 状态或结果文本变化经 mutableMessage 复制
        // (指针已变), 此处附加结构特征进一步防 ABA
        if (m.role == TUIMessage::Role::Tip && m.tip && m.tip->interrupt) {
            h = combine(h, static_cast<uint64_t>(m.tip->interrupt->status));
            h = combine(h, static_cast<uint64_t>(m.tip->interrupt->interruptId));
            h = combine(h, m.tip->interrupt->resultText.size());
            h = combine(h, m.tip->interrupt->node.size());
            h = combine(h, m.tip->interrupt->handle.size());
        }
        // 轮次统计提示: 结构化字段参与特征, 防止地址重用 (ABA) 误命中旧缓存
        if (m.role == TUIMessage::Role::Tip && m.tip && m.tip->turnStats) {
            h = combine(h, static_cast<uint64_t>(m.tip->turnStats->totalTokens));
            h = combine(h, static_cast<uint64_t>(m.tip->turnStats->compactionCount));
        }
        if (m.role == TUIMessage::Role::Think) {
            h = combine(h, static_cast<uint64_t>(TUISettings::instance().tailThinkingMode()));
            const bool isTailMsg = (index + 1 == st.messages().size() && !hasStreamingToken(st));
            h                    = combine(h, isTailMsg ? 1 : 0);
            // 正在接收文本增量的行: 头部是加载动画, 预览取末行 (形态与已结束的
            // 思考行不同, 状态切换时缓存必须失效重建)
            h = combine(h, isLiveRow(st, m) ? 1ULL : 0ULL);
        }
        // Tool/Think 消息头部可能使用加载动画 (动画等级 >= High), 计入动画标志:
        // 运行期间热切换动画等级时使缓存失效重建 (静态 +/- ↔ spinner 点阵),
        // 避免缓存残留旧形态的渲染快照
        if (m.role == TUIMessage::Role::Tool || m.role == TUIMessage::Role::Think
            || m.role == TUIMessage::Role::Tip) {
            h = combine(h, runSpinner_->animationEnabled() ? 1ULL : 0ULL);
        }
        // 工具消息装饰版本: 装饰在消息创建后由插件异步推送 (tool_start 事件
        // 先建消息, 随后 update_tool_decor 到达), 消息指针不变 —— 版本号变化
        // 触发该块重建, 保证装饰内容及时上屏
        if (m.role == TUIMessage::Role::Tool) {
            const std::string callId   = m.tool ? m.tool->toolCallId : std::string{};
            const std::string toolName = m.tool ? m.tool->toolName : std::string{};
            if (const auto* d = findToolDecor(st, callId)) {
                h = combine(h, d->rev);
            }
            // 显示名是同步查表的静态信息, 注册项变化 (插件启用/禁用) 不会改缓存版本:
            // 把名字的字符计进 key, 让名字切换时该块重建
            const std::string_view nameSv
                = agentxx::plugin::toolDisplayNameFor(st.pluginRegistry.get(), callId, toolName);
            for (const char c : nameSv) {
                h = combine(h, static_cast<uint64_t>(static_cast<uint8_t>(c)));
            }
            // 结果版本按部分分开: 折叠态只看折叠内容的键, 展开态再加展开内容的键
            // (两部分各自异步写入, 互不影响)
            if (ctx_.pluginManager && m.tool) {
                const auto cache = ctx_.pluginManager->toolRenderCache();
                h                = combine(
                    h,
                    cache->rev(agentxx::plugin::ClientToolRenderRequest::keyFor(
                        callId,
                        toolName,
                        agentxx::plugin::ClientToolRenderPart::Collapsed
                    ))
                );
                if (!m.collapsed) {
                    h = combine(
                        h,
                        cache->rev(agentxx::plugin::ClientToolRenderRequest::keyFor(
                            callId,
                            toolName,
                            agentxx::plugin::ClientToolRenderPart::Expanded
                        ))
                    );
                }
            }
        }
        return h;
    }
    // ---- 生成占位提示项 (列表最后一项; 见 [genPlaceholderIndex]) ----
    if (hasGenPlaceholder(st) && index == genPlaceholderIndex(st)) {
        // 阶段与工具名进入 key (阶段推进/工具名到达时重建); 运行中头部使用
        // 加载动画, 动画等级热切换同样使缓存失效
        uint64_t h = combine(0x6707E000ull, static_cast<uint64_t>(st.genPhase));
        for (const char c : st.genToolName) {
            h = combine(h, static_cast<uint64_t>(static_cast<uint8_t>(c)));
        }
        h = combine(h, runSpinner_->animationEnabled() ? 1ULL : 0ULL);
        return h;
    }
    // ---- 流式区 ----
    if (!streamUseIncremental_) {
        // 降级路径: 单个 paragraph 项, 以 (指针, 长度, role) 作为 key 触发高度重估。
        // 折叠/展开状态计入 key: 点击切换时若 token 长度未变 (帧间无新 token),
        // 仅凭指针+长度无法使缓存失效, 渲染内容将不随点击更新
        uint64_t h = reinterpret_cast<uint64_t>(st.stream().text.get());
        h          = combine(h, st.stream().text ? st.stream().text->size() : 0);
        h          = combine(h, static_cast<uint64_t>(st.stream().role));
        h          = combine(h, std::hash<std::string>{}(st.stream().id));
        h          = combine(h, static_cast<uint64_t>(TUISettings::instance().tailThinkingMode()));
        h          = combine(h, streamThinkCollapsed(st) ? 1ULL : 0ULL);
        h          = combine(h, 0xDEAD0000ull);
        return h;
    }
    const size_t si = index - st.messages().size();
    // 头部项 (thinking 时长行): key 稳定, 帧间缓存;
    // 动画标志计入 key: 热切换动画等级时使缓存失效重建 (静态 "-" ↔ spinner 点阵)
    if (si < streamHeaderCount_) {
        uint64_t h = combine(streamGen_, 0xFACE0000ull);
        h          = combine(h, runSpinner_->animationEnabled() ? 1ULL : 0ULL);
        return h;
    }
    const size_t bi = si - streamHeaderCount_;
    if (streamRenderer_ && bi < streamRenderer_->stableBlockCount()) {
        // 稳定块: 内容不可变, key = (代次, 块序号) 稳定, LazyScrollable 缓存布局
        return combine(streamGen_, 0xC0FFEE00ull + static_cast<uint64_t>(bi));
    }
    // 尾部块: 每帧内容变化, key 随 (token 长度, 尾部起点) 变化触发重建
    uint64_t h = combine(streamGen_, 0xFEED0000ull);
    h          = combine(h, st.stream().text ? st.stream().text->size() : 0);
    h          = combine(h, streamRenderer_ ? streamRenderer_->frontierStart() : 0);
    return h;
}

size_t MessageListComponent::quickHeight(size_t index, int width) {
    const auto& st = *ctx_.frameState;
    // 未进入视口的条目高度**粗略**估算: 只服务总高度 (滚动条长度) 与吸附底部
    // 以外的定位需求, **不做任何渲染**: 不查插件语义渲染 (toolRenderCache 会加锁
    // 查缓存、必要时投递渲染请求)、不 measureItems (真渲染装饰), 也不做中断表单
    // 的 layoutForm —— 这些成本只应发生在条目真正进入视口被构建时 (布局即测量,
    // 实测值随 key 缓存)。视口内的定位只由锚点与实测高度决定, 估算偏差不影响
    // 视口内容 (只让滚动条长度暂时偏旧)。
    if (showEmptyBanner(st)) {
        return 1; // banner 为 fillViewport, 高度由 LazyScrollable 置为视口高度
    }
    // 按字节折算行数 (含中文时略有高估, 属可接受偏差; 低估更安全, 见上)
    const auto roughRows = [width](size_t bytes) {
        const auto cols = static_cast<size_t>(std::max(8, width));
        return bytes / cols + 1;
    };
    if (index < st.messages().size()) {
        const auto& msg = *st.messages()[index];
        // 注意: 所有消息分支的估算高度 = buildMessageBlock 内容行数 + 1 (尾部空行)。
        // buildMessageItem 产出 vbox({block, text("")}), 实测高度恒比内容多 1 行;
        // 若估算漏掉该空行, 不可见项 (未测量) 高度恒偏低 1 行/条, 总高度偏低
        // -> stickToBottom 滚动偏移偏小, 底部最新消息被推出视口 (整行不显示
        // 但滚动条/总高度仍存在)。此偏差还使"估算==实测"恒不成立, 每帧触发
        // corrected 重算, 浪费且无法稳定到精确总高度。
        //
        // 附件段由所有角色共用 (见 appendAttachmentList): 展开态在内容末尾额外
        // `1 + 附件数` 行; 折叠态数量画在折叠头行上, 不额外占行 (attachmentListLinesOf)
        size_t contentLines = 0;
        switch (msg.role) {
            case TUIMessage::Role::User: {
                // 展开: 正文按纯文本折行 (不解析 markdown), 按行计数即可
                // (段内换行就是硬换行); 折叠: 只有一行 (标记 + 单行预览 + 右侧附件数量)
                // 正文视觉为空且带附件时不画正文行 (与 buildMessageBlock 一致)
                const bool hasAttachments = !msg.attachments.empty();
                const bool textBlank      = agentxx::util::isVisuallyBlank(msg.text);
                if (msg.collapsed) {
                    // 正文为空且无附件时什么也不画 (保持原估算: 占位 1 行)
                    if (!textBlank || hasAttachments) {
                        contentLines = 1;
                    }
                } else {
                    if (!textBlank || !hasAttachments) {
                        contentLines = estimateLines(msg.text, width);
                    }
                }
            } break;
            case TUIMessage::Role::Event: {
                // 折叠: 仅 header 行; 展开: header + 正文
                // (事件正文是事件中心渲染的纯文本, 与 User 同一套估算)
                const bool hasBody = !agentxx::util::isVisuallyBlank(msg.text);
                contentLines = (msg.collapsed || !hasBody) ? 1 : 1 + estimateLines(msg.text, width);
            } break;
            case TUIMessage::Role::Assistant:
                // Assistant 走 renderMarkdown (cmark-gfm + DomBuilder): 段内
                // 单换行 (softbreak) 合并为空格, 按此语义估算 (estimateLines
                // 按 \n 硬换行计数, 对"多行单换行"文本严重高估 -> 顶部消息
                // 被推出视口空白, 见 estimateMarkdownLines 注释)。该函数是
                // 纯文本扫描 (不渲染), 保留其精度
                contentLines = estimateMarkdownLines(msg.text, width);
                break;
            case TUIMessage::Role::System:
                // 折叠: 仅 header 行; 展开: header + 内容
                contentLines = msg.collapsed ? 1 : 1 + estimateLines(msg.text, width);
                break;
            case TUIMessage::Role::Think:
                // 折叠: 仅 header 行; 展开: header + 内容
                // (展开内容走 renderMarkdown, 同 Assistant 用 markdown 语义估算)
                contentLines = msg.collapsed ? 1 : 1 + estimateMarkdownLines(msg.text, width);
                break;
            case TUIMessage::Role::Tip:
                // 带中断信息的提示行: 恒一行状态文本 (不可折叠)
                if (isInterruptTip(msg)) {
                    contentLines = 1;
                    break;
                }
                // 折叠: 仅 header 行
                if (msg.collapsed) {
                    contentLines = 1;
                    break;
                }
                if (hasTurnStatsTip(msg)) {
                    // 轮次统计提示: 展开为多行纯文本 (每项一行)
                    contentLines = 1 + estimateLines(turnStatsExpandedTextOf(msg), width);
                } else {
                    // 展开内容走 renderMarkdown, 同 Assistant/Think 用 markdown 语义估算
                    contentLines = 1 + estimateMarkdownLines(msg.text, width);
                }
                break;
            case TUIMessage::Role::Tool: {
                if (msg.collapsed) {
                    contentLines = 1; // header 行
                    break;
                }
                // 展开: header + 参数 + 结果 (粗略折算; 不做插件渲染查询/装饰实测,
                // 也不做参数 JSON 缩进格式化 —— 那些都留给进入视口的真实构建)
                const bool finished  = msg.tool && msg.tool->toolFinished;
                contentLines         = 1; // header
                contentLines        += roughRows(msg.text.size());
                contentLines        += finished ? roughRows(msg.tool->toolResult.size()) : 1;
            } break;
            default:
                contentLines = 1; // 未知角色按默认处理: 内容 1 行
                break;
        }
        return contentLines + attachmentListLinesOf(msg) + 1; // +1: 尾部空行
    }
    // ---- 流式区 ----
    // 生成占位提示项先判定 (判定顺序必须与 itemKey/buildItem 一致): 占位提示出现
    // 时流式区通常还未开始 (首个 token 未到达, 尾部流式项不存在), 若先走
    // 降级路径, 占位项下标会落到流式子项分支上解引空的流式文本
    if (hasGenPlaceholder(st) && index == genPlaceholderIndex(st)) {
        // 占位提示: 1 行 header + 1 行尾部空行 (与消息块一致)。上方即使是流式区
        // 末尾子项也自带尾部空行, 故无需前置空行 (见 buildGenPlaceholderItem)
        return 2;
    }
    if (!streamUseIncremental_) {
        if (st.stream().role == TUIMessage::Role::Think && streamThinkCollapsed(st)) {
            // 单行折叠流式 thinking: 1 行 header + 1 行尾部空行
            return 2;
        }
        // 降级路径: 单个子项 (think 展开态为头部行 + 整段正文) + 尾部空行。
        // 无流式 token 时按 1 行估算: 占位项已在上方返回, 走到这里的无 token
        // 分支只用于防御异常状态
        if (!st.replica.hasStream()) {
            return 1;
        }
        const size_t body   = estimateLines(*st.stream().text, width);
        const bool   header = (st.stream().role == TUIMessage::Role::Think);
        return (header ? 1 + body : body) + 1; // +1: 尾部空行
    }
    const size_t si = index - st.messages().size();
    if (si < streamHeaderCount_) {
        return 1; // thinking 头部行 (正文标题行, 其后紧接正文, 不带尾部空行)
    }
    const size_t bi = si - streamHeaderCount_;
    if (streamRenderer_) {
        if (bi < streamRenderer_->stableBlockCount()) {
            // 稳定块 + 尾部空行分隔 (与 buildStreamingStable 的 vbox{block, text("")} 对应)
            // 稳定块内容为 markdown 块 (段落 softbreak 合并语义), 同消息估算
            return 1 + estimateMarkdownLines(streamRenderer_->stableBlockSource(bi), width);
        }
        // 尾部块 (仍增长) + 尾部空行 (与 buildStreamingFrontier 的
        // vbox{block, text("")} 对应); markdown 语义估算 (softbreak 合并/围栏等), 同消息
        const auto   t = streamRenderer_->text();
        const size_t f = streamRenderer_->frontierStart();
        if (f < t.size()) {
            return std::max(static_cast<size_t>(1), estimateMarkdownLines(t.substr(f), width)) + 1;
        }
    }
    return 1; // 无渲染器的默认项 (buildStreamingFrontier 的防御分支: 1 行空项)
}

bool MessageListComponent::fillViewport(size_t index) {
    const auto& st = *ctx_.frameState;
    return index == 0 && showEmptyBanner(st);
}

void MessageListComponent::maybeRequestMoreHistory(bool scrollUp) {
    if (!scrollUp) {
        // 下滚: 正在离开窗口顶部 (顶行停在列表开头时尤其如此), 不该因为
        // "当前偏移很小" 就拉更早历史 —— 前插会把视口上方凭空填回一页
        return;
    }
    if (!ctx_.requestMoreHistory) {
        return; // 未设置历史分页回调 (如测试环境)
    }
    if (!ctx_.frameState || !ctx_.frameState->hasMoreHistory()) {
        return; // 无更早历史 (完整同步 / 已加载到会话开头)
    }
    if (scrollable_->wheelIgnored()) {
        // 分页请求在飞, 或刚恢复滚动还在忽略时间内: 本次滚轮没有生效, 不拉页
        return;
    }
    // 首帧布局前视口未测量 (高度/偏移未就绪), 不触发
    if (scrollable_->viewportHeight() <= 0) {
        return;
    }
    if (scrollable_->scrollOffset() > kHistoryPrefetchRows) {
        return; // 距窗口顶部尚远
    }
    // 执行中去重与边界校验在实现方内部完成 (historyLoading 原子判定)
    ctx_.requestMoreHistory();
}

void MessageListComponent::onHistoryTrimmed(size_t count) {
    if (count == 0) {
        return;
    }
    // 滚动列表: 并行数组头删 + 被删条目的渲染缓存立即释放 + 锚点随索引前移
    // (视口顶行仍指向同一条消息, 不需要任何偏移校正)
    scrollable_->notifyTrimmedHead(count);
    // 附件行命中区与折叠行命中区: 指向被删消息的丢弃, 其余下标前移。这些
    // 命中区在下一帧渲染重建之前仍参与点击判定, 不跟着前移会点到"下一条"消息
    trimHeadHits(
        attachmentHits_,
        count,
        [](const AttachmentHitBox& hit) {
            return hit.msgIndex;
        },
        [](AttachmentHitBox& hit, size_t index) {
            hit.msgIndex = index;
        }
    );
    trimHeadHits(
        collapsibleHits_,
        count,
        [](const CollapsibleHit& hit) {
            return hit.index;
        },
        [](CollapsibleHit& hit, size_t index) {
            hit.index = index;
        }
    );
}

size_t MessageListComponent::trimSafeHeadCount(size_t messageCount) const {
    // 锚点 = 视口顶行所在子项: 它之前的子项都在视口上方 (不可见), 可以清理。
    // 锚点落在流式/占位子项 (> 消息数) 时夹到消息数 (消息全部不可见)
    return std::min(scrollable_->anchorIndex(), messageCount);
}

LazyBuiltItem MessageListComponent::buildItem(size_t index) {
    const auto& st = *ctx_.frameState;
    if (showEmptyBanner(st)) {
        LazyBuiltItem out;
        out.element = buildBanner();
        // 启动进度行使用加载动画时不可缓存: 缓存命中的旧 Element 是静止帧快照,
        // 点阵不会随动画推进转动; 每帧重建仅此一条 banner, 成本可忽略。
        // 动画等级不足 (静态 "~") 时保持可缓存, 与原行为一致
        const bool bannerAnimating = startupSpinner_ && startupSpinner_->animationEnabled()
                                     && st.connState == ConnState::Connecting
                                     && !st.startupProgress.empty();
        // 艺术字变形动画 ("++" → 机器人图案) 播放期间同样不可缓存:
        // 缓存命中的旧 Element 停留在动画的某一帧, 不再推进
        const bool artAnimating = bannerArt_ && bannerArt_->animating();
        out.cacheable           = !bannerAnimating && !artAnimating;
        return out;
    }
    if (index < st.messages().size()) {
        return buildMessageItem(*st.messages()[index], index);
    }
    // ---- 生成占位提示项 (列表最后一项; 见 [genPlaceholderIndex]) ----
    if (hasGenPlaceholder(st) && index == genPlaceholderIndex(st)) {
        return buildGenPlaceholderItem(st);
    }
    // ---- 流式区 ----
    if (!streamUseIncremental_) {
        return buildStreamingItem(st);
    }
    const size_t si = index - st.messages().size();
    if (si < streamHeaderCount_) {
        return buildStreamingHeader();
    }
    const size_t bi = si - streamHeaderCount_;
    if (streamRenderer_ && bi < streamRenderer_->stableBlockCount()) {
        return buildStreamingStable(st, bi);
    }
    return buildStreamingFrontier(st);
}

Element MessageListComponent::buildBanner() {
    const auto& theme = *ctx_.theme;
    const auto& st    = *ctx_.frameState;

    // banner 命中表: 本次构建重新登记 (上一帧的 [重试] 按钮登记先清空,
    // 因此状态切到非 Failed 后该按钮立即失去命中区域)
    bannerHits_.beginFrame();

    // 连接状态行 (banner 下半部):
    // - Connecting: server-io 正在启动, 下方逐步显示当前正在执行的启动
    //   操作 (如"加载 MCP server: xxx"), 并提示输入将在连接完成后自动发送
    // - Failed:     连接失败提示 + 可点击的 [重试] 按钮 (命中经 bannerHits_ 登记,
    //               点击经 onRetryClick_ 回调重新发起连接)
    // - Connected:  启动完成提示 + 默认按键提示
    Element statusLine;
    switch (st.connState) {
        case ConnState::Connecting: {
            Elements els;
            els.push_back(text(tr("banner.connecting")) | color(theme.hintColor) | center);
            if (!st.startupProgress.empty()) {
                // 当前正在执行的启动步骤 (agent 线程逐步上报):
                // 动画等级 >= High 时行首 "~" 替换为 braille 旋转加载动画,
                // 等级不足时保持静态 "~" (与 runSpinner_/输入框前缀同门槛)
                if (startupSpinner_ && startupSpinner_->animationEnabled()) {
                    els.push_back(
                        hbox({
                            startupSpinner_->Render() | color(theme.accentColor),
                            text(" " + st.startupProgress) | color(theme.accentColor),
                        })
                        | center
                    );
                } else {
                    els.push_back(
                        text(fmt::format("~ {}", st.startupProgress)) | color(theme.accentColor)
                        | center
                    );
                }
            }
            statusLine = vbox(std::move(els));
            break;
        }
        case ConnState::Failed: {
            statusLine = hbox({
                filler(),
                text(fmt::format("  {}  ", tr("banner.failed"))) | color(theme.errorColor),
                bannerHits_.add(
                    text(tr("banner.retry")) | bgcolor(theme.buttonBgColor)
                        | color(theme.buttonTextColor) | bold,
                    std::string{}
                ),
                filler(),
            });
            break;
        }
        default: // Connected: 启动完成提示 + 按键提示
            statusLine = vbox({
                text(tr("banner.connected")) | color(theme.hintColor) | center,
            });
            break;
    }

    return vbox({
        filler(),
        // 艺术字 "AGENT++": 右侧 "++" 由 BannerArtComponent 逐帧给出
        // (启动阶段由两个与 AGENT 同风格的大字 "+" 变形为机器人图案, 见 banner_art.h);
        // 上下各留两行空白, 与静态艺术字的间距一致
        vbox({
            text(""),
            text(""),
            bannerArt_->Render() | bold | color(theme.accentColor),
            text(""),
            text(""),
        }) | center,
        statusLine,
        filler(),
    });
}

LazyBuiltItem MessageListComponent::buildMessageItem(const TUIMessage& msg, size_t index) {
    const int maxWidth = std::max(1, scrollable_->contentWidth());
    std::vector<std::unique_ptr<markdown::DomBuilder>> builders;
    const size_t                                       decorHitsBefore = decorHits_.size();
    const size_t attachmentHitsBefore = attachmentHits_.size();
    auto         block                = buildMessageBlock(msg, index, maxWidth, builders);
    const bool   hasDecorHits         = (decorHits_.size() > decorHitsBefore);
    const bool   hasAttachmentHits    = (attachmentHits_.size() > attachmentHitsBefore);

    LazyBuiltItem out;
    // 尾部空行 = 消息之间的固定间距。视觉为空的消息 (模型输出的零宽占位符等) 不再追加:
    // 它本身已经是一行空白, 再补一行就让相邻两条消息之间多出一整行 (看起来像
    // "消息间距突然变大")。工具/中断消息不计入 (头部与控件始终有可见内容)
    if (isBlankMessage(msg)) {
        out.element = vbox({std::move(block)});
    } else {
        out.element = vbox({std::move(block), text("")});
    }
    const size_t srcBytes = msg.text.size() + (msg.tool ? msg.tool->toolResult.size() : 0)
                            + (msg.tool ? msg.tool->toolName.size() : 0);
    // 渲染树内存估算: 由实测标定 (见 test_ftxui_text 的 "markdown render tree"
    // 用例: 929B 源 -> 32KB 存活, 约 ×35; 纯文本消息接近 ×1.4) ——
    // 紧凑文本节点 (存原文) + 自绘折行节点 (一行一个片段) 之后, 渲染树 = 每块
    // 固定开销 (节点/容器/折行结构, 约 2KB) + 源字节 × 约 24 (折行片段/样式/
    // 链接区段等)。旧实现按 ×64 折算 (与旧的逐字素/逐词渲染树相符), 现在明显
    // 偏高, 会把预算耗在虚高的估算上 (见构造函数预算注释)
    out.sourceBytes = srcBytes * 24 + 2048;
    // 带有可点击 decor 按钮的工具消息不缓存: 每帧重建以刷新 decorHits_,
    // 避免缓存命中时 reflect 持有的 Box 随 decorHits_.clear() 被释放导致 UAF,
    // 且保证每帧点击命中区域有效
    // 运行中的 Tool 消息在头部使用加载动画时同样不缓存: 缓存命中的旧 Element
    // 是静止帧快照, 点阵不会随动画推进转动; 每帧重建仅此一条消息, 成本可忽略
    // (动画等级不足时保持可缓存, 与原行为一致)
    const bool runToolAnimating = msg.role == TUIMessage::Role::Tool && msg.tool
                                  && !msg.tool->toolFinished && runSpinner_->animationEnabled();
    // 运行中的提示消息 (如正在压缩上下文) 头部同样使用加载动画, 因同一原因不可缓存
    const bool runTipAnimating = msg.role == TUIMessage::Role::Tip && msg.tip && msg.tip->running
                                 && runSpinner_->animationEnabled();
    // 正在接收文本的已定稿行 (重试后 token 继续追加到那一行): 头部是加载动画,
    // 正文走增量渲染器 (块 Element 由渲染器持有) —— 缓存命中的旧快照会过期,
    // 因此这类行不缓存
    const bool liveRow = ctx_.frameState && isLiveRow(*ctx_.frameState, msg);
    out.cacheable = !runToolAnimating && !runTipAnimating && !liveRow && !hasDecorHits
                    && !hasAttachmentHits;
    // markdown DomBuilder 生命周期与 Element 绑定
    // (Element 内 reflect 的链接 Box 指向 builder 内部容器)
    for (auto& b : builders) {
        out.attachments.push_back(std::move(b));
    }
    // 控件 Box 的生命周期与 Element 绑定:
    // 即使 decorHits_ / 附件命中区域在下一帧被清空, Reflect 所引用的 Box
    // 也由 Element 的 attachments 持有而不会被提前析构, 杜绝 UAF 悬空指针
    for (size_t i = decorHitsBefore; i < decorHits_.size(); ++i) {
        if (decorHits_[i].box) {
            out.attachments.push_back(decorHits_[i].box);
        }
    }
    for (size_t i = attachmentHitsBefore; i < attachmentHits_.size(); ++i) {
        if (attachmentHits_[i].box) {
            out.attachments.push_back(attachmentHits_[i].box);
        }
    }
    return out;
}

LazyBuiltItem MessageListComponent::buildStreamingItem(const TUIRenderState& st) {
    // 降级路径 (动画等级不足, 未启用增量渲染): 整段 paragraph 单子项
    // (同样自带尾部空行, 与消息块/增量稳定块统一)
    const auto& theme = *ctx_.theme;

    LazyBuiltItem out;
    out.cacheable   = false;
    out.sourceBytes = st.stream().text ? st.stream().text->size() : 0;

    const auto& streamText  = *st.stream().text;
    const auto& streamThink = st.stream().think;
    Element     block;
    if (st.stream().role == TUIMessage::Role::Think) {
        // 流式输出期间不显示耗时: 耗时由 agent 端写在定稿行上 (本端只是预览),
        // 因此这里不渲染任何时长文本

        // 折叠态 (SingleLine 设置或用户点击折叠): 单行 header + 末尾截取预览;
        // 展开态: "- " + 角色标签 header + 全文多行渲染 (标签随界面语言切换)。
        // 两种形态均支持点击切换 (见 OnRender 流式区命中登记)
        // 头部前缀 = 1 列折叠标记/加载动画 + 角色标签 (两侧空格由这里添加)
        const std::string roleLabel = fmt::format(" {} ", tr("msg.roleThink"));
        if (streamThinkCollapsed(st)) {
            Elements header;
            // 流式输出中的 think 恒为运行态: 动画等级 >= High 时用加载动画替代 "+"
            header.push_back(runningHeaderMark(false) | color(theme.thinkingColor));
            header.push_back(text(roleLabel) | color(theme.thinkingColor));
            // 前缀显示列数 (按实际标签宽度计, 宽字符占 2 列): 供预览宽度预算使用
            int prefixCols = 1 + static_cast<int>(markdown::utf8_display_width(roleLabel));
            if (!streamText.empty()) {
                // 预览自适应宽度: 内容区剩余列数与用户设置截取长度取较小值
                const int budget
                    = collapsedPreviewBudget(std::max(1, scrollable_->contentWidth()), prefixCols);
                const size_t previewLen = budget > 0 ? static_cast<size_t>(budget) : prefixCols;
                header.push_back(
                    text(tailLinePreview(lastNonBlankLine(streamText), previewLen))
                    | color(theme.thinkingColor) | theme.dim() | xflex_shrink
                );
            } else if (streamThink && streamThink->reasoningTokens > 0) {
                header.push_back(
                    text(trf("think.encryptedTokens", streamThink->reasoningTokens))
                    | color(theme.thinkingColor) | theme.dim() | xflex_shrink
                );
            } else if (streamThink && streamThink->isEncrypted) {
                header.push_back(
                    text(tr("think.encrypted")) | color(theme.thinkingColor) | theme.dim()
                    | xflex_shrink
                );
            }
            block = hbox(std::move(header));
        } else {
            Elements lines;
            Elements header;
            // 流式输出中的 think 恒为运行态: 动画等级 >= High 时用加载动画替代 "-"
            header.push_back(runningHeaderMark(true) | color(theme.thinkingColor));
            header.push_back(text(roleLabel) | color(theme.thinkingColor));
            lines.push_back(hbox(std::move(header)));
            lines.push_back(paragraph(streamText) | color(theme.thinkingColor));
            block = vbox(std::move(lines));
        }
    } else {
        block = paragraph(streamText) | color(theme.normalColor);
    }
    // 尾部空行: 列表内所有子项 (消息块、增量稳定块、流式区末尾项) 都自带尾部
    // 空行, 因此占位提示/后续内容直接接排, 无需判断"上方是哪类子项"
    out.element = vbox({std::move(block), text("")});
    return out;
}

LazyBuiltItem MessageListComponent::buildGenPlaceholderItem(const TUIRenderState& st) {
    using Phase          = agentxx::agent::WireDelta::GenPhase;
    const auto& theme    = *ctx_.theme;
    const bool  toolCall = (st.genPhase == Phase::ToolCall);
    const auto  c        = toolCall ? theme.toolColor : theme.thinkingColor;

    // 单行占位项: 折叠标记 (生成中恒为运行态) + 角色标签 + 阶段说明 (工具调用阶段
    // 附带已解析出的工具名)。首个正文/思考 token 或工具消息到达后由 client 线程
    // 清除占位 (见 TUIRenderState::genPhase 注释), 位置由真实内容接替
    //
    // 工具调用阶段的格式与工具行同一套写法: `{符号} [工具] <名字> · 正在调用工具...`
    // (工具名还没解析出来时不画 " · "); 它是单行提示, 没有折叠/展开状态与命中区
    Elements   header;
    const bool animMark = runSpinner_->animationEnabled();
    header.push_back((animMark ? runningHeaderMark(true) : text("-")) | color(c));
    // 角色标签两侧的空格由这里添加 (翻译表条目本身不带空格)
    header.push_back(
        text(fmt::format(" {} ", toolCall ? tr("msg.roleTool") : tr("msg.roleThink"))) | color(c)
    );
    const std::string toolDisplayName
        = toolCall ? genPlaceholderToolDisplayName(st) : std::string{};
    if (toolCall && !toolDisplayName.empty()) {
        // 工具名按正常工具消息的同一套规则换成显示名 (如 agentxx_filesystem_read
        // -> "Read"): 名字是注册时确定的静态信息, 同步可读
        header.push_back(text(toolDisplayName) | color(theme.accentColor) | bold);
        header.push_back(text(" · ") | color(c) | theme.dim());
    }
    header.push_back(
        text(tr(toolCall ? "msg.genToolCalling" : "msg.genWaiting")) | color(c) | theme.dim()
        | xflex_shrink
    );

    Elements rows;
    rows.push_back(hbox(std::move(header)));
    rows.push_back(text("")); // 尾部空行 (与消息块一致, 见 quickHeight 的高度说明)

    LazyBuiltItem out;
    out.element = vbox(std::move(rows));
    // 使用加载动画时不可缓存 (每帧重建刷新点阵帧); 静态标识时保持可缓存
    out.cacheable   = !animMark;
    out.sourceBytes = 0;
    return out;
}

std::string MessageListComponent::toolDisplayNameOf(
    const TUIRenderState& st,
    std::string_view      toolName
) const {
    if (toolName.empty()) {
        return {};
    }
    // 只按工具名查注册表 (无 tool_call_id: 没有实例级装饰): 名字在注册时确定,
    // 同步读得到, 不需要投递渲染请求, 也没有"未就绪"状态
    const auto name = agentxx::plugin::toolDisplayNameFor(st.pluginRegistry.get(), {}, toolName);
    return name.empty() ? std::string{toolName} : std::string{name};
}

std::string MessageListComponent::genPlaceholderToolDisplayName(const TUIRenderState& st) const {
    if (st.genToolName.empty()) {
        return {};
    }
    // 只按工具名换显示名 (参数还没接收完): 未命中注册表时回退原始工具名
    return toolDisplayNameOf(st, st.genToolName);
}

LazyBuiltItem MessageListComponent::buildStreamingHeader() {
    // thinking 头部项: "[Think] <时长>" 单行 (角色标签随界面语言切换)
    const auto& theme = *ctx_.theme;
    Elements    header;
    // 流式输出中的 think 恒为运行态: 动画等级 >= High 时用加载动画替代 "-"。
    // 此时该项不可缓存 —— 缓存命中的旧 Element 是静止帧快照, 点阵不会转动;
    // 不可缓存项由 LazyScrollable 每帧重建, spinner 帧随动画推进刷新
    const bool animMark = runSpinner_->animationEnabled();
    header.push_back((animMark ? runningHeaderMark(true) : text("-")) | color(theme.thinkingColor));
    header.push_back(
        text(fmt::format(" {} ", tr("msg.roleThink"))) | color(theme.thinkingColor)
    );
    // 流式输出期间不显示耗时 (同 buildStreamingItem): 耗时由 agent 端写在定稿行上
    LazyBuiltItem out;
    out.element = hbox(std::move(header));
    // 使用加载动画时不可缓存 (每帧重建刷新点阵帧); 静态标识时保持可缓存
    out.cacheable   = !animMark;
    out.sourceBytes = 0;
    return out;
}

LazyBuiltItem MessageListComponent::buildStreamingStable(const TUIRenderState& st, size_t bi) {
    // 已闭合顶层块: 构建一次后由 LazyScrollable 缓存 (key 稳定, 仅可见项被布局)
    const auto&        theme    = *ctx_.theme;
    const int          maxWidth = std::max(1, scrollable_->contentWidth());
    const bool         thinking = (st.stream().role == TUIMessage::Role::Think);
    const ftxui::Color c        = thinking ? theme.thinkingColor : theme.normalColor;

    LazyBuiltItem out;
    out.cacheable = true;
    if (streamRenderer_) {
        out.element = vbox({
            streamRenderer_->stableBlockElement(bi, theme.markdownTheme, maxWidth) | color(c),
            text(""), // 块间空行分隔 (与整篇解析一致)
        });
        // 渲染树估算: 同 buildMessageItem (实测标定的"固定 + 线性"模型)
        out.sourceBytes = streamRenderer_->stableBlockSource(bi).size() * 24 + 2048;
    } else {
        out.element = text("");
    }
    return out;
}

LazyBuiltItem MessageListComponent::buildStreamingFrontier(const TUIRenderState& st) {
    // 尾部 (仍增长) 块: 每帧重建
    const auto&        theme    = *ctx_.theme;
    const int          maxWidth = std::max(1, scrollable_->contentWidth());
    const bool         thinking = (st.stream().role == TUIMessage::Role::Think);
    const ftxui::Color c        = thinking ? theme.thinkingColor : theme.normalColor;

    LazyBuiltItem out;
    out.cacheable   = false;
    out.sourceBytes = st.stream().text ? st.stream().text->size() : 0;
    if (streamRenderer_) {
        std::unique_ptr<markdown::DomBuilder> fb;
        auto el = streamRenderer_->renderFrontier(theme.markdownTheme, maxWidth, fb);
        if (fb) {
            out.attachments.push_back(std::move(fb));
        }
        if (!el) {
            el = text("");
        }
        // 尾部空行: 与消息块/增量稳定块一致 (见 quickHeight 的高度说明)。
        // 有此空行后, 紧跟其后的占位提示/后续内容直接接排即可, 不再需要判断
        // "上方是哪类子项"
        out.element = vbox({el | color(c), text("")});
    } else {
        // 防御分支 (无渲染器): 1 行空项, 与 quickHeight 的估算一致
        out.element = text("");
    }
    return out;
}

void MessageListComponent::syncStream(const TUIRenderState& st) {
    streamUseIncremental_ = false;
    streamHeaderCount_    = 0;

    if (!hasStreamingToken(st)) {
        // 流式结束: 释放渲染器缓存 (OnRender 也会在无 token 时重置)
        if (streamRenderer_ && !streamRenderer_->text().empty()) {
            streamRenderer_->reset();
            ++streamGen_;
        }
        streamFedLen_ = 0;
        // 下一流强制全部重建 (防御: 即使 id 比较失手, 此处也能保证渲染器不与新流串用)
        streamId_.clear();
        // 流结束: 清除流式折叠的用户点击覆盖态 (已提交的 Think 消息由
        // msg.collapsed 管理 —— 手动展开过的流已在提交时写入磁盘为展开),
        // 下一次思考回到设置模式的默认展示
        clearStreamThinkOverride();
        return;
    }

    // 末尾思考折叠展示时 (SingleLine 设置或用户点击折叠): 不启用增量多行渲染,
    // 走 buildStreamingItem 单行折叠子项; 点击展开后恢复增量路径 —— 折叠期间
    // 不 feed 渲染器、不更新 fedLen/epoch, 恢复后按 fedLen 补齐缺失增量即可
    // (与下方动画降级路径的恢复语义一致)
    if (st.stream().role == TUIMessage::Role::Think && streamThinkCollapsed(st)) {
        return;
    }

    // 增量渲染仅在动画等级满足时启用; 否则降级为整段 paragraph 单子项。
    // 降级期间不 feed 渲染器、不更新 fedLen/epoch —— renderer 内容与 fedLen
    // 的一致性保持 (renderer text == token[0..fedLen)), 恢复增量后按 fedLen
    // 追加缺失的增量即可, 无需重建 (与"新流"路径区分)。
    const bool inc = (st.stream().role == TUIMessage::Role::Think)
                         ? TUISettings::instance().isAnimationEnabled(AnimationLevel::Ultra)
                         : TUISettings::instance().isAnimationEnabled(AnimationLevel::Low);
    if (!inc) {
        return;
    }
    streamUseIncremental_ = true;
    streamHeaderCount_    = (st.stream().role == TUIMessage::Role::Think) ? 1 : 0;

    if (!streamRenderer_) {
        streamRenderer_ = std::make_unique<markdown::IncrementalRenderer>();
    }
    const auto& tok = *st.stream().text;
    if (st.stream().id != streamId_) {
        // 新流 (id 变化): 重建渲染器并整段 feed。
        // 判定依据: 每段流在 agent 端有自己的消息 id (stream_begin 下发),
        // 同一段内的 token 只会追加, 故 id 相同即"同一流", 无需再对整段累积
        // 文本做前缀比较
        //
        // 注意: 此处不得清除用户的点击折叠覆盖态 —— 折叠展示期间不更新
        // streamId_ (见上方提前 return), 用户点击展开后首个渲染帧必然
        // 走到本分支, 若在此重置覆盖态, 展开会在下一帧被撤销 (表现为点击
        // 展开闪一下又折回, 需再点一次)。覆盖态的生命周期由 client 线程
        // 管理: 定稿行到达与新流开始时重置 (见 onDelta)
        streamRenderer_->reset();
        ++streamGen_;
        streamId_ = st.stream().id;
        if (!tok.empty()) {
            streamRenderer_->append(tok);
        }
        streamFedLen_ = tok.size();
    } else if (tok.size() > streamFedLen_) {
        // 同一流: 仅 feed 新增字节 (fedLen 不变量: renderer text == token[0..fedLen))
        streamRenderer_->append(std::string_view(tok).substr(streamFedLen_));
        streamFedLen_ = tok.size();
    }
}

// ---------------------------------------------------------------------------
// 消息块构建
// ---------------------------------------------------------------------------

void MessageListComponent::appendAttachmentList(
    Elements&         out,
    const TUIMessage& msg,
    size_t            msgIndex
) {
    if (msg.attachments.empty()) {
        return;
    }
    const auto& theme = *ctx_.theme;
    // 首行: 数量 + 点击说明 (各行的点击区在下方逐个登记)
    Elements header;
    header.push_back(text("|- ") | color(theme.accentColor) | bold);
    header.push_back(
        text(attachmentCountText(msg.attachments.size())) | color(theme.accentColor) | bold
    );
    header.push_back(text(tr("msg.attachOpen")) | theme.dim() | bold);
    out.push_back(hbox(std::move(header)));

    // 每条附件一行 (只展示元信息, 不展示 Base64 数据): 类型 + 文件名 + 大小,
    // 行命中后在文件管理器中定位该文件
    for (size_t ai = 0; ai < msg.attachments.size(); ++ai) {
        const auto&      att = msg.attachments[ai];
        AttachmentHitBox hit;
        hit.msgIndex = msgIndex;
        hit.attIndex = ai;
        hit.box      = std::make_shared<Box>();
        attachmentHits_.push_back(std::move(hit));
        auto       boxPtr  = attachmentHits_.back().box;
        const auto iconKey = att.type == agentxx::agent::MediaType::Image   ? "msg.attachImage"
                             : att.type == agentxx::agent::MediaType::Audio ? "msg.attachAudio"
                                                                            : "msg.attachVideo";
        Elements   row;
        row.push_back(text("|- ") | color(theme.accentColor));
        row.push_back(
            text(fmt::format("{}: {}", tr(iconKey), att.displayName)) | color(theme.accentColor)
        );
        if (const std::string sizeText = attachmentSizeText(att.sizeBytes); !sizeText.empty()) {
            row.push_back(text(" " + sizeText) | color(theme.hintColor));
        }
        out.push_back(hbox(std::move(row)) | theme.dim() | reflect(*boxPtr));
    }
}

markdown::IncrementalRenderer*
    MessageListComponent::liveRowStream(const TUIRenderState& st, const TUIMessage& msg) {
    if (!isLiveRow(st, msg)) {
        return nullptr;
    }
    if (!liveRowRenderer_) {
        liveRowRenderer_ = std::make_unique<markdown::IncrementalRenderer>();
    }
    if (liveRowRendererId_ != msg.id) {
        // 换了一行: 整段重喂
        liveRowRenderer_->reset();
        liveRowRendererId_ = msg.id;
        liveRowFedLen_     = 0;
    }
    if (msg.text.size() < liveRowFedLen_) {
        // 文本变短: 这一行被整条覆盖过, 已喂内容作废, 重新喂
        liveRowRenderer_->reset();
        liveRowFedLen_ = 0;
    }
    if (msg.text.size() > liveRowFedLen_) {
        liveRowRenderer_->append(std::string_view{msg.text}.substr(liveRowFedLen_));
        liveRowFedLen_ = msg.text.size();
    }
    return liveRowRenderer_.get();
}

Element MessageListComponent::renderRowMarkdown(
    const TUIMessage&                                   msg,
    Color                                               rowColor,
    int                                                 maxWidth,
    std::vector<std::unique_ptr<markdown::DomBuilder>>& mdBuilders
) {
    const auto& theme = *ctx_.theme;
    if (msg.text.empty()) {
        return text("");
    }
    if (auto* inc = liveRowStream(*ctx_.frameState, msg); inc != nullptr) {
        // 增量渲染: 已闭合的块直接用缓存的 Element (只建一次), 末尾仍在增长的
        // 块每帧重建一块
        Elements parts;
        for (size_t i = 0; i < inc->stableBlockCount(); ++i) {
            parts.push_back(inc->stableBlockElement(i, theme.markdownTheme, maxWidth));
        }
        std::unique_ptr<markdown::DomBuilder> frontierBuilder;
        if (auto frontier = inc->renderFrontier(theme.markdownTheme, maxWidth, frontierBuilder);
            frontier) {
            parts.push_back(std::move(frontier));
        }
        if (frontierBuilder) {
            mdBuilders.push_back(std::move(frontierBuilder));
        }
        Elements rows;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i > 0) {
                rows.push_back(text("")); // 块间空行 (与整篇解析一致)
            }
            rows.push_back(std::move(parts[i]) | color(rowColor));
        }
        if (rows.empty()) {
            return text("");
        }
        return vbox(std::move(rows));
    }
    auto [el, builder] = renderMarkdown(msg.text, rowColor, theme.markdownTheme, maxWidth);
    if (builder) {
        mdBuilders.push_back(std::move(builder));
    }
    return el;
}

Element MessageListComponent::buildMessageBlock(
    const TUIMessage&                                   msg,
    size_t                                              msgIndex,
    int                                                 maxWidth,
    std::vector<std::unique_ptr<markdown::DomBuilder>>& mdBuilders
) {
    const auto& theme = *ctx_.theme;

    switch (msg.role) {
        case TUIMessage::Role::User: {
            // 内容超宽时 xflex_shrink 使段落吸收剩余宽度换行/裁剪,
            // 避免 hbox 按比例压缩开头标记 (见 ftxui box_helper::ComputeShrinkHard)
            Elements userElements;

            // 可折叠: 开头标记 `-` (展开) / `+` (折叠, 后接单行预览)
            // 正文按纯文本折行渲染 (不解析 markdown): 单节点包含整段文本,
            // 折行结果按宽度缓存 (见 markdown::FlowText)
            const bool expanded       = !msg.collapsed;
            const bool textBlank      = agentxx::util::isVisuallyBlank(msg.text);
            const bool hasAttachments = !msg.attachments.empty();
            if (expanded) {
                // 正文为空且带附件时不再画一个只有标记的空行 (附件列表自己占行)
                if (!textBlank || !hasAttachments) {
                    userElements.push_back(hbox({
                        text("- ") | color(theme.userColor),
                        renderPlainText(msg.text, theme.userColor),
                    }));
                }
                appendAttachmentList(userElements, msg, msgIndex);
            } else {
                // 折叠态: 标记 + 单行预览 (弱化), 宽度按内容区剩余列数自适应;
                // 有附件时把数量推到本行最右侧 (折叠行只有一行, 右侧即列表项最右)
                const std::string countText = attachmentCountTextOf(msg);
                if (!textBlank || !countText.empty()) {
                    Elements row;
                    row.push_back(text("+ ") | color(theme.userColor));
                    if (!textBlank) {
                        // 预览预算扣除标记与右侧附件数量 (含 1 列间隔)
                        const int   prefixCols = 2 + attachmentCountColumnsOf(msg);
                        const int   budget     = collapsedPreviewBudget(maxWidth, prefixCols);
                        std::string preview = oneLinePreview(msg.text, static_cast<size_t>(budget));
                        if (!preview.empty()) {
                            row.push_back(
                                text(std::move(preview)) | color(theme.userColor) | xflex_shrink
                            );
                        }
                    }
                    appendAttachmentCount(row, msg, theme);
                    userElements.push_back(hbox(std::move(row)));
                }
            }
            return vbox(std::move(userElements));
        }
        case TUIMessage::Role::Event: {
            // 事件中心投递的输入 (正文是事件中心渲染好的 `[Event]` / `[Info]` / `[Content]`
            // 三段文本, 通常很长): 头部与工具消息同一套折叠头 (标记 + 角色前缀 + 事件名),
            // 默认折叠; 折叠态其后接 " · " 与内容预览, 展开态下一行显示全文。
            // 事件名取结构化来源字段, 不解析正文 (预览取正文的 `[Content]` 段,
            // 见 eventContentPreview)
            const bool        expanded  = !msg.collapsed;
            const auto        eventName = agentxx::agent::eventNameOfInputSource(msg.source);
            const std::string prefix    = fmt::format(" {} ", tr("msg.eventPrefix"));
            const bool        hasBody   = !agentxx::util::isVisuallyBlank(msg.text);
            Elements          lines;
            Elements          header;
            // 标记与角色前缀用高亮色: 一眼认出这是事件输入而不是普通用户消息
            header.push_back(text(expanded ? "-" : "+") | color(theme.accentColor));
            header.push_back(text(prefix) | color(theme.accentColor));
            // 事件名: 折叠态弱化 (与工具名同一规则), 展开态保持高亮
            if (expanded) {
                header.push_back(text(eventName) | color(theme.accentColor));
            } else {
                header.push_back(text(eventName) | color(theme.accentColor) | theme.dim());
            }
            if (!expanded) {
                // 预览自适应内容区剩余列宽 (前缀 = 标记 1 列 + 角色前缀 + 事件名
                // + 分隔符 " · " + 右侧附件数量)
                std::string_view sep = " · ";
                const int prefixCols = 1 + static_cast<int>(markdown::utf8_display_width(prefix))
                                       + static_cast<int>(markdown::utf8_display_width(eventName))
                                       + static_cast<int>(markdown::utf8_display_width(sep))
                                       + attachmentCountColumnsOf(msg);
                const int   budget  = collapsedPreviewBudget(maxWidth, prefixCols);
                std::string preview = eventContentPreview(msg.text, static_cast<size_t>(budget));
                if (!preview.empty()) {
                    header.push_back(text(sep) | color(theme.toolColor) | theme.dim());
                    header.push_back(
                        text(std::move(preview)) | color(theme.toolColor) | theme.dim()
                        | xflex_shrink
                    );
                }
                // 带附件时的数量贴在本行最右侧 (列表只在展开态画)
                appendAttachmentCount(header, msg, theme);
            }
            lines.push_back(hbox(std::move(header)));
            if (expanded) {
                if (hasBody) {
                    // 正文保留硬换行 (事件文本是逐行的分段内容), 配色同工具消息
                    lines.push_back(renderPlainText(msg.text, theme.toolColor));
                }
                appendAttachmentList(lines, msg, msgIndex);
            }
            return vbox(std::move(lines));
        }
        case TUIMessage::Role::Assistant: {
            auto el = renderRowMarkdown(msg, theme.assistantColor, maxWidth, mdBuilders);
            if (msg.attachments.empty()) {
                return el;
            }
            // Assistant 不可折叠: 带附件时总是把列表放在消息末尾
            Elements lines;
            lines.push_back(std::move(el));
            appendAttachmentList(lines, msg, msgIndex);
            return vbox(std::move(lines));
        }
        case TUIMessage::Role::System: {
            ftxui::Color tipColor = theme.systemColor;
            // 可折叠: header 行带 +/- 折叠标记与单行预览 (折叠态), 展开态显示全文
            // (与 Think 消息同一折叠模式; 默认折叠见创建处 makeText / onDelta)
            // 角色标签随界面语言切换 (见 tui_i18n.h); 两侧空格由这里添加
            const std::string roleLabel = fmt::format(" {} ", tr("msg.roleSystem"));
            const bool        expanded  = !msg.collapsed;
            Elements          lines;
            Elements          header;
            header.push_back(text(expanded ? "-" : "+") | color(tipColor));
            header.push_back(text(roleLabel) | color(tipColor));
            if (!expanded) {
                // 预览自适应宽度: 按内容区剩余列数截断 (宽字符按 2 列计),
                // 不再固定 60 字符; 超出部分仍由 xflex_shrink 右缘裁剪处理
                const int prefixCols = 1 + static_cast<int>(markdown::utf8_display_width(roleLabel))
                                       + attachmentCountColumnsOf(msg);
                const int budget = collapsedPreviewBudget(maxWidth, prefixCols);
                header.push_back(
                    text(oneLinePreview(msg.text, static_cast<size_t>(budget))) | color(tipColor)
                    | theme.dim() | xflex_shrink
                );
                appendAttachmentCount(header, msg, theme);
            }
            lines.push_back(hbox(std::move(header)));
            if (expanded) {
                lines.push_back(paragraph(msg.text) | color(tipColor));
                appendAttachmentList(lines, msg, msgIndex);
            }
            return vbox(std::move(lines));
        }
        case TUIMessage::Role::Tip: {
            // 带中断信息的提示行: 只提示中断的当前状态, 不可点击、不折叠
            // (来源: 中断建立时服务端往源会话展示历史写的提示消息)
            if (isInterruptTip(msg)) {
                const auto& intr       = *msg.tip->interrupt;
                ftxui::Color stateColor = theme.thinkingColor;
                std::string statusText;
                switch (intr.status) {
                    case TUIMessage::TipInterruptStatus::Pending:
                        statusText = intr.handle.empty()
                                         ? std::string{trf("interrupt.tipPendingNode", intr.node)}
                                         : std::string{trf(
                                               "interrupt.tipPending",
                                               intr.node,
                                               intr.handle
                                           )};
                        break;
                    case TUIMessage::TipInterruptStatus::Handled:
                        stateColor = theme.accentColor;
                        statusText = intr.resultText.empty()
                                         ? std::string{tr("interrupt.tipHandledEmpty")}
                                         : std::string{trf("interrupt.tipHandled", intr.resultText)};
                        break;
                    case TUIMessage::TipInterruptStatus::Canceled:
                        stateColor = theme.errorColor;
                        statusText = tr("interrupt.tipCanceled");
                        break;
                    case TUIMessage::TipInterruptStatus::Timeout:
                        stateColor = theme.errorColor;
                        statusText = tr("interrupt.tipTimeout");
                        break;
                    case TUIMessage::TipInterruptStatus::Invalid:
                    default:
                        stateColor = theme.errorColor;
                        statusText = tr("interrupt.tipInvalid");
                        break;
                }
                Elements line;
                line.push_back(text("!") | color(stateColor) | bold);
                line.push_back(
                    text(fmt::format("{} ", tr("interrupt.header"))) | color(stateColor)
                );
                line.push_back(text(statusText) | color(stateColor) | theme.dim() | xflex_shrink);
                return vbox({hbox(std::move(line))});
            }
            // 提示消息: 折叠标记、级别标签与正文都按提示级别着色
            // (Info = hint, Warning = thinking, Error = error; 标签随界面语言切换),
            // 折叠态的单行预览再叠加 dim 弱化, 展开态全文保持原色
            ftxui::Color     levelColor = theme.hintColor;
            std::string_view levelKey   = "";
            const auto       tipLevel   = msg.tip ? msg.tip->tipLevel : TUIMessage::TipLevel::Info;
            switch (tipLevel) {
                case TUIMessage::TipLevel::Warning:
                    levelColor = theme.thinkingColor;
                    levelKey   = "msg.tipLevelWarn";
                    break;
                case TUIMessage::TipLevel::Error:
                    levelColor = theme.errorColor;
                    levelKey   = "msg.tipLevelError";
                    break;
                case TUIMessage::TipLevel::Info:
                    // 不增加提示
                    // levelKey = "msg.tipLevelInfo";
                    break;
            }
            // 正文颜色: 同级别色 (展开态直接用它; 折叠态再叠加 dim)
            const ftxui::Color contentColor = levelColor;
            // 头部前缀 " [Tip] " / " [Tip] Warn " (级别为空时不留多余空格;
            // 级别文本随语言切换; 行首空格由这里添加)。井号分隔符已去掉
            // (旧格式 " [Tip] # {}")
            std::string prefix = fmt::format(" {}", trf("msg.tipPrefix", tr(levelKey)));
            while (!prefix.empty() && prefix.back() == ' ') {
                prefix.pop_back();
            }
            prefix.push_back(' ');
            // 可折叠: header 行带 +/- 折叠标记与单行预览 (折叠态), 展开态显示全文
            // (与 Think 消息同一折叠模式; 默认折叠见创建处 makeText / onDelta)
            const bool expanded = !msg.collapsed;
            Elements   lines;
            Elements   header;
            // 运行中的提示 (如正在压缩上下文): 折叠标记处显示加载动画;
            // 动画等级不足或工作已结束时仍是静态 +/- 标记 (见 runningHeaderMark)
            if (msg.tip && msg.tip->running) {
                header.push_back(runningHeaderMark(expanded) | color(levelColor));
            } else {
                header.push_back(text(expanded ? "-" : "+") | color(levelColor));
            }
            header.push_back(text(prefix) | color(levelColor));
            if (!expanded) {
                // 同 System: 预览自适应内容区剩余列宽, 超宽时右缘裁剪处理
                // 前缀列数 = 折叠标记 (1 列) + 头部前缀 + 分隔符 ("· ")
                // + 右侧附件数量 (带附件时)
                // 折叠态的分隔符与预览同属正文区, 一并叠加 dim
                std::string_view sep = "· ";
                int prefixCols       = 1 + static_cast<int>(markdown::utf8_display_width(prefix))
                                 + static_cast<int>(markdown::utf8_display_width(sep))
                                 + attachmentCountColumnsOf(msg);
                header.push_back(text(sep) | color(contentColor) | theme.dim());
                const int         budget      = collapsedPreviewBudget(maxWidth, prefixCols);
                const std::string previewText = hasTurnStatsTip(msg) ? turnStatsSummaryOf(msg)
                                                                    : msg.text;
                header.push_back(
                    text(oneLinePreview(previewText, static_cast<size_t>(budget)))
                    | color(contentColor) | theme.dim() | xflex_shrink
                );
                appendAttachmentCount(header, msg, theme);
            }
            lines.push_back(hbox(std::move(header)));
            if (expanded) {
                if (hasTurnStatsTip(msg)) {
                    // 轮次统计提示: 展开为多行纯文本, 每项一行 (模型/速度/耗时/时间、
                    // 本轮 token 用量与缓存命中率、上下文压缩次数)
                    lines.push_back(renderPlainText(turnStatsExpandedTextOf(msg), contentColor));
                } else {
                    // 展开态正文按 markdown 渲染 (与 Assistant/Think 同一套实现):
                    // 压缩提示的 `[Result]` 段就是摘要原文, 里面常有标题/列表/代码块
                    auto [el, builder]
                        = renderMarkdown(msg.text, contentColor, theme.markdownTheme, maxWidth);
                    if (builder) {
                        mdBuilders.push_back(std::move(builder));
                    }
                    lines.push_back(std::move(el));
                }
                appendAttachmentList(lines, msg, msgIndex);
            }
            return vbox(std::move(lines));
        }
        case TUIMessage::Role::Think: {
            const bool  expanded = !msg.collapsed;
            const auto& st       = *ctx_.frameState;
            // 正在接收文本增量的行 (流式段定稿后 token 继续追加到它): 头部沿用
            // 加载动画, 也不显示耗时 (本次输出还没完, 耗时定稿后才有最终值)
            const bool  live = isLiveRow(st, msg);
            Elements    lines;
            Elements    header;
            // 角色标签两侧的空格由这里添加 (翻译表条目本身不带空格)
            const std::string roleLabel = fmt::format(" {} ", tr("msg.roleThink"));
            // 时长文本先计算, 供头部渲染与预览列宽预算共用
            std::string durationText;
            if (msg.durationMs > 0 && !live) {
                durationText = utilxx_base::formatDurationMilliseconds(msg.durationMs);
            }
            header.push_back(
                (live ? runningHeaderMark(expanded) : text(expanded ? "-" : "+"))
                | color(theme.thinkingColor)
            );
            header.push_back(text(roleLabel) | color(theme.thinkingColor));
            if (!durationText.empty()) {
                header.push_back(text(durationText) | color(theme.thinkingColor));
                header.push_back(text(" "));
            }
            if (!expanded) {
                // 预览自适应宽度: 前缀列数 = 折叠标记 (1 列) + 角色标签 + 时长 + 空格
                // + 右侧附件数量 (标签随语言切换, 按实际显示宽度计, 不按英文宽度写死)
                int prefixCols
                    = 1 + static_cast<int>(markdown::utf8_display_width(roleLabel))
                      + attachmentCountColumnsOf(msg);
                if (!durationText.empty()) {
                    prefixCols += static_cast<int>(markdown::utf8_display_width(durationText)) + 1;
                }
                const int   budget = collapsedPreviewBudget(maxWidth, prefixCols);
                std::string previewText;
                if (!msg.text.empty()) {
                    const bool isTailMsg
                        = (msgIndex + 1 == st.messages().size() && !hasStreamingToken(st));
                    // 末行预览: 末尾的思考行 (按设置)、或正在接收文本增量的行 ——
                    // 后者的文字还在往后长, 预览跟末行才能看出输出在进行
                    const bool wantTailLine
                        = live
                          || (isTailMsg
                              && TUISettings::instance().tailThinkingMode()
                                     == TailThinkingMode::SingleLine);
                    if (wantTailLine) {
                        previewText = tailLinePreview(
                            lastNonBlankLine(msg.text),
                            static_cast<size_t>(budget)
                        );
                    } else {
                        previewText = oneLinePreview(msg.text, static_cast<size_t>(budget));
                    }
                } else if (msg.think && msg.think->reasoningTokens > 0) {
                    previewText = trf("think.encryptedTokens", msg.think->reasoningTokens);
                } else if (msg.think && msg.think->isEncrypted) {
                    previewText = std::string(tr("think.encrypted"));
                }
                if (!previewText.empty()) {
                    header.push_back(
                        text(std::move(previewText)) | color(theme.thinkingColor) | theme.dim()
                        | xflex_shrink
                    );
                }
                appendAttachmentCount(header, msg, theme);
            }
            lines.push_back(hbox(std::move(header)));
            if (expanded) {
                if (!msg.text.empty()) {
                    lines.push_back(
                        renderRowMarkdown(msg, theme.thinkingColor, maxWidth, mdBuilders)
                    );
                } else {
                    std::string infoText;
                    if (msg.think && msg.think->reasoningTokens > 0) {
                        infoText = trf("think.encryptedTokens", msg.think->reasoningTokens);
                    } else if (msg.think && msg.think->isEncrypted) {
                        infoText = std::string(tr("think.encrypted"));
                    }
                    if (!infoText.empty()) {
                        lines.push_back(
                            text(std::move(infoText)) | color(theme.thinkingColor) | theme.dim()
                        );
                    }
                }
                appendAttachmentList(lines, msg, msgIndex);
            }
            return vbox(std::move(lines));
        }
        case TUIMessage::Role::Tool: {
            // 防御: 类型不变量下 tool 应非空 (fromJson/构造均保证), 缺失时跳过渲染
            if (!msg.tool) {
                return text("");
            }
            const bool expanded = !msg.collapsed;
            const bool finished = msg.tool && msg.tool->toolFinished;
            const auto visual   = finished ? toolVisualOf(msg) : ToolVisual::Normal;
            const bool isError  = visual == ToolVisual::Error;

            // 角色标签两侧的空格由这里添加 (翻译表条目本身不带空格)
            const std::string roleLabel = fmt::format(" {} ", tr("msg.roleTool"));

            // 两部分独立查询: 折叠内容总是查, 展开内容只在展开态查
            // (展开体可能是差异对比、状态图这类开销较大的内容, 折叠行不该为它付代价)
            auto collapsed = queryToolCollapsed(
                ctx_,
                *ctx_.frameState,
                msg.tool->toolCallId,
                msg.tool->toolName,
                msg.text,
                msg.tool->toolResult,
                finished,
                isError,
                maxWidth
            );
            agentxx::plugin::ClientToolExpandedResult expandedRes;
            if (expanded) {
                expandedRes = queryToolExpanded(
                    ctx_,
                    *ctx_.frameState,
                    msg.tool->toolCallId,
                    msg.tool->toolName,
                    msg.text,
                    msg.tool->toolResult,
                    finished,
                    isError,
                    maxWidth
                );
            }

            Elements lines;
            Elements header;
            {
                // 头部折叠标记: 运行中且动画等级 >= High 时用加载动画 (braille
                // 点阵, 同输入框前缀) 替代静态 +/-; 已完成/等级不足保持原标识。
                // spinner 与 +/- 均为 1 列宽, 后续角色标签文本与预览列宽预算不变
                if (!finished) {
                    header.push_back(runningHeaderMark(expanded) | color(theme.toolColor));
                } else {
                    header.push_back(text(expanded ? "-" : "+") | color(theme.toolColor));
                }
                header.push_back(text(roleLabel) | color(theme.toolColor));
            }

            // 显示名: 同步查表 (实例级装饰 > 注册表注册名), 都未命中时用消息里的
            // 原始工具名。名字是注册时确定的静态信息, 首帧即可显示
            const std::string_view displayNameSv = agentxx::plugin::toolDisplayNameFor(
                ctx_.frameState->pluginRegistry.get(),
                msg.tool->toolCallId,
                msg.tool->toolName
            );
            const std::string displayName
                = displayNameSv.empty() ? msg.tool->toolName : std::string{displayNameSv};

            if (!expanded) {
                // 折叠态格式固定: `+ [工具] <名字> · <内容>`
                // 内容顺序: 失败结果首行 > 自定义折叠内容 > (未就绪则留空) > 默认渲染
                const int nameCols = static_cast<int>(markdown::utf8_display_width(displayName));
                // 头部前缀列数 (折叠标记 1 列 + 角色标签; 标签随语言切换, 不按英文宽度写死)
                // + 右侧附件数量 (带附件时)
                const int prefixCols
                    = 1 + static_cast<int>(markdown::utf8_display_width(roleLabel))
                      + attachmentCountColumnsOf(msg);
                // " · " 占 3 列, 内容预算按它扣除
                const int contentBudget
                    = collapsedPreviewBudget(maxWidth, prefixCols + nameCols + 3);

                std::string content; // 含分隔符 (空 = 不画 " · ")
                const auto  withSeparator = [&content, &displayName](std::string_view body) {
                    if (body.empty() || displayName.empty()) {
                        return;
                    }
                    content.assign(" · ");
                    content += body;
                };

                if (isError) {
                    // 执行失败: 内容固定为结果首行 (错误色), 不显示自定义内容
                    withSeparator(
                        oneLinePreview(msg.tool->toolResult, static_cast<size_t>(contentBudget))
                    );
                } else if (!collapsed.text.empty()) {
                    // 自定义折叠内容 (装饰的 summary 或注册项算出的内容)
                    withSeparator(oneLinePreview(collapsed.text, static_cast<size_t>(contentBudget))
                    );
                } else if (collapsed.pending) {
                    // 自定义内容还在 client io 线程算, 且没有上一份可沿用:
                    // 只画名字。不用默认内容顶替 —— 否则会先闪一句默认内容再换掉
                } else if (!finished) {
                    // 默认渲染 · 运行中 (与占位行同一句文案)
                    withSeparator(tr("msg.genToolCalling"));
                } else {
                    // 默认渲染 · 已完成: 结果首行 (结果为空则不画)
                    withSeparator(
                        oneLinePreview(msg.tool->toolResult, static_cast<size_t>(contentBudget))
                    );
                }

                // 工具名: 运行中高亮
                if (!finished) {
                    header.push_back(text(displayName) | color(theme.accentColor) | bold);
                } else {
                    header.push_back(text(displayName) | color(theme.toolColor) | theme.dim());
                }

                if (!content.empty()) {
                    // 折叠头内容按终态配色: Failed = 错误色, Interrupted = 警告色,
                    // Ok/Canceled = 普通色 (与展开体同一分类, 见 toolVisualOf)
                    const auto previewColor = [&]() {
                        switch (visual) {
                            case ToolVisual::Error:
                                return theme.errorColor;
                            case ToolVisual::Warning:
                                return theme.thinkingColor;
                            case ToolVisual::Normal:
                            default:
                                return theme.toolColor;
                        }
                    }();
                    header.push_back(
                        text(std::move(content)) | color(previewColor) | theme.dim() | xflex_shrink
                    );
                }
                // 带附件时的数量贴在本行最右侧 (列表只在展开态画)
                appendAttachmentCount(header, msg, theme);
            } else {
                // 展开头格式固定: `- [工具] <名字> <耗时>`
                if (!finished) {
                    header.push_back(text(displayName) | color(theme.accentColor) | bold);
                } else {
                    header.push_back(text(displayName) | color(theme.toolColor));
                    if (msg.durationMs > 0) {
                        header.push_back(text(" "));
                        header.push_back(
                            text(utilxx_base::formatDurationMilliseconds(msg.durationMs))
                            | color(theme.toolColor) | theme.dim()
                        );
                    }
                }
            }

            lines.push_back(hbox(std::move(header)));
            if (expanded) {
                // 展开体: 首行之后留空 (自定义内容未就绪) > 自定义 items > 默认展开体
                // - 失败 (Failed) 时固定走默认展开体 (参数 + 结果), 不渲染自定义 items
                // - 自定义展开内容还在算且没有上一份时: 首行之后留空, 不用默认内容顶替
                const auto appendDefaultBody = [&]() {
                    if (!msg.text.empty()) {
                        // 参数 JSON 缩进格式化 (2 空格) 便于阅读; 解析失败回退原文
                        lines.push_back(hbox({
                            text(fmt::format("  {} ", tr("tool.args")))
                                | color(theme.toolColor),
                            paragraph(formatToolArgs(msg.text)) | color(theme.toolColor)
                                | xflex_shrink,
                        }));
                    }
                    if (!finished) {
                        // 运行中与占位行同一句文案 (默认渲染才会走到这里)
                        lines.push_back(
                            text(fmt::format("  {}", tr("msg.genToolCalling")))
                            | color(theme.toolColor)
                        );
                        return;
                    }
                    if (msg.tool->toolResult.empty()) {
                        return; // 结果为空不画
                    }
                    // 结果正文按终态配色: Failed = 错误色, Interrupted = 警告色,
                    // Ok/Canceled = 普通色 (取消的情绪由占位文本自己表达)
                    const auto bodyColor = [&]() {
                        switch (toolVisualOf(msg)) {
                            case ToolVisual::Error:
                                return theme.errorColor;
                            case ToolVisual::Warning:
                                return theme.thinkingColor;
                            case ToolVisual::Normal:
                            default:
                                return theme.toolColor;
                        }
                    }();
                    lines.push_back(hbox({
                        text(fmt::format("  {} ", tr("tool.result")))
                            | color(theme.toolColor),
                        paragraph(msg.tool->toolResult) | color(bodyColor) | xflex_shrink,
                    }));
                };

                if (finished && isError) {
                    appendDefaultBody();
                } else if (!expandedRes.items.empty()) {
                    // 插件装饰/特化展开 items (按钮 owner=tool_call_id, 见下方说明)
                    agentxx::plugin::ClientToolDecor decorForBody;
                    if (expandedRes.isDecor) {
                        decorForBody.plugin     = expandedRes.decorPlugin;
                        decorForBody.toolCallId = expandedRes.decorToolCallId.empty()
                                                      ? msg.tool->toolCallId
                                                      : expandedRes.decorToolCallId;
                        decorForBody.items      = expandedRes.items;
                    } else {
                        decorForBody.toolCallId = msg.tool->toolCallId;
                        decorForBody.items      = expandedRes.items;
                    }
                    appendDecorToolBody(decorForBody, lines, maxWidth, mdBuilders);
                } else if (expandedRes.pending) {
                    // 自定义展开内容还在 client io 线程算, 且没有上一份: 首行之后留空
                } else {
                    appendDefaultBody();
                }
                appendAttachmentList(lines, msg, msgIndex);
            }
            return vbox(std::move(lines));
        }
    }
    return text("");
}

// ---------------------------------------------------------------------------
// 差异对比渲染 (diff)
// ---------------------------------------------------------------------------
// 说明: 曾经有过"主程序为 edit 工具专门渲染展开体"的入口 (appendEditToolBody /
// renderEditToolDiff), 现在工具特化渲染统一由插件提供 (消息装饰 / 工具渲染器),
// 该入口已删除; 需要 diff 外观时用 [renderPluginDiff]。

// ---------------------------------------------------------------------------
// 插件工具消息装饰渲染 (通用机制, 无任何具体工具特化):
// 装饰内容 (displayName/summary/items) 由插件经 update_tool_decor 推送,
// items schema 见
// [client_plugin_api.h](/agent/lib/include/agentxx/plugin/api/client_plugin_api.h)
// (text/button/diagram/separator/diff); button 走通用 action_id 派发
// (owner=tool_call_id), 解析/配色走 plugin_ui_items 共享 helper
// ---------------------------------------------------------------------------

void MessageListComponent::appendDecorToolBody(
    const agentxx::plugin::ClientToolDecor&             decor,
    Elements&                                           lines,
    int                                                 maxWidth,
    std::vector<std::unique_ptr<markdown::DomBuilder>>& mdBuilders
) {
    appendDecorItems(decor.items, decor.plugin, decor.toolCallId, lines, maxWidth, mdBuilders);
}

void MessageListComponent::appendDecorItems(
    const utilxx_base::Json&                            items,
    const std::string&                                  plugin,
    const std::string&                                  ownerId,
    Elements&                                           lines,
    int                                                 maxWidth,
    std::vector<std::unique_ptr<markdown::DomBuilder>>& mdBuilders
) {
    auto reg = ctx_.frameState && ctx_.frameState->pluginRegistry
                   ? ctx_.frameState->pluginRegistry.get()
                   : nullptr;

    // 插件装饰 items 与中断内容块**共用同一渲染实现** (见 ui_components.h):
    // 逐项解析为组件 → 行模型 (元素 + 行数 + 元素内可命中区域), 再把行元素追加到
    // lines, 含可点区域的行转写为 decorHits_ 命中项。
    // 高度估算侧 (quickHeight) 不做插件渲染查询/装饰实测 —— 展开的工具消息按
    // 参数/结果字节粗略折算行数 (进入视口后由本条渲染实测修正)
    UiRenderCtx rc;
    rc.theme    = ctx_.theme;
    rc.width    = maxWidth;
    rc.indent   = kDecorItemIndent;
    rc.plugin   = plugin;
    rc.ownerId  = ownerId;
    rc.registry = reg;

    UiRenderResult out;
    renderItems(pluginxx::ui::parseBlocks(items), rc, out);
    // markdown 渲染器生命周期交回调用方 (随 LazyBuiltItem.attachments 与 Element 同存活)
    for (auto& builder : out.builders) {
        mdBuilders.push_back(std::move(builder));
    }
    // 区域尺寸上报 (owner = tool_call_id): 装饰可用宽度与内容行数 —— 插件据此查询
    // `regionSize(owner)` 或接收 UI_LAYOUT 事件。消息块在宽度变化时会重建
    // (LazyScrollable 的 clearCache), 因此上报值随消息列表宽度变化自动刷新。
    if (auto mgr = ctx_.pluginManager; mgr && !ownerId.empty() && maxWidth > 0) {
        size_t linesTotal = 0;
        for (const auto& row : out.rows) {
            linesTotal += std::max<size_t>(1, row.lines);
        }
        mgr->reportRegionSize(ownerId, maxWidth, static_cast<int>(linesTotal));
    }
    for (auto& row : out.rows) {
        // 含可点区域的行: 命中归属 owner=tool_call_id (以 toolCallId 作 owner_id,
        // 未精确绑定则回落到实例级绑定), 命中后在行内按局部坐标定位具体区域
        if (row.box && !row.regions.empty()) {
            DecorHitBox hb;
            hb.plugin     = plugin;
            hb.ownerId    = ownerId;
            hb.generation = reg ? reg->generationOf(plugin) : 0;
            hb.box        = std::move(row.box);
            // 整行只有一个区域时同时保留动作信息 (便于展示/测试读取)
            if (row.regions.size() == 1) {
                hb.actionId = row.regions[0].id;
                hb.argsJson = row.regions[0].arg;
            }
            hb.regions = std::move(row.regions);
            decorHits_.push_back(std::move(hb));
        }
        lines.push_back(std::move(row.element));
    }
}

bool MessageListComponent::handleRetryClick(const Mouse& mouse) {
    if (bannerHits_.findClick(mouse) == nullptr) {
        return false;
    }
    ctx_.postRedraw();
    if (onRetryClick_) {
        onRetryClick_();
    }
    return true;
}

bool MessageListComponent::handleDecorButtonClick(const Mouse& mouse) {
    if (mouse.button != Mouse::Left || mouse.motion != Mouse::Released) {
        return false;
    }
    for (const auto& h : decorHits_) {
        if (!h.box) {
            continue;
        }
        const auto& box = *h.box;
        if (mouse.y < box.y_min || mouse.y > box.y_max || mouse.x < box.x_min
            || mouse.x > box.x_max) {
            continue;
        }
        // 行内可命中区域按局部坐标定位 (如表格里某一列的可点单元格)
        std::string actionId = h.actionId;
        std::string argsJson = h.argsJson;
        if (!h.regions.empty()) {
            const int   localX = mouse.x - box.x_min;
            const int   localY = mouse.y - box.y_min;
            const auto* region = matchUiHitRegion(h.regions, localX, localY);
            if (region == nullptr) {
                continue; // 落在行内的非可点位置: 不算命中
            }
            actionId = region->id;
            argsJson = region->arg;
        }
        if (auto mgr = ctx_.pluginManager) {
            mgr->dispatchAction(h.plugin, h.ownerId, actionId, argsJson, h.generation);
        }
        return true;
    }
    return false;
}

/// 多模态附件写入磁盘/文件管理器定位辅助 (与 MessageListComponent 解耦, 便于测试)
namespace {

std::string attachmentSizeText(uint64_t bytes);

/// 将附件解析为本地可打开路径:
/// - 本地已存在文件直接返回
/// - 远端 dataUrl 则解码写入到临时目录后返回 (失败返回空)

std::string resolveAttachmentLocalPath(const agentxx::agent::MediaAttachment& att) {
    std::error_code ec;
    // 路径字符串为 UTF-8 (与界面/线上一致); 访问文件系统前经 [utf8ToPath] 转换
    if (!att.pathOrUrl.empty()
        && std::filesystem::is_regular_file(utilxx_base::utf8ToPath(att.pathOrUrl), ec) && !ec) {
        return att.pathOrUrl;
    }
    if (!att.dataUrl.empty() && att.dataUrl.rfind("data:", 0) == 0) {
        const auto comma = att.dataUrl.find(',');
        if (comma == std::string::npos) {
            return "";
        }
        auto raw = utilxx_base::base64Decode(std::string_view{att.dataUrl}.substr(comma + 1));
        if (!raw.has_value()) {
            return "";
        }
        auto dir = std::filesystem::temp_directory_path(ec) / "agentxx-media";
        if (ec) {
            return "";
        }
        std::filesystem::create_directories(dir, ec);
        // 防目录穿越: 仅取文件名部分
        std::string name = att.displayName.empty() ? "attachment.bin" : att.displayName;
        name             = utilxx_base::pathToUtf8Generic(utilxx_base::utf8ToPath(name).filename());
        if (name.empty()) {
            name = "attachment.bin";
        }
        auto          dst = dir / name;
        std::ofstream ofs(dst, std::ios::binary);
        if (!ofs) {
            return "";
        }
        ofs.write(raw->data(), static_cast<std::streamsize>(raw->size()));
        if (!ofs) {
            return "";
        }
        return utilxx_base::pathToUtf8Generic(dst);
    }
    return att.pathOrUrl;
}

/// 在文件管理器中定位显示文件 (选中对应文件; 不阻塞界面: 有后台执行器时投递过去)
/// - Windows: explorer /select,<path> (选中文件)
///
/// - macOS: open -R <path> (在 Finder 中显示)
///
/// - Linux: 优先 xdg-open 所在目录 (文件管理器中显示目录),
///   回退 xdg-open 直接打开 (按桌面默认程序)
void revealPathInFileManager(const TUICtx& ctx, std::string path) {
    if (path.empty()) {
        return;
    }
    auto launch = [p = std::move(path)] {
    // 命令参数中的路径加双引号包裹, 防空格/特殊字符截断
    // (路径本身含双引号属极端情况, 此处不做转义处理)
    // 路径字符串为 UTF-8: 下面的宽字符 API 调用负责转成 UTF-16
#if XX_IS_WIN_D
        auto wpath = utilxx_base::utf8ToPath(p);
        // Explorer 的 /select, 只认反斜杠的原生路径; 附件路径保存的是通用形式
        // (正斜杠), 直接传过去会定位失败并打开默认目录
        wpath.make_preferred();
        std::error_code ec;
        if (!std::filesystem::exists(wpath, ec) || ec) {
            // 目标不存在时不要启动 Explorer, 否则也会打开默认目录
            XX_LOGW("[tui] attachment path does not exist: {}", p);
            return;
        }
        // 直接用 ShellExecuteW 启动 explorer.exe (不经 cmd 解析): 路径中的
        // 空格、&、括号等字符不会被当成命令分隔符; 启动后立即返回
        const std::wstring params = L"/select,\"" + wpath.wstring() + L"\"";
        const auto         ret    = reinterpret_cast<intptr_t>(
            ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL)
        );
        // ShellExecuteW 返回值 <= 32 表示启动失败 (见 Win32 文档)
        if (ret <= 32) {
            XX_LOGW("[tui] failed to open file manager for attachment path: {}", p);
        }
#elif XX_IS_MACOS_D
        std::string cmd = "open -R \"" + p + "\" >/dev/null 2>&1 &";
        (void)std::system(cmd.c_str());
#else
        // Linux 各桌面文件管理器选中文件的参数不统一 (nautilus/dolphin 等),
        // 统一用文件所在目录调起文件管理器保证可显示对应位置;
        // 目录不存在 (如临时写入磁盘失败的远端残留路径) 时回退直接打开原路径
        std::error_code       ec;
        std::filesystem::path fp   = utilxx_base::utf8ToPath(p);
        std::filesystem::path dir  = fp.parent_path();
        const bool        hasDir   = !dir.empty() && std::filesystem::is_directory(dir, ec) && !ec;
        const std::string showPath = hasDir ? utilxx_base::pathToUtf8Generic(dir) : p;
        std::string       cmd      = "xdg-open \"" + showPath + "\" >/dev/null 2>&1 &";
        (void)std::system(cmd.c_str());
#endif
    };
    if (ctx.postBackgroundTask) {
        ctx.postBackgroundTask(std::move(launch));
        return;
    }
    // 没有后台执行器 (测试直连) 时就地执行
    launch();
}

std::string attachmentSizeText(uint64_t bytes) {
    if (bytes == 0) {
        return "";
    }
    if (bytes < 1024 * 1024) {
        return fmt::format("{:.1f} KB", static_cast<double>(bytes) / 1024.0);
    }
    return fmt::format("{:.1f} MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
}

} // namespace

bool MessageListComponent::handleAttachmentClick(const Mouse& mouse) {
    // 仅支持鼠标点击打开 (无 Enter 等键盘绑定: OnEvent 键盘分支仅处理
    // 中断输入, 此处不处理任何键盘事件)
    if (mouse.button != Mouse::Left || mouse.motion != Mouse::Released) {
        return false;
    }
    if (!ctx_.frameState) {
        return false;
    }
    for (const auto& h : attachmentHits_) {
        if (!h.box) {
            continue;
        }
        const auto& box = *h.box;
        if (mouse.y < box.y_min || mouse.y > box.y_max || mouse.x < box.x_min
            || mouse.x > box.x_max) {
            continue;
        }
        const auto& msgs = ctx_.frameState->messages();
        if (h.msgIndex >= msgs.size()) {
            continue;
        }
        const auto& atts = msgs[h.msgIndex]->attachments;
        if (h.attIndex >= atts.size()) {
            continue;
        }
        revealPathInFileManager(ctx_, resolveAttachmentLocalPath(atts[h.attIndex]));
        return true;
    }
    return false;
}

} // namespace agentxx::client
