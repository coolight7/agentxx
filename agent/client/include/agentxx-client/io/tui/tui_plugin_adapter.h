#pragma once

#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx/plugin/client_plugin_manager.h"
#include "utilxx_base/json.h"
#include <memory>
#include <string>

namespace agentxx {
namespace client {

/// TUI 插件 UI 适配器: 把 UI 无关语义层 (ClientPluginManager) 的注册/更新/
/// 交互信号翻译为 TUI 组件操作
///
/// 线程模型:
/// - 各回调由 ClientPluginManager 在 client io 线程同步调用 (快速返回约定)
/// - 组件树操作 (sidebar tab / toast) 经 TUIClientAgentIO::postToUi 投递到
///   UI 线程执行 (TUI 组件 UI 线程独占)
/// - sendPluginMessage / requestCancel / sendPluginDataUp 在 io 线程直接执行
///   (端点方法线程安全或本就在 io 线程)
///
/// 面板挂载: onContentRegistered 时经 postToUi 调 sidebar()->addTab, render 回调
/// 读取 TUIClientAgentIO::renderPluginPanel (UI 线程渲染, 从内容快照读取);
/// 内容撤销 (onContentRemoved) 时 removeTab。
class TuiPluginAdapter : public agentxx::plugin::PluginUiAdapter {
public:

    explicit TuiPluginAdapter(std::weak_ptr<TUIClientAgentIO> tui) :
        tui_(std::move(tui)) {}

    agentxx::plugin::InterfaceSet supportedInterfaces() const override {
        namespace pi = agentxx::plugin::plugin_interfaces;
        return {
            // ui 表整体 (表 IID): 本适配器覆盖 "agentxx.client.ui" 表的全部子能力
            // (下方逐个声明), 因此同时声明表整体 —— 清单里按表名声明依赖的插件
            // 视为已满足; 子能力不全的主程序 (cli) 不声明本项
            std::string{pi::ClientUi},
            std::string{pi::ClientToast},
            std::string{pi::ClientCommand},
            // 工具消息装饰与工具行内容 (ui 表 update_tool_decor 与
            // `agentxx.client.tool` 上的声明项 + 内容): 消息列表按装饰 items 通用渲染
            // 插件推送的工具体内容, 并按工具行内容生成折叠头/展开体
            std::string{pi::ClientMsgDecor},
            // 通用交互 (ui 表 v3 bind/unbind + button 拾取派发)
            std::string{pi::ClientAction},
            // 通用 overlay (ui 表 v3 open/close)
            std::string{pi::ClientOverlay},
            // 组件描述能力: 能渲染 agentxx.ui.item 全部组件 (布局/结构化/图表/控件)
            std::string{pi::ClientComponents},
            // 插件表单: 控件状态由主程序维护, 提交结果经动作通道回传
            std::string{pi::ClientForm},
            // 区域尺寸通知: 布局后把可用宽高告知插件 (事件 + 快照)
            std::string{pi::ClientLayout},
            // 定时器: 主程序驱动 (asio steady_timer, 回调在 client io 线程);
            // 面板/Info 不可见时可暂停, 动画等级 Disabled 时拒绝注册
            std::string{pi::ClientTimer},
            // 全局快捷键: 注册/注销/列表; 按键派发到插件的执行线程 (默认 = client io 线程)
            std::string{pi::ClientKeybind},
        };
    }

    /// 客户端界面能力段 (`get_client_state()` 的 `ui` 段): 终端如实上报自己能画的
    /// 组件/控件、每格相当于多少 u 与默认行距。内容由界面描述层的
    /// `capabilitiesToJson` 生成, 与渲染前 `adaptItems` 使用的是同一份
    /// [tuiUiCapabilities] —— 插件读到的能力与本端实际能力不会出现差异。
    ///
    /// 另外补一段**体验级别**字段: 描述层的能力段只表达"能画哪些
    /// 组件/控件", 而插件在选择交互形态时还需要知道表单提交方式、尺寸形态与终端
    /// 能力。这些字段只增不改 (未知字段插件忽略即可), 描述层的解析不受影响。
    std::string uiCapabilitiesJson() const override {
        auto j = pluginxx::ui::capabilitiesToJson(tuiUiCapabilities());

        // 表单: 一次提交整份表单的值 (本项目域内约定 `__submit`/`__cancel`),
        // 单个控件点击即派发; 多字段提交是中断表单与插件面板的共同形态
        utilxx_base::Json form = utilxx_base::Json::object();
        form["multi_field"]    = true; // 一次提交多个控件值
        form["submit_cancel"]  = true; // 提供 __submit / __cancel
        form["commit_on_pick"] = true; // 中断一问一答: 点击候选项即提交
        form["validation"]     = true; // 校验失败在控件下方给出提示
        j["form"]              = std::move(form);

        // 布局/尺寸形态: 描述层的 percent/aspect 之外, 本端还支持 auto 与固定尺寸
        utilxx_base::Json layout = utilxx_base::Json::object();
        layout["auto"]           = true;
        layout["fixed"]          = true;
        layout["scroll"]         = true; // 内容超高时滚动 (面板/overlay)
        j["layout"]              = std::move(layout);

        // 终端能力: 颜色数/鼠标/宽字符/光标
        utilxx_base::Json term = utilxx_base::Json::object();
        term["truecolor"]      = true;
        term["mouse"]          = true;
        term["wide_chars"]     = true; // CJK 双宽正确测量
        // 输入栏硬件光标: 终端支持时把光标放在真实光标位置 (输入法候选框跟随);
        // 不支持时回退到输入栏自绘的光标格
        term["hardware_cursor"] = tuiHardwareCursorSupported();
        j["terminal"]           = std::move(term);

        // 取值方式: 只用广播绑定 (`$bind`), 不认表达式里算值、不做字符串插值。
        // `values.bindings` 为真时说明本端会在属性上原地求值（含 `follow`），
        // 并且 overlay / 装饰 / 工具行的绑定同样会就地更新。
        utilxx_base::Json values = utilxx_base::Json::object();
        values["bindings"]      = true;
        values["interpolation"] = false;
        values["expressions"]   = false;
        values["kinds"]         = utilxx_base::Json::array();
        j["values"]             = std::move(values);

        // 插槽: 插件可自建插槽（insert / replace），不支持给插槽传参数与回退块；
        // `maxNesting` 是容器嵌层上限（0 = 未声明）
        utilxx_base::Json slots = utilxx_base::Json::object();
        slots["args"]          = false;
        slots["fallback"]      = false;
        slots["declare"]       = true;
        slots["maxNesting"]    = 0;
        j["slots"]             = std::move(slots);

        return j.dump();
    }

    // ---- 声明式界面内容 (状态栏 / 面板 / Info 段落 / 插件自建插槽) ----
    //
    // 状态栏与 Info 段落每帧从内容快照渲染, 只需触发重绘;
    // 面板要按内容 id 建/删侧边栏 tab (内容标题就是 tab 标题)。
    void onContentRegistered(
        const std::string& slot,
        const std::string& shortId,
        const std::string& title
    ) override {
        auto tui = tui_.lock();
        if (!tui) {
            return;
        }
        if (slot == agentxx::plugin::kClientUiSlotPanel) {
            const std::string tabTitle = title.empty() ? shortId : title;
            tui->postToUi([tui, shortId, tabTitle]() {
                tui->addPluginPanelTab(shortId, tabTitle);
            });
            return;
        }
        tui->requestRedraw();
    }

    void onContentUpdated(const std::string& /*slot*/, const std::string& /*shortId*/) override {
        if (auto tui = tui_.lock()) {
            tui->requestRedraw();
        }
    }

    void onContentRemoved(const std::string& slot, const std::string& shortId) override {
        auto tui = tui_.lock();
        if (!tui) {
            return;
        }
        if (slot == agentxx::plugin::kClientUiSlotPanel) {
            tui->postToUi([tui, shortId]() {
                tui->removePluginPanelTab(shortId);
            });
            return;
        }
        tui->requestRedraw();
    }

    // ---- toast ----
    void onToast(const std::string& text, int level) override {
        if (auto tui = tui_.lock()) {
            tui->uiToast(text, level);
        }
    }

    // ---- send 动作: 代发用户消息 (io 线程; 与用户输入同排队语义) ----
    void sendPluginMessage(const std::string& text) override {
        if (auto tui = tui_.lock()) {
            tui->sendPluginUserInput(text);
        }
    }

    void requestCancel(const std::string& sessionId) override {
        if (auto tui = tui_.lock()) {
            tui->requestCancel(sessionId);
        }
    }

    bool sendPluginData(const std::string& topic, const std::string& json) override {
        auto tui = tui_.lock();
        return tui ? tui->sendPluginDataUp(topic, json) : false;
    }

    /// 要 / 不要 agent 端广播: 直接告诉端点（io 线程; 不需要投递到界面线程）
    void watchBroadcasts(
        const std::vector<std::string>& watch,
        const std::vector<std::string>& unwatch
    ) override {
        if (auto tui = tui_.lock()) {
            tui->sendBroadcastWatch(watch, unwatch);
        }
    }

    // ---- 通用 overlay (io 线程; 投递到 UI 线程打开 / 更新 / 关闭) ----
    void onOverlayOpen(
        const std::string& plugin,
        int                type,
        const std::string& title,
        const std::string& payload,
        const std::string& optionsJson
    ) override {
        auto tui = tui_.lock();
        if (!tui) {
            return;
        }
        tui->postToUi([tui, plugin, type, title, payload, optionsJson]() {
            tui->openOverlay(type, title, payload, optionsJson, plugin);
        });
    }

    void onOverlayUpdated(const std::string& plugin, const std::string& payload) override {
        auto tui = tui_.lock();
        if (!tui) {
            return;
        }
        // 只换弹窗里的内容：不重建弹窗，不闪，也不会丢点击
        tui->postToUi([tui, plugin, payload]() {
            tui->updateOverlay(plugin, payload);
        });
    }

    void onOverlayClose(const std::string& plugin) override {
        auto tui = tui_.lock();
        if (!tui) {
            return;
        }
        tui->postToUi([tui, plugin]() {
            (void)plugin; // 来源记录预留 (当前单模态 last-wins, 直接关闭)
            tui->closeOverlay();
        });
    }

    // ---- 工具语义渲染 (自定义 renderer 在 client io 线程执行, 结果写入缓存) ----
    void onToolDecorUpdated(const std::string& /*toolCallId*/) override {
        // 消息块缓存 key 含装饰版本号, 触发重绘即可让新内容上屏
        if (auto tui = tui_.lock()) {
            tui->requestRedraw();
        }
    }

    void onToolRenderUpdated(
        const std::string& /*toolCallId*/,
        const std::string& /*toolName*/
    ) override {
        // 消息块缓存 key 含渲染缓存版本号, 触发重绘即可让语义内容上屏
        if (auto tui = tui_.lock()) {
            tui->requestRedraw();
        }
    }

private:

    std::weak_ptr<TUIClientAgentIO> tui_;
};

} // namespace client
} // namespace agentxx
