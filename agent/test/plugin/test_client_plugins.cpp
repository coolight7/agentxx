/// test_client_plugins.cpp —— client 侧插件系统测试 (模块名 `client_plugins`)
///
/// 覆盖:
/// 1. 加载 example_plugin 的 client 入口 (agentxx_client_plugin_create)
/// 2. UI 注册表: 状态栏项 / 面板 / Info 栏段落 / 命令 (含快照读取)
/// 3. 频道分发: `agentxx.client.ready` / `turn_end` / `user_input` → 插件回调
/// 4. 命令执行: /example (send 动作) / example_toast (toast 动作)
/// 5. 跨端数据: send_plugin_data → adapter sendPluginData (WirePluginDataUp 路径)
/// 6. disable/enable 恢复与 unload 清理 (含 Info 栏段落注册/移除信号)
/// 13b. agentxx_chatbot client 插件: 侧边栏「机器人」栏 (面板注册 / 快照渲染 /
///      刷新请求 / 坏载荷容错 / 卸载清理)
/// 13d. 双端插件 client 侧登记的能力: agentxx_mediaxx 8 条 / agentxx_paddle_ocr.ocr
/// 18. 通用交互: bind/unbind 覆盖 + 精确优先 vs fallback + 上下文原样转发
/// 19. 通用 overlay: open/close 参数校验 + 适配器信号
/// 20. planning 全流程: dispatch(open_graph) → open_overlay(MERMAID)
/// 21. kit::ActionController 单测 (header-only, 无主程序)
/// 28. 主程序内置工具特化渲染: agentxx_share_store / agentxx_agent_run / agentxx_agent_cancel / agentxx_agent_query
///     (lib 内置工具无对应插件, 由主程序注册内置渲染器)
/// 34. JS 脚本作为 client 插件: 工具行 / 展示面 / 命令 / 动作
/// 34b. 形态注册表: 第二个运行器接管预置 `js` (native 不可接管、代次沿用自带声明)
/// 29. 接口协商: TUI 主程序声明 ui 表整体 + 全部子能力, 构建产物中的内置插件
///     client 侧声明必须全部被满足 (避免启动误报"可选接口不支持")
#include "agentxx-test/plugin/test_client_plugins.h"
#include "agentxx-test/fixtures/table_op.h"
#include "agentxx-test/fixtures/coro_util.h"

#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/tui_plugin_adapter.h"
#include "agentxx/plugin/api/agentxx_broadcast_ids.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/client/builtin_tool_renderers.h"
#include "agentxx/plugin/client/client_plugin_manager.h"
#include "agentxx/plugin/plugin_sides.h"
#include "agentxx/agent/diagnostics.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/executor_work_guard.hpp"
#include "asio/io_context.hpp"
#include "asio/post.hpp"
#include "asio/use_awaitable.hpp"
#include "pluginxx/host/kind_registry.h"
#include "pluginxx/runtime/instance_base.h"
#include "utilxx_base/log.h"
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_client_plugin_passed = 0;
int g_client_plugin_failed = 0;

/// 求值后的值位置读显示文本（数字按通用格式化，与渲染时读 `TextValue` 一致）
///
/// 值位置求值后保留原类型（`{"var": …}` 是数字就写成数字），断言不想关心 JSON 类型时用它。
static std::string uiTextOf(const utilxx_base::Json& node) {
    const auto item = pluginxx::ui::parseBlock(node);
    if (item == nullptr) {
        return {};
    }
    const auto* text = pluginxx::ui::as<pluginxx::ui::TextItem>(*item);
    return text == nullptr ? std::string{} : text->text.fallback;
}

/// 等待若干毫秒 (工具语义渲染请求投递到 io 线程后等待其完成)
static asio::awaitable<void> sleepMs(int ms) {
    auto timer
        = asio::steady_timer(co_await asio::this_coro::executor, std::chrono::milliseconds{ms});
    co_await timer.async_wait(asio::use_awaitable);
}

/// 轮询等待条件成立 (插件回调在插件执行线程上跑, 断言前要先等效果出现)
///
/// - `pred` 在测试协程 (client io 线程) 上检查, 只读主程序注册表快照与适配器计数器
/// - 超时返回 false, 由调用处断言报出 (helper 自己不记失败, 便于一次定位)
asio::awaitable<bool> waitUntil(
    std::function<bool()> pred,
    int                   timeoutMs = 2000,
    int                   stepMs    = 5
) {
    const int loops = timeoutMs / stepMs;
    for (int i = 0; i < loops; ++i) {
        if (pred()) {
            co_return true;
        }
        co_await sleepMs(stepMs);
    }
    co_return pred();
}

/// 一次能力调用的结果 (测试夹具)
struct CapabilityCall {
    bool        accepted = false; ///< 入口是否受理 (false = 立即可拒, 原因在 error)
    bool        done     = false; ///< 是否收到完成通知
    int32_t     status   = PLUGINXX_OPERATOR_FAILED;
    std::string payload;          ///< 结果正文 (能力约定是 JSON 文本)
    std::string error;            ///< 受理失败原因
};

/// 在 client 主程序上调用一条已登记的能力
///
/// - 调用方实例作 caller (能力调用必须携带实例, 租约保护); 能力表是进程级的, scope 传空
/// - 完成通知在插件一侧的线程上投回, 因此状态与正文都放在带锁的共享块里
/// - 有界等待 (5 秒上限), 没等到就如实报 `done == false`, 不悬挂测试
asio::awaitable<CapabilityCall> invokeCapability(
    const std::shared_ptr<agentxx::plugin::ClientPluginManager>& mgr,
    agentxx::plugin::ClientPluginInstance*                       caller,
    std::string                                                  capability,
    std::string                                                  argsJson = "{}"
) {
    struct State {
        std::mutex  mutex;
        bool        done   = false;
        int32_t     status = PLUGINXX_OPERATOR_FAILED;
        std::string payload;
    };

    CapabilityCall call;
    PluginxxString error{nullptr, 0};
    auto           state = std::make_shared<State>();
    auto*          op    = mgr->invokeCapabilityAsync(
        caller,
        nullptr,
        capability,
        argsJson,
        0,   ///< phase = 0: 走完整链 (before → impl → after)
        -1,  ///< timeoutMs < 0: 用声明里的值
        [](void* ud, int32_t status, const PluginxxStringView* payload) {
            auto*                       s    = static_cast<State*>(ud);
            std::lock_guard<std::mutex> lock(s->mutex);
            s->status = status;
            if (payload && payload->data && payload->size > 0) {
                s->payload.assign(payload->data, payload->size);
            }
            s->done = true;
        },
        state.get(),
        &error
    );
    if (op == nullptr) {
        call.error = std::string{error.data ? error.data : "", static_cast<size_t>(error.size)};
        co_return call;
    }
    call.accepted = true;
    for (int i = 0; i < 2500; ++i) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->done) {
                call.done    = true;
                call.status  = state->status;
                call.payload = state->payload;
                break;
            }
        }
        co_await sleepMs(2);
    }
    co_return call;
}

/// 等某个插件的执行线程把已投递的回调都跑完 (FIFO 探针)
///
/// 事件注入 (`onPluginData` / `onReady` / `onConnStateChanged` / `onDelta` / 命令 ...)
/// 只是把回调投到插件执行线程, 效果要等它跑完才出现在注册表与适配器上。探针与
/// 先前回调同在一条队列上, 探针跑到就说明先前的都已返回 (插件回调里的表操作是同步
/// 等待, 返回即已生效)。
asio::awaitable<void> drainPlugin(
    const std::shared_ptr<agentxx::plugin::ClientPluginManager>& mgr,
    const std::string&                                           name
) {
    auto inst = mgr->find(name);
    if (!inst) {
        co_return;
    }
    auto owner = inst->self.lock();
    if (!owner) {
        co_return;
    }
    auto       done   = std::make_shared<std::atomic<bool>>(false);
    const bool queued = pluginxx::dispatchToPlugin(
        owner,
        "test drain",
        [done] { done->store(true, std::memory_order_release); },
        pluginxx::PluginDispatchOptions{.allowClosing = true, .measure = false}
    );
    if (!queued) {
        co_return;
    }
    (void)co_await waitUntil(
        [done] { return done->load(std::memory_order_acquire); },
        5000
    );
}

/// client 表调用的结果 (测试夹具)
///
/// client 六张表都是异步操作约定。测试协程与 `ClientPluginManager` 的 io 线程是**同一个
/// 线程**, 因此表操作在提交点内联完成: 提交返回时 `done` 已经是 true。
struct ClientCall {
    bool        accepted = false; ///< 入口是否受理 (false = 立即被拒, 原因在 payload)
    bool        done     = false; ///< 是否已收到完成通知
    int32_t     status   = PLUGINXX_OPERATOR_FAILED;
    std::string payload; ///< 结果正文 (未受理时 = 拒绝原因)

    bool ok() const noexcept {
        return accepted && done && status == PLUGINXX_OPERATOR_OK;
    }
};

/// 取回表操作的句柄 (payload = 进程内地址的十进制文本)
template<typename Handle>
Handle* handleOf(const ClientCall& call) {
    return call.ok() ? agentxx::plugin::clientHandleFromText<Handle>(call.payload) : nullptr;
}

void PLUGINXX_CALL clientCallDone(void* ud, int32_t status, const PluginxxStringView* payload) {
    auto* call   = static_cast<ClientCall*>(ud);
    call->done   = true;
    call->status = status;
    if (payload && payload->data && payload->size > 0) {
        call->payload.assign(payload->data, static_cast<size_t>(payload->size));
    }
}

/// 提交一次 client 表调用并取回结果 (见 [ClientCall])
template<typename StartFn>
ClientCall clientCall(const PluginxxHost* host, StartFn&& start) {
    ClientCall     call;
    PluginxxString err{nullptr, 0};
    call.accepted = start(&clientCallDone, &call, &err) != nullptr;
    if (!call.accepted) {
        call.done = true;
        if (err.data) {
            call.payload.assign(err.data, static_cast<size_t>(err.size));
        }
    }
    if (err.data) {
        agentxx::plugin::PluginString::free(host, &err);
    }
    return call;
}

/* ---------- client 表便捷包装 (测试侧: 提交即取结果) ----------
 *
 * 形态与改造前的同步入口一一对应, 便于用例本体保持原样; 实现走 [clientCall]。
 */

static int32_t uiBindAction(
    const PluginxxHost*         host,
    const AgentxxClientUiInterface* ui,
    std::string_view            target,
    AgentxxUiActionFn           fn,
    void*                       ud
) {
    if (!ui || !ui->bind_action_handler || !fn) {
        return -1;
    }
    auto targetSv = agentxx::plugin::PluginStringView::from(target.data(), target.size());
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return ui->bind_action_handler(host, &targetSv, fn, ud, cb, cud, err);
    });
    return call.ok() ? 0 : -1;
}

static int32_t uiUnbindAction(
    const PluginxxHost*         host,
    const AgentxxClientUiInterface* ui,
    std::string_view            target
) {
    if (!ui || !ui->unbind_action_handler) {
        return -1;
    }
    auto targetSv = agentxx::plugin::PluginStringView::from(target.data(), target.size());
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return ui->unbind_action_handler(host, &targetSv, cb, cud, err);
    });
    return call.ok() ? 0 : -1;
}

static int32_t uiOpenOverlay(
    const PluginxxHost*         host,
    const AgentxxClientUiInterface* ui,
    const AgentxxOverlaySpec*   spec
) {
    if (!ui || !ui->open_overlay || !spec) {
        return -1;
    }
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return ui->open_overlay(host, spec, cb, cud, err);
    });
    return call.ok() ? 0 : -1;
}

static int32_t uiCloseOverlay(const PluginxxHost* host, const AgentxxClientUiInterface* ui) {
    if (!ui || !ui->close_overlay) {
        return -1;
    }
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return ui->close_overlay(host, cb, cud, err);
    });
    return call.ok() ? 0 : -1;
}

static int32_t uiUpdateToolDecor(
    const PluginxxHost*         host,
    const AgentxxClientUiInterface* ui,
    std::string_view            toolCallId,
    std::string_view            decorJson
) {
    if (!ui || !ui->update_tool_decor) {
        return -1;
    }
    auto tcidSv  = agentxx::plugin::PluginStringView::from(toolCallId.data(), toolCallId.size());
    auto decorSv = agentxx::plugin::PluginStringView::from(decorJson.data(), decorJson.size());
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return ui->update_tool_decor(host, &tcidSv, &decorSv, cb, cud, err);
    });
    return call.ok() ? 0 : -1;
}

/// 注册一份声明项 (界面内容的位置与参数); 返回 0 成功
static int32_t uiRegisterUiItem(
    const PluginxxHost*         host,
    const PluginxxUiInterface*      ui,
    std::string_view            id,
    std::string_view            slot,
    std::string_view            dataJson
) {
    if (!ui || !ui->register_entry) {
        return -1;
    }
    auto idSv   = agentxx::plugin::PluginStringView::from(id.data(), id.size());
    auto slotSv = agentxx::plugin::PluginStringView::from(slot.data(), slot.size());
    auto dataSv = agentxx::plugin::PluginStringView::from(dataJson.data(), dataJson.size());
    PluginxxUiEntrySpec spec{};
    spec.version     = 1;
    spec.struct_size = sizeof(PluginxxUiEntrySpec);
    spec.item_id     = idSv;
    spec.type        = slotSv;
    spec.data_json   = dataSv;
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return ui->register_entry(host, &spec, cb, cud, err);
    });
    return call.ok() ? 0 : -1;
}

/// 推一份算好的界面内容 (内容要已注册); 返回 0 成功
static int32_t uiPushContent(
    const PluginxxHost*         host,
    const PluginxxUiInterface*      ui,
    std::string_view            id,
    std::string_view            docJson
) {
    if (!ui || !ui->push_content) {
        return -1;
    }
    auto idSv  = agentxx::plugin::PluginStringView::from(id.data(), id.size());
    auto docSv = agentxx::plugin::PluginStringView::from(docJson.data(), docJson.size());
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return ui->push_content(host, &idSv, &docSv, cb, cud, err);
    });
    return call.ok() ? 0 : -1;
}

static AgentxxTimer* timerSet(
    const PluginxxHost*            host,
    const AgentxxClientTimerInterface* table,
    const AgentxxTimerSpec*        spec
) {
    if (!table || !table->set_timer || !spec) {
        return nullptr;
    }
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return table->set_timer(host, spec, cb, cud, err);
    });
    return handleOf<AgentxxTimer>(call);
}

static void
    timerCancel(const PluginxxHost* host, const AgentxxClientTimerInterface* table, AgentxxTimer* timer) {
    if (!table || !table->cancel_timer) {
        return;
    }
    table->cancel_timer(host, timer, nullptr, nullptr, nullptr);
}

/// 关联区域是否可见; 未上报/非法 = 0 (与表成员的取值相同)
static int32_t timerIsVisible(
    const PluginxxHost*            host,
    const AgentxxClientTimerInterface* table,
    std::string_view               ownerId
) {
    if (!table || !table->is_visible) {
        return 0;
    }
    auto idSv = agentxx::plugin::PluginStringView::from(ownerId.data(), ownerId.size());
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return table->is_visible(host, &idSv, cb, cud, err);
    });
    return (call.ok() && call.payload == "1") ? 1 : 0;
}

static AgentxxKeybind* keybindRegister(
    const PluginxxHost*              host,
    const AgentxxClientKeybindInterface* table,
    const AgentxxKeybindSpec*        spec
) {
    if (!table || !table->register_keybind || !spec) {
        return nullptr;
    }
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return table->register_keybind(host, spec, cb, cud, err);
    });
    return handleOf<AgentxxKeybind>(call);
}

static void keybindUnregister(
    const PluginxxHost*              host,
    const AgentxxClientKeybindInterface* table,
    AgentxxKeybind*                  bind
) {
    if (!table || !table->unregister_keybind) {
        return;
    }
    table->unregister_keybind(host, bind, nullptr, nullptr, nullptr);
}

/// 已注册快捷键列表 JSON (失败返回空串)
static std::string
    keybindList(const PluginxxHost* host, const AgentxxClientKeybindInterface* table) {
    if (!table || !table->list_keybinds) {
        return {};
    }
    const auto call = clientCall(host, [&](PluginxxOperatorCallback cb, void* cud, PluginxxString* err) {
        return table->list_keybinds(host, cb, cud, err);
    });
    return call.ok() ? call.payload : std::string{};
}

/// 同步关闭路径无法等待 stop 事务: 该 hook 只用于断言“未被调用”。
void PLUGINXX_CALL fakeClientStopHook(void*, const PluginxxOperatorNotify*, PluginxxString*) {}

/// client 侧 create/stop 事务探针 (记录调用次数; 不保存任何跨调用全局状态)
struct ClientLifecycleProbe {
    int starts = 0;
    int stops  = 0;
};

/// create = 构造 + 注册 (可重入): 上下文已经是上一次的 `&probe`, 只计数
void PLUGINXX_CALL probeClientCreateHook(
    const PluginxxHost*,
    void**                        plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    ++static_cast<ClientLifecycleProbe*>(*plugin_ctx)->starts;
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
}

void PLUGINXX_CALL
    probeClientStopHook(void* ud, const PluginxxOperatorNotify* notify, PluginxxString*) {
    ++static_cast<ClientLifecycleProbe*>(ud)->stops;
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
}

#if XX_IS_WIN_D
static void setSystemEnvVar(const std::string& key, const std::string& value) {
    _putenv_s(key.c_str(), value.c_str());
}

static void clearSystemEnvVar(const std::string& key) {
    _putenv_s(key.c_str(), "");
}
#else
static void setSystemEnvVar(const std::string& key, const std::string& value) {
    setenv(key.c_str(), value.c_str(), 1);
}

static void clearSystemEnvVar(const std::string& key) {
    unsetenv(key.c_str());
}
#endif

} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_client_plugin_passed
#define XX_TEST_FAILED g_client_plugin_failed

namespace agentxx {
namespace test {

/// 定位插件目录 (与 agent 侧 test_plugins 同路径: cwd/plugins/<name>)
/// 兼容从其他 cwd 运行: 优先 exe 同目录的构建产物, cwd 仅作回退;
/// 校验目录内存在动态库产物, 避免误命中 agent/plugins/ 源码目录
static std::string findPluginPath(const std::string& name) {
    namespace fs = std::filesystem;
    std::error_code       ec;
    std::vector<fs::path> candidates;
    if (auto exeDir = executableDir()) {
        candidates.push_back(*exeDir / "plugins" / name);
    }
    candidates.push_back(fs::current_path(ec) / "plugins" / name);
    auto hasLibFile = [](const fs::path& dir) {
        std::error_code                     ec2;
        std::filesystem::directory_iterator it(dir, ec2);
        std::filesystem::directory_iterator end;
        bool                                hasScript = false;
        for (; it != end; it.increment(ec2)) {
            auto ext = it->path().extension().string();
            if (ext == ".so" || ext == ".dll" || ext == ".dylib") {
                return true;
            }
            if (it->path().filename() == "plugin.js") {
                hasScript = true;
            }
        }
        // 纯脚本插件 (如 example_js) 没有动态库: 清单 + plugin.js 也算插件目录;
        // 只有 plugin.yaml 的 C++ 插件源码目录不算, 否则 cwd 在仓库根时会误命中
        if (hasScript && std::filesystem::exists(dir / "plugin.yaml", ec2)) {
            return true;
        }
        return false;
    };
    for (const auto& c : candidates) {
        if (fs::is_directory(c, ec) && hasLibFile(c)) {
            return c.string();
        }
    }
    return "plugins/" + name;
}

static std::string findExamplePluginPath() {
    return findPluginPath("example_plugin");
}

/// 插件目录里是否真的有动态库产物（未构建的可选插件不能当作加载失败）
static bool pluginDirReady(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(path, ec)) {
        return false;
    }
    for (const auto& entry : fs::directory_iterator(path, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (name.rfind("lib", 0) == 0 && (name.size() > 4)
            && (name.find(".dll") != std::string::npos
                || name.find(".so") != std::string::npos
                || name.find(".dylib") != std::string::npos)) {
            return true;
        }
    }
    return false;
}

/// Mock UI 适配器: 记录信号 (线程安全)
class MockPluginUiAdapter : public agentxx::plugin::PluginUiAdapter {
public:

    agentxx::plugin::InterfaceSet supportedInterfaces() const override {
        namespace pi = agentxx::plugin::plugin_interfaces;
        return {// 与 TuiPluginAdapter 声明集保持一致 (完整消息渲染面主程序):
                // ui 表整体 + 全部子能力
                std::string{pi::ClientUi},
                std::string{pi::ClientToast},
                std::string{pi::ClientCommand},
                std::string{pi::ClientMsgDecor},
                std::string{pi::ClientAction},
                std::string{pi::ClientOverlay},
                std::string{pi::ClientTimer},
                std::string{pi::ClientKeybind}
        };
    }

    void onContentRegistered(
        const std::string& slot,
        const std::string& shortId,
        const std::string& /*title*/
    ) override {
        std::lock_guard<std::mutex> lock(m_);
        ++contentRegistered_;
        lastContentSlot_ = slot;
        lastContentId_   = shortId;
    }

    /// 声明式内容更新 (推一份 / 生成函数回一份都到这里)
    void onContentUpdated(const std::string& slot, const std::string& shortId) override {
        std::lock_guard<std::mutex> lock(m_);
        ++contentUpdated_;
        lastContentSlot_ = slot;
        lastContentId_   = shortId;
    }

    void onContentRemoved(const std::string& slot, const std::string& shortId) override {
        std::lock_guard<std::mutex> lock(m_);
        ++contentRemoved_;
        lastContentSlot_ = slot;
        lastContentId_   = shortId;
    }

    /// 激活中的插槽有条目变化 (FFI 界面用: 增量推送)
    void onSlotChanged(const utilxx_base::Json& delta) override {
        std::lock_guard<std::mutex> lock(m_);
        ++slotChanged_;
        lastSlotDelta_ = delta.dump();
        slotDeltas_.push_back(lastSlotDelta_);
    }

    void onToast(const std::string& text, int level) override {
        std::lock_guard<std::mutex> lock(m_);
        ++toastCount_;
        lastToast_    = text;
        lastToastLvl_ = level;
    }

    void sendPluginMessage(const std::string& text) override {
        std::lock_guard<std::mutex> lock(m_);
        ++sendCount_;
        lastSent_ = text;
    }

    bool sendPluginData(const std::string& topic, const std::string& json) override {
        std::lock_guard<std::mutex> lock(m_);
        ++dataUpCount_;
        lastDataTopic_ = topic;
        lastDataJson_  = json;
        dataUpTopics_.push_back(topic);
        return true;
    }

    void onOverlayOpen(
        const std::string& plugin,
        int                kind,
        const std::string& title,
        const std::string& payload,
        const std::string& optionsJson
    ) override {
        std::lock_guard<std::mutex> lock(m_);
        ++overlayOpenCount_;
        lastOverlayPlugin_  = plugin;
        lastOverlayType_    = kind;
        lastOverlayTitle_   = title;
        lastOverlayPayload_ = payload;
        lastOverlayExtra_   = optionsJson;
    }

    void onOverlayClose(const std::string& plugin) override {
        std::lock_guard<std::mutex> lock(m_);
        ++overlayCloseCount_;
        lastOverlayClosePlugin_ = plugin;
    }

    void onOverlayUpdated(const std::string& plugin, const std::string& payload, uint64_t rev)
        override {
        std::lock_guard<std::mutex> lock(m_);
        ++overlayUpdateCount_;
        lastOverlayUpdatePlugin_  = plugin;
        lastOverlayUpdatePayload_ = payload;
        lastOverlayUpdateRev_     = rev;
    }

    /// 要 / 不要远端广播的名单（记下来供用例断言）
    void watchBroadcasts(
        const std::vector<std::string>& watch,
        const std::vector<std::string>& unwatch
    ) override {
        std::lock_guard<std::mutex> lock(m_);
        ++watchCallCount_;
        lastWatch_   = watch;
        lastUnwatch_ = unwatch;
        for (const auto& id : watch) {
            watchRequested_.insert(id);
        }
        for (const auto& id : unwatch) {
            watchRequested_.erase(id);
        }
    }

    /// 当前被请求（还没退）的远端广播
    std::set<std::string> watchRequested() const {
        std::lock_guard<std::mutex> lock(m_);
        return watchRequested_;
    }

    /// 工具装饰更新信号（按 toolCallId 逐个记）
    void onToolDecorUpdated(const std::string& toolCallId) override {
        std::lock_guard<std::mutex> lock(m_);
        ++toolDecorUpdated_;
        lastDecorToolCallId_ = toolCallId;
        decorUpdatedIds_.push_back(toolCallId);
    }

    /// 工具行结果更新信号
    void onToolRenderUpdated(
        const std::string& toolCallId,
        const std::string& /*toolName*/
    ) override {
        std::lock_guard<std::mutex> lock(m_);
        ++toolRenderUpdated_;
        lastRenderToolCallId_ = toolCallId;
    }

    int toolDecorUpdated() const {
        std::lock_guard<std::mutex> lock(m_);
        return toolDecorUpdated_;
    }

    std::string lastDecorToolCallId() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastDecorToolCallId_;
    }

    std::vector<std::string> decorUpdatedIds() const {
        std::lock_guard<std::mutex> lock(m_);
        return decorUpdatedIds_;
    }

    int toolRenderUpdated() const {
        std::lock_guard<std::mutex> lock(m_);
        return toolRenderUpdated_;
    }

    std::string lastRenderToolCallId() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastRenderToolCallId_;
    }

    int watchCallCount() const {
        std::lock_guard<std::mutex> lock(m_);
        return watchCallCount_;
    }

    // ---- 读取 (加锁) ----
    int contentRegistered() const {
        std::lock_guard<std::mutex> lock(m_);
        return contentRegistered_;
    }

    int contentUpdated() const {
        std::lock_guard<std::mutex> lock(m_);
        return contentUpdated_;
    }

    /// 最近一次收到内容更新通知的短 id
    std::string lastContentId() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastContentId_;
    }

    int contentRemoved() const {
        std::lock_guard<std::mutex> lock(m_);
        return contentRemoved_;
    }

    /// 插槽增量推送的次数
    int slotChangedCount() const {
        std::lock_guard<std::mutex> lock(m_);
        return slotChanged_;
    }

    /// 最后一次插槽增量的内容 (JSON 文本)
    std::string lastSlotDelta() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastSlotDelta_;
    }

    /// 全部插槽增量 (按到达顺序)
    std::vector<std::string> slotDeltas() const {
        std::lock_guard<std::mutex> lock(m_);
        return slotDeltas_;
    }

    int toastCount() const {
        std::lock_guard<std::mutex> lock(m_);
        return toastCount_;
    }

    int sendCount() const {
        std::lock_guard<std::mutex> lock(m_);
        return sendCount_;
    }

    int dataUpCount() const {
        std::lock_guard<std::mutex> lock(m_);
        return dataUpCount_;
    }

    int overlayOpenCount() const {
        std::lock_guard<std::mutex> lock(m_);
        return overlayOpenCount_;
    }

    int overlayCloseCount() const {
        std::lock_guard<std::mutex> lock(m_);
        return overlayCloseCount_;
    }

    int overlayUpdateCount() const {
        std::lock_guard<std::mutex> lock(m_);
        return overlayUpdateCount_;
    }

    std::string lastOverlayUpdatePlugin() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastOverlayUpdatePlugin_;
    }

    std::string lastOverlayUpdatePayload() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastOverlayUpdatePayload_;
    }

    /// 最后一次 overlay 更新的结果版本
    uint64_t lastOverlayUpdateRev() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastOverlayUpdateRev_;
    }

    int lastOverlayType() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastOverlayType_;
    }

    std::string lastOverlayPlugin() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastOverlayPlugin_;
    }

    std::string lastOverlayTitle() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastOverlayTitle_;
    }

    std::string lastOverlayPayload() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastOverlayPayload_;
    }

    std::string lastSent() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastSent_;
    }

    std::string lastToast() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastToast_;
    }

    int lastToastLvl() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastToastLvl_;
    }

    std::string lastDataTopic() const {
        std::lock_guard<std::mutex> lock(m_);
        return lastDataTopic_;
    }

    /// 某主题是否曾经上行过 (插件回调异步执行, 多条上行的先后不固定)
    bool hasDataTopic(const std::string& topic) const {
        std::lock_guard<std::mutex> lock(m_);
        for (const auto& t : dataUpTopics_) {
            if (t == topic) {
                return true;
            }
        }
        return false;
    }

private:

    mutable std::mutex m_;
    int                contentRegistered_ = 0;
    int                contentUpdated_    = 0;
    int                contentRemoved_    = 0;
    int                slotChanged_       = 0;
    std::string        lastSlotDelta_;
    std::vector<std::string> slotDeltas_;
    std::string        lastContentSlot_;
    std::string        lastContentId_;
    int                toastCount_            = 0;
    int                sendCount_             = 0;
    int                dataUpCount_           = 0;
    int                overlayOpenCount_      = 0;
    int                overlayCloseCount_     = 0;
    int                overlayUpdateCount_    = 0;
    int                watchCallCount_        = 0;
    int                toolDecorUpdated_      = 0;
    int                toolRenderUpdated_     = 0;
    std::string        lastDecorToolCallId_;
    std::string        lastRenderToolCallId_;
    std::vector<std::string> decorUpdatedIds_;
    std::vector<std::string>   lastWatch_;
    std::vector<std::string>   lastUnwatch_;
    std::set<std::string>      watchRequested_;
    int                lastToastLvl_          = 0;
    int                lastOverlayType_       = -1;
    std::string        lastToast_;
    std::string        lastSent_;
    std::string        lastDataTopic_;
    std::string        lastDataJson_;
    std::vector<std::string> dataUpTopics_; ///< 全部上行主题 (按到达顺序)
    std::string        lastOverlayPlugin_;
    std::string        lastOverlayTitle_;
    std::string        lastOverlayPayload_;
    std::string        lastOverlayExtra_;
    std::string        lastOverlayClosePlugin_;
    std::string        lastOverlayUpdatePlugin_;
    std::string        lastOverlayUpdatePayload_;
    uint64_t           lastOverlayUpdateRev_ = 0;
};

/// 一次插槽操作 (激活 / 作用域 / 候选 ...) 的回调结果
///
/// 操作在 client io 线程上执行, 回调可能晚些才到; 测试协程poll 这个对象等结果。
struct SlotOpSink : std::enable_shared_from_this<SlotOpSink> {
    std::atomic<bool> done{false};
    mutable std::mutex m;
    utilxx_base::Json  result = utilxx_base::Json::object();

    std::function<void(utilxx_base::Json)> fn() {
        auto self = shared_from_this();
        return [self](utilxx_base::Json value) {
            std::lock_guard<std::mutex> lock(self->m);
            self->result = std::move(value);
            self->done.store(true, std::memory_order_release);
        };
    }

    bool finished() const {
        return done.load(std::memory_order_acquire);
    }

    utilxx_base::Json value() const {
        std::lock_guard<std::mutex> lock(m);
        return result;
    }
};

/// 工具特化渲染的测试视图 (折叠内容与展开内容各查一次, 与 UI 线程同一路径)
struct RenderedTool {
    std::string       displayName; ///< 同步查表的生效显示名 (未命中时为原始工具名)
    std::string       summary;     ///< 折叠内容 (不含分隔符 " · ")
    utilxx_base::Json items;       ///< 展开内容
    bool              matched          = false; ///< 折叠内容非空 (有自定义内容)
    bool              collapsedPending = false; ///< 折叠内容未就绪且没有上一份
    bool              expandedPending  = false; ///< 展开内容未就绪且没有上一份
};

/// 展开内容查询模型: UI 线程只读缓存, 未命中时提交一次请求再等结果写入
asio::awaitable<agentxx::plugin::ClientToolExpandedResult> queryExpandedAsync(
    const std::shared_ptr<agentxx::plugin::ClientPluginManager>& mgr,
    const std::string&                                           toolCallId,
    const std::string&                                           toolName,
    const std::string&                                           argsJson,
    const std::string&                                           resultText,
    bool                                                         isFinished,
    bool                                                         isError,
    int                                                          maxWidth
) {
    auto reg   = mgr->uiRegistrySnapshot();
    auto cache = mgr->toolRenderCache();
    auto res   = agentxx::plugin::renderClientToolExpanded(
        reg.get(),
        cache.get(),
        toolCallId,
        toolName,
        argsJson,
        resultText,
        isFinished,
        isError,
        maxWidth
    );
    if (!res.pending) {
        co_return res;
    }
    agentxx::plugin::ClientToolRenderRequest req;
    req.toolCallId = toolCallId;
    req.toolName   = toolName;
    req.argsJson   = argsJson;
    req.resultText = resultText;
    req.part       = agentxx::plugin::ClientToolRenderPart::Expanded;
    req.isFinished = isFinished;
    req.isError    = isError;
    req.maxWidth   = maxWidth;
    const std::string key = agentxx::plugin::ClientToolRenderRequest::keyFor(
        toolCallId,
        toolName,
        agentxx::plugin::ClientToolRenderPart::Expanded
    );
    const uint64_t hash = req.inputHash();
    mgr->requestToolRender(req);
    // 请求可能内联执行 (本协程与 manager 同 executor), 否则让出执行权等它完成
    for (int i = 0; i < 500 && !cache->lookup(key, hash); ++i) {
        co_await sleepMs(1);
    }
    auto reg2 = mgr->uiRegistrySnapshot();
    co_return agentxx::plugin::renderClientToolExpanded(
        reg2.get(),
        cache.get(),
        toolCallId,
        toolName,
        argsJson,
        resultText,
        isFinished,
        isError,
        maxWidth
    );
}

/// 工具特化渲染模型:
/// - 显示名: 同步查表 (decor > 注册表), 不投递请求
/// - 折叠内容 / 展开内容: 各自只读缓存, 未命中时提交一次请求并等结果写入,
///   再从缓存读取 (UI 线程只读主程序语义快照, 不进入插件代码)
asio::awaitable<RenderedTool> renderToolAsync(
    const std::shared_ptr<agentxx::plugin::ClientPluginManager>& mgr,
    std::string                                                  toolCallId,
    std::string                                                  toolName,
    std::string                                                  argsJson,
    std::string                                                  resultText,
    bool                                                         isFinished,
    bool                                                         isError,
    int                                                          maxWidth
) {
    RenderedTool out;
    auto         reg = mgr->uiRegistrySnapshot();
    auto         cache = mgr->toolRenderCache();
    const auto   name
        = agentxx::plugin::toolDisplayNameFor(reg.get(), toolCallId, toolName);
    out.displayName = name.empty() ? toolName : std::string{name};

    // 折叠内容
    auto collapsed = agentxx::plugin::renderClientToolCollapsed(
        reg.get(),
        cache.get(),
        toolCallId,
        toolName,
        argsJson,
        resultText,
        isFinished,
        isError,
        maxWidth
    );
    if (collapsed.pending) {
        agentxx::plugin::ClientToolRenderRequest req;
        req.toolCallId = toolCallId;
        req.toolName   = toolName;
        req.argsJson   = argsJson;
        req.resultText = resultText;
        req.part       = agentxx::plugin::ClientToolRenderPart::Collapsed;
        req.isFinished = isFinished;
        req.isError    = isError;
        req.maxWidth   = maxWidth;
        const std::string key = agentxx::plugin::ClientToolRenderRequest::keyFor(
            toolCallId,
            toolName,
            agentxx::plugin::ClientToolRenderPart::Collapsed
        );
        const uint64_t hash = req.inputHash();
        mgr->requestToolRender(req);
        for (int i = 0; i < 500 && !cache->lookup(key, hash); ++i) {
            co_await sleepMs(1);
        }
        auto reg2  = mgr->uiRegistrySnapshot();
        collapsed  = agentxx::plugin::renderClientToolCollapsed(
            reg2.get(),
            cache.get(),
            toolCallId,
            toolName,
            argsJson,
            resultText,
            isFinished,
            isError,
            maxWidth
        );
    }
    out.summary          = collapsed.text;
    out.matched          = !collapsed.text.empty();
    out.collapsedPending = collapsed.pending;

    // 展开内容 (调用方会渲染展开体时才需要; 测试里总是查一次)
    auto expanded          = co_await queryExpandedAsync(
        mgr,
        toolCallId,
        toolName,
        argsJson,
        resultText,
        isFinished,
        isError,
        maxWidth
    );
    out.items           = std::move(expanded.items);
    out.expandedPending = expanded.pending;
    co_return out;
}

// ---- 声明式界面的测试生成函数 ----

/// 生成函数的现场 (测试自己持有, 必须在内容撤销之后再释放)
struct UiGenProbe {
    std::atomic<int> calls{0};
    int              delayMs = 0;
    bool             fail    = false;
};

/// 固定文档的生成函数（用来看绑定重算 / `follow` / 通知次数）
///
/// 文档由外面写好放在探针里，每次生成原样交回；只数调用次数。
struct UiDocProbe {
    std::atomic<int> calls{0};
    std::string      doc;
};

void PLUGINXX_CALL testFixedDocGenerate(
    const PluginxxHost*           /*host*/,
    const PluginxxStringView*     /*ctx*/,
    void*                         ud,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               /*error_out*/
) {
    auto* probe = static_cast<UiDocProbe*>(ud);
    if (probe == nullptr || notify == nullptr || notify->done == nullptr) {
        return;
    }
    ++probe->calls;
    const std::string        payload = std::string{"{\"json\":"} + probe->doc + "}";
    const PluginxxStringView view{payload.data(), payload.size()};
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &view);
}

/// 生成函数: 数次数 + 把上下文原样放进 `data`
/// - `delayMs > 0` 时先睡一下 (抛给“插件卡住时界面不阻塞”的用例)
/// - `fail` 时用失败状态交回 (主程序保留上一份内容)
void PLUGINXX_CALL testUiGenerate(
    const PluginxxHost*           /*host*/,
    const PluginxxStringView*     ctx,
    void*                         ud,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               /*error_out*/
) {
    auto* probe = static_cast<UiGenProbe*>(ud);
    if (probe == nullptr || notify == nullptr || notify->done == nullptr) {
        return;
    }
    if (probe->delayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{probe->delayMs});
    }
    if (probe->fail) {
        const std::string        reason{"generate failed on purpose"};
        const PluginxxStringView view{reason.data(), reason.size()};
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_FAILED, &view);
        return;
    }
    const int n = probe->calls.fetch_add(1) + 1;
    utilxx_base::Json block;
    block["kind"] = "Text";
    block["text"] = fmt::format("n={}", n);
    utilxx_base::Json doc;
    doc["blocks"] = utilxx_base::Json::array({block});
    utilxx_base::Json body;
    body["json"] = doc;
    if (ctx != nullptr && ctx->data != nullptr) {
        body["data"] = utilxx_base::Json::parse(
            std::string{ctx->data, static_cast<size_t>(ctx->size)}
        );
    }
    const std::string        payload = body.dump();
    const PluginxxStringView view{payload.data(), payload.size()};
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &view);
}

/// 工具行内容的测试生成函数 (声明式写法)
/// - 折叠头 (`values["scope:agentxx.part"] == "summary"`) 给一行文本的块
/// - 展开体 (其余 part) 给一块 Text (带这次调用的参数)
/// 同时把收到的上下文顺序记进 [g_toolRowContexts], 供用例检查"只给声明过的广播 + 作用域"。
std::vector<std::string> g_toolRowContexts;

void PLUGINXX_CALL testToolRowGenerate(
    const PluginxxHost*           /*host*/,
    const PluginxxStringView*     ctx,
    void*                         /*ud*/,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               /*error_out*/
) {
    if (notify == nullptr || notify->done == nullptr) {
        return;
    }
    const std::string ctxText
        = (ctx != nullptr && ctx->data != nullptr)
              ? std::string{ctx->data, static_cast<size_t>(ctx->size)}
              : std::string{"{}"};
    g_toolRowContexts.push_back(ctxText);
    utilxx_base::Json parsed;
    try {
        parsed = utilxx_base::Json::parse(ctxText);
    } catch (...) {
        parsed = utilxx_base::Json::object();
    }
    const auto  argsIt = parsed.find("args");
    const auto* argsObj = (argsIt != parsed.end() && argsIt->is_object()) ? &*argsIt : nullptr;
    const auto  valuesIt = parsed.find("values");
    const auto* values
        = (valuesIt != parsed.end() && valuesIt->is_object()) ? &*valuesIt : nullptr;
    std::string part;
    std::string args;
    if (values != nullptr) {
        part = values->value(std::string{"scope:agentxx.part"}, std::string{});
    }
    if (argsObj != nullptr) {
        const auto toolIt = argsObj->find("tool");
        if (toolIt != argsObj->end() && toolIt->is_object()) {
            args = toolIt->value("args", std::string{});
        }
    }
    utilxx_base::Json doc   = utilxx_base::Json::object();
    utilxx_base::Json block = utilxx_base::Json::object();
    if (part == "summary") {
        block["kind"] = "Text";
        block["text"] = "summary line";
    } else {
        block["kind"]  = "Text";
        block["text"]  = "body " + args;
    }
    doc["blocks"] = utilxx_base::Json::array({block});
    utilxx_base::Json body = utilxx_base::Json::object();
    body["json"]           = doc;
    const std::string        payload = body.dump();
    const PluginxxStringView view{payload.data(), payload.size()};
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &view);
}

/// 工具行内容: 生成结果里带 `broadcasts` + `$bind`（静态生成器也能写绑定）
///
/// - 折叠头与展开体交回同一份文档, 区别只是主程序取纯文本还是取块数组；
/// - `delayMs` 用于"结果还没到就被失效"的用例。
struct ToolRowBindProbe {
    std::atomic<int> calls{0};
    int              delayMs = 0;
    std::string      topic; ///< 绑定的广播 id
    std::string      field; ///< 读它的哪个字段（`value` 等）
};

void PLUGINXX_CALL testToolRowBindGenerate(
    const PluginxxHost*           /*host*/,
    const PluginxxStringView*     /*ctx*/,
    void*                         ud,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               /*error_out*/
) {
    auto* probe = static_cast<ToolRowBindProbe*>(ud);
    if (probe == nullptr || notify == nullptr || notify->done == nullptr) {
        return;
    }
    if (probe->delayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{probe->delayMs});
    }
    ++probe->calls;
    utilxx_base::Json bind = utilxx_base::Json::object();
    bind["expr"]           = std::string{"vol."} + probe->field;
    utilxx_base::Json text  = utilxx_base::Json::object();
    text["$bind"]          = bind;
    utilxx_base::Json block = utilxx_base::Json::object();
    block["kind"]          = "Text";
    block["text"]          = text;
    // 第二块读工具调用数据: 文档里的 `args.tool` 就是这次调用的数据
    utilxx_base::Json nameText  = utilxx_base::Json::object();
    nameText["$bind"]          = std::string{"args.tool.name"};
    utilxx_base::Json nameBlock = utilxx_base::Json::object();
    nameBlock["kind"]          = "Text";
    nameBlock["text"]          = nameText;
    utilxx_base::Json doc    = utilxx_base::Json::object();
    doc["broadcasts"]        = utilxx_base::Json::object();
    doc["broadcasts"]["vol"] = probe->topic;
    doc["blocks"]            = utilxx_base::Json::array({block, nameBlock});
    utilxx_base::Json body   = utilxx_base::Json::object();
    body["json"]             = doc;
    const std::string        payload = body.dump();
    const PluginxxStringView view{payload.data(), payload.size()};
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &view);
}

asio::awaitable<TestResult> run_client_plugin_tests() {
    g_client_plugin_passed = 0;
    g_client_plugin_failed = 0;
    auto ex      = co_await asio::this_coro::executor;
    auto adapter = std::make_shared<MockPluginUiAdapter>();
    auto mgr     = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
    mgr->setUiAdapter(adapter);
    mgr->setSessionId("sess-test");

    // ---- 1. 加载 example_plugin (client 入口) ----
    auto path = findExamplePluginPath();
    XX_TEST_EXPECT_TRUE(path.find("example_plugin") != std::string::npos);
    auto inst = co_await mgr->loadNativeAsync(path);
    XX_TEST_EXPECT_TRUE(inst != nullptr);
    if (!inst) {
        co_return TestResult{g_client_plugin_passed, g_client_plugin_failed};
    }
    XX_TEST_EXPECT_EQ(inst->name, "example_plugin");
    // 首次加载插件时管理器自动起插件执行线程 (不再有开关): 插件代码不在 client io 线程
    XX_TEST_EXPECT_TRUE(mgr->hasPluginExecutor());

    // ---- 2. UI 注册表 ----
    // 三处展示位置都是"声明项 + 内容": 界面只读内容快照 (一条绘制路径)
    try {
        auto reg = mgr->uiRegistrySnapshot();
        XX_TEST_EXPECT_TRUE(reg != nullptr);
        if (reg) {
            XX_TEST_EXPECT_TRUE(reg->commands.size() >= 2);
        }
        // 内容由 start 事务注册并推一份初始文档 (推送是提交即返回, 等它落到快照上)
        XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
            auto snap = mgr->uiContentSnapshot();
            if (!snap) {
                return false;
            }
            const auto* status = snap->contentOf(
                agentxx::plugin::kClientUiSlotStatus,
                "example_plugin.turns"
            );
            return status != nullptr && status->hasResult
                && status->json.find("turns: 0") != std::string::npos;
        }));
        if (auto uiSnap = mgr->uiContentSnapshot()) {
            const auto* status = uiSnap->contentOf(
                agentxx::plugin::kClientUiSlotStatus,
                "example_plugin.turns"
            );
            XX_TEST_EXPECT_TRUE(status != nullptr);
            if (status != nullptr) {
                // 状态栏项的文档是 `{"blocks":[…]}`: 只画一行文本
                XX_TEST_EXPECT_TRUE(
                    status->document != nullptr && !status->document->blocks.empty()
                );
            }
            const auto* panel = uiSnap->contentOf(
                agentxx::plugin::kClientUiSlotPanel,
                "example_plugin.panel"
            );
            XX_TEST_EXPECT_TRUE(panel != nullptr);
            if (panel != nullptr) {
                XX_TEST_EXPECT_TRUE(panel->hasResult);
                XX_TEST_EXPECT_EQ(panel->title, "Example");
            }
            const auto* info = uiSnap->contentOf(
                agentxx::plugin::kClientUiSlotInfo,
                "example_plugin.info"
            );
            XX_TEST_EXPECT_TRUE(info != nullptr);
            if (info != nullptr) {
                XX_TEST_EXPECT_TRUE(info->hasResult);
                XX_TEST_EXPECT_EQ(info->title, "Example Info");
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 2. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 2. threw an unknown exception" << std::endl;
    }
    XX_TEST_EXPECT_TRUE(mgr->hasCommand("example"));
    XX_TEST_EXPECT_TRUE(mgr->hasCommand("example_toast"));

    // ---- 2.4 接口表: `<应用名>.net` (客户端也提供网络能力) ----
    try {
        auto interfaceNet = agentxx::plugin::queryInterface<PluginxxNetInterface>(
            inst->hostView(),
            AGENTXX_INTERFACE_NET
        );
        XX_TEST_EXPECT_TRUE(interfaceNet != nullptr);
        if (interfaceNet) {
            XX_TEST_EXPECT_EQ(interfaceNet->version, PLUGINXX_INTERFACE_NET_VERSION);

            // 表入口是异步操作约定: 提交后结果经完成回调交回 (client io 线程)
            struct WaitDone {
                std::mutex              mutex;
                bool                    done   = false;
                int32_t                 status = PLUGINXX_OPERATOR_FAILED;
                std::string             payload;
            };
            auto submitNet = [&](const char* opText, const char* argsText) {
                auto               state = std::make_shared<WaitDone>();
                PluginxxStringView opSv
                    = agentxx::plugin::PluginStringView::from(opText, std::strlen(opText));
                PluginxxStringView argsSv
                    = agentxx::plugin::PluginStringView::from(argsText, std::strlen(argsText));
                int64_t        requestId = 0;
                PluginxxString err{};
                auto*          handle   = interfaceNet->call(
                    inst->hostView(),
                    &opSv,
                    &argsSv,
                    &requestId,
                    [](void* ud, int32_t status, const PluginxxStringView* payload) {
                        auto* s = static_cast<WaitDone*>(ud);
                        std::lock_guard<std::mutex> lk(s->mutex);
                        s->done   = true;
                        s->status = status;
                        if (payload && payload->data) {
                            s->payload.assign(payload->data, static_cast<size_t>(payload->size));
                        }
                    },
                    state.get(),
                    &err
                );
                if (handle == nullptr) {
                    std::lock_guard<std::mutex> lk(state->mutex);
                    state->done = true;
                    if (err.data) {
                        state->payload.assign(err.data, static_cast<size_t>(err.size));
                        agentxx::plugin::PluginString::free(inst->hostView(), &err);
                    }
                }
                return state;
            };
            auto waitNet = [&](const std::shared_ptr<WaitDone>& state) -> asio::awaitable<bool> {
                for (int i = 0; i < 400; ++i) {
                    {
                        std::lock_guard<std::mutex> lk(state->mutex);
                        if (state->done) {
                            co_return true;
                        }
                    }
                    co_await sleepMs(5);
                }
                co_return false;
            };

            // net.info: 服务/连接快照, 空闲时也是合法结果
            {
                auto state = submitNet("net.info", "{}");
                XX_TEST_EXPECT_TRUE(co_await waitNet(state));
                XX_TEST_EXPECT_EQ(state->status, PLUGINXX_OPERATOR_OK);
                XX_TEST_EXPECT_TRUE(state->payload.find("\"ok\":true") != std::string::npos);
            }

            // 未知 op: 参数层拒绝 (不是"业务失败"), 返回 NULL + 原因
            {
                PluginxxStringView opSv
                    = agentxx::plugin::PluginStringView::from("net.no_such_op", 15);
                PluginxxStringView argsSv = agentxx::plugin::PluginStringView::from("{}", 2);
                PluginxxString     err{};
                int64_t            requestId = 0;
                auto*              handle    = interfaceNet->call(
                    inst->hostView(),
                    &opSv,
                    &argsSv,
                    &requestId,
                    nullptr,
                    nullptr,
                    &err
                );
                XX_TEST_EXPECT_TRUE(handle == nullptr);
                if (err.data) {
                    agentxx::plugin::PluginString::free(inst->hostView(), &err);
                }
            }

            // cancel 不存在的请求: 参数层给出 NOT_FOUND
            {
                PluginxxString out{};
                XX_TEST_EXPECT_EQ(interfaceNet->cancel(inst->hostView(), 999999, &out),
                                  PLUGINXX_RESULT_ERROR_NOT_FOUND);
                if (out.data) {
                    agentxx::plugin::PluginString::free(inst->hostView(), &out);
                }
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 2.4 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 2.4 threw an unknown exception" << std::endl;
    }

    // ---- 2.5 接口表: agentxx.client.self get_language / set_language ----
    try {
        auto interfaceSelf = agentxx::plugin::queryInterface<AgentxxClientSelfInterface>(
            inst->hostView(),
            AGENTXX_INTERFACE_CLIENT_SELF
        );
        XX_TEST_EXPECT_TRUE(interfaceSelf != nullptr);
        if (interfaceSelf) {
            XX_TEST_EXPECT_EQ(interfaceSelf->version, AGENTXX_INTERFACE_CLIENT_SELF_VERSION);
            auto host  = inst->hostView();
            auto getLanguage = [&]() {
                return clientCall(host, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return interfaceSelf->get_language(host, cb, ud, err);
                });
            };            auto setLanguage = [&](std::string_view lang) {
                auto sv = agentxx::plugin::PluginStringView::from(lang.data(), lang.size());
                return clientCall(host, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return interfaceSelf->set_language(host, &sv, cb, ud, err);
                });
            };
            // 默认语言为 "en"
            {
                const auto lang = getLanguage();
                XX_TEST_EXPECT_TRUE(lang.ok());
                XX_TEST_EXPECT_EQ(lang.payload, std::string("en"));
            }
            // 设置语言为 "zh-cn"
            {
                XX_TEST_EXPECT_TRUE(setLanguage("zh-cn").ok());
                const auto lang = getLanguage();
                XX_TEST_EXPECT_TRUE(lang.ok());
                XX_TEST_EXPECT_EQ(lang.payload, std::string("zh-cn"));
            }
            // 不支持 auto, 传 auto 回退为 en
            {
                XX_TEST_EXPECT_TRUE(setLanguage("auto").ok());
                const auto lang = getLanguage();
                XX_TEST_EXPECT_TRUE(lang.ok());
                XX_TEST_EXPECT_EQ(lang.payload, std::string("en"));
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 2.5 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 2.5 threw an unknown exception" << std::endl;
    }
    XX_TEST_EXPECT_FALSE(mgr->hasCommand("no_such_command"));

    // 三处位置都是"声明项 + 内容": 适配器收到的是内容注册与更新信号
    XX_TEST_EXPECT_TRUE(adapter->contentRegistered() >= 3);
    XX_TEST_EXPECT_TRUE(adapter->contentUpdated() >= 3);

    // ---- 3. 事件分发 ----
    // READY: 插件回调更新状态栏 + 跨端 send_plugin_data("hello");
    //        插件事件分发完成后主程序上报 client_interfaces (三期6, 镜像
    //        server_plugins —— agent 侧插件据此知道 client 接口集)
    mgr->onReady();
    // 插件 READY 处理器在插件执行线程上跑, 主程序的接口集上报在 io 线程先发出:
    // 两条上行都会到, 但先后不固定, 所以按主题查找而不看最后一条
    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return adapter->dataUpCount() >= 2; }));
    XX_TEST_EXPECT_TRUE(adapter->hasDataTopic("agentxx.client.host.client_interfaces"));
    XX_TEST_EXPECT_TRUE(adapter->hasDataTopic("agentxx.client.plugin.example_plugin.hello"));

    // TURN_END: 状态栏项文本更新 (turns: 1)
    {
        agentxx::agent::WireTurnResult r;
        r.sessionId = "sess-test";
        r.hasError  = false;
        mgr->onTurnResult(r);
    }
    // TURN_END 的处理在插件执行线程上: 等这次回调整段跑完再断言
    // (状态栏项与 Info 段落同属一次回调, 只等其中一个会漏)
    co_await drainPlugin(mgr, "example_plugin");
    // 状态栏项与 Info 段落都由同一次回调推内容 (推送提交即返回, 等它落到快照上)
    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
        auto snap = mgr->uiContentSnapshot();
        if (!snap) {
            return false;
        }
        const auto* status = snap->contentOf(
            agentxx::plugin::kClientUiSlotStatus,
            "example_plugin.turns"
        );
        return status != nullptr && status->json.find("turns: 1") != std::string::npos;
    }));
    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
        auto snap = mgr->uiContentSnapshot();
        if (!snap) {
            return false;
        }
        const auto* info = snap->contentOf(
            agentxx::plugin::kClientUiSlotInfo,
            "example_plugin.info"
        );
        if (info == nullptr || !info->document || info->document->blocks.empty()) {
            return false;
        }
        const auto& first = info->document->blocks.front();
        if (first == nullptr) {
            return false;
        }
        const auto* text = pluginxx::ui::as<pluginxx::ui::TextItem>(*first);
        return text != nullptr && text->text.fallback == "Turns: 1";
    }));
    XX_TEST_EXPECT_TRUE(adapter->contentUpdated() >= 1);

    // USER_INPUT: 通知事件 (payload 含 text)
    mgr->onUserInput("sess-test", "hello world");

    // PLUGIN_DATA: 面板内容更新 (adapter onPanelUpdated)
    {
        agentxx::agent::WirePluginData d;
        d.topic = "plugin.example_plugin.progress";
        d.data  = R"({"done":1})";
        mgr->onPluginData(d);
    }
    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
        auto snap = mgr->uiContentSnapshot();
        if (!snap) {
            return false;
        }
        const auto* panel = snap->contentOf(
            agentxx::plugin::kClientUiSlotPanel,
            "example_plugin.panel"
        );
        return panel != nullptr
            && panel->json.find("plugin.example_plugin.progress") != std::string::npos;
    }));

    // ---- 4. 命令执行 ----
    // /example (send 动作)
    mgr->invokeCommand("example", R"({"text":"hi"})");
    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return adapter->sendCount() >= 1; }));
    XX_TEST_EXPECT_EQ(adapter->sendCount(), 1);
    XX_TEST_EXPECT_TRUE(adapter->lastSent().find("Hello from example plugin") != std::string::npos);
    XX_TEST_EXPECT_TRUE(adapter->lastSent().find("(hi)") != std::string::npos);

    // example_toast (toast 动作)
    mgr->invokeCommand("example_toast", R"({"text":"notice"})");
    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return adapter->toastCount() >= 1; }));
    XX_TEST_EXPECT_EQ(adapter->toastCount(), 1);
    XX_TEST_EXPECT_EQ(adapter->lastToast(), "notice");
    XX_TEST_EXPECT_EQ(adapter->lastToastLvl(), 1);

    // 未注册命令: 记日志不崩溃
    mgr->invokeCommand("no_such_command", "{}");

    // ---- 5. 跨端数据 (agentxx.client.wire 接口表 send_plugin_data 路径) ----
    try {
        // 通用能力表在 client 侧同样可查 (双端插件的 client 入口也能注册能力)
        XX_TEST_EXPECT_TRUE(
            agentxx::plugin::ClientInterfaces::query(inst->hostView()).capabilities != nullptr
        );
        // client 入口登记的 `example.demo`: 插件写短名, 主程序补 `plugin.<插件 id>.`
        XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
            return mgr->hasCapability("plugin.example_plugin.example.demo") > 0;
        }));
        const auto demoCall = co_await invokeCapability(
            mgr,
            inst.get(),
            "plugin.example_plugin.example.demo"
        );
        XX_TEST_EXPECT_TRUE(demoCall.accepted);
        XX_TEST_EXPECT_TRUE(demoCall.done);
        XX_TEST_EXPECT_EQ(demoCall.status, PLUGINXX_OPERATOR_OK);
        XX_TEST_EXPECT_TRUE(demoCall.payload.find("example_plugin") != std::string::npos);

        const auto wire = agentxx::plugin::ClientInterfaces::query(inst->hostView()).wire;
        XX_TEST_EXPECT_TRUE(wire != nullptr && wire->send_plugin_data != nullptr);
        auto host = inst->hostView();
        // 主题写全名: `agentxx.client.plugin.<本实例插件名>.<事件>`
        auto sendData = [&](std::string_view topic, std::string_view json) {
            auto topicSv = agentxx::plugin::PluginStringView::from(topic.data(), topic.size());
            auto jsonSv  = agentxx::plugin::PluginStringView::from(json.data(), json.size());
            return clientCall(host, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return wire->send_plugin_data(host, &topicSv, &jsonSv, cb, ud, err);
            });
        };
        const auto sent = sendData("agentxx.client.plugin.example_plugin.rebuild", R"({"x":1})");
        XX_TEST_EXPECT_TRUE(sent.ok());

        // 不在自己那一族里的主题被拒 (框架只校验不补前缀)
        // - 形状合法但主题不在自己那一族: 受理后按失败交回 (主程序记警告)
        const auto rejected = sendData("rebuild", "{}");
        XX_TEST_EXPECT_FALSE(rejected.ok());
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 5. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 5. threw an unknown exception" << std::endl;
    }
    XX_TEST_EXPECT_TRUE(adapter->dataUpCount() >= 2);
    XX_TEST_EXPECT_EQ(adapter->lastDataTopic(), "agentxx.client.plugin.example_plugin.rebuild");

    // ---- 6. disable / enable ----
    co_await mgr->disable("example_plugin");
    {
        auto reg = mgr->uiRegistrySnapshot();
        XX_TEST_EXPECT_TRUE(reg != nullptr);
        if (reg) {
            bool any = false;
            for (const auto& c : reg->commands) {
                if (c.plugin == "example_plugin") {
                    any = true;
                }
            }
            XX_TEST_EXPECT_FALSE(any); // 全部移除
        }
    }
    // 内容跟着实例撤销 (声明项与内容一起摘)
    {
        auto snap      = mgr->uiContentSnapshot();
        bool anyContent = false;
        if (snap) {
            anyContent
                = snap->contentOf(agentxx::plugin::kClientUiSlotStatus, "example_plugin.turns")
                      != nullptr
                || snap->contentOf(agentxx::plugin::kClientUiSlotPanel, "example_plugin.panel")
                       != nullptr
                || snap->contentOf(agentxx::plugin::kClientUiSlotInfo, "example_plugin.info")
                       != nullptr;
        }
        XX_TEST_EXPECT_FALSE(anyContent);
    }
    XX_TEST_EXPECT_FALSE(mgr->hasCommand("example"));
    // disable 期间命令不执行
    mgr->invokeCommand("example", R"({"text":"x"})");
    XX_TEST_EXPECT_EQ(adapter->sendCount(), 1); // 未增加

    co_await mgr->enable("example_plugin");
    // 启用走 client start 事务 (client io 线程异步执行): 等待 UI 注册恢复
    for (int i = 0; i < 200 && !mgr->hasCommand("example"); ++i) {
        co_await sleepMs(5);
    }
    {
        auto reg    = mgr->uiRegistrySnapshot();
        bool hasCmd = false;
        if (reg) {
            for (const auto& c : reg->commands) {
                if (c.name == "example") {
                    hasCmd = true;
                }
            }
        }
        XX_TEST_EXPECT_TRUE(hasCmd);
    }
    // 内容由 start 事务重新注册, 注册完先推一份初始文档 (推送提交即返回, 等它写进快照)
    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
        auto snap = mgr->uiContentSnapshot();
        if (!snap) {
            return false;
        }
        return snap->contentOf(agentxx::plugin::kClientUiSlotStatus, "example_plugin.turns")
                   != nullptr
            && snap->contentOf(agentxx::plugin::kClientUiSlotInfo, "example_plugin.info")
                   != nullptr;
    }));
    XX_TEST_EXPECT_TRUE(mgr->hasCommand("example"));

    // ---- 7. unload 清理 ----
    bool unloaded = co_await mgr->unloadAsync("example_plugin");
    XX_TEST_EXPECT_TRUE(unloaded);
    {
        auto reg = mgr->uiRegistrySnapshot();
        bool any = false;
        if (reg) {
            for (const auto& c : reg->commands) {
                if (c.plugin == "example_plugin") {
                    any = true;
                }
            }
        }
        XX_TEST_EXPECT_FALSE(any);
    }
    // 卸载时声明项与内容一起撤销
    {
        auto snap       = mgr->uiContentSnapshot();
        bool anyContent = false;
        if (snap) {
            anyContent
                = snap->contentOf(agentxx::plugin::kClientUiSlotStatus, "example_plugin.turns")
                      != nullptr
                || snap->contentOf(agentxx::plugin::kClientUiSlotPanel, "example_plugin.panel")
                       != nullptr
                || snap->contentOf(agentxx::plugin::kClientUiSlotInfo, "example_plugin.info")
                       != nullptr;
        }
        XX_TEST_EXPECT_FALSE(anyContent);
    }
    XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);

    // ---- 广播频道 (客户端事件的唯一通道) ----
    // - 状态类 / 事件类频道在管理器构造时声明好, 插件在 start 里就能订阅;
    // - 跨进程频道 (`plugin.<插件名>.*` / `agentxx.client.plugin.<插件名>.*`)
    //   本进程常常还没人声明, 订阅入口先补一条声明;
    // - 卸载时框架按归属撤销订阅 (句柄由实例保活, 裸指针不悬垂)。
    try {
        auto registry = mgr->broadcasts();
        XX_TEST_EXPECT_TRUE(registry != nullptr);
        if (registry != nullptr) {
            for (const auto id : {
                     "agentxx.client.ready",
                     "agentxx.client.state",
                     "agentxx.client.user_input",
                     "agentxx.client.delta",
                     "agentxx.client.turn_end",
                     "agentxx.client.session_switch",
                     "agentxx.client.regions",
                 }) {
                XX_TEST_EXPECT_TRUE(registry->declares(id));
            }
            // 状态类频道保留当前值 (插件上线能读到最新状态), 事件类不缓存
            const auto readyDecl = registry->declOf("agentxx.client.ready");
            XX_TEST_EXPECT_TRUE(
                readyDecl != nullptr
                && readyDecl->cache == pluginxx::BroadcastCache_e::Latest
            );
            const auto deltaDecl = registry->declOf("agentxx.client.delta");
            XX_TEST_EXPECT_TRUE(
                deltaDecl != nullptr && deltaDecl->cache == pluginxx::BroadcastCache_e::None
            );
        }

        auto inst2 = co_await mgr->loadNativeAsync(path);
        XX_TEST_EXPECT_TRUE(inst2 != nullptr);
        if (!inst2) {
            co_return TestResult{g_client_plugin_passed, g_client_plugin_failed};
        }

        // 8.1 一次发布到达多个订阅; 逐个退订后不再到达
        std::atomic<int>      hits{0};
        PluginxxSubscription* subs[3] = {};
        auto                  subFn   = +[](const PluginxxStringView*, void* ud) {
            ++(*static_cast<std::atomic<int>*>(ud));
        };
        const auto broadcasts8
            = agentxx::plugin::ClientInterfaces::query(inst2->hostView()).broadcasts;
        XX_TEST_EXPECT_TRUE(
            broadcasts8 != nullptr && broadcasts8->subscribe_broadcast != nullptr
        );
        for (int i = 0; i < 3; ++i) {
            subs[i] = broadcasts8
                          ? agentxx::test::subscribeBroadcastWait(
                                inst2->hostView(),
                                broadcasts8,
                                nullptr,
                                agentxx::plugin::broadcasts::ClientState,
                                subFn,
                                &hits
                            )
                          : nullptr;
            XX_TEST_EXPECT_TRUE(subs[i] != nullptr);
        }
        mgr->onConnStateChanged("connected", "100%");
        co_await drainPlugin(mgr, "example_plugin");
        XX_TEST_EXPECT_EQ(hits.load(), 3);
        for (auto* sub : subs) {
            if (broadcasts8 && sub) {
                XX_TEST_EXPECT_TRUE(
                    agentxx::plugin::unsubscribePluginBroadcastNoWait(
                        inst2->hostView(),
                        broadcasts8,
                        sub
                    )
                );
            }
        }
        mgr->onConnStateChanged("connected", "100%");
        co_await drainPlugin(mgr, "example_plugin");
        XX_TEST_EXPECT_EQ(hits.load(), 3); ///< 全部退订后不再到达

        // 8.2 未声明的跨进程频道: 订阅入口先补声明 (否则跨端事件永远收不到)
        {
            constexpr std::string_view kTopic = "plugin.agentxx_other.telemetry";
            XX_TEST_EXPECT_FALSE(mgr->broadcasts()->declares(kTopic));
            auto sub = agentxx::test::subscribeBroadcastWait(
                inst2->hostView(),
                broadcasts8,
                nullptr,
                kTopic,
                subFn,
                &hits
            );
            XX_TEST_EXPECT_TRUE(sub != nullptr);
            XX_TEST_EXPECT_TRUE(mgr->broadcasts()->declares(kTopic));
            const auto decl = mgr->broadcasts()->declOf(kTopic);
            // 属主按名字推断 (按实例回收频道用), 发布权与插件自己声明的默认值一致
            // ("任何人可发", 几个插件可以共写一条频道)
            XX_TEST_EXPECT_TRUE(
                decl != nullptr && decl->owner == "agentxx_other"
                && decl->publish == pluginxx::BroadcastPublisher_e::Anyone
            );
            // 主程序代发 (发布者 = 应用) → 订阅收到
            mgr->publishClientChannelValue(kTopic, R"({"n":1})");
            co_await drainPlugin(mgr, "example_plugin");
            XX_TEST_EXPECT_EQ(hits.load(), 4);
            XX_TEST_EXPECT_TRUE(
                agentxx::plugin::unsubscribePluginBroadcastNoWait(inst2->hostView(), broadcasts8, sub)
            );
        }

        // 8.3 收尾: 卸载时订阅被撤销, 之后再发布不再进入插件代码
        const int beforeUnload = hits.load();
        bool      unloaded2    = co_await mgr->unloadAsync("example_plugin");
        XX_TEST_EXPECT_TRUE(unloaded2);
        XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);
        mgr->onConnStateChanged("connected", "100%");
        co_await sleepMs(50); ///< 实例已卸载: 没有可派的回调, 只给误派留时间
        XX_TEST_EXPECT_EQ(hits.load(), beforeUnload);
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 广播频道 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 广播频道 threw an unknown exception" << std::endl;
    }

    // ---- 9. loadConfiguredClientPlugins: sides 过滤 + args 传递 (client 侧对称) ----
    // - 配置只写 agent (`sides: [agent]`) 的条目在 client 侧跳过
    // - 未声明 (两边都允许): 加载 + args 随配置直接传入实例 (get_plugin_args 可读)
    // - 未声明的纯 agent 插件没有 client 入口时静默跳过 (允许缺失, 不报错)
    try {
        std::vector<agentxx::agent::PluginConfig> cfgs;
        agentxx::agent::PluginConfig              pc;
        pc.path    = path;
        pc.enabled = true;
        pc.args    = utilxx_base::Json{
               {"client_key", "client_val"}
        };

        // 9.1 配置只写 agent: client 侧跳过 (配置声明的端不含 client)
        pc.sides = agentxx::agent::PluginSides{.agent = true, .client = false};
        cfgs.push_back(pc);
        co_await mgr->loadConfiguredClientPlugins(cfgs);
        XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);

        // 9.2 未声明 (默认: 两端都允许): 加载 + args 传递
        pc.sides = agentxx::agent::PluginSides{};
        cfgs.clear();
        cfgs.push_back(pc);
        co_await mgr->loadConfiguredClientPlugins(cfgs);
        auto instCfg = mgr->find("example_plugin");
        XX_TEST_EXPECT_TRUE(instCfg != nullptr);
        if (instCfg) {
            XX_TEST_EXPECT_EQ(instCfg->args.value("client_key", std::string{}), "client_val");
            // agentxx.client.self 接口表 get_plugin_args 返回实例 args
            const auto self9 = agentxx::plugin::ClientInterfaces::query(instCfg->hostView()).self;
            XX_TEST_EXPECT_TRUE(self9 != nullptr && self9->get_plugin_args != nullptr);
            if (self9 && self9->get_plugin_args) {
                const auto args = clientCall(
                    instCfg->hostView(),
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        return self9->get_plugin_args(instCfg->hostView(), cb, ud, err);
                    }
                );
                XX_TEST_EXPECT_TRUE(args.ok());
                try {
                    auto j = utilxx_base::Json::parse(args.payload);
                    XX_TEST_EXPECT_EQ(j["client_key"].get<std::string>(), "client_val");
                } catch (const std::exception& e) {
                    XX_TEST_EXPECT_TRUE(false);
                    XX_LOGE("[client_plugin] 9.2 args json parse failed: {}", e.what());
                }
            }
            bool unloadedCfg = co_await mgr->unloadAsync("example_plugin");
            XX_TEST_EXPECT_TRUE(unloadedCfg);
            XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);
        }

        // 9.3 配置只写 client: 加载 (显式要求 client 入口, 缺失时须报错)
        pc.sides = agentxx::agent::PluginSides{.agent = false, .client = true};
        cfgs.clear();
        cfgs.push_back(pc);
        co_await mgr->loadConfiguredClientPlugins(cfgs);
        auto instCfg2 = mgr->find("example_plugin");
        XX_TEST_EXPECT_TRUE(instCfg2 != nullptr);
        if (instCfg2) {
            co_await mgr->unloadAsync("example_plugin");
        }

        // 9.4 两端都写: 与未声明同义, 照常加载
        pc.sides = agentxx::agent::PluginSides{.agent = true, .client = true};
        cfgs.clear();
        cfgs.push_back(pc);
        co_await mgr->loadConfiguredClientPlugins(cfgs);
        auto instCfg3 = mgr->find("example_plugin");
        XX_TEST_EXPECT_TRUE(instCfg3 != nullptr);
        if (instCfg3) {
            co_await mgr->unloadAsync("example_plugin");
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 9. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 9. threw an unknown exception" << std::endl;
    }

    // ---- 10. 主程序约定事件 (server_plugins) + 对端缺失时的诊断信息 ----
    // - server_plugins (结构化载荷) → 记录服务端已加载插件列表, get_client_state
    //   以 "agentPlugins" 暴露 [{name,version,interfaces},...] (client 插件
    //   判断对端可用性/能力的正式通道)
    // - 无订阅者提示只看插件族主题 (每插件名一次): 主程序约定事件
    //   (`agentxx.agent.host.*`) 不属于任何插件, 不得报警 (TUI 启动时
    //   client_attached 每次都会到, 报警是误报)
    try {
        // 捕获日志后断言: 约定事件无警告, 插件族主题恰好一次
        agentxx::util::enableLogCapture(256);
        agentxx::util::clearCapturedLogs();

        agentxx::agent::WirePluginData d;
        d.topic = "agentxx.agent.host.server_plugins";
        d.data
            = R"({"plugins":[)"
              R"({"name":"agentxx_codegraph","version":"1.0.0","interfaces":["agentxx.agent.core"]},)"
              R"({"name":"agentxx_system_monitor","version":"1.0.0",)"
              R"("interfaces":["agentxx.agent.core"]}]})";
        mgr->onPluginData(d);
        auto stateJson = mgr->clientStateJson();
        XX_TEST_EXPECT_TRUE(stateJson.find("agentPlugins") != std::string::npos);
        XX_TEST_EXPECT_TRUE(stateJson.find("\"interfaces\"") != std::string::npos);
        XX_TEST_EXPECT_TRUE(stateJson.find("agentxx_codegraph") != std::string::npos);
        XX_TEST_EXPECT_TRUE(stateJson.find("agentxx_system_monitor") != std::string::npos);

        // 非法载荷: 保留旧值, 不崩溃
        agentxx::agent::WirePluginData bad;
        bad.topic = "agentxx.agent.host.server_plugins";
        bad.data   = "not-json";
        mgr->onPluginData(bad);
        auto stateJson2 = mgr->clientStateJson();
        XX_TEST_EXPECT_TRUE(stateJson2.find("agentxx_codegraph") != std::string::npos);

        // 约定事件 client_attached / 无订阅方的 server_plugins: 只分发, 不报警
        agentxx::agent::WirePluginData attached;
        attached.topic = "agentxx.agent.host.client_attached";
        attached.data  = R"({"sessionId":"session"})";
        mgr->onPluginData(attached);
        mgr->onPluginData(d);

        // 插件族主题无订阅者 (当前无任何已加载插件): 安全, 同一插件名只警告一次
        agentxx::agent::WirePluginData orphan;
        orphan.topic = "plugin.some_plugin.progress";
        orphan.data   = R"({})";
        mgr->onPluginData(orphan);
        mgr->onPluginData(orphan);

        size_t hostWarn = 0;
        size_t orphanWarn = 0;
        for (const auto& line : agentxx::util::recentLogLines()) {
            if (line.find("no client plugin subscribed") == std::string::npos) {
                continue;
            }
            if (line.find("agentxx.agent.host.") != std::string::npos) {
                ++hostWarn;
            }
            if (line.find("plugin.some_plugin.progress") != std::string::npos) {
                ++orphanWarn;
            }
        }
        XX_TEST_EXPECT_EQ(hostWarn, size_t{0});
        XX_TEST_EXPECT_EQ(orphanWarn, size_t{1});
        agentxx::util::clearCapturedLogs();
        agentxx::util::disableLogCapture();
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 10. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 10. threw an unknown exception" << std::endl;
    }

    // ---- 11. 接口协商: 主程序支持集 / require 限制 / 发现通道 ----
    // - 限制双道生效: dlopen 前跳过 (loadConfiguredClientPlugins) 与
    //   dlopen 后直连路径 (loadNativeAsync); 此处覆盖后者 + 发现通道
    try {
        namespace fs = std::filesystem;

        // 11.1 clientStateJson 暴露主程序接口清单 (Mock 适配器: ui 表整体 /
        //      toast / command / 消息装饰 / 动作 / overlay / 定时器 / 快捷键)
        auto stateJson = mgr->clientStateJson();
        XX_TEST_EXPECT_TRUE(stateJson.find("\"interfaces\"") != std::string::npos);
        XX_TEST_EXPECT_TRUE(stateJson.find("agentxx.client.toast") != std::string::npos);
        XX_TEST_EXPECT_TRUE(stateJson.find("agentxx.client.command") != std::string::npos);
        XX_TEST_EXPECT_TRUE(stateJson.find("agentxx.client.msg_decor") != std::string::npos);
        // 本次实现的能力 (定时器/快捷键) 由 Mock 适配器声明, 应出现在清单里
        // (接口名就是表 IID: 点分形式 `agentxx.client.<表名>`)
        XX_TEST_EXPECT_TRUE(stateJson.find("agentxx.client.timer") != std::string::npos);
        XX_TEST_EXPECT_TRUE(stateJson.find("agentxx.client.keybind") != std::string::npos);

        // 11.1b 区域尺寸快照: 上报后进入 client_state.regions, 值未变化不重复记录
        XX_TEST_EXPECT_TRUE(mgr->regionSizes().empty());
        mgr->reportRegionSize("agentxx_test.panel", 60, 12);
        mgr->reportRegionSize("agentxx_test.panel", 60, 12); // 重复上报: 无变化
        auto sizes = mgr->regionSizes();
        XX_TEST_EXPECT_EQ(sizes.size(), size_t{1});
        if (!sizes.empty()) {
            XX_TEST_EXPECT_EQ(sizes[0].id, std::string{"agentxx_test.panel"});
            XX_TEST_EXPECT_EQ(sizes[0].width, 60);
            XX_TEST_EXPECT_EQ(sizes[0].height, 12);
        }
        // 尺寸变化后覆盖同一 id (不新增条目)
        mgr->reportRegionSize("agentxx_test.panel", 80, 20);
        sizes = mgr->regionSizes();
        XX_TEST_EXPECT_EQ(sizes.size(), size_t{1});
        if (!sizes.empty()) {
            XX_TEST_EXPECT_EQ(sizes[0].width, 80);
            XX_TEST_EXPECT_EQ(sizes[0].height, 20);
        }
        // 非法上报 (空 id / 非正宽度) 被忽略
        mgr->reportRegionSize("", 10, 10);
        mgr->reportRegionSize("agentxx_test.panel", 0, 10);
        XX_TEST_EXPECT_EQ(mgr->regionSizes().size(), size_t{1});
        XX_TEST_EXPECT_TRUE(mgr->clientStateJson().find("\"regions\"") != std::string::npos);
        XX_TEST_EXPECT_TRUE(mgr->clientStateJson().find("agentxx_test.panel") != std::string::npos);

        // 11.2 require 未满足 → 加载跳过并记录原因 (直连路径, dlopen 后限制):
        // 拷贝真实可加载的示例库, manifest 声明本主程序不支持的必选接口
        auto gateDir
            = fs::temp_directory_path()
              / ("agentxx_interface_gate_"
                 + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::error_code ec;
        fs::create_directories(gateDir, ec);
        bool copied = false;
        for (fs::directory_iterator it(findExamplePluginPath(), ec), end; it != end;
             it.increment(ec)) {
            auto ext = it->path().extension().string();
            if (ext == ".so" || ext == ".dll" || ext == ".dylib") {
                fs::copy_file(
                    it->path(),
                    gateDir / it->path().filename(),
                    fs::copy_options::overwrite_existing,
                    ec
                );
                copied = !ec;
                break;
            }
        }
        XX_TEST_EXPECT_TRUE(copied);
        if (copied) {
            {
                std::ofstream f(gateDir / "plugin.yaml", std::ios::binary | std::ios::trunc);
                f << "name: gate_missing_interface\nentry: libexample_plugin.so\ndepends:\n"
                     "interfaces:\n  require:\n    - agentxx.client.panel\n    - vendor.nonexistent\n";
            }
            size_t skippedBefore = mgr->skippedPlugins().size();
            auto   gated         = co_await mgr->loadNativeAsync(gateDir.string());
            XX_TEST_EXPECT_TRUE(gated == nullptr); // 未注册进插件表
            // 实例名以 get_info 为准 ("example_plugin"; 清单名仅用于依赖/
            // 排序 —— 既有行为), 跳过记录用同一名字
            XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);
            // 跳过原因已记录 (含缺失接口名)
            XX_TEST_EXPECT_TRUE(mgr->skippedPlugins().size() == skippedBefore + 1);
            if (mgr->skippedPlugins().contains("example_plugin")) {
                XX_TEST_EXPECT_TRUE(
                    mgr->skippedPlugins().at("example_plugin").find("vendor.nonexistent")
                    != std::string::npos
                );
            }

            // 11.3 同一插件声明全部可满足 → 正常加载 (限制放行回归) +
            //      READY payload 携带接口清单
            {
                std::ofstream f(gateDir / "plugin.yaml", std::ios::binary | std::ios::trunc);
                f << "name: gate_ok_interface\nentry: libexample_plugin.so\ndepends:\n"
                     "interfaces:\n  require:\n    - agentxx.client.command\n"
                     "    - agentxx.client.msg_decor\n"
                     "  optional:\n    - agentxx.client.toast\n";
            }
            auto okInst = co_await mgr->loadNativeAsync(gateDir.string());
            XX_TEST_EXPECT_TRUE(okInst != nullptr);
            if (okInst) {
                // 声明已随加载保存 (list() 可查)
                bool foundDecl = false;
                for (const auto& v : mgr->list()) {
                    if (v.name == "example_plugin") {
                        foundDecl = true;
                        XX_TEST_EXPECT_TRUE(v.requiredInterfaces.size() == 2);
                        XX_TEST_EXPECT_TRUE(v.optionalInterfaces.size() == 1);
                    }
                }
                XX_TEST_EXPECT_TRUE(foundDecl);

                // READY 频道载荷含 interfaces 数组 (频道值由 onReady 发布到
                // `agentxx.client.ready`; onReady 同步分发到当前 io 线程)
                std::string readyPayload;
                auto        readyFn = +[](const PluginxxStringView* payload, void* ud) {
                    if (payload && payload->data) {
                        static_cast<std::string*>(ud)->assign(payload->data, payload->size);
                    }
                };
                const auto broadcasts11
                    = agentxx::plugin::ClientInterfaces::query(okInst->hostView()).broadcasts;
                auto sub = broadcasts11
                               ? agentxx::test::subscribeBroadcastWait(
                                     okInst->hostView(),
                                     broadcasts11,
                                     nullptr,
                                     agentxx::plugin::broadcasts::ClientReady,
                                     readyFn,
                                     &readyPayload
                                 )
                               : nullptr;
                XX_TEST_EXPECT_TRUE(sub != nullptr);
                mgr->onReady();
                co_await drainPlugin(mgr, "example_plugin");
                XX_TEST_EXPECT_TRUE(readyPayload.find("\"interfaces\"") != std::string::npos);
                XX_TEST_EXPECT_TRUE(
                    readyPayload.find("agentxx.client.msg_decor") != std::string::npos
                );
                if (broadcasts11 && sub) {
                    XX_TEST_EXPECT_TRUE(
                        agentxx::plugin::unsubscribePluginBroadcastNoWait(
                            okInst->hostView(),
                            broadcasts11,
                            sub
                        )
                    );
                }

                co_await mgr->unloadAsync("example_plugin");
                XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);
            }
        }
        fs::remove_all(gateDir, ec);

        // 11.4 加载后 skippedPlugins() 不回退 (仅记录, 不影响后续加载决策)
        XX_TEST_EXPECT_TRUE(!mgr->skippedPlugins().empty());

        // 11.5 端声明 (`sides` 列表): 只列 agent 的清单在 client 侧直接跳过;
        //      列了 client 却没有 client 入口的库拒绝加载
        {
            auto sidesDir
                = fs::temp_directory_path()
                  / ("agentxx_interface_sides_"
                     + std::to_string(
                         std::chrono::steady_clock::now().time_since_epoch().count()
                     ));
            fs::create_directories(sidesDir, ec);
            bool copiedExample = false;
            for (fs::directory_iterator it(findExamplePluginPath(), ec), end; it != end;
                 it.increment(ec)) {
                auto ext = it->path().extension().string();
                if (ext == ".so" || ext == ".dll" || ext == ".dylib") {
                    fs::copy_file(
                        it->path(),
                        sidesDir / it->path().filename(),
                        fs::copy_options::overwrite_existing,
                        ec
                    );
                    copiedExample = !ec;
                    break;
                }
            }
            XX_TEST_EXPECT_TRUE(copiedExample);
            if (copiedExample) {
                // 只列 agent: client 侧加载直接返回空, 不注册进插件表
                {
                    std::ofstream f(sidesDir / "plugin.yaml", std::ios::binary | std::ios::trunc);
                    f << "name: example_plugin\nentry: libexample_plugin.so\ndepends:\n"
                         "sides: [agent]\n";
                }
                auto skipBySides = co_await mgr->loadNativeAsync(sidesDir.string());
                XX_TEST_EXPECT_TRUE(skipBySides == nullptr);
                XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);

                // 列出两端 (双端插件): 正常加载
                {
                    std::ofstream f(sidesDir / "plugin.yaml", std::ios::binary | std::ios::trunc);
                    f << "name: example_plugin\nentry: libexample_plugin.so\ndepends:\n"
                         "sides: [agent, client]\n";
                }
                auto bothInst = co_await mgr->loadNativeAsync(sidesDir.string());
                XX_TEST_EXPECT_TRUE(bothInst != nullptr);
                if (bothInst) {
                    co_await mgr->unloadAsync("example_plugin");
                    XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);
                }
            }
            fs::remove_all(sidesDir, ec);

            // 声明了 client 却只有 agent 入口 (agentxx_math 只导出 agent 入口)
            auto mathPath = findPluginPath("agentxx_math");
            if (pluginDirReady(mathPath)) {
                auto mathSidesDir
                    = fs::temp_directory_path()
                      / ("agentxx_interface_sides_math_"
                         + std::to_string(
                             std::chrono::steady_clock::now().time_since_epoch().count()
                         ));
                fs::create_directories(mathSidesDir, ec);
                bool copiedMath = false;
                for (fs::directory_iterator it(mathPath, ec), end; it != end; it.increment(ec)) {
                    auto ext = it->path().extension().string();
                    if (ext == ".so" || ext == ".dll" || ext == ".dylib") {
                        fs::copy_file(
                            it->path(),
                            mathSidesDir / it->path().filename(),
                            fs::copy_options::overwrite_existing,
                            ec
                        );
                        copiedMath = !ec;
                        break;
                    }
                }
                XX_TEST_EXPECT_TRUE(copiedMath);
                if (copiedMath) {
                    {
                        std::ofstream f(
                            mathSidesDir / "plugin.yaml",
                            std::ios::binary | std::ios::trunc
                        );
                        f << "name: agentxx_math\nentry: libagentxx_math.so\ndepends:\n"
                             "sides: [agent, client]\n";
                    }
                    auto badInst = co_await mgr->loadNativeAsync(mathSidesDir.string());
                    XX_TEST_EXPECT_TRUE(badInst == nullptr);
                    XX_TEST_EXPECT_TRUE(mgr->find("agentxx_math") == nullptr);
                }
                fs::remove_all(mathSidesDir, ec);
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 11. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 11. threw an unknown exception" << std::endl;
    }

    // ---- 12. agentxx_codegraph client 插件: 索引状态与进度 Info 栏渲染 ----
    try {
        auto cgPath = findPluginPath("agentxx_codegraph");
        auto cgInst = co_await mgr->loadNativeAsync(cgPath);
        XX_TEST_EXPECT_TRUE(cgInst != nullptr);
        if (cgInst) {
            // Info 段落是声明项 + 内容: 标题在内容上, 正文由插件按事件推
            auto cgItems = [&]() -> std::string {
                auto        snap = mgr->uiContentSnapshot();
                const auto* sec  = snap ? snap->contentOf(
                                             agentxx::plugin::kClientUiSlotInfo,
                                             "agentxx_codegraph.status"
                                         )
                                        : nullptr;
                return sec != nullptr ? sec->json : std::string{};
            };
            {
                auto        snap = mgr->uiContentSnapshot();
                const auto* sec  = snap ? snap->contentOf(
                                             agentxx::plugin::kClientUiSlotInfo,
                                             "agentxx_codegraph.status"
                                         )
                                        : nullptr;
                XX_TEST_EXPECT_TRUE(sec != nullptr);
                if (sec != nullptr) {
                    XX_TEST_EXPECT_EQ(sec->title, std::string{"CodeGraph"});
                }
            }

            // status 事件: 新版 Append 段风格仅显示 “|- wait for index” (已加载但无进度时)
            agentxx::agent::WirePluginData st;
            st.topic = "plugin.agentxx_codegraph.status";
            st.data   = R"({"loaded":true,"project_root":"/workspace/test_proj"})";
            mgr->onPluginData(st);
            co_await drainPlugin(mgr, "agentxx_codegraph");
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                return cgItems().find("wait for index") != std::string::npos;
            }));

            // progress 事件 (进行中): 新版为 “|- indexing 25% (25/100)” + progress 条 + 文件名
            agentxx::agent::WirePluginData prog;
            prog.topic = "plugin.agentxx_codegraph.progress";
            prog.data   = R"({"processed":25,"total":100,"current_file":"src/main.cpp"})";
            mgr->onPluginData(prog);
            co_await drainPlugin(mgr, "agentxx_codegraph");
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                const std::string dump = cgItems();
                // 25/100 -> 25% ( {:.0f}% 保留整数, 25%)
                return dump.find("25/100") != std::string::npos
                    && (dump.find("indexing") != std::string::npos
                        || dump.find("Indexing") != std::string::npos)
                    // 文件名仅保留 basename "main.cpp"
                    && dump.find("main.cpp") != std::string::npos
                    && dump.find("Progress") != std::string::npos;
            }));

            // progress 事件 (完成): 新版为 “|- available · 100”
            agentxx::agent::WirePluginData progDone;
            progDone.topic = "plugin.agentxx_codegraph.progress";
            progDone.data   = R"({"processed":100,"total":100,"current_file":""})";
            mgr->onPluginData(progDone);
            co_await drainPlugin(mgr, "agentxx_codegraph");
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                const std::string dump = cgItems();
                return dump.find("available") != std::string::npos
                    && dump.find("100") != std::string::npos;
            }));

            co_await mgr->unloadAsync("agentxx_codegraph");
            XX_TEST_EXPECT_TRUE(mgr->find("agentxx_codegraph") == nullptr);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 12. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 12. threw an unknown exception" << std::endl;
    }

    // ---- 13. agentxx_system_monitor client 插件: CPU/内存/GPU 资源监控渲染 ----
    // 同时校验官方能力 agentxx.client.system_usage 的 client 侧实现行 (load 后有, 卸载后无)
    // 插件平台支持情况: windows/linux/android/macos 有真实实现 (iOS 无产物), 其余跳过
#if XX_IS_WIN_D || XX_IS_LINUX_D || XX_IS_ANDROID_D || XX_IS_MACOS_D
    {
        auto smPath = findPluginPath("agentxx_system_monitor");
        auto smInst = co_await mgr->loadNativeAsync(smPath);
        XX_TEST_EXPECT_TRUE(smInst != nullptr);
        if (smInst) {
            // 官方能力 agentxx.client.system_usage: client 主程序构造时同样声明它, 插件的 client
            // 入口也登记一份实现行 (界面进程里的脚本与其他插件能直接读当前机器负担)
            XX_TEST_EXPECT_TRUE(mgr->hasCapability("agentxx.client.system_usage") > 0);
            {
                const auto usageCall = co_await invokeCapability(
                    mgr,
                    smInst.get(),
                    "agentxx.client.system_usage"
                );
                XX_TEST_EXPECT_TRUE(usageCall.accepted);
                XX_TEST_EXPECT_TRUE(usageCall.done);
                XX_TEST_EXPECT_EQ(usageCall.status, PLUGINXX_OPERATOR_OK);
                if (!usageCall.payload.empty()) {
                    const auto usageJson = utilxx_base::Json::parse(usageCall.payload);
                    XX_TEST_EXPECT_TRUE(usageJson.is_object());
                    XX_TEST_EXPECT_TRUE(usageJson.contains("cpu"));
                    XX_TEST_EXPECT_TRUE(usageJson.value<int64_t>("cpu_cores", 0) > 0);
                    XX_TEST_EXPECT_TRUE(usageJson.value<uint64_t>("mem_total_mb", 0) > 0);
                }
            }
            // Info 段落是声明项 + 内容: 标题在内容上, 正文由插件按事件推
            auto smItems = [&]() -> std::string {
                auto        snap = mgr->uiContentSnapshot();
                const auto* sec  = snap ? snap->contentOf(
                                             agentxx::plugin::kClientUiSlotInfo,
                                             "agentxx_system_monitor.usage"
                                         )
                                        : nullptr;
                return sec != nullptr ? sec->json : std::string{};
            };
            {
                auto        snap = mgr->uiContentSnapshot();
                const auto* sec  = snap ? snap->contentOf(
                                             agentxx::plugin::kClientUiSlotInfo,
                                             "agentxx_system_monitor.usage"
                                         )
                                        : nullptr;
                XX_TEST_EXPECT_TRUE(sec != nullptr);
                if (sec != nullptr) {
                    XX_TEST_EXPECT_EQ(sec->title, std::string{"System"});
                }
            }

            // usage 事件: Append 段风格为 “|- CPU 36% · 12x” / “|- RAM 52% · 8G/16G” / “|- GPU 42%”
            agentxx::agent::WirePluginData usage;
            usage.topic = "plugin.agentxx_system_monitor.usage";
            usage.data
                = R"({"cpu":35.5,"cpu_cores":12,"mem_percent":52.0,"mem_used_mb":8192,"mem_total_mb":16384,"gpus":[{"name":"NVIDIA RTX 4090","dedicated_vram_mb":24576,"dedicated_vram_used_mb":6144,"usage_percent":42.0}]})";
            mgr->onPluginData(usage);
            co_await drainPlugin(mgr, "agentxx_system_monitor");
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                const std::string dump = smItems();
                // CPU 段首个 item 的完整文案: “|- CPU 36% · 12x”
                // (核数 12 -> “12x”, 利用率四舍五入到整数 35.5 -> 36)
                return dump.find("|- CPU 36% · 12x") != std::string::npos
                    && (dump.find("36%") != std::string::npos
                        || dump.find("35.5%") != std::string::npos)
                    // RAM 带格式化大小 (8192 MB -> 8G, 16384 -> 16G)
                    && dump.find("RAM") != std::string::npos
                    && dump.find("52%") != std::string::npos
                    && dump.find("8G") != std::string::npos
                    && dump.find("16G") != std::string::npos
                    // GPU 仅显示峰值百分比, 不含名称及 MB
                    && dump.find("GPU") != std::string::npos
                    && dump.find("42%") != std::string::npos;
            }));

            // 旧版本 agent 侧未上报 cpu_cores (取值 0): 回退为不带核数的 “|- CPU 71%”
            usage.data
                = R"({"cpu":71.2,"mem_percent":52.0,"mem_used_mb":8192,"mem_total_mb":16384})";
            mgr->onPluginData(usage);
            co_await drainPlugin(mgr, "agentxx_system_monitor");
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                return smItems().find("CPU 71%") != std::string::npos;
            }));

            // sysinfo 命令执行: 新版切换文案为 “System resource info: ON/OFF”
            XX_TEST_EXPECT_TRUE(mgr->hasCommand("sysinfo"));
            auto toastBefore = adapter->toastCount();
            mgr->invokeCommand("sysinfo", R"({})");
            co_await drainPlugin(mgr, "agentxx_system_monitor");
            // 命令回调是异步操作约定: 插件回传内容前可能还要等一次表调用
            // (查询服务端插件清单), 因此这里等到 toast 出现, 不假设它已就绪
            XX_TEST_EXPECT_TRUE(
                co_await waitUntil([&] { return adapter->toastCount() > toastBefore; }, 5000)
            );
            XX_TEST_EXPECT_TRUE(
                adapter->lastToast().find("System resource info") != std::string::npos
            );

            co_await mgr->unloadAsync("agentxx_system_monitor");
            XX_TEST_EXPECT_TRUE(mgr->find("agentxx_system_monitor") == nullptr);
            // 卸载带走实现行: 能力表里不再有可用的 agentxx.client.system_usage
            XX_TEST_EXPECT_EQ(mgr->hasCapability("agentxx.client.system_usage"), 0);
        }
    }
#endif // XX_IS_WIN_D || XX_IS_LINUX_D || XX_IS_ANDROID_D || XX_IS_MACOS_D

    // ---- 13b. agentxx_chatbot client 插件: 侧边栏「机器人」栏 ----
    //  面板数据只来自 agent 侧发布的快照 (topic agentxx_chatbot.panel 经
    //  WirePluginData 下发), 所以这里直接投一条快照事件断言渲染结果。
    try {
        auto cbPath = findPluginPath("agentxx_chatbot");
        if (!cbPath.empty()) {
            auto cbInst = co_await mgr->loadNativeAsync(cbPath);
            XX_TEST_EXPECT_TRUE(cbInst != nullptr);
            if (cbInst) {
                // 面板是声明项 + 内容: 标题在内容上, 正文是插件推的文档
                auto cbPanel = [&]() -> std::string {
                    auto        snap = mgr->uiContentSnapshot();
                    const auto* p    = snap ? snap->contentOf(
                                                  agentxx::plugin::kClientUiSlotPanel,
                                                  "agentxx_chatbot.bots"
                                              )
                                           : nullptr;
                    return p != nullptr ? p->json : std::string{};
                };
                {
                    auto        snap = mgr->uiContentSnapshot();
                    const auto* p    = snap ? snap->contentOf(
                                                  agentxx::plugin::kClientUiSlotPanel,
                                                  "agentxx_chatbot.bots"
                                              )
                                           : nullptr;
                    XX_TEST_EXPECT_TRUE(p != nullptr);
                    if (p != nullptr) {
                        XX_TEST_EXPECT_EQ(p->title, std::string{"机器人"});
                    }
                }
                // 还没收到快照: 一行提示 (不留空白栏); 初始文档是注册后推的, 等它写进快照
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                    return cbPanel().find("等待服务端数据") != std::string::npos;
                }));

                // 快照事件: 一个在线账号 + 一个人设 + 一条正在执行且排队 3 条的群会话
                const auto snapshot = std::string{
                    R"({"v":1,"tick":7,"startupTime":"2026-10-29 20:00:00",)"
                    R"("accounts":[{"id":"qq_main","type":"qq","state":"online"}],)"
                    R"("personas":[{"name":"assistant","model":"gpt-x","promptHead":"你是 QQ 群里的助手","rootId":"root-1","mounted":true,"chats":2,"budget":64,"binds":3}],)"
                    R"("sessions":[{"key":"qq_main|group|G1","title":"技术群","persona":"assistant","account":"qq_main","type":"group","mode":"always","channelId":7,"ready":true,"running":true,"queued":3,"turns":4,"sent":6}],)"
                    R"("stats":{"received":12,"sent":5,"failed":1}})"
                };
                agentxx::agent::WirePluginData panelData;
                panelData.topic = "plugin.agentxx_chatbot.panel";
                panelData.data   = snapshot;
                mgr->onPluginData(panelData);
                co_await drainPlugin(mgr, "agentxx_chatbot");
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                    return cbPanel().find("技术群") != std::string::npos;
                }));
                {
                    const std::string dump = cbPanel();
                    // 段标题 `标题: 数量` + 列表项 `|- 内容`, 段之间是一行空白
                    XX_TEST_EXPECT_TRUE(dump.find("会话: 1") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("|- ") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("账号: 1") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("Gap") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("Divider") == std::string::npos);
                    // 副标题/说明等减淡内容走 hint 色 (与 `|- ` 前缀一致, 不再叠加 dim)
                    XX_TEST_EXPECT_TRUE(dump.find("\"color\":\"hint\"") != std::string::npos);
                    // 会话行: 标题 + 副标题 + 会话 id + 左侧加载动画（Spinner 组件）
                    XX_TEST_EXPECT_TRUE(dump.find("技术群") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("assistant · 群聊 · always") != std::string::npos);
                    // 会话 id 单独一行 (从 chatKey 第三段取, 用户要抄进 bind.chats[].id)
                    XX_TEST_EXPECT_TRUE(dump.find("\"text\":\"id G1\"") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("\"kind\":\"Spinner\"") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("\"active\":false") == std::string::npos);
                    // 右侧排队条数
                    XX_TEST_EXPECT_TRUE(dump.find("\"text\":\"3\"") != std::string::npos);
                    // 人设段
                    XX_TEST_EXPECT_TRUE(dump.find("会话 2/64 · 绑定 3") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("gpt-x") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("你是 QQ 群里的助手") != std::string::npos);
                    // 底部: 账号状态与收发计数
                    XX_TEST_EXPECT_TRUE(dump.find("qq_main online") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("失败 1") != std::string::npos);
                }

                // 坏载荷不能清掉已有内容 (面板停在上一份快照)
                agentxx::agent::WirePluginData broken;
                broken.topic = "plugin.agentxx_chatbot.panel";
                broken.data   = "not-json";
                mgr->onPluginData(broken);
                co_await drainPlugin(mgr, "agentxx_chatbot");
                XX_TEST_EXPECT_TRUE(cbPanel().find("技术群") != std::string::npos);

                // 连接就绪: 插件向上要一份快照 (send_plugin_data("refresh"))
                // 注: 用连接状态事件而不是 onReady —— onReady 末尾主程序自己还会发
                // client_interfaces, 会把 adapter 记的"最后一条"盖掉
                const int upBefore = adapter->dataUpCount();
                mgr->onConnStateChanged("connected", "100%");
                co_await drainPlugin(mgr, "agentxx_chatbot");
                XX_TEST_EXPECT_TRUE(adapter->dataUpCount() > upBefore);
                XX_TEST_EXPECT_EQ(
                    adapter->lastDataTopic(),
                    std::string{"agentxx.client.plugin.agentxx_chatbot.refresh"}
                );

                // 卸载: 面板内容随之撤销
                co_await mgr->unloadAsync("agentxx_chatbot");
                XX_TEST_EXPECT_TRUE(mgr->find("agentxx_chatbot") == nullptr);
                {
                    auto        snap = mgr->uiContentSnapshot();
                    const auto* p    = snap ? snap->contentOf(
                                                  agentxx::plugin::kClientUiSlotPanel,
                                                  "agentxx_chatbot.bots"
                                              )
                                           : nullptr;
                    XX_TEST_EXPECT_TRUE(p == nullptr);
                }
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 13b. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 13b. threw an unknown exception" << std::endl;
    }

    // ---- 13c. agentxx_ggml client 插件: 侧边栏「本地推理」栏 ----
    //  ggml 插件默认不参与构建, 没编出来时跳过 (不能把"没编"当成加载失败)。
    try {
        const auto ggmlPath = findPluginPath("agentxx_ggml");
        if (pluginDirReady(ggmlPath)) {
            auto ggmlInst = co_await mgr->loadNativeAsync(ggmlPath);
            XX_TEST_EXPECT_TRUE(ggmlInst != nullptr);
            if (ggmlInst) {
                auto ggmlPanel = [&]() -> std::string {
                    auto        snap = mgr->uiContentSnapshot();
                    const auto* p    = snap ? snap->contentOf(
                                                  agentxx::plugin::kClientUiSlotPanel,
                                                  "agentxx_ggml.models"
                                              )
                                           : nullptr;
                    return p != nullptr ? p->json : std::string{};
                };
                {
                    auto        snap = mgr->uiContentSnapshot();
                    const auto* p    = snap ? snap->contentOf(
                                                  agentxx::plugin::kClientUiSlotPanel,
                                                  "agentxx_ggml.models"
                                              )
                                           : nullptr;
                    XX_TEST_EXPECT_TRUE(p != nullptr);
                    if (p != nullptr) {
                        XX_TEST_EXPECT_EQ(p->title, std::string{"本地推理"});
                    }
                }
                // 还没收到快照: 一行等待提示
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                    return ggmlPanel().find("等待服务端数据") != std::string::npos;
                }));

                // 两个模型: 一个已加载并常驻, 一个加载失败; 队列正在跑一个任务
                const auto snapshot = std::string{
                    R"({"v":1,"tick":3,)"
                    R"("memory":{"budgetMb":8192,"residentMb":469,"hostAvailableMb":20480,"processRssMb":512,"policy":"lru"},)"
                    R"("queue":{"running":true,"pending":1,"maxPending":4,"current":"llm_generate","completed":2,"failed":0,"lastError":""},)"
                    R"("errors":[],)"
                    R"("models":[)"
                    R"({"name":"qwen-local","engine":"llama-cpp","kind":"text","state":"resident","running":true,"path":"D:/models/q.gguf","error":"","estimatedMb":469,)"
                    R"("details":[{"k":"上下文","v":"32768"},{"k":"常驻","v":"是"}]},)"
                    R"({"name":"asr-local","engine":"audio-cpp","kind":"asr","state":"unloaded","running":false,"path":"D:/models/a.gguf","error":"load failed: bad file","estimatedMb":242,)"
                    R"("details":[{"k":"模型族","v":"sense_asr"}]}]})"
                };
                agentxx::agent::WirePluginData panelData;
                panelData.topic = "plugin.agentxx_ggml.panel";
                panelData.data   = snapshot;
                mgr->onPluginData(panelData);
                co_await drainPlugin(mgr, "agentxx_ggml");
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                    return ggmlPanel().find("qwen-local") != std::string::npos;
                }));
                {
                    const std::string dump = ggmlPanel();
                    // 顶部一行只写排队情况; 内存与队列明细在 ggml_status 工具里
                    XX_TEST_EXPECT_TRUE(dump.find("本地推理: 排队 1") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("qwen-local · 运行中") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("asr-local · 未加载") != std::string::npos);
                    // 模型行是折叠分组：展开状态由客户端按 id 维护
                    XX_TEST_EXPECT_TRUE(dump.find("\"kind\":\"Collapse\"") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(
                        dump.find("\"id\":\"ggml:qwen-local\"") != std::string::npos
                    );
                    XX_TEST_EXPECT_TRUE(
                        dump.find("\"id\":\"ggml:asr-local\"") != std::string::npos
                    );
                    XX_TEST_EXPECT_TRUE(dump.find("\"expanded\":false") != std::string::npos);
                    // 正在推理的模型：行首由客户端换成加载动画（loading=true）
                    XX_TEST_EXPECT_TRUE(dump.find("\"loading\":true") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("运行中") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("未加载") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("469MB") != std::string::npos);
                    // 展开体是折叠分组的子块，结构上一直在（收起只是渲染层不画）
                    XX_TEST_EXPECT_TRUE(dump.find("32768") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(
                        dump.find("load failed: bad file") != std::string::npos
                    );
                    // 行不再自带点击动作（折叠由客户端按 id 处理）
                    XX_TEST_EXPECT_TRUE(dump.find("ggml.toggle") == std::string::npos);
                }
                // 坏载荷不能清掉已有内容 (面板停在上一份快照)
                agentxx::agent::WirePluginData broken;
                broken.topic = "plugin.agentxx_ggml.panel";
                broken.data   = "not-json";
                mgr->onPluginData(broken);
                co_await drainPlugin(mgr, "agentxx_ggml");
                XX_TEST_EXPECT_TRUE(ggmlPanel().find("qwen-local") != std::string::npos);

                // 连接就绪: 插件向上要一份快照 (send_plugin_data("refresh"))
                const int upBefore = adapter->dataUpCount();
                mgr->onConnStateChanged("connected", "100%");
                co_await drainPlugin(mgr, "agentxx_ggml");
                XX_TEST_EXPECT_TRUE(adapter->dataUpCount() > upBefore);
                XX_TEST_EXPECT_EQ(
                    adapter->lastDataTopic(),
                    std::string{"agentxx.client.plugin.agentxx_ggml.refresh"}
                );

                // 卸载: 面板内容随之撤销
                co_await mgr->unloadAsync("agentxx_ggml");
                XX_TEST_EXPECT_TRUE(mgr->find("agentxx_ggml") == nullptr);
                {
                    auto        snap = mgr->uiContentSnapshot();
                    const auto* p    = snap ? snap->contentOf(
                                                  agentxx::plugin::kClientUiSlotPanel,
                                                  "agentxx_ggml.models"
                                              )
                                           : nullptr;
                    XX_TEST_EXPECT_TRUE(p == nullptr);
                }
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 13c. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 13c. threw an unknown exception" << std::endl;
    }

    // ---- 13d. 双端插件在 client 侧登记的能力: agentxx_mediaxx / agentxx_paddle_ocr ----
    // 能力与端无关 (能力名 + JSON 载荷的本地 RPC): 两份插件的 client 入口也按同一个
    // 名字登记一份实现行 (短名由主程序补 `plugin.<插件 id>.`), 卸载时随之撕走。
    //   - 媒体: 8 条 (ffmpeg / ffprobe 路径与进程内调用 + 三项分析 + 取消)
    //   - OCR: `ocr`
    try {
        auto mxPath = findPluginPath("agentxx_mediaxx");
        if (pluginDirReady(mxPath)) {
            auto mxInst = co_await mgr->loadNativeAsync(mxPath);
            XX_TEST_EXPECT_TRUE(mxInst != nullptr);
            if (mxInst) {
                constexpr const char* kMediaCaps[] = {
                    "plugin.agentxx_mediaxx.ffmpeg_path",
                    "plugin.agentxx_mediaxx.ffprobe_path",
                    "plugin.agentxx_mediaxx.execute_ffmpeg",
                    "plugin.agentxx_mediaxx.execute_ffprobe",
                    "plugin.agentxx_mediaxx.fftools_cancel",
                    "plugin.agentxx_mediaxx.audio_visualization",
                    "plugin.agentxx_mediaxx.analyse_audio_chorus",
                    "plugin.agentxx_mediaxx.analyse_picture_color",
                };
                for (const auto* name : kMediaCaps) {
                    XX_TEST_EXPECT_TRUE(mgr->hasCapability(name) > 0);
                }

                // 路径能力: 只读插件自己解析出的位置, 不启动 ffmpeg
                const auto pathCall = co_await invokeCapability(
                    mgr,
                    mxInst.get(),
                    "plugin.agentxx_mediaxx.ffmpeg_path"
                );
                XX_TEST_EXPECT_TRUE(pathCall.accepted);
                XX_TEST_EXPECT_TRUE(pathCall.done);
                XX_TEST_EXPECT_EQ(pathCall.status, PLUGINXX_OPERATOR_OK);
                if (!pathCall.payload.empty()) {
                    const auto pathJson = utilxx_base::Json::parse(pathCall.payload);
                    XX_TEST_EXPECT_TRUE(pathJson.is_object());
                    XX_TEST_EXPECT_TRUE(pathJson.contains("path"));
                }

                co_await mgr->unloadAsync("agentxx_mediaxx");
                XX_TEST_EXPECT_TRUE(mgr->find("agentxx_mediaxx") == nullptr);
                for (const auto* name : kMediaCaps) {
                    XX_TEST_EXPECT_EQ(mgr->hasCapability(name), 0);
                }
            }
        }

        auto ocrPath = findPluginPath("agentxx_paddle_ocr");
        if (pluginDirReady(ocrPath)) {
            auto ocrInst = co_await mgr->loadNativeAsync(ocrPath);
            XX_TEST_EXPECT_TRUE(ocrInst != nullptr);
            if (ocrInst) {
                XX_TEST_EXPECT_TRUE(mgr->hasCapability("plugin.agentxx_paddle_ocr.ocr") > 0);
                co_await mgr->unloadAsync("agentxx_paddle_ocr");
                XX_TEST_EXPECT_TRUE(mgr->find("agentxx_paddle_ocr") == nullptr);
                XX_TEST_EXPECT_EQ(mgr->hasCapability("plugin.agentxx_paddle_ocr.ocr"), 0);
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 13d. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 13d. threw an unknown exception" << std::endl;
    }

    // ---- 14. agentxx_planning client 插件: 工具消息装饰与侧边栏概览 ----
    try {
        auto plPath = findPluginPath("agentxx_planning");
        auto plInst = co_await mgr->loadNativeAsync(plPath);
        XX_TEST_EXPECT_TRUE(plInst != nullptr);
        if (plInst) {
            // 14.1 规划事件推送 -> Info 栏段落更新
            agentxx::agent::WirePluginData plData;
            plData.topic = "plugin.agentxx_planning.planning";
            plData.data
                = R"({"roadmap":"stateDiagram-v2\n[*] --> step1\nstep1 --> [*]","todos":[{"state":"in_progress","content":"do step 1","summary":"doing step 1"},{"state":"completed","content":"done step 0"}],"notes":"test note 123"})";
            mgr->onPluginData(plData);
            co_await drainPlugin(mgr, "agentxx_planning");

            auto reg            = mgr->uiRegistrySnapshot();
            bool hasPlanSection = false;
            // 段落是 `info` 插槽上的一份内容 (插件推 `{"blocks":[…]}`)
            auto planSnap = mgr->uiContentSnapshot();
            const auto* planContent
                = planSnap
                      ? planSnap->contentOf(agentxx::plugin::kClientUiSlotInfo, "agentxx_planning.plan")
                      : nullptr;
            if (planContent != nullptr) {
                hasPlanSection = true;
                XX_TEST_EXPECT_EQ(planContent->title, std::string{"Plan"});
                XX_TEST_EXPECT_TRUE(planContent->document != nullptr);
                // 文档按模型写回 JSON（与求值后的原文同形），下面的断言照旧看字段
                const utilxx_base::Json planDoc = pluginxx::ui::dumpDocument(*planContent->document);
                const utilxx_base::Json& secItems = planDoc["blocks"];
                std::string dump     = secItems.dump();
                XX_TEST_EXPECT_TRUE(dump.find("Graph") != std::string::npos);
                XX_TEST_EXPECT_TRUE(dump.find("[~] do step 1") != std::string::npos);
                XX_TEST_EXPECT_TRUE(dump.find("[#] done step 0") != std::string::npos);
                XX_TEST_EXPECT_TRUE(dump.find("test note 123") != std::string::npos);
                // 验证 "|- " 前缀 + Graph 按钮的布局约定: 前缀文本与按钮是**相邻两项**
                // (客户端把相邻的 Text + Button 渲染在同一行, 按钮紧跟文本之后),
                // 动作是 dispatch (描述层规范写法)
                XX_TEST_EXPECT_TRUE(secItems.is_array());
                XX_TEST_EXPECT_TRUE(secItems.size() >= 3);
                const auto& graphPrefix = secItems[0];
                XX_TEST_EXPECT_EQ(graphPrefix.value("kind", ""), std::string{"Text"});
                XX_TEST_EXPECT_EQ(graphPrefix.value("text", ""), std::string{"|- "});
                const auto& graphButton = secItems[1];
                XX_TEST_EXPECT_EQ(graphButton.value("kind", ""), std::string{"Button"});
                XX_TEST_EXPECT_EQ(graphButton.value("label", ""), std::string{"Graph"});
                // 前缀与按钮之间不夹别的项, 否则客户端不会合并到同一行
                XX_TEST_EXPECT_TRUE(secItems[2].is_object());
                XX_TEST_EXPECT_EQ(secItems[2].value("kind", ""), std::string{"Text"});
                // 动作按描述层解析: 短写字符串与对象写法等价 (dispatch + 名字)
                const auto graphAction = pluginxx::ui::parseAction(graphButton["action"]);
                XX_TEST_EXPECT_EQ(graphAction.kind, pluginxx::ui::Action::Kind::Call);
                XX_TEST_EXPECT_EQ(graphAction.name, std::string{"planning.open_graph"});
                // 状态图源码经 dispatch 动作派发时由插件自持 (不随按钮双发)
            }
            XX_TEST_EXPECT_TRUE(hasPlanSection);

            // 工具行构造: 与 agent 端下发的一致 (insert_message 未完成 / update_message 已完成)
            auto toolRowDelta
                = [](std::string callId, std::string args, std::string result, bool finished) {
                      auto row = agentxx::agent::ViewMessage::makeText(
                          agentxx::agent::ViewMessage::Role::Tool,
                          std::move(args)
                      );
                      row.tool               = agentxx::agent::ViewMessage::ToolData{};
                      row.tool->toolName     = "agentxx_planning";
                      row.tool->toolCallId   = std::move(callId);
                      row.tool->toolResult   = std::move(result);
                      row.tool->toolFinished = finished;
                      row.collapsed          = true;
                      agentxx::agent::WireDelta d;
                      d.type    = finished ? agentxx::agent::WireDelta::Type::UpdateMessage
                                           : agentxx::agent::WireDelta::Type::InsertMessage;
                      d.msgId   = row.id;
                      d.message = std::make_shared<agentxx::agent::ViewMessage>(std::move(row));
                      return d;
                  };

            // 14.2 工具行插入 (write 模式) -> 工具装饰推送
            auto deltaWriteStart = toolRowDelta(
                "call_plan_write_1",
                R"({"mode":"write","roadmap":"stateDiagram-v2\n[*] --> p1\np1 --> [*]","todos":[{"state":"in_progress","content":"write task"}]})",
                "",
                false
            );
            mgr->onDelta(deltaWriteStart);
            co_await drainPlugin(mgr, "agentxx_planning");

            reg             = mgr->uiRegistrySnapshot();
            bool foundDecor = false;
            for (const auto& d : reg->toolDecors) {
                if (d.toolCallId == "call_plan_write_1") {
                    foundDecor = true;
                    XX_TEST_EXPECT_EQ(d.title, std::string{"Plan"});
                    XX_TEST_EXPECT_TRUE(d.summary.find("[~] write task") != std::string::npos);
                    std::string dump = d.items.dump();
                    XX_TEST_EXPECT_TRUE(dump.find("Diagram") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(dump.find("write task") != std::string::npos);
                }
            }
            XX_TEST_EXPECT_TRUE(foundDecor);

            // 14.3 工具行插入 (read 模式) -> 占位装饰
            auto deltaReadStart = toolRowDelta("call_plan_read_1", R"({"mode":"read"})", "", false);
            mgr->onDelta(deltaReadStart);
            co_await drainPlugin(mgr, "agentxx_planning");

            reg = mgr->uiRegistrySnapshot();
            for (const auto& d : reg->toolDecors) {
                if (d.toolCallId == "call_plan_read_1") {
                    std::string dump = d.items.dump();
                    XX_TEST_EXPECT_TRUE(
                        dump.find("Reading saved planning...") != std::string::npos
                    );
                }
            }

            // 工具行更新 (read 模式完成) -> 结果装饰刷新
            auto deltaReadEnd = toolRowDelta(
                "call_plan_read_1",
                R"({"mode":"read"})",
                R"({"roadmap":"stateDiagram-v2\n[*] --> p2\np2 --> [*]","todos":[{"state":"completed","content":"read task done"}]})",
                true
            );
            mgr->onDelta(deltaReadEnd);
            co_await drainPlugin(mgr, "agentxx_planning");

            reg = mgr->uiRegistrySnapshot();
            for (const auto& d : reg->toolDecors) {
                if (d.toolCallId == "call_plan_read_1") {
                    std::string dump = d.items.dump();
                    XX_TEST_EXPECT_TRUE(dump.find("read task done") != std::string::npos);
                }
            }

            // 14.4 历史恢复路径 (重启/重连/切换会话后由 Sync 回放的 Tool 消息):
            // 没有任何 EVENT_DELTA / update_tool_decor 推送, 渲染内容由 `tool` 插槽上的
            // 声明项 + 内容从消息自带的参数/结果推导 —— 改动前此类消息走通用渲染
            // (折叠头显示原始 toolName "agentxx_planning" + 参数/结果原文)
            {
                // 渲染器已按 tool_name 注册
                reg              = mgr->uiRegistrySnapshot();
                bool hasRenderer = false;
                for (const auto& r : reg->toolRenderers) {
                    if (r.plugin == "agentxx_planning" && r.toolName == "agentxx_planning") {
                        hasRenderer = r.binding != nullptr && r.binding->generate != nullptr;
                    }
                }
                XX_TEST_EXPECT_TRUE(hasRenderer);

                // 14.4.1 write 模式: 参数即规划内容 (历史消息只有参数, 无装饰)
                auto planWrite = co_await renderToolAsync(
                    mgr,
                    "call_plan_hist_write_1",
                    "agentxx_planning",
                    R"({"mode":"write","roadmap":"stateDiagram-v2\n[*] --> h1\nh1 --> [*]","todos":[{"state":"in_progress","content":"hist task"}],"notes":"hist note"})",
                    "success",
                    true,
                    false,
                    100
                );
                XX_TEST_EXPECT_TRUE(planWrite.matched);
                XX_TEST_EXPECT_EQ(planWrite.displayName, "Plan");
                XX_TEST_EXPECT_TRUE(planWrite.summary.find("[~] hist task") != std::string::npos);
                std::string writeItems = planWrite.items.dump();
                XX_TEST_EXPECT_TRUE(writeItems.find("Diagram") != std::string::npos);
                XX_TEST_EXPECT_TRUE(writeItems.find("[~] hist task") != std::string::npos);
                XX_TEST_EXPECT_TRUE(writeItems.find("hist note") != std::string::npos);

                // 14.4.2 read 模式: 结果即已保存的规划 JSON
                auto planRead = co_await renderToolAsync(
                    mgr,
                    "call_plan_hist_read_1",
                    "agentxx_planning",
                    R"({"mode":"read"})",
                    R"({"roadmap":"stateDiagram-v2\n[*] --> h2\nh2 --> [*]","todos":[{"state":"completed","content":"hist read task"}]})",
                    true,
                    false,
                    100
                );
                XX_TEST_EXPECT_TRUE(planRead.matched);
                XX_TEST_EXPECT_EQ(planRead.displayName, "Plan");
                XX_TEST_EXPECT_TRUE(
                    planRead.items.dump().find("hist read task") != std::string::npos
                );

                // 14.4.3 read 模式结果未返回: 占位提示
                auto planReading = co_await renderToolAsync(
                    mgr,
                    "call_plan_hist_read_2",
                    "agentxx_planning",
                    R"({"mode":"read"})",
                    "",
                    false,
                    false,
                    100
                );
                XX_TEST_EXPECT_FALSE(planReading.matched); ///< 占位内容只有 items, 没有折叠内容
                XX_TEST_EXPECT_TRUE(
                    planReading.items.dump().find("Reading saved planning...") != std::string::npos
                );

                // 14.4.4 参数不可解析: 展开体回退通用展示 (items 为空), 不产生错误内容
                auto planBadArgs = co_await renderToolAsync(
                    mgr,
                    "call_plan_hist_bad_1",
                    "agentxx_planning",
                    R"({"mode":"write","roadmap":)",
                    "",
                    true,
                    false,
                    100
                );
                XX_TEST_EXPECT_TRUE(planBadArgs.items.empty());

                // 渲染器路径不得产生运行时装饰 (历史消息没有装饰推送)
                reg                     = mgr->uiRegistrySnapshot();
                bool histDecorFromDelta = false;
                for (const auto& d : reg->toolDecors) {
                    if (d.toolCallId == "call_plan_hist_write_1"
                        || d.toolCallId == "call_plan_hist_read_1") {
                        histDecorFromDelta = true;
                    }
                }
                XX_TEST_EXPECT_FALSE(histDecorFromDelta);
            }

            // 14.5 会话切换 -> 清除装饰与段落
            mgr->onSessionSwitched("new_session_123");
            co_await drainPlugin(mgr, "agentxx_planning");
            reg                        = mgr->uiRegistrySnapshot();
            bool hasPlanSecAfterSwitch = false;
            // 会话切换后段落被推成空文档 (`items` 为空), 界面据此不画这一段
            if (auto snap = mgr->uiContentSnapshot()) {
                if (const auto* planAfter
                    = snap->contentOf(agentxx::plugin::kClientUiSlotInfo, "agentxx_planning.plan")) {
                    hasPlanSecAfterSwitch = planAfter->document != nullptr
                                            && !planAfter->document->blocks.empty();
                }
            }
            XX_TEST_EXPECT_FALSE(hasPlanSecAfterSwitch);
            bool hasDecorAfterSwitch = false;
            for (const auto& d : reg->toolDecors) {
                if (d.plugin == "agentxx_planning") {
                    hasDecorAfterSwitch = true;
                }
            }
            XX_TEST_EXPECT_FALSE(hasDecorAfterSwitch);

            co_await mgr->unloadAsync("agentxx_planning");
            XX_TEST_EXPECT_TRUE(mgr->find("agentxx_planning") == nullptr);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 14. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 14. threw an unknown exception" << std::endl;
    }

    // ---- 15. agentxx_filesystem client 插件: 工具特化渲染 (template + func + diff) ----
    try {
        auto fsPath = findPluginPath("agentxx_filesystem");
        auto fsInst = co_await mgr->loadNativeAsync(fsPath);
        XX_TEST_EXPECT_TRUE(fsInst != nullptr);
        if (fsInst) {
            auto reg = mgr->uiRegistrySnapshot();
            XX_TEST_EXPECT_TRUE(reg != nullptr);

            // 15.1 list (折叠内容 = 路径)
            auto listRes = co_await renderToolAsync(
                mgr,
                "call_list_1",
                "agentxx_filesystem_list",
                R"({"path":"/home/user"})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(listRes.matched);
            XX_TEST_EXPECT_EQ(listRes.displayName, "List");
            XX_TEST_EXPECT_EQ(listRes.summary, "/home/user");

            // 15.2 read (回调函数: [offset, limit] 区间参数)
            auto readRes = co_await renderToolAsync(
                mgr,
                "call_read_1",
                "agentxx_filesystem_read",
                R"({"path":"/home/user/a.cpp","offset":10,"limit":50})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(readRes.matched);
            XX_TEST_EXPECT_EQ(readRes.displayName, "Read");
            XX_TEST_EXPECT_TRUE(readRes.summary.find("[10, 60]") != std::string::npos);
            XX_TEST_EXPECT_TRUE(readRes.summary.find("/home/user/a.cpp") != std::string::npos);

            // 15.3 edit (回调函数: "[+行 -行] path" 摘要 + diff items)
            auto editRes = co_await renderToolAsync(
                mgr,
                "call_edit_1",
                "agentxx_filesystem_edit",
                R"({"path":"/home/user/b.cpp","old_str":"foo","new_str":"bar"})",
                "success",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(editRes.matched);
            XX_TEST_EXPECT_EQ(editRes.displayName, "Edit");
            // 折叠头摘要: 类似 git 的增删行数提示 (与展开体 diff 行数同源)
            XX_TEST_EXPECT_TRUE(editRes.summary.find("[+1 -1]") != std::string::npos);
            XX_TEST_EXPECT_TRUE(editRes.summary.find("/home/user/b.cpp") != std::string::npos);
            XX_TEST_EXPECT_EQ(editRes.items.size(), 1U);
            if (!editRes.items.empty()) {
                XX_TEST_EXPECT_EQ(editRes.items[0].value("kind", std::string{}), "agentxx.Diff");
                XX_TEST_EXPECT_EQ(
                    editRes.items[0].value("path", std::string{}),
                    "/home/user/b.cpp"
                );
                XX_TEST_EXPECT_EQ(editRes.items[0].value("oldStr", std::string{}), "foo");
                XX_TEST_EXPECT_EQ(editRes.items[0].value("newStr", std::string{}), "bar");
            }

            // 15.3b edit: 增删行数按逐行 diff 统计 (未变的上下文行不计入)
            auto editCtx = co_await renderToolAsync(
                mgr,
                "call_edit_2",
                "agentxx_filesystem_edit",
                R"({"path":"/home/user/c.cpp","old_str":"int a = 1;\nreturn a;\n}","new_str":"int a = 2;\nreturn a;\n}"})",
                "success",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(editCtx.matched);
            XX_TEST_EXPECT_TRUE(
                editCtx.summary.find("[+1 -1] /home/user/c.cpp") != std::string::npos
            );

            // 15.3c edit: old_str/new_str 缺失时不加中括号提示 (仅路径)
            auto editNoText = co_await renderToolAsync(
                mgr,
                "call_edit_3",
                "agentxx_filesystem_edit",
                R"({"path":"/home/user/d.cpp"})",
                "success",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(editNoText.matched);
            XX_TEST_EXPECT_TRUE(editNoText.summary.find("[+0 -0]") == std::string::npos);
            XX_TEST_EXPECT_TRUE(editNoText.summary.find("/home/user/d.cpp") != std::string::npos);

            // 15.3d edit 单段: 每段各替换一处, 折叠头按逐行 diff 给出增删行数
            auto editSingle = co_await renderToolAsync(
                mgr,
                "call_edit_4",
                "agentxx_filesystem_edit",
                R"({"path":"/home/user/e.cpp","old_str":"oldCall();","new_str":"newCall();"})",
                "success",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(editSingle.matched);
            XX_TEST_EXPECT_TRUE(
                editSingle.summary.find("[+1 -1] /home/user/e.cpp") != std::string::npos
            );

            // 15.3f edit 多段替换 (`edits` 数组): 展开体每段一个 Diff 片段
            // (路径只在首段) + 段间分隔线; 折叠头各段增删行数求和
            auto editSegments = co_await renderToolAsync(
                mgr,
                "call_edit_6",
                "agentxx_filesystem_edit",
                R"({"path":"/home/user/g.cpp","edits":[{"old_str":"oldA();","new_str":"newA();"},{"old_str":"x();","new_str":"x2();\ny2();"}]})",
                "success",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(editSegments.matched);
            XX_TEST_EXPECT_EQ(editSegments.displayName, "Edit");
            // 第 1 段 +1 -1, 第 2 段 +2 -1 → 合计 [+3 -2]
            XX_TEST_EXPECT_TRUE(
                editSegments.summary.find("[+3 -2] /home/user/g.cpp") != std::string::npos
            );
            XX_TEST_EXPECT_EQ(editSegments.items.size(), 3U);
            if (editSegments.items.size() == 3) {
                XX_TEST_EXPECT_EQ(editSegments.items[0].value("kind", std::string{}), "agentxx.Diff");
                XX_TEST_EXPECT_EQ(
                    editSegments.items[0].value("path", std::string{}),
                    "/home/user/g.cpp"
                );
                XX_TEST_EXPECT_EQ(editSegments.items[0].value("oldStr", std::string{}), "oldA();");
                XX_TEST_EXPECT_EQ(editSegments.items[1].value("kind", std::string{}), "Divider");
                XX_TEST_EXPECT_EQ(editSegments.items[2].value("kind", std::string{}), "agentxx.Diff");
                // 后续段不带 path (路径只在首段展示一次)
                XX_TEST_EXPECT_EQ(editSegments.items[2].value("path", std::string{}), "");
                XX_TEST_EXPECT_EQ(
                    editSegments.items[2].value("newStr", std::string{}),
                    "x2();\ny2();"
                );
            }

            // 15.3h edit `edits`: 客户端只收到数组形态
            // - 模型少写一层数组 (传单个对象) 时, agent 在写展示历史前已按工具 schema
            //   包成数组 (见 util::autoFixToolArgsTypes 与 event_bridge 的
            //   tool_args_normalize 用例), 渲染器不再自己做兼容
            auto editSingleObj = co_await renderToolAsync(
                mgr,
                "call_edit_8",
                "agentxx_filesystem_edit",
                R"({"path":"/home/user/i.cpp","edits":[{"old_str":"oldA();","new_str":"newA();"}]})",
                "success",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(editSingleObj.matched);
            XX_TEST_EXPECT_EQ(editSingleObj.displayName, "Edit");
            XX_TEST_EXPECT_TRUE(
                editSingleObj.summary.find("[+1 -1] /home/user/i.cpp") != std::string::npos
            );
            XX_TEST_EXPECT_EQ(editSingleObj.items.size(), 1U);
            if (editSingleObj.items.size() == 1) {
                XX_TEST_EXPECT_EQ(editSingleObj.items[0].value("kind", std::string{}), "agentxx.Diff");
                XX_TEST_EXPECT_EQ(
                    editSingleObj.items[0].value("path", std::string{}),
                    "/home/user/i.cpp"
                );
                XX_TEST_EXPECT_EQ(editSingleObj.items[0].value("oldStr", std::string{}), "oldA();");
                XX_TEST_EXPECT_EQ(editSingleObj.items[0].value("newStr", std::string{}), "newA();");
            }

            // 15.3i 同一份参数多次请求: 展开体与折叠头逐字一致 (缓存/幂等)
            auto editArrayOne = co_await renderToolAsync(
                mgr,
                "call_edit_9",
                "agentxx_filesystem_edit",
                R"({"path":"/home/user/i.cpp","edits":[{"old_str":"oldA();","new_str":"newA();"}]})",
                "success",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(editArrayOne.matched);
            XX_TEST_EXPECT_EQ(editArrayOne.summary, editSingleObj.summary);
            XX_TEST_EXPECT_EQ(editArrayOne.items.dump(), editSingleObj.items.dump());

            co_await mgr->unloadAsync("agentxx_filesystem");
            XX_TEST_EXPECT_TRUE(mgr->find("agentxx_filesystem") == nullptr);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 15. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 15. threw an unknown exception" << std::endl;
    }

    // ---- 15b. agentxx_filesystem client 插件: glob/grep 渲染 (数組参数) ----
    // 真实会话中 LLM 常把 file_patterns/text_patterns/regex_patterns 下发为单个字符串;
    // agent 在写展示历史前已按工具 schema 包成数组 (util::autoFixToolArgsTypes,
    // 见 event_bridge 的 tool_args_normalize 用例), 所以渲染器拿到的总是数组。
    try {
        auto fsPath = findPluginPath("agentxx_filesystem");
        auto fsInst = co_await mgr->loadNativeAsync(fsPath);
        XX_TEST_EXPECT_TRUE(fsInst != nullptr);
        if (fsInst) {
            auto reg = mgr->uiRegistrySnapshot();
            XX_TEST_EXPECT_TRUE(reg != nullptr);

            // glob 数组形态 (旧行为, 回归保护)
            auto globArr = co_await renderToolAsync(
                mgr,
                "call_glob_arr",
                "agentxx_filesystem_glob",
                R"({"file_patterns":["a","b","c","d"]})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(globArr.matched);
            XX_TEST_EXPECT_EQ(globArr.displayName, "Glob");
            XX_TEST_EXPECT_TRUE(globArr.summary.find("a, b, ...") != std::string::npos);

            // glob 单元素数组 (模型下发单字符串, 经 agent 参数自愈后的形态)
            auto globStr = co_await renderToolAsync(
                mgr,
                "call_glob_str",
                "agentxx_filesystem_glob",
                R"({"file_patterns":["agent/test/*.cpp"]})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(globStr.matched);
            XX_TEST_EXPECT_EQ(globStr.displayName, "Glob");
            XX_TEST_EXPECT_TRUE(globStr.summary.find("agent/test/*.cpp") != std::string::npos);

            // grep 数组形态 (旧行为, 回归保护)
            auto grepArr = co_await renderToolAsync(
                mgr,
                "call_grep_arr",
                "agentxx_filesystem_grep",
                R"({"text_patterns":["foo"],"file_patterns":["src/**/*.h"]})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(grepArr.matched);
            XX_TEST_EXPECT_EQ(grepArr.displayName, "Grep");
            XX_TEST_EXPECT_TRUE(grepArr.summary.find(R"("foo")") != std::string::npos);
            XX_TEST_EXPECT_TRUE(grepArr.summary.find("src/**/*.h") != std::string::npos);

            // grep 单元素数组 (模型对 text/file 都下发单字符串时的自愈形态)
            auto grepStr = co_await renderToolAsync(
                mgr,
                "call_grep_str",
                "agentxx_filesystem_grep",
                R"({"text_patterns":["startDaSimServer"],"file_patterns":["agent/test/core/test_agent.cpp"]})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(grepStr.matched);
            XX_TEST_EXPECT_EQ(grepStr.displayName, "Grep");
            XX_TEST_EXPECT_TRUE(grepStr.summary.find(R"("startDaSimServer")") != std::string::npos);
            XX_TEST_EXPECT_TRUE(
                grepStr.summary.find("agent/test/core/test_agent.cpp") != std::string::npos
            );

            // grep 混合形态: 单元素 text 数组 + 单元素 regex 数组 (摘要合并展示)
            auto grepMix = co_await renderToolAsync(
                mgr,
                "call_grep_mix",
                "agentxx_filesystem_grep",
                R"({"text_patterns":["hello"],"regex_patterns":["world"],"file_patterns":["src/**/*.txt"]})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(grepMix.matched);
            XX_TEST_EXPECT_TRUE(grepMix.summary.find(R"("hello")") != std::string::npos);
            XX_TEST_EXPECT_TRUE(grepMix.summary.find(R"("world")") != std::string::npos);
            XX_TEST_EXPECT_TRUE(grepMix.summary.find("src/**/*.txt") != std::string::npos);

            co_await mgr->unloadAsync("agentxx_filesystem");
            XX_TEST_EXPECT_TRUE(mgr->find("agentxx_filesystem") == nullptr);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 15b. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 15b. threw an unknown exception" << std::endl;
    }

    // ---- 16. agentxx_websearch client 插件: 工具特化渲染 (折叠内容) ----
    try {
        auto wsPath = findPluginPath("agentxx_websearch");
        auto wsInst = co_await mgr->loadNativeAsync(wsPath);
        XX_TEST_EXPECT_TRUE(wsInst != nullptr);
        if (wsInst) {
            auto reg = mgr->uiRegistrySnapshot();
            XX_TEST_EXPECT_TRUE(reg != nullptr);

            auto searchRes = co_await renderToolAsync(
                mgr,
                "call_search_1",
                "agentxx_web_search",
                R"({"query":"c++26 features"})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(searchRes.matched);
            XX_TEST_EXPECT_EQ(searchRes.displayName, "Search");
            XX_TEST_EXPECT_EQ(searchRes.summary, "c++26 features");

            co_await mgr->unloadAsync("agentxx_websearch");
            XX_TEST_EXPECT_TRUE(mgr->find("agentxx_websearch") == nullptr);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 16. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 16. threw an unknown exception" << std::endl;
    }

    // ---- 17. agentxx_execute_command client 插件: 工具特化渲染 (折叠内容) ----
    try {
        auto cmdPath = findPluginPath("agentxx_execute_command");
        auto cmdInst = co_await mgr->loadNativeAsync(cmdPath);
        XX_TEST_EXPECT_TRUE(cmdInst != nullptr);
        if (cmdInst) {
            auto reg = mgr->uiRegistrySnapshot();
            XX_TEST_EXPECT_TRUE(reg != nullptr);

            auto bashRes = co_await renderToolAsync(
                mgr,
                "call_bash_1",
                "agentxx_execute_bash_command",
                R"({"command":"uname -a"})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(bashRes.matched);
            XX_TEST_EXPECT_EQ(bashRes.displayName, "Bash");
            XX_TEST_EXPECT_EQ(bashRes.summary, "uname -a");

            co_await mgr->unloadAsync("agentxx_execute_command");
            XX_TEST_EXPECT_TRUE(mgr->find("agentxx_execute_command") == nullptr);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 17. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 17. threw an unknown exception" << std::endl;
    }

    // ---- 18. 通用交互: bind/unbind 覆盖语义 + 精确优先 vs fallback ----
    try {
        std::atomic<int> hitsExact{0};
        std::atomic<int> hitsFallback{0};
        std::string      gotOwner, gotAction, gotArgs;
        auto             exactFn = +[](const AgentxxUiActionContext* ctx, void* ud) {
            ++(*static_cast<std::atomic<int>*>(ud));
            (void)ctx;
        };
        auto fallbackFn = +[](const AgentxxUiActionContext* ctx, void* ud) {
            ++(*static_cast<std::atomic<int>*>(ud));
            (void)ctx;
        };
        // 用 example_plugin 实例的 host 直调 vtable (io 线程同步)
        auto exPath = findExamplePluginPath();
        auto exInst = co_await mgr->loadNativeAsync(exPath);
        XX_TEST_EXPECT_TRUE(exInst != nullptr);
        if (exInst) {
            const auto ui = agentxx::plugin::ClientInterfaces::query(exInst->hostView()).clientUi;
            XX_TEST_EXPECT_TRUE(ui != nullptr && ui->bind_action_handler != nullptr);
            XX_TEST_EXPECT_TRUE(ui != nullptr && ui->unbind_action_handler != nullptr);
            if (ui && ui->bind_action_handler && ui->unbind_action_handler) {
                auto exHost = exInst->hostView();
                // cb 空 → 失败
                XX_TEST_EXPECT_TRUE(uiBindAction(exHost, ui, "", nullptr, &hitsFallback) != 0);
                // bind fallback ("") + 精确 ("sec1")
                XX_TEST_EXPECT_EQ(uiBindAction(exHost, ui, "", fallbackFn, &hitsFallback), 0);
                XX_TEST_EXPECT_EQ(uiBindAction(exHost, ui, "sec1", exactFn, &hitsExact), 0);
                // 快照可见 (UI 线程渲染依据)
                {
                    auto reg = mgr->uiRegistrySnapshot();
                    XX_TEST_EXPECT_TRUE(reg != nullptr);
                    if (reg) {
                        XX_TEST_EXPECT_TRUE(reg->actionBindings.size() >= 2);
                    }
                }
                // 精确优先: owner=sec1 → exact
                mgr->dispatchAction("example_plugin", "sec1", "a.do", "{}");
                co_await drainPlugin(mgr, "example_plugin");
                XX_TEST_EXPECT_EQ(hitsExact.load(), 1);
                XX_TEST_EXPECT_EQ(hitsFallback.load(), 0);
                // 未命中精确 → 回落 "": owner=other → fallback
                mgr->dispatchAction("example_plugin", "other", "a.do", "{}");
                co_await drainPlugin(mgr, "example_plugin");
                XX_TEST_EXPECT_EQ(hitsExact.load(), 1);
                XX_TEST_EXPECT_EQ(hitsFallback.load(), 1);
                // 覆盖语义: 同 (plugin,target) 重绑覆盖
                std::atomic<int> hitsExact2{0};
                XX_TEST_EXPECT_EQ(uiBindAction(exHost, ui, "sec1", exactFn, &hitsExact2), 0);
                mgr->dispatchAction("example_plugin", "sec1", "a.do", "{}");
                co_await drainPlugin(mgr, "example_plugin");
                XX_TEST_EXPECT_EQ(hitsExact.load(), 1);
                XX_TEST_EXPECT_EQ(hitsExact2.load(), 1);
                // unbind 精确后回落 fallback
                XX_TEST_EXPECT_EQ(uiUnbindAction(exHost, ui, "sec1"), 0);
                mgr->dispatchAction("example_plugin", "sec1", "a.do", "{}");
                co_await drainPlugin(mgr, "example_plugin");
                XX_TEST_EXPECT_EQ(hitsFallback.load(), 2);
                // disable 保留 / enable 恢复
                co_await mgr->disable("example_plugin");
                {
                    auto reg = mgr->uiRegistrySnapshot();
                    bool any = false;
                    if (reg) {
                        for (const auto& b : reg->actionBindings) {
                            if (b.plugin == "example_plugin") {
                                any = true;
                            }
                        }
                    }
                    XX_TEST_EXPECT_FALSE(any);
                }
                co_await mgr->enable("example_plugin");
                // 启用走 client start 事务 (client io 线程异步执行): 等插件自身注册恢复;
                // 测试手动绑定的处理器不属于插件 start 事务, 需要重新绑定
                for (int i = 0; i < 200 && !mgr->hasCommand("example"); ++i) {
                    co_await sleepMs(5);
                }
                XX_TEST_EXPECT_EQ(uiBindAction(exHost, ui, "sec1", exactFn, &hitsExact), 0);
                {
                    auto reg = mgr->uiRegistrySnapshot();
                    bool any = false;
                    if (reg) {
                        for (const auto& b : reg->actionBindings) {
                            if (b.plugin == "example_plugin") {
                                any = true;
                            }
                        }
                    }
                    XX_TEST_EXPECT_TRUE(any);
                }

                // dispatch 上下文内容校验 (owner/action/args 原样转发)
                struct CtxCap {
                    std::string owner, action, args;
                };

                CtxCap cap;
                auto   capFn = +[](const AgentxxUiActionContext* ctx, void* ud) {
                    auto* c = static_cast<CtxCap*>(ud);
                    if (ctx) {
                        if (ctx->owner_id.data) {
                            c->owner.assign(ctx->owner_id.data, ctx->owner_id.size);
                        }
                        if (ctx->action_id.data) {
                            c->action.assign(ctx->action_id.data, ctx->action_id.size);
                        }
                        if (ctx->action_args.data) {
                            c->args.assign(ctx->action_args.data, ctx->action_args.size);
                        }
                    }
                };
                XX_TEST_EXPECT_EQ(uiBindAction(exHost, ui, "", capFn, &cap), 0);
                mgr->dispatchAction(
                    "example_plugin",
                    "toolCallX",
                    "planning.open_graph",
                    R"({"k":1})"
                );
                co_await drainPlugin(mgr, "example_plugin");
                XX_TEST_EXPECT_EQ(cap.owner, "toolCallX");
                XX_TEST_EXPECT_EQ(cap.action, "planning.open_graph");
                XX_TEST_EXPECT_TRUE(cap.args.find("\"k\"") != std::string::npos);
                // 未知 action_id 同样派发 (插件侧查表, 主程序不拦截);
                // 无绑定插件 → 丢弃不崩溃
                mgr->dispatchAction("example_plugin", "sec1", "no.such", "{}");
                mgr->dispatchAction("no_plugin", "sec1", "a.do", "{}");
            }
            co_await mgr->unloadAsync("example_plugin");
            XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);
            // unload 后点击丢弃 (快照已清)
            {
                auto reg = mgr->uiRegistrySnapshot();
                bool any = false;
                if (reg) {
                    for (const auto& b : reg->actionBindings) {
                        if (b.plugin == "example_plugin") {
                            any = true;
                        }
                    }
                }
                XX_TEST_EXPECT_FALSE(any);
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 18. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 18. threw an unknown exception" << std::endl;
    }

    // ---- 19. 通用 overlay: open/close 参数校验 + 适配器信号 ----
    try {
        auto exPath = findExamplePluginPath();
        auto exInst = co_await mgr->loadNativeAsync(exPath);
        XX_TEST_EXPECT_TRUE(exInst != nullptr);
        if (exInst) {
            const auto ui = agentxx::plugin::ClientInterfaces::query(exInst->hostView()).clientUi;
            XX_TEST_EXPECT_TRUE(ui != nullptr && ui->open_overlay != nullptr);
            XX_TEST_EXPECT_TRUE(ui != nullptr && ui->close_overlay != nullptr);
            if (ui && ui->open_overlay && ui->close_overlay) {
                auto exHost = exInst->hostView();
                // version 非法 → 失败
                AgentxxOverlaySpec badVer{};
                badVer.version = 99;
                badVer.kind    = AGENTXX_OVERLAY_MERMAID;
                XX_TEST_EXPECT_TRUE(uiOpenOverlay(exHost, ui, &badVer) != 0);
                // type 越界 → 失败
                AgentxxOverlaySpec badType{};
                badType.version = 1;
                badType.kind    = 99;
                XX_TEST_EXPECT_TRUE(uiOpenOverlay(exHost, ui, &badType) != 0);
                // MERMAID 成功 → 适配器收到信号
                const char*        mermaid = "stateDiagram-v2\n[*] --> a\na --> [*]";
                AgentxxOverlaySpec spec{};
                spec.version    = 1;
                spec.kind       = AGENTXX_OVERLAY_MERMAID;
                spec.title      = agentxx::plugin::PluginStringView::fromCstr("T");
                spec.payload    = agentxx::plugin::PluginStringView::fromCstr(mermaid);
                spec.options_json = agentxx::plugin::PluginStringView::fromCstr("{}");
                XX_TEST_EXPECT_EQ(uiOpenOverlay(exHost, ui, &spec), 0);
                XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), 1);
                XX_TEST_EXPECT_EQ(adapter->lastOverlayType(), AGENTXX_OVERLAY_MERMAID);
                XX_TEST_EXPECT_EQ(adapter->lastOverlayPlugin(), "example_plugin");
                XX_TEST_EXPECT_TRUE(
                    adapter->lastOverlayPayload().find("stateDiagram-v2") != std::string::npos
                );
                // close → 适配器收到信号 (不崩溃)
                uiCloseOverlay(exHost, ui);
                XX_TEST_EXPECT_EQ(adapter->overlayCloseCount(), 1);
                // DIFF payload 原样转发 (主程序不解析, 仅校验类型)
                AgentxxOverlaySpec diffSpec{};
                diffSpec.version = 1;
                diffSpec.kind    = AGENTXX_OVERLAY_DIFF;
                diffSpec.title   = agentxx::plugin::PluginStringView::fromCstr("D");
                diffSpec.payload = agentxx::plugin::PluginStringView::fromCstr(
                    R"({"path":"a","edits":[{"old_str":"x","new_str":"y"}]})"
                );
                diffSpec.options_json = agentxx::plugin::PluginStringView::fromCstr("{}");
                XX_TEST_EXPECT_EQ(uiOpenOverlay(exHost, ui, &diffSpec), 0);
                XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), 2);
                XX_TEST_EXPECT_EQ(adapter->lastOverlayType(), AGENTXX_OVERLAY_DIFF);

                // SDK 便捷方法 showDiffOverlay: 段统一放在 `edits` 数组里下发
                // (单段也是一段); 空段列表打开"无变化"的 diff
                struct SdkProbe : agentxx::plugin::ClientPluginBase {};

                SdkProbe sdk;
                sdk.host            = exInst->hostView();
                sdk.iface           = agentxx::plugin::ClientInterfaces::query(exInst->hostView());
                const int beforeSdk = adapter->overlayOpenCount();

                XX_TEST_EXPECT_EQ(
                    sdk.showDiffOverlay(
                        "单段",
                        "/p/a.cpp",
                        {
                            {"old();", "new();"}
                },
                        "{}"
                    ),
                    0
                );
                XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), beforeSdk + 1);
                XX_TEST_EXPECT_EQ(adapter->lastOverlayType(), AGENTXX_OVERLAY_DIFF);
                {
                    auto payload = utilxx_base::Json::parse(adapter->lastOverlayPayload());
                    XX_TEST_EXPECT_EQ(payload.value("path", std::string{}), "/p/a.cpp");
                    XX_TEST_EXPECT_TRUE(payload.contains("edits"));
                    XX_TEST_EXPECT_EQ(payload["edits"].size(), size_t{1});
                    XX_TEST_EXPECT_EQ(
                        payload["edits"][0].value("old_str", std::string{}),
                        "old();"
                    );
                    XX_TEST_EXPECT_EQ(
                        payload["edits"][0].value("new_str", std::string{}),
                        "new();"
                    );
                    XX_TEST_EXPECT_FALSE(payload.contains("old_str"));
                }

                XX_TEST_EXPECT_EQ(
                    sdk.showDiffOverlay(
                        "多段",
                        "/p/b.cpp",
                        {
                            {"a();", "A();"},
                            {"b();", "B();"}
                },
                        "{}"
                    ),
                    0
                );
                XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), beforeSdk + 2);
                {
                    auto payload = utilxx_base::Json::parse(adapter->lastOverlayPayload());
                    XX_TEST_EXPECT_EQ(payload.value("path", std::string{}), "/p/b.cpp");
                    XX_TEST_EXPECT_TRUE(payload.contains("edits"));
                    XX_TEST_EXPECT_EQ(payload["edits"].size(), size_t{2});
                    XX_TEST_EXPECT_EQ(payload["edits"][0].value("old_str", std::string{}), "a();");
                    XX_TEST_EXPECT_EQ(payload["edits"][1].value("new_str", std::string{}), "B();");
                }

                XX_TEST_EXPECT_EQ(sdk.showDiffOverlay("空", "/p/c.cpp", {}, "{}"), 0);
                XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), beforeSdk + 3);
            }
            co_await mgr->unloadAsync("example_plugin");
            XX_TEST_EXPECT_TRUE(mgr->find("example_plugin") == nullptr);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 19. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 19. threw an unknown exception" << std::endl;
    }

    // ---- 20. planning 全流程: dispatch(open_graph) → open_overlay(MERMAID) ----
    try {
        auto plPath = findPluginPath("agentxx_planning");
        auto plInst = co_await mgr->loadNativeAsync(plPath);
        XX_TEST_EXPECT_TRUE(plInst != nullptr);
        if (plInst) {
            // 先推送规划 (Info 段 + last_plan_json 就绪)
            agentxx::agent::WirePluginData plData;
            plData.topic = "plugin.agentxx_planning.planning";
            plData.data   = R"({"roadmap":"stateDiagram-v2\n[*] --> e2e\ne2e --> [*]","todos":[]})";
            mgr->onPluginData(plData);
            co_await drainPlugin(mgr, "agentxx_planning");
            const int openBefore = adapter->overlayOpenCount();
            // decor owner=toolCallId 同样被 fallback 接住
            mgr->dispatchAction("agentxx_planning", "call_e2e_1", "planning.open_graph", "{}");
            co_await drainPlugin(mgr, "agentxx_planning");
            XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), openBefore + 1);
            XX_TEST_EXPECT_EQ(adapter->lastOverlayType(), AGENTXX_OVERLAY_MERMAID);
            XX_TEST_EXPECT_TRUE(adapter->lastOverlayPayload().find("e2e") != std::string::npos);
            XX_TEST_EXPECT_EQ(adapter->lastOverlayTitle(), "Planning Roadmap");
            co_await mgr->unloadAsync("agentxx_planning");
            XX_TEST_EXPECT_TRUE(mgr->find("agentxx_planning") == nullptr);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 20. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 20. threw an unknown exception" << std::endl;
    }

    // ---- 21. kit::ActionController 单测 (header-only, 无主程序) ----
    try {
        agentxx::plugin::kit::ActionController ctl;
        XX_TEST_EXPECT_TRUE(ctl.empty());
        int hitsA = 0, hitsB = 0;
        ctl.on("a.open", [&](const utilxx_base::Json&) {
            ++hitsA;
        });
        // 生成按钮组件 (界面描述层): 动作以 dispatch 形式写在 item.action 上,
        // 函数指针留在插件侧 map (见 ActionController 说明)
        auto btn = ctl.makeButton(
            "Go",
            [&](const utilxx_base::Json& args) {
                ++hitsB;
                XX_TEST_EXPECT_EQ(args.value("k", 0), 1);
        },
            "accent",
            utilxx_base::Json{{"k", 1}}
        );
        XX_TEST_EXPECT_TRUE(!ctl.empty());
        XX_TEST_EXPECT_EQ(ctl.size(), 2U);
        XX_TEST_EXPECT_TRUE(btn != nullptr);
        if (btn != nullptr) {
            const auto* button = pluginxx::ui::as<pluginxx::ui::ButtonItem>(*btn);
            XX_TEST_EXPECT_TRUE(button != nullptr);
            if (button != nullptr) {
                XX_TEST_EXPECT_EQ(std::string{btn->kindName()}, std::string{"Button"});
                XX_TEST_EXPECT_EQ(button->label.fallback, std::string{"Go"});
                XX_TEST_EXPECT_EQ(button->color, std::string{"accent"});
                XX_TEST_EXPECT_EQ(button->variant, std::string{"normal"});
                XX_TEST_EXPECT_TRUE(btn->action.kind == pluginxx::ui::Action::Kind::Call);
                XX_TEST_EXPECT_TRUE(btn->action.name.rfind("act_", 0) == 0);
                XX_TEST_EXPECT_EQ(btn->action.argsJson, std::string{R"({"k":1})"});
            }
        }
        // dispatch 固定 id
        AgentxxUiActionContext ctxA{};
        ctxA.version     = 1;
        auto aId         = agentxx::plugin::PluginStringView::fromCstr("a.open");
        auto emptyArgs   = agentxx::plugin::PluginStringView::fromCstr("{}");
        ctxA.action_id   = aId;
        ctxA.action_args = emptyArgs;
        agentxx::plugin::kit::ActionController::dispatch(&ctxA, &ctl);
        XX_TEST_EXPECT_EQ(hitsA, 1);
        // dispatch 自增 id (args 原样转发)
        AgentxxUiActionContext ctxB{};
        ctxB.version         = 1;
        std::string bIdStr   = btn->action.name;
        std::string bArgsStr = btn->action.argsJson;
        auto        bIdSv = agentxx::plugin::PluginStringView::from(bIdStr.data(), bIdStr.size());
        auto bArgsSv   = agentxx::plugin::PluginStringView::from(bArgsStr.data(), bArgsStr.size());
        ctxB.action_id = bIdSv;
        ctxB.action_args = bArgsSv;
        agentxx::plugin::kit::ActionController::dispatch(&ctxB, &ctl);
        XX_TEST_EXPECT_EQ(hitsB, 1);
        // 未知 id / 空指针守卫 (不崩溃)
        AgentxxUiActionContext ctxC{};
        ctxC.version     = 1;
        auto cId         = agentxx::plugin::PluginStringView::fromCstr("no.such");
        ctxC.action_id   = cId;
        ctxC.action_args = emptyArgs;
        agentxx::plugin::kit::ActionController::dispatch(&ctxC, &ctl);
        agentxx::plugin::kit::ActionController::dispatch(nullptr, &ctl);
        agentxx::plugin::kit::ActionController::dispatch(&ctxC, nullptr);
        XX_TEST_EXPECT_EQ(hitsA, 1);
        XX_TEST_EXPECT_EQ(hitsB, 1);
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 21. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 21. threw an unknown exception" << std::endl;
    }

    // ---- 22. 按钮绑定判定与渲染 helper (headless, 无 FTXUI 布局) ----
    try {
        using namespace agentxx::client;
        agentxx::plugin::ClientUiRegistry reg;
        // 无绑定 → 不可点
        XX_TEST_EXPECT_FALSE(hasPluginBinding("agentxx_planning", &reg));
        // 绑定后 → 可点 (fallback "" 覆盖)
        agentxx::plugin::ClientActionBinding b;
        b.plugin   = "agentxx_planning";
        b.targetId = "";
        b.cb       = +[](const AgentxxUiActionContext*, void*) {};
        reg.actionBindings.push_back(b);
        XX_TEST_EXPECT_TRUE(hasPluginBinding("agentxx_planning", &reg));
        XX_TEST_EXPECT_TRUE(hasPluginBindingFor("agentxx_planning", "call_x", &reg));
        XX_TEST_EXPECT_FALSE(hasPluginBindingFor("agentxx_planning", "call_x", nullptr));
        XX_TEST_EXPECT_FALSE(hasPluginBinding("other_plugin", &reg));
        // 精确绑定同样可点; 他插件不可点
        reg.actionBindings.clear();
        b.targetId = "call_x";
        reg.actionBindings.push_back(b);
        XX_TEST_EXPECT_TRUE(hasPluginBindingFor("agentxx_planning", "call_x", &reg));
        // owner=other 时精确未命中且无 "" 绑定 → false
        XX_TEST_EXPECT_FALSE(hasPluginBindingFor("agentxx_planning", "other_owner", &reg));
        XX_TEST_EXPECT_FALSE(hasPluginBinding("other_plugin", &reg));
        // color → 主题色映射 (组件层与中断项共用)
        const auto theme = TUITheme::darkTheme();
        XX_TEST_EXPECT_TRUE(uiRoleColor("hint", theme) == theme.hintColor);
        XX_TEST_EXPECT_TRUE(uiRoleColor("title", theme) == theme.accentColor);
        XX_TEST_EXPECT_TRUE(uiRoleColor("error", theme) == theme.errorColor);
        XX_TEST_EXPECT_TRUE(uiRoleColor("weird", theme) == theme.normalColor);
        // render 不崩溃 (headless 仅构造 Element, 不布局)
        {
            PluginButtonDesc desc;
            desc.label    = "Graph";
            desc.actionId = "planning.open_graph";
            desc.argsJson = "{}";
            desc.role     = PluginButtonRole::Accent;
            auto el1      = renderPluginButton(desc, theme);
            XX_TEST_EXPECT_TRUE(static_cast<bool>(el1));
            auto el3 = renderPluginDiff("p", "a\n", "b\n", theme, 120);
            XX_TEST_EXPECT_TRUE(static_cast<bool>(el3));
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 22. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 22. threw an unknown exception" << std::endl;
    }

    // ---- 21b. 工具语义渲染缓存: UI 线程不调用插件 renderer, 旧快照安全回退 ----
    try {
        auto fsPath = findPluginPath("agentxx_filesystem");
        auto fsInst = co_await mgr->loadNativeAsync(fsPath);
        XX_TEST_EXPECT_TRUE(fsInst != nullptr);
        if (fsInst) {
            auto reg   = mgr->uiRegistrySnapshot();
            auto cache = mgr->toolRenderCache();
            XX_TEST_EXPECT_TRUE(reg != nullptr && cache != nullptr);

            // 显示名是注册时确定的静态信息: UI 线程同步读得到, 首帧就能显示名字,
            // 不投递渲染请求
            XX_TEST_EXPECT_EQ(
                agentxx::plugin::toolDisplayNameFor(reg.get(), "call_read_cache_1",
                                                   "agentxx_filesystem_read"),
                std::string_view{"Read"}
            );
            XX_TEST_EXPECT_EQ(
                agentxx::plugin::toolDisplayNameFor(reg.get(), {}, "agentxx_filesystem_read"),
                std::string_view{"Read"}
            );
            XX_TEST_EXPECT_TRUE(
                agentxx::plugin::toolDisplayNameFor(reg.get(), {}, "no_such_tool").empty()
            );

            agentxx::plugin::ClientToolRenderRequest req;
            req.toolCallId = "call_read_cache_1";
            req.toolName   = "agentxx_filesystem_read";
            req.argsJson   = R"({"path":"/home/user/a.cpp","offset":10,"limit":50})";
            req.resultText = "";
            req.part       = agentxx::plugin::ClientToolRenderPart::Collapsed;
            req.isFinished = true;
            req.isError    = false;
            req.maxWidth   = 100;
            const std::string collapsedKey = agentxx::plugin::ClientToolRenderRequest::keyFor(
                req.toolCallId,
                req.toolName,
                agentxx::plugin::ClientToolRenderPart::Collapsed
            );
            const std::string expandedKey = agentxx::plugin::ClientToolRenderRequest::keyFor(
                req.toolCallId,
                req.toolName,
                agentxx::plugin::ClientToolRenderPart::Expanded
            );
            XX_TEST_EXPECT_TRUE(collapsedKey != expandedKey);
            const uint64_t hash = req.inputHash();

            // 首次查询折叠内容: 回调还没算出来 → pending 且没有上一份 → 内容为空
            // (界面此时只画名字, 不画 " · ")
            auto first = agentxx::plugin::renderClientToolCollapsed(
                reg.get(),
                cache.get(),
                req.toolCallId,
                req.toolName,
                req.argsJson,
                req.resultText,
                req.isFinished,
                req.isError,
                req.maxWidth
            );
            XX_TEST_EXPECT_TRUE(first.pending);
            XX_TEST_EXPECT_EQ(first.pendingPlugin, std::string{"agentxx_filesystem"});
            XX_TEST_EXPECT_TRUE(first.text.empty());
            XX_TEST_EXPECT_FALSE(first.isDecor);
            XX_TEST_EXPECT_TRUE(cache->lookup(collapsedKey, hash) == nullptr);
            // 折叠行不触发展开内容渲染: 展开部分的键还没有任何条目
            XX_TEST_EXPECT_EQ(cache->rev(expandedKey), uint64_t{0});

            // 提交折叠内容请求: 结果由 client io 线程写入缓存 (含插件名与结果版本)
            mgr->requestToolRender(req);
            for (int i = 0; i < 500 && !cache->lookup(collapsedKey, hash); ++i) {
                co_await sleepMs(1);
            }
            auto entry = cache->lookup(collapsedKey, hash);
            XX_TEST_EXPECT_TRUE(entry != nullptr);
            if (entry) {
                XX_TEST_EXPECT_TRUE(entry->matched);
                XX_TEST_EXPECT_EQ(entry->plugin, std::string{"agentxx_filesystem"});
                // 第一次写入就有版本号 (值由下方与缓存键的版本对帐)
                XX_TEST_EXPECT_TRUE(entry->rev >= 1);
                XX_TEST_EXPECT_TRUE(entry->text.find("[10, 60]") != std::string::npos);
                XX_TEST_EXPECT_TRUE(entry->items.empty()); ///< 折叠部分不带 items
            }
            const uint64_t revAfterRender = cache->rev(collapsedKey);
            XX_TEST_EXPECT_TRUE(revAfterRender > 0);
            if (entry) {
                // 结果版本与缓存键上的版本同源 (界面按它判断这块要不要重建)
                XX_TEST_EXPECT_EQ(entry->rev, revAfterRender);
            }
            // 折叠内容写入不影响展开内容的键 (两部分各自独立)
            XX_TEST_EXPECT_EQ(cache->rev(expandedKey), uint64_t{0});

            auto second = agentxx::plugin::renderClientToolCollapsed(
                reg.get(),
                cache.get(),
                req.toolCallId,
                req.toolName,
                req.argsJson,
                req.resultText,
                req.isFinished,
                req.isError,
                req.maxWidth
            );
            XX_TEST_EXPECT_FALSE(second.pending);
            XX_TEST_EXPECT_TRUE(second.text.find("[10, 60]") != std::string::npos);

            // 展开内容: 同一输入但独立的键与请求 (Read 只注册了折叠内容 →
            // 展开部分没有自定义内容, 界面走默认展开体)
            // 展开内容: 工具行内容是同一个生成函数管两处, 所以展开部分也有注册项 ——
            // 首次查询是 pending (生成要在插件线程上跑), 这一帧展开体为空
            auto expandedFirst = agentxx::plugin::renderClientToolExpanded(
                reg.get(),
                cache.get(),
                req.toolCallId,
                req.toolName,
                req.argsJson,
                req.resultText,
                req.isFinished,
                req.isError,
                req.maxWidth
            );
            XX_TEST_EXPECT_TRUE(expandedFirst.pending);
            XX_TEST_EXPECT_EQ(expandedFirst.pendingPlugin, std::string{"agentxx_filesystem"});
            XX_TEST_EXPECT_TRUE(expandedFirst.items.empty());

            // 生成结果为空 (Read 没有展开体内容) → matched == false 写进缓存,
            // 界面回到默认展开体, 且不会每帧重复请求
            {
                agentxx::plugin::ClientToolRenderRequest expandedReq;
                expandedReq.toolCallId = req.toolCallId;
                expandedReq.toolName   = req.toolName;
                expandedReq.argsJson   = req.argsJson;
                expandedReq.resultText = req.resultText;
                expandedReq.part       = agentxx::plugin::ClientToolRenderPart::Expanded;
                expandedReq.isFinished = true;
                expandedReq.isError    = false;
                expandedReq.maxWidth   = req.maxWidth;
                mgr->requestToolRender(expandedReq);
                for (int i = 0; i < 500 && !cache->lookup(expandedKey, hash); ++i) {
                    co_await sleepMs(1);
                }
                const auto expandedEntry = cache->lookup(expandedKey, hash);
                XX_TEST_EXPECT_TRUE(expandedEntry != nullptr);
                if (expandedEntry) {
                    XX_TEST_EXPECT_FALSE(expandedEntry->matched);
                    XX_TEST_EXPECT_TRUE(expandedEntry->items.empty());
                }
            }

            auto expandedSecond = agentxx::plugin::renderClientToolExpanded(
                reg.get(),
                cache.get(),
                req.toolCallId,
                req.toolName,
                req.argsJson,
                req.resultText,
                req.isFinished,
                req.isError,
                req.maxWidth
            );
            XX_TEST_EXPECT_TRUE(expandedSecond.items.empty());
            XX_TEST_EXPECT_FALSE(expandedSecond.isDecor);

            // 输入变化 (参数) → 折叠内容不命中 → pending, 但沿用同一调用同一部分的
            // 上一份内容 (界面上内容只增不减)
            auto changed = agentxx::plugin::renderClientToolCollapsed(
                reg.get(),
                cache.get(),
                req.toolCallId,
                req.toolName,
                R"({"path":"/home/user/a.cpp","offset":1,"limit":2})",
                req.resultText,
                req.isFinished,
                req.isError,
                req.maxWidth
            );
            XX_TEST_EXPECT_TRUE(changed.pending);
            XX_TEST_EXPECT_TRUE(changed.text.find("[10, 60]") != std::string::npos);

            // 上一份内容的归属插件不一致 (插件重载/被其它插件覆盖) 时不得沿用
            {
                agentxx::plugin::ClientToolRenderEntry foreign;
                foreign.key = agentxx::plugin::ClientToolRenderRequest::keyFor(
                    "call_read_foreign",
                    req.toolName,
                    agentxx::plugin::ClientToolRenderPart::Collapsed
                );
                foreign.plugin  = "some_other_plugin";
                foreign.matched = true;
                foreign.text    = "stale content";
                cache->store(std::move(foreign));

                auto foreignSticky = agentxx::plugin::renderClientToolCollapsed(
                    reg.get(),
                    cache.get(),
                    "call_read_foreign",
                    req.toolName,
                    R"({"path":"/home/user/b.cpp"})",
                    "",
                    false,
                    false,
                    100
                );
                XX_TEST_EXPECT_TRUE(foreignSticky.pending);
                XX_TEST_EXPECT_TRUE(foreignSticky.text.empty());
            }

            // 没有 tool_call_id 时键退化为 "#工具名#c", 可能是另一次调用的内容:
            // 只报 pending, 不沿用
            {
                auto noId = agentxx::plugin::renderClientToolCollapsed(
                    reg.get(),
                    cache.get(),
                    std::string_view{},
                    req.toolName,
                    R"({"path":"/home/user/d.cpp"})",
                    "",
                    false,
                    false,
                    100
                );
                XX_TEST_EXPECT_TRUE(noId.pending);
                XX_TEST_EXPECT_TRUE(noId.text.empty());
            }

            // 回调返回失败/空内容 = "null": 写入 unmatched 条目, 之后不再 pending,
            // 内容为空由界面走默认渲染 (Edit 参数为空 → 折叠内容为空)
            {
                const std::string editArgs = R"({"path":"","old_str":"","new_str":""})";
                agentxx::plugin::ClientToolRenderRequest editReq;
                editReq.toolCallId = "call_edit_null";
                editReq.toolName   = "agentxx_filesystem_edit";
                editReq.argsJson   = editArgs;
                editReq.part       = agentxx::plugin::ClientToolRenderPart::Collapsed;
                editReq.isFinished = true;
                editReq.maxWidth   = 100;
                const std::string editKey = agentxx::plugin::ClientToolRenderRequest::keyFor(
                    editReq.toolCallId,
                    editReq.toolName,
                    agentxx::plugin::ClientToolRenderPart::Collapsed
                );
                const uint64_t editHash = editReq.inputHash();
                auto           pendingRes = agentxx::plugin::renderClientToolCollapsed(
                    reg.get(),
                    cache.get(),
                    editReq.toolCallId,
                    editReq.toolName,
                    editArgs,
                    "",
                    true,
                    false,
                    100
                );
                XX_TEST_EXPECT_TRUE(pendingRes.pending);
                mgr->requestToolRender(editReq);
                for (int i = 0; i < 500 && !cache->lookup(editKey, editHash); ++i) {
                    co_await sleepMs(1);
                }
                auto nullEntry = cache->lookup(editKey, editHash);
                XX_TEST_EXPECT_TRUE(nullEntry != nullptr);
                if (nullEntry) {
                    XX_TEST_EXPECT_FALSE(nullEntry->matched);
                    XX_TEST_EXPECT_TRUE(nullEntry->text.empty());
                }
                auto nullRes = agentxx::plugin::renderClientToolCollapsed(
                    reg.get(),
                    cache.get(),
                    editReq.toolCallId,
                    editReq.toolName,
                    editArgs,
                    "",
                    true,
                    false,
                    100
                );
                XX_TEST_EXPECT_FALSE(nullRes.pending); ///< 已算出 (无自定义内容), 不再请求
                XX_TEST_EXPECT_TRUE(nullRes.text.empty());
            }

            // 装饰 (update_tool_decor) 优先, 但缺某一项时回落注册项 (不是清空)
            {
                std::string decorJson = R"({"title":"ReadDecor"})";
                auto        ui = agentxx::plugin::ClientInterfaces::query(fsInst->hostView()).clientUi;
                XX_TEST_EXPECT_TRUE(ui != nullptr && ui->update_tool_decor != nullptr);
                if (ui && ui->update_tool_decor) {
                    XX_TEST_EXPECT_EQ(
                        uiUpdateToolDecor(fsInst->hostView(), ui, "call_read_decor", decorJson),
                        0
                    );
                    auto decorReg = mgr->uiRegistrySnapshot();
                    // 名字: 装饰优先
                    XX_TEST_EXPECT_EQ(
                        agentxx::plugin::toolDisplayNameFor(
                            decorReg.get(),
                            "call_read_decor",
                            "agentxx_filesystem_read"
                        ),
                        std::string_view{"ReadDecor"}
                    );
                    // 折叠内容: 装饰没给 summary → 回落注册项 (pending + 请求)
                    auto decorCollapsed = agentxx::plugin::renderClientToolCollapsed(
                        decorReg.get(),
                        cache.get(),
                        "call_read_decor",
                        "agentxx_filesystem_read",
                        R"({"path":"/home/user/e.cpp"})",
                        "",
                        true,
                        false,
                        100
                    );
                    XX_TEST_EXPECT_TRUE(decorCollapsed.pending);
                    XX_TEST_EXPECT_FALSE(decorCollapsed.isDecor);
                    // 展开内容: 装饰没给 items → 同样回落注册项 (内容没给展开体,
                    // 第一次展开先 pending, 结果为空后回到默认展开体)
                    auto decorExpanded = agentxx::plugin::renderClientToolExpanded(
                        decorReg.get(),
                        cache.get(),
                        "call_read_decor",
                        "agentxx_filesystem_read",
                        R"({"path":"/home/user/e.cpp"})",
                        "",
                        true,
                        false,
                        100
                    );
                    XX_TEST_EXPECT_TRUE(decorExpanded.pending);
                    XX_TEST_EXPECT_FALSE(decorExpanded.isDecor);
                    XX_TEST_EXPECT_TRUE(decorExpanded.items.empty());
                }
            }

            // 卸载后旧快照 + 旧缓存只能回退: 版本号递增驱动 UI 重建为默认渲染
            co_await mgr->unloadAsync("agentxx_filesystem");
            XX_TEST_EXPECT_TRUE(mgr->find("agentxx_filesystem") == nullptr);
            XX_TEST_EXPECT_TRUE(cache->lookup(collapsedKey, hash) == nullptr);
            XX_TEST_EXPECT_TRUE(cache->rev(collapsedKey) > revAfterRender);
            auto afterUnload = agentxx::plugin::renderClientToolCollapsed(
                reg.get(),
                cache.get(),
                req.toolCallId,
                req.toolName,
                req.argsJson,
                req.resultText,
                req.isFinished,
                req.isError,
                req.maxWidth
            );
            // 旧快照里的注册项还在, 但租约已失效 → 结果为默认渲染 (无自定义内容)
            XX_TEST_EXPECT_FALSE(afterUnload.isDecor);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 21b. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 21b. threw an unknown exception" << std::endl;
    }

    // ---- 21c. 动作代次: 重新加载同名插件后旧点击不转交新实例 ----
    try {
        std::atomic<int> hits{0};
        auto             probeFn = +[](const AgentxxUiActionContext*, void* ud) {
            ++(*static_cast<std::atomic<int>*>(ud));
        };
        auto fsPath = findPluginPath("agentxx_filesystem");
        auto first  = co_await mgr->loadNativeAsync(fsPath);
        XX_TEST_EXPECT_TRUE(first != nullptr);
        if (first) {
            const auto ui = agentxx::plugin::ClientInterfaces::query(first->hostView()).clientUi;
            XX_TEST_EXPECT_TRUE(ui != nullptr && ui->bind_action_handler != nullptr);
            if (ui && ui->bind_action_handler) {
                auto secSv = agentxx::plugin::PluginStringView::fromCstr("gen_sec");
                XX_TEST_EXPECT_EQ(
                    uiBindAction(first->hostView(), ui, "gen_sec", probeFn, &hits),
                    0
                );
                auto           reg  = mgr->uiRegistrySnapshot();
                const uint64_t gen1 = reg ? reg->generationOf("agentxx_filesystem") : 0;
                XX_TEST_EXPECT_TRUE(gen1 != 0);

                // 当前代次点击 → 派发
                mgr->dispatchAction("agentxx_filesystem", "gen_sec", "a.do", "{}", gen1);
                co_await drainPlugin(mgr, "agentxx_filesystem");
                XX_TEST_EXPECT_EQ(hits.load(), 1);

                // 卸载 + 重新加载 (新代次) → 旧代次点击丢弃, 新代次点击派发
                co_await mgr->unloadAsync("agentxx_filesystem");
                XX_TEST_EXPECT_TRUE(mgr->find("agentxx_filesystem") == nullptr);
                auto second = co_await mgr->loadNativeAsync(fsPath);
                XX_TEST_EXPECT_TRUE(second != nullptr);
                if (second) {
                    auto           reg2 = mgr->uiRegistrySnapshot();
                    const uint64_t gen2 = reg2 ? reg2->generationOf("agentxx_filesystem") : 0;
                    XX_TEST_EXPECT_TRUE(gen2 != 0);
                    XX_TEST_EXPECT_TRUE(gen2 != gen1);
                    // 旧代次点击: 实例已重载 → 丢弃 (即使绑定同名同 owner)
                    mgr->dispatchAction("agentxx_filesystem", "gen_sec", "a.do", "{}", gen1);
                    co_await drainPlugin(mgr, "agentxx_filesystem");
                    XX_TEST_EXPECT_EQ(hits.load(), 1);
                    // 新实例重新绑定后, 新代次点击正常派发
                    const auto ui2 = agentxx::plugin::ClientInterfaces::query(second->hostView()).clientUi;
                    XX_TEST_EXPECT_TRUE(ui2 != nullptr && ui2->bind_action_handler != nullptr);
                    if (ui2 && ui2->bind_action_handler) {
                        XX_TEST_EXPECT_EQ(
                            uiBindAction(second->hostView(), ui2, "gen_sec", probeFn, &hits),
                            0
                        );
                    }
                    mgr->dispatchAction("agentxx_filesystem", "gen_sec", "a.do", "{}", gen2);
                    co_await drainPlugin(mgr, "agentxx_filesystem");
                    XX_TEST_EXPECT_EQ(hits.load(), 2);
                    co_await mgr->unloadAsync("agentxx_filesystem");
                }
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 21c. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 21c. threw an unknown exception" << std::endl;
    }

    // ---- 22. 同步关闭不得绕过 stop: 实例、上下文与 DSO 保留 + CloseFailed ----
    try {
        asio::io_context syncIo;
        auto             syncMgr
            = std::make_shared<agentxx::plugin::ClientPluginManager>(syncIo.get_executor());
        auto fake = std::make_shared<agentxx::plugin::ClientPluginInstance>("fake_pending_stop");
        fake->lifecycleStop    = &fakeClientStopHook;
        fake->lifecycleStarted = true;
        fake->pluginCreated    = true;
        fake->manager          = syncMgr;
        fake->self             = fake;
        fake->runtime          = syncMgr->runtime();
        fake->lifetime         = std::make_shared<pluginxx::InstanceLifetime>(
            syncIo.get_executor(),
            fake->name,
            uint64_t{1}
        );
        fake->lifetime->setState(pluginxx::PluginInstanceState::Ready);
        syncMgr->plugins_.emplace(fake->name, fake);

        XX_TEST_EXPECT_TRUE(fake->lifecycleStopPending());
        syncMgr->shutdownAll();
        XX_TEST_EXPECT_TRUE(syncMgr->find("fake_pending_stop") != nullptr);
        XX_TEST_EXPECT_EQ(
            static_cast<int>(fake->lifetime->state()),
            static_cast<int>(pluginxx::PluginInstanceState::CloseFailed)
        );
        XX_TEST_EXPECT_FALSE(fake->pluginDestroyed);
        XX_TEST_EXPECT_TRUE(syncMgr->hasPendingClose());

        // 直接构造的伪实例 (无 stop 入口, 只有测试会这样构造) 仍走同步关闭:
        // 约定要求真实插件必须导出 start/stop, 但关闭守卫不能因此变成无条件泄漏。
        auto legacy      = std::make_shared<agentxx::plugin::ClientPluginInstance>("fake_legacy");
        legacy->manager  = syncMgr;
        legacy->self     = legacy;
        legacy->runtime  = syncMgr->runtime();
        legacy->lifetime = std::make_shared<pluginxx::InstanceLifetime>(
            syncIo.get_executor(),
            legacy->name,
            uint64_t{2}
        );
        legacy->lifetime->setState(pluginxx::PluginInstanceState::Ready);
        legacy->pluginCreated = true;
        syncMgr->plugins_.emplace(legacy->name, legacy);

        syncMgr->shutdownAll();
        XX_TEST_EXPECT_TRUE(syncMgr->find("fake_legacy") == nullptr);
        XX_TEST_EXPECT_TRUE(legacy->pluginDestroyed);
        // stop 未完成的实例仍然保留, 不能因其它实例关闭成功而被清理。
        XX_TEST_EXPECT_TRUE(syncMgr->find("fake_pending_stop") != nullptr);
        XX_TEST_EXPECT_TRUE(syncMgr->hasPendingClose());
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 22. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 22. threw an unknown exception" << std::endl;
    }

    // ---- 23. client 侧禁用/启用事务: 导出 start/stop 的插件收到 stop/start ----
    try {
        auto createFake = [](const std::shared_ptr<agentxx::plugin::ClientPluginManager>& m,
                             asio::io_context&                                            io,
                             std::string                                                  name,
                             uint64_t generation) {
            auto inst  = std::make_shared<agentxx::plugin::ClientPluginInstance>(std::move(name));
            inst->self = inst;
            inst->manager  = m;
            inst->runtime  = m->runtime();
            inst->lifetime = std::make_shared<pluginxx::InstanceLifetime>(
                io.get_executor(),
                inst->name,
                generation
            );
            inst->lifetime->setState(pluginxx::PluginInstanceState::Ready);
            inst->pluginCreated = true;
            m->plugins_.emplace(inst->name, inst);
            return inst;
        };
        // 管理器自带插件执行线程: 禁用/启用事务在插件线程上跑, 推进要把两边都跑完
        auto drainIo = [](asio::io_context& io, agentxx::plugin::ClientPluginManager& mgr) {
            for (int round = 0; round < 8; ++round) {
                io.restart();
                io.poll();
                auto ex = mgr.pluginExecutor();
                if (!ex) {
                    continue;
                }
                // 哨兵: 插件线程按 FIFO 执行, 它跑完说明之前派发的回调都已结束
                std::atomic<bool> reached{false};
                asio::post(ex, [&reached] {
                    reached.store(true, std::memory_order_release);
                });
                for (int spin = 0; spin < 2000 && !reached.load(std::memory_order_acquire); ++spin) {
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
            }
            io.restart();
        };

        asio::io_context io;
        auto mgr2 = std::make_shared<agentxx::plugin::ClientPluginManager>(io.get_executor());
        ClientLifecycleProbe probe;
        auto                 fakeInst = createFake(mgr2, io, "fake_lifecycle", uint64_t{7});
        fakeInst->lifecycleCreate = &probeClientCreateHook;
        fakeInst->lifecycleStop   = &probeClientStopHook;
        fakeInst->pluginCtx       = &probe;
        fakeInst->lifecycleStarted = true;
        // disable/enable 是协程: 完成包落在管理器自己的 io 上, 外层测试协程直接
        // co_await 会互相等 (没有别人推进这个局部 io), 所以投到它上面再推动它
        auto runLocal = [&]<typename Fn>(Fn fn) {
            bool finished = false;
            asio::co_spawn(
                io,
                keepAliveRun([fn = std::move(fn), &finished]() -> asio::awaitable<void> {
                    co_await fn();
                    finished = true;
                }),
                asio::detached
            );
            for (int round = 0; round < 2000 && !finished; ++round) {
                io.restart();
                io.poll();
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            io.restart();
            io.poll();
        };

        // 禁用: 主程序侧移除 + stop 事务已走完 (disable 返回即已落定)
        runLocal([&]() -> asio::awaitable<void> {
            co_await mgr2->disable("fake_lifecycle");
        });
        XX_TEST_EXPECT_FALSE(fakeInst->enabled);
        XX_TEST_EXPECT_TRUE(fakeInst->userDisabled);
        XX_TEST_EXPECT_EQ(probe.stops, 1);
        XX_TEST_EXPECT_TRUE(fakeInst->lifecycleStopped);
        XX_TEST_EXPECT_EQ(
            static_cast<int>(fakeInst->lifetime->state()),
            static_cast<int>(pluginxx::PluginInstanceState::Disabled)
        );

        // 启用: create 事务重新声明注册, 成功后回到 Ready
        runLocal([&]() -> asio::awaitable<void> {
            co_await mgr2->enable("fake_lifecycle");
        });
        XX_TEST_EXPECT_TRUE(fakeInst->enabled);
        XX_TEST_EXPECT_FALSE(fakeInst->userDisabled);
        XX_TEST_EXPECT_EQ(probe.starts, 1);
        XX_TEST_EXPECT_FALSE(fakeInst->lifecycleStopped);
        XX_TEST_EXPECT_EQ(
            static_cast<int>(fakeInst->lifetime->state()),
            static_cast<int>(pluginxx::PluginInstanceState::Ready)
        );

        // 关闭流程中拒绝启用状态变化
        fakeInst->lifetime->requestClose();
        runLocal([&]() -> asio::awaitable<void> {
            co_await mgr2->disable("fake_lifecycle");
        });
        XX_TEST_EXPECT_TRUE(fakeInst->enabled);

        // 收尾: 卸载路径补齐欠着的 stop, 之后才能 destroy/dlclose
        bool closed = false;
        asio::co_spawn(
            io,
            keepAliveRun([&]() -> asio::awaitable<void> {
                closed
                    = co_await mgr2->unloadAsync("fake_lifecycle", std::chrono::milliseconds{500});
            }),
            asio::detached
        );
        drainIo(io, *mgr2);
        XX_TEST_EXPECT_TRUE(closed);
        XX_TEST_EXPECT_EQ(probe.stops, 2);
        XX_TEST_EXPECT_TRUE(mgr2->find("fake_lifecycle") == nullptr);
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 23. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 23. threw an unknown exception" << std::endl;
    }

    // ---- 24. client 侧依赖级联: 三级/菱形禁用-恢复 + 用户禁用不被级联恢复 ----
    try {
        auto createFake = [](const std::shared_ptr<agentxx::plugin::ClientPluginManager>& m,
                             asio::io_context&                                            io,
                             std::string                                                  name,
                             uint64_t generation) {
            auto inst  = std::make_shared<agentxx::plugin::ClientPluginInstance>(std::move(name));
            inst->self = inst;
            inst->manager  = m;
            inst->runtime  = m->runtime();
            inst->lifetime = std::make_shared<pluginxx::InstanceLifetime>(
                io.get_executor(),
                inst->name,
                generation
            );
            inst->lifetime->setState(pluginxx::PluginInstanceState::Ready);
            m->plugins_.emplace(inst->name, inst);
            return inst;
        };
        asio::io_context io;
        auto mgr2     = std::make_shared<agentxx::plugin::ClientPluginManager>(io.get_executor());
        auto leaf     = createFake(mgr2, io, "leaf", 30);
        auto mid      = createFake(mgr2, io, "mid", 31);
        auto side     = createFake(mgr2, io, "side", 32);
        auto top      = createFake(mgr2, io, "top", 33);
        mid->depends  = {"leaf"};
        side->depends = {"leaf"};
        top->depends  = {"mid", "side"}; // 菱形: top 经 mid/side 两级依赖 leaf

        // disable/enable 是协程: 完成包落在管理器自己的 io 上, 外层测试协程直接
        // co_await 会互相等 (没有别人推进这个局部 io), 所以投到它上面再推动它
        auto runLocal = [&]<typename Fn>(Fn fn) {
            bool finished = false;
            asio::co_spawn(
                io,
                keepAliveRun([fn = std::move(fn), &finished]() -> asio::awaitable<void> {
                    co_await fn();
                    finished = true;
                }),
                asio::detached
            );
            for (int round = 0; round < 2000 && !finished; ++round) {
                io.restart();
                io.poll();
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            io.restart();
            io.poll();
        };

        runLocal([&]() -> asio::awaitable<void> {
            co_await mgr2->disable("leaf");
        });
        XX_TEST_EXPECT_FALSE(leaf->enabled);
        XX_TEST_EXPECT_FALSE(mid->enabled);
        XX_TEST_EXPECT_TRUE(mid->blockedByDependencies);
        XX_TEST_EXPECT_FALSE(side->enabled);
        XX_TEST_EXPECT_FALSE(top->enabled); // 三级依赖同样被级联
        XX_TEST_EXPECT_TRUE(top->blockedByDependencies);

        runLocal([&]() -> asio::awaitable<void> {
            co_await mgr2->enable("leaf");
        });
        XX_TEST_EXPECT_TRUE(leaf->enabled);
        XX_TEST_EXPECT_TRUE(mid->enabled);
        XX_TEST_EXPECT_TRUE(side->enabled);
        XX_TEST_EXPECT_TRUE(top->enabled);

        // 用户显式禁用的插件不被级联恢复
        runLocal([&]() -> asio::awaitable<void> {
            co_await mgr2->disable("top");
        });
        XX_TEST_EXPECT_TRUE(top->userDisabled);
        runLocal([&]() -> asio::awaitable<void> {
            co_await mgr2->disable("leaf");
        });
        XX_TEST_EXPECT_FALSE(mid->enabled);
        runLocal([&]() -> asio::awaitable<void> {
            co_await mgr2->enable("leaf");
        });
        XX_TEST_EXPECT_TRUE(mid->enabled);
        XX_TEST_EXPECT_FALSE(top->enabled);
        XX_TEST_EXPECT_TRUE(top->userDisabled);
        runLocal([&]() -> asio::awaitable<void> {
            co_await mgr2->enable("top");
        });
        XX_TEST_EXPECT_TRUE(top->enabled);
        XX_TEST_EXPECT_FALSE(top->userDisabled);
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 24. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 24. threw an unknown exception" << std::endl;
    }

    // ---- 25. 客户端旧 host 指针在卸载后安全失败 (client 侧) ----
    // 插件保存的 host 指针跨卸载继续调用时必须安全失败: 控制块地址稳定,
    // 实例失效后各入口返回失败值, 且同名重载后旧指针不会转交新实例。
    try {
        auto mgr2     = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto adapter2 = std::make_shared<MockPluginUiAdapter>();
        mgr2->setUiAdapter(adapter2);

        auto instA = co_await mgr2->loadNativeAsync(path);
        XX_TEST_EXPECT_TRUE(instA != nullptr);
        if (instA) {
            const PluginxxHost* oldHost = instA->hostView();
            XX_TEST_EXPECT_TRUE(oldHost != nullptr && oldHost->vtable != nullptr);
            XX_TEST_EXPECT_TRUE(
                co_await mgr2->unloadAsync("example_plugin", std::chrono::seconds{5})
            );
            // 控制块视图地址保持稳定; 接口表本身是进程级静态只读, 查询仍可用
            XX_TEST_EXPECT_TRUE(oldHost->vtable != nullptr);
            auto ui = agentxx::plugin::queryInterface<PluginxxUiInterface>(
                oldHost,
                AGENTXX_INTERFACE_UI
            );
            XX_TEST_EXPECT_TRUE(ui != nullptr);
            if (ui) {
                // 迟到注册: 实例已销毁 -> 安全失败, 不访问已释放对象
                XX_TEST_EXPECT_TRUE(
                    uiRegisterUiItem(oldHost, ui, "late.probe", "status", "{}") != 0
                );

                // 同名重载: 旧指针不得路由到新实例
                auto instB = co_await mgr2->loadNativeAsync(path);
                XX_TEST_EXPECT_TRUE(instB != nullptr);
                if (instB) {
                    XX_TEST_EXPECT_TRUE(instB->hostView() != oldHost);
                    XX_TEST_EXPECT_TRUE(
                        uiRegisterUiItem(oldHost, ui, "late.probe", "status", "{}") != 0
                    );
                    // 新实例自己的 host 视图可以注册 (证明失败来自指针失效而非环境)
                    XX_TEST_EXPECT_EQ(
                        uiRegisterUiItem(instB->hostView(), ui, "late.probe", "status", "{}"),
                        0
                    );
                    XX_TEST_EXPECT_TRUE(
                        co_await mgr2->unloadAsync("example_plugin", std::chrono::seconds{5})
                    );
                }
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 25. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 25. threw an unknown exception" << std::endl;
    }

    // ---- 26. 客户端加载期 start 失败的真实 DSO 回滚 (UI 项) ----
    // 测试插件 start 依次注册状态栏 / 面板 / Info 栏三份内容与命令/订阅, 每步注册后
    // 立即自检 (推一份内容, 保证"走到最后一步"意味着前面的注册真实生效),
    // 然后主动失败: 主程序必须回滚全部 UI 注册与订阅。
    // 随后置 `AGENTXX_TEST_CLIENT_START_OK` 再次加载同一 DSO 必须完整成功
    // (证明 id/命令/订阅无残留冲突), 卸载后再次清空。
    try {
#ifdef AGENTXX_TEST_CLIENT_START_FAIL_PLUGIN_PATH
        auto mgr2     = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto adapter2 = std::make_shared<MockPluginUiAdapter>();
        mgr2->setUiAdapter(adapter2);
        mgr2->setSessionId("sess-rollback");

        const std::string dsoPath = AGENTXX_TEST_CLIENT_START_FAIL_PLUGIN_PATH;
        // 这三份内容是否还在快照里 (插槽 + 短名)
        auto hasContent = [](const std::shared_ptr<const agentxx::plugin::ClientUiSnapshot>& snap,
                             std::string_view                                              slot,
                             const char*                                                   id) {
            return snap != nullptr && snap->contentOf(slot, id) != nullptr;
        };

        // 第一次加载: 全注册后失败, 主程序回滚
        clearSystemEnvVar("AGENTXX_TEST_CLIENT_START_OK");
        auto failed = co_await mgr2->loadNativeAsync(dsoPath);
        XX_TEST_EXPECT_TRUE(failed == nullptr);
        XX_TEST_EXPECT_FALSE(mgr2->hasCommand("test_client_start_fail_cmd"));
        {
            auto snap = mgr2->uiContentSnapshot();
            XX_TEST_EXPECT_TRUE(snap != nullptr);
            XX_TEST_EXPECT_FALSE(
                hasContent(snap, agentxx::plugin::kClientUiSlotStatus, "test_client_start_fail.status")
            );
            XX_TEST_EXPECT_FALSE(
                hasContent(snap, agentxx::plugin::kClientUiSlotPanel, "test_client_start_fail.panel")
            );
            XX_TEST_EXPECT_FALSE(
                hasContent(snap, agentxx::plugin::kClientUiSlotInfo, "test_client_start_fail.info")
            );
        }

        // 第二次加载: 同名注册必须完整重新成功 (无残留冲突)
        setSystemEnvVar("AGENTXX_TEST_CLIENT_START_OK", "1");
        auto ok = co_await mgr2->loadNativeAsync(dsoPath);
        clearSystemEnvVar("AGENTXX_TEST_CLIENT_START_OK");
        XX_TEST_EXPECT_TRUE(ok != nullptr);
        if (ok) {
            XX_TEST_EXPECT_EQ(ok->name, "test_client_start_fail_plugin");
            XX_TEST_EXPECT_TRUE(mgr2->hasCommand("test_client_start_fail_cmd"));
            auto snap = mgr2->uiContentSnapshot();
            XX_TEST_EXPECT_TRUE(snap != nullptr);
            if (snap) {
                const auto* status = snap->contentOf(
                    agentxx::plugin::kClientUiSlotStatus,
                    "test_client_start_fail.status"
                );
                XX_TEST_EXPECT_TRUE(status != nullptr);
                if (status != nullptr) {
                    XX_TEST_EXPECT_TRUE(status->hasResult);
                    XX_TEST_EXPECT_TRUE(
                        status->json.find("probe: 1") != std::string::npos
                    );
                }
                const auto* panel = snap->contentOf(
                    agentxx::plugin::kClientUiSlotPanel,
                    "test_client_start_fail.panel"
                );
                XX_TEST_EXPECT_TRUE(panel != nullptr);
                if (panel != nullptr) {
                    XX_TEST_EXPECT_EQ(panel->title, std::string{"Probe"});
                }
                const auto* info = snap->contentOf(
                    agentxx::plugin::kClientUiSlotInfo,
                    "test_client_start_fail.info"
                );
                XX_TEST_EXPECT_TRUE(info != nullptr);
                if (info != nullptr) {
                    XX_TEST_EXPECT_EQ(info->title, std::string{"Probe Info"});
                }
            }
            // 卸载: UI 项与命令再次清空
            XX_TEST_EXPECT_TRUE(
                co_await mgr2->unloadAsync("test_client_start_fail_plugin", std::chrono::seconds{5})
            );
            XX_TEST_EXPECT_FALSE(mgr2->hasCommand("test_client_start_fail_cmd"));
            auto snapAfter = mgr2->uiContentSnapshot();
            XX_TEST_EXPECT_FALSE(
                hasContent(
                    snapAfter,
                    agentxx::plugin::kClientUiSlotStatus,
                    "test_client_start_fail.status"
                )
            );
            XX_TEST_EXPECT_FALSE(
                hasContent(
                    snapAfter,
                    agentxx::plugin::kClientUiSlotPanel,
                    "test_client_start_fail.panel"
                )
            );
            XX_TEST_EXPECT_FALSE(
                hasContent(snapAfter, agentxx::plugin::kClientUiSlotInfo, "test_client_start_fail.info")
            );
        }
#else
        // 独立构建未接线测试插件: 记一条跳过
        TEST_SKIP << "[client_plugins] section 26: AGENTXX_TEST_CLIENT_START_FAIL_PLUGIN_PATH not "
                     "defined, skipped"
                  << std::endl;
#endif
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 26. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 26. threw an unknown exception" << std::endl;
    }

    // ---- 27. 工具语义渲染缓存容量上限 ----
    // 长会话按 tool_call_id 持续写入不再无限增长: 超限淘汰最旧条目并回收
    // 其版本记录; 插件失效时的版本号仍单调变化 (旧快照重建信号)。
    try {
        agentxx::plugin::ClientToolRenderCache cache(3);
        auto makeEntry = [](const std::string& key, const std::string& plugin) {
            agentxx::plugin::ClientToolRenderEntry entry;
            entry.key         = key;
            entry.plugin      = plugin;
            entry.inputHash   = 1;
            entry.matched     = true;
            entry.text        = key;
            return entry;
        };

        cache.store(makeEntry("k1", "p"));
        cache.store(makeEntry("k2", "p"));
        cache.store(makeEntry("k3", "p"));
        XX_TEST_EXPECT_EQ(cache.size(), size_t{3});
        XX_TEST_EXPECT_TRUE(cache.lookup("k1", 1) != nullptr);

        // 超限: 最旧的 k1 条目与版本记录一并回收
        cache.store(makeEntry("k4", "p"));
        XX_TEST_EXPECT_EQ(cache.size(), size_t{3});
        XX_TEST_EXPECT_TRUE(cache.lookup("k1", 1) == nullptr);
        XX_TEST_EXPECT_TRUE(cache.lookup("k4", 1) != nullptr);
        XX_TEST_EXPECT_EQ(cache.rev("k1"), uint64_t{0});

        // 插件失效: 剩余条目的结果版本递增 (即使条目被移除)
        const uint64_t versionK2 = cache.rev("k2");
        cache.invalidatePlugin("p");
        XX_TEST_EXPECT_TRUE(cache.lookup("k2", 1) == nullptr);
        XX_TEST_EXPECT_TRUE(cache.rev("k2") > versionK2);

        // 继续写入: 被失效键的版本记录随后续淘汰按序回收 (有界)
        cache.store(makeEntry("k5", "p"));
        cache.store(makeEntry("k6", "p"));
        cache.store(makeEntry("k7", "p"));
        XX_TEST_EXPECT_EQ(cache.size(), size_t{3});
        XX_TEST_EXPECT_TRUE(cache.lookup("k5", 1) != nullptr);
        XX_TEST_EXPECT_TRUE(cache.lookup("k7", 1) != nullptr);
        XX_TEST_EXPECT_EQ(cache.rev("k2"), uint64_t{0});
        XX_TEST_EXPECT_EQ(cache.rev("k3"), uint64_t{0});
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 27. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 27. threw an unknown exception" << std::endl;
    }

    // ---- 27b. 结果版本: 同键写入递增, 失效后晚到的结果丢掉 ----
    try {
        agentxx::plugin::ClientToolRenderCache cache(4);
        auto makeEntry = [](const std::string& key) {
            agentxx::plugin::ClientToolRenderEntry entry;
            entry.key       = key;
            entry.plugin    = "p";
            entry.inputHash = 1;
            entry.matched   = true;
            entry.text      = key;
            entry.topics.live.push_back("plugin.p.tick");
            return entry;
        };

        const auto first = cache.store(makeEntry("k"));
        XX_TEST_EXPECT_TRUE(first != nullptr);
        if (first) {
            XX_TEST_EXPECT_EQ(first->rev, uint64_t{1});
        }
        XX_TEST_EXPECT_EQ(cache.rev("k"), uint64_t{1});

        // 同一键再写一次: 结果版本 +1, 缓存换成这一份
        const auto second = cache.store(makeEntry("k"));
        XX_TEST_EXPECT_TRUE(second != nullptr);
        if (second) {
            XX_TEST_EXPECT_EQ(second->rev, uint64_t{2});
        }
        XX_TEST_EXPECT_EQ(cache.rev("k"), uint64_t{2});

        // 广播命中: 条目丢掉, 还有未完成请求的键标成过期
        XX_TEST_EXPECT_TRUE(cache.beginRequest("k", 2));
        const auto dropped = cache.invalidateTopic("plugin.p.tick");
        XX_TEST_EXPECT_EQ(dropped.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(cache.lookupLatest("k") == nullptr);

        // 晚到的旧结果: 不进缓存但版本继续递增 (界面据此再请求一次)
        const auto late = cache.store(makeEntry("k"));
        XX_TEST_EXPECT_TRUE(late != nullptr);
        if (late) {
            XX_TEST_EXPECT_EQ(late->rev, uint64_t{4});
        }
        XX_TEST_EXPECT_TRUE(cache.lookupLatest("k") == nullptr);
        XX_TEST_EXPECT_EQ(cache.rev("k"), uint64_t{4});
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 27b. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 27b. threw an unknown exception" << std::endl;
    }

    // ---- 28. 主程序内置工具特化渲染: agentxx_share_store / agent 会话三工具 ----
    // lib 内置工具没有对应插件, 渲染器由主程序自身注册
    // (registerBuiltinToolRows → ClientPluginManager::registerBuiltinToolContent):
    // 登记成 `agentxx.client.tool` 上的声明项 + 内容, 渲染走与插件内容相同的路径
    // (client io 线程同步算 + 语义缓存), 展开体保持主程序通用展示 (不提供 blocks)。
    try {
        auto mgr2     = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto adapter2 = std::make_shared<MockPluginUiAdapter>();
        mgr2->setUiAdapter(adapter2);
        mgr2->setSessionId("sess-builtin");

        // 28.1 注册前: 无特化渲染 (UI 回退通用展示)
        {
            auto res = co_await renderToolAsync(
                mgr2,
                "call_bs_before",
                "agentxx_share_store",
                R"({"opt":"new","text":"a\nb"})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_FALSE(res.matched);
        }

        // 28.2 注册: 内置工具行登记成 `agentxx.client.tool` 上的声明项 + 内容;
        // 重复注册幂等 (9 条 = share_store + agent run/cancel/query + 后台任务族 5 条)
        agentxx::plugin::registerBuiltinToolRows(*mgr2);
        {
            auto content = mgr2->uiContentSnapshot();
            XX_TEST_EXPECT_TRUE(content != nullptr);
            if (content) {
                XX_TEST_EXPECT_EQ(
                    content->contentsOn(agentxx::plugin::kClientUiSlotTool).size(),
                    size_t{9}
                );
                const auto* store = content->contentOf(
                    agentxx::plugin::kClientUiSlotTool,
                    "agentxx_share_store"
                );
                XX_TEST_EXPECT_TRUE(store != nullptr);
                if (store) {
                    XX_TEST_EXPECT_EQ(store->title, std::string{"Store"});
                }
            }
            auto reg = mgr2->uiRegistrySnapshot();
            XX_TEST_EXPECT_TRUE(reg != nullptr);
            if (reg) {
                XX_TEST_EXPECT_EQ(reg->toolRenderers.size(), size_t{9});
                for (const auto& r : reg->toolRenderers) {
                    XX_TEST_EXPECT_TRUE(r.binding != nullptr);
                    XX_TEST_EXPECT_EQ(
                        r.plugin,
                        std::string{agentxx::plugin::kBuiltinRendererOwner}
                    );
                    // 内置工具行只给折叠内容; 展开体保持默认展示
                    XX_TEST_EXPECT_TRUE(r.binding->row.summary != nullptr);
                    XX_TEST_EXPECT_TRUE(r.binding->row.body == nullptr);
                }
            }
        }
        agentxx::plugin::registerBuiltinToolRows(*mgr2);
        XX_TEST_EXPECT_EQ(mgr2->uiRegistrySnapshot()->toolRenderers.size(), size_t{9});

        // 28.3 share_store new: 操作 + 新增 id (取自结果 JSON; 区间只有 get 才有)
        {
            auto res = co_await renderToolAsync(
                mgr2,
                "call_bs_new",
                "agentxx_share_store",
                R"({"opt":"new","text":"line1\nline2\nline3"})",
                R"({"id":7})",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(res.matched);
            XX_TEST_EXPECT_EQ(res.displayName, "Store");
            XX_TEST_EXPECT_EQ(res.summary, "new #7");
            XX_TEST_EXPECT_TRUE(res.items.empty()); ///< 展开体保持通用展示 (无 items)
        }

        // 28.4 运行中 (结果未回): 摘要不含新增 id
        {
            auto res = co_await renderToolAsync(
                mgr2,
                "call_bs_new_running",
                "agentxx_share_store",
                R"({"opt":"new","text":"a\nb"})",
                "",
                false,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(res.matched);
            XX_TEST_EXPECT_EQ(res.summary, "new");
        }

        // 28.5 get/set/delete: 区间只有 get 展示; 操作与 id 依次排列 (仅一侧分页参数时另一侧开放)
        {
            auto getRes = co_await renderToolAsync(
                mgr2,
                "call_bs_get",
                "agentxx_share_store",
                R"({"opt":"get","id":12,"offset":0,"limit":100})",
                "content",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_EQ(getRes.displayName, "Store");
            XX_TEST_EXPECT_EQ(getRes.summary, "[0, 100] get #12");

            auto getOpen = co_await renderToolAsync(
                mgr2,
                "call_bs_get_open",
                "agentxx_share_store",
                R"({"opt":"get","id":12,"offset":40})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_EQ(getOpen.summary, "[40, ~] get #12");

            auto setRes = co_await renderToolAsync(
                mgr2,
                "call_bs_set",
                "agentxx_share_store",
                R"({"opt":"update","id":3,"text":"x\ny"})",
                "success",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_EQ(setRes.summary, "update #3");

            // `delete` 操作已移除: 与其它未识别的 opt 一样原样展示 (不带 id 摘要)
            auto delRes = co_await renderToolAsync(
                mgr2,
                "call_bs_delete",
                "agentxx_share_store",
                R"({"opt":"delete","id":3})",
                "success",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_EQ(delRes.summary, "delete");
        }

        // 28.6 参数未就绪 (空串 / 半截 JSON): 只提供显示名, 摘要为空 (不报错)
        {
            auto emptyArgs = co_await renderToolAsync(
                mgr2,
                "call_bs_empty",
                "agentxx_share_store",
                "",
                "",
                false,
                false,
                100
            );
            XX_TEST_EXPECT_FALSE(emptyArgs.matched); ///< 折叠内容为空 = 无自定义内容 (界面走默认渲染)
            XX_TEST_EXPECT_EQ(emptyArgs.displayName, "Store");
            XX_TEST_EXPECT_TRUE(emptyArgs.summary.empty());

            auto partialArgs = co_await renderToolAsync(
                mgr2,
                "call_bs_partial",
                "agentxx_share_store",
                R"({"opt":"ins)",
                "",
                false,
                false,
                100
            );
            XX_TEST_EXPECT_FALSE(partialArgs.matched);
            XX_TEST_EXPECT_EQ(partialArgs.displayName, "Store");
            XX_TEST_EXPECT_TRUE(partialArgs.summary.empty());
        }

        // 28.7 agent 会话 run: agent 类型 + 消息首行 (多行只取首行)
        {
            auto res = co_await renderToolAsync(
                mgr2,
                "call_agent_run",
                "agentxx_agent_run",
                R"({"agent_type":"explorer","message":"fix login\ndetails"})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(res.matched);
            XX_TEST_EXPECT_EQ(res.displayName, "Agent/Run");
            XX_TEST_EXPECT_EQ(res.summary, "explorer · fix login");
        }

        // 28.8 agent 会话 cancel / query: 操作 + 会话 id
        {
            auto cancelRes = co_await renderToolAsync(
                mgr2,
                "call_agent_cancel",
                "agentxx_agent_cancel",
                R"({"agentSessionId":"agent_task_1_2"})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_EQ(cancelRes.displayName, "Agent/Cancel");
            XX_TEST_EXPECT_EQ(cancelRes.summary, "cancel agent_task_1_2");

            auto queryRes = co_await renderToolAsync(
                mgr2,
                "call_agent_query",
                "agentxx_agent_query",
                R"({"agentSessionId":"s1","opt":"interrupt"})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_EQ(queryRes.displayName, "Agent/Query");
            XX_TEST_EXPECT_EQ(queryRes.summary, "interrupt s1");

            // 不传 opt: 默认 info
            auto queryDefault = co_await renderToolAsync(
                mgr2,
                "call_agent_query_default",
                "agentxx_agent_query",
                R"({"agentSessionId":"s2"})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_EQ(queryDefault.summary, "info s2");
        }

        // 28.9 agent 会话 run 无 agent_type (只有消息) / 长文本截断
        {
            auto noName = co_await renderToolAsync(
                mgr2,
                "call_agent_noname",
                "agentxx_agent_run",
                R"({"message":"summarize the module"})",
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_EQ(noName.summary, "summarize the module");

            // 宽度预算不足 (<20) 时按固定 80 列预算截断
            const std::string longTask(200, 't');
            auto              longRes = co_await renderToolAsync(
                mgr2,
                "call_agent_long",
                "agentxx_agent_run",
                R"({"agent_type":"x","message":")" + longTask + R"("})",
                "",
                true,
                false,
                10
            );
            XX_TEST_EXPECT_TRUE(longRes.summary.size() < longTask.size());
            XX_TEST_EXPECT_TRUE(longRes.summary.find("...") != std::string::npos);
        }

        // 28.10 匹配优先级: 插件注册项优先于主程序内置项 (同一 tool_name)
        {
            // 插件内容有自己的生成函数 (在插件执行线程上算)
            auto pluginGenerate = +[](const PluginxxHost*,
                                      const PluginxxStringView* ctx,
                                      void*,
                                      const PluginxxOperatorNotify* notify,
                                      PluginxxString*) {
                (void)ctx;
                auto doc = agentxx::plugin::PluginStringView::fromCstr(
                    R"({"json":{"blocks":[{"kind":"Text","text":"plugin wins"}]}})"
                );
                if (notify && notify->done) {
                    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &doc);
                }
            };

            agentxx::plugin::ClientUiRegistry reg;
            auto builtinBinding = std::make_shared<agentxx::plugin::ClientToolContentBinding>();
            builtinBinding->plugin      = std::string{agentxx::plugin::kBuiltinRendererOwner};
            builtinBinding->toolName    = "agentxx_share_store";
            builtinBinding->displayName = "Store";
            builtinBinding->row.summary = &agentxx::plugin::builtinShareStoreSummary;
            reg.toolRenderers.push_back({
                .plugin      = std::string{agentxx::plugin::kBuiltinRendererOwner},
                .toolName    = "agentxx_share_store",
                .displayName = "Store",
                .binding     = builtinBinding,
            });

            auto pluginBinding = std::make_shared<agentxx::plugin::ClientToolContentBinding>();
            pluginBinding->plugin      = "some_plugin";
            pluginBinding->toolName    = "agentxx_share_store";
            pluginBinding->displayName = "PluginStore";
            pluginBinding->generate    = pluginGenerate;
            reg.toolRenderers.push_back({
                .plugin      = "some_plugin",
                .toolName    = "agentxx_share_store",
                .displayName = "PluginStore",
                .binding     = pluginBinding,
            });

            const std::string args = R"({"opt":"new","text":"a\nb"})";
            // 显示名: 插件内容优先
            XX_TEST_EXPECT_EQ(
                agentxx::plugin::toolDisplayNameFor(&reg, {}, "agentxx_share_store"),
                std::string_view{"PluginStore"}
            );

            // 无语义缓存: 只能算内置工具行 (插件内容需要执行线程)
            auto withPlugin = agentxx::plugin::renderClientToolCollapsed(
                &reg,
                nullptr,
                "call_prec_1",
                "agentxx_share_store",
                args,
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(withPlugin.text.empty());
            XX_TEST_EXPECT_FALSE(withPlugin.pending);

            // 有缓存: 选中插件内容 (等它的生成结果), 不落到内置工具行
            agentxx::plugin::ClientToolRenderCache cache;
            auto pendingPlug = agentxx::plugin::renderClientToolCollapsed(
                &reg,
                &cache,
                "call_prec_1b",
                "agentxx_share_store",
                args,
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(pendingPlug.pending);
            XX_TEST_EXPECT_EQ(pendingPlug.pendingPlugin, std::string{"some_plugin"});

            // 插件内容不存在时回退主程序内置工具行
            reg.toolRenderers.clear();
            reg.toolRenderers.push_back({
                .plugin      = std::string{agentxx::plugin::kBuiltinRendererOwner},
                .toolName    = "agentxx_share_store",
                .displayName = "Store",
                .binding     = builtinBinding,
            });
            XX_TEST_EXPECT_EQ(
                agentxx::plugin::toolDisplayNameFor(&reg, {}, "agentxx_share_store"),
                std::string_view{"Store"}
            );
            auto builtinOnly = agentxx::plugin::renderClientToolCollapsed(
                &reg,
                nullptr,
                "call_prec_2",
                "agentxx_share_store",
                args,
                "",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_EQ(builtinOnly.text, std::string{"new"});
            XX_TEST_EXPECT_FALSE(builtinOnly.pending);
        }

        // 28.11 内置渲染器不受插件禁用/卸载影响 (进程级注册, 与插件生命周期无关)
        {
            auto exInst = co_await mgr2->loadNativeAsync(findExamplePluginPath());
            XX_TEST_EXPECT_TRUE(exInst != nullptr);
            if (exInst) {
                co_await mgr2->unloadAsync("example_plugin");
                XX_TEST_EXPECT_TRUE(mgr2->find("example_plugin") == nullptr);
            }
            auto afterUnload = co_await renderToolAsync(
                mgr2,
                "call_bs_after_unload",
                "agentxx_share_store",
                R"({"opt":"new","text":"a\nb"})",
                R"({"id":9})",
                true,
                false,
                100
            );
            XX_TEST_EXPECT_TRUE(afterUnload.matched);
            XX_TEST_EXPECT_EQ(afterUnload.summary, "new #9");
            XX_TEST_EXPECT_EQ(
                mgr2->uiRegistrySnapshot()->toolRenderers.size(),
                size_t{9}
            );
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 28. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 28. threw an unknown exception" << std::endl;
    }

    // ---- 29. 接口协商: TUI 主程序声明 ui 表整体 + 内置插件 client 侧声明全被满足 ----
    // "agentxx.client.ui" 是 ui 表 IID (表整体): 只有覆盖表内全部子能力的主程序才声明它;
    // 内置插件的 client 入口只用到工具消息特化渲染, 清单按细粒度名
    // agentxx.client.msg_decor 声明。两者必须互相对应 —— 否则 TUI 启动会误报
    // "optional interface `...` not supported by host, related features disabled"
    // (或 require 该接口的插件被跳过加载)。
    try {
        namespace fs = std::filesystem;
        namespace pi = agentxx::plugin::plugin_interfaces;

        agentxx::client::TuiPluginAdapter tuiAdapter{
            std::weak_ptr<agentxx::client::TUIClientAgentIO>{}
        };
        const auto tuiInterfaces = tuiAdapter.supportedInterfaces();

        // 29.1 表整体 + 全部已实现子能力 (第三方插件按表名声明时同样不再误报)
        const std::string_view tuiUiInterfaces[] = {
            pi::ClientUi,
            pi::ClientToast,
            pi::ClientCommand,
            pi::ClientMsgDecor,
            pi::ClientAction,
            pi::ClientOverlay,
            pi::ClientComponents,
            pi::ClientForm,
            pi::ClientLayout,
            pi::ClientTimer,
            pi::ClientKeybind,
        };
        for (auto interfaceName : tuiUiInterfaces) {
            XX_TEST_EXPECT_TRUE(tuiInterfaces.contains(std::string{interfaceName}));
        }
        // 完整客户端界面集 (plugin_interfaces 里的一份清单, FFI 门面也用它):
        // 表整体、声明式界面表与全部细粒度能力都在内
        {
            const auto fullSet = agentxx::plugin::clientUiFullInterfaceSet();
            XX_TEST_EXPECT_EQ(tuiInterfaces.size(), fullSet.size());
            for (const auto& name : fullSet) {
                XX_TEST_EXPECT_TRUE(tuiInterfaces.contains(name));
            }
            XX_TEST_EXPECT_TRUE(fullSet.contains(std::string{pi::ClientDeclarativeUi}));
            XX_TEST_EXPECT_TRUE(fullSet.contains(std::string{pi::ClientLayout}));
        }

        // 29.2 构建产物中的内置插件清单: client 侧声明 (require + optional) 必须全部
        // 被 TUI 支持集满足 (未满足即启动告警/插件被跳过, 属于本次修复要消除的情况)
        const fs::path  pluginsRoot = fs::path{findPluginPath("agentxx_filesystem")}.parent_path();
        std::error_code ec;
        if (fs::is_directory(pluginsRoot, ec)) {
            int checkedPlugins = 0;
            for (const auto& entry : fs::directory_iterator{pluginsRoot, ec}) {
                if (ec || !entry.is_directory()) {
                    continue;
                }
                if (!fs::exists(entry.path() / "plugin.yaml", ec)) {
                    continue;
                }
                std::string                               pluginName;
                std::string                               entryName;
                std::vector<std::string>                  depends;
                std::vector<std::string>                  optionalDepends;
                agentxx::plugin::PluginManifestInterfaces decl;
                agentxx::plugin::PluginManifestSides        declSides;
                if (!agentxx::plugin::parsePluginManifest(
                        entry.path(),
                        pluginName,
                        entryName,
                        depends,
                        optionalDepends,
                        nullptr,
                        &decl,
                        nullptr,
                        nullptr,
                        nullptr,
                        nullptr,
                        &declSides
                    )) {
                    continue;
                }
                // 内置插件清单要写明端声明 (只 agent / 只 client / 双端)
                XX_TEST_EXPECT_TRUE(!declSides.empty());
                const auto declared
                    = agentxx::plugin::parsePluginDeclaredSides(declSides, pluginName);
                XX_TEST_EXPECT_TRUE(declared.declared && (declared.agent || declared.client));
                auto check = agentxx::plugin::checkInterfacesForSide(decl, tuiInterfaces, false);
                if (!check.satisfied || !check.missingOptional.empty()) {
                    std::string missing;
                    for (const auto& n : check.missingRequired) {
                        missing += " " + n;
                    }
                    for (const auto& n : check.missingOptional) {
                        missing += " " + n;
                    }
                    XX_LOGW(
                        "[test] plugin `{}` client-side interface declarations not supported by the TUI host: {}",
                        pluginName,
                        missing
                    );
                }
                XX_TEST_EXPECT_TRUE(check.satisfied);
                XX_TEST_EXPECT_TRUE(check.missingOptional.empty());
                ++checkedPlugins;
            }
            XX_TEST_EXPECT_TRUE(checkedPlugins > 0);
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 29. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 29. threw an unknown exception" << std::endl;
    }
    // ---- 30. 定时器表 (agentxx.client.timer): 注册/触发/门控/取消/生命周期 ----
    try {
        auto mgrT = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        mgrT->setUiAdapter(std::make_shared<MockPluginUiAdapter>());
        auto instT = co_await mgrT->loadNativeAsync(findExamplePluginPath());
        XX_TEST_EXPECT_TRUE(instT != nullptr);
        auto interfaceTimer = agentxx::plugin::queryInterface<AgentxxClientTimerInterface>(
            instT->hostView(),
            AGENTXX_INTERFACE_CLIENT_TIMER
        );
        XX_TEST_EXPECT_TRUE(interfaceTimer != nullptr);
        if (instT && interfaceTimer) {
            XX_TEST_EXPECT_EQ(interfaceTimer->version, AGENTXX_INTERFACE_CLIENT_TIMER_VERSION);
            XX_TEST_EXPECT_TRUE(interfaceTimer->set_timer != nullptr);
            XX_TEST_EXPECT_TRUE(interfaceTimer->cancel_timer != nullptr);

            struct Counter {
                int ticks = 0;
            } counter;

            auto makeSpec = [&](int intervalMs, int repeat, bool pauseHidden) {
                AgentxxTimerSpec spec{};
                spec.version           = 1;
                spec.interval_ms       = intervalMs;
                spec.repeat            = repeat;
                spec.pause_when_hidden = pauseHidden ? 1 : 0;
                spec.owner_id = agentxx::plugin::PluginStringView::from("example_plugin.panel", 20);
                spec.on_timer = [](void* ud) {
                    ++static_cast<Counter*>(ud)->ticks;
                };
                spec.user_data = &counter;
                return spec;
            };

            // 30.1 基本校验: 版本/回调缺失 → 拒绝
            {
                auto bad    = makeSpec(60, 0, false);
                bad.version = 2;
                XX_TEST_EXPECT_TRUE(timerSet(instT->hostView(), interfaceTimer, &bad) == nullptr);
                bad.version  = 1;
                bad.on_timer = nullptr;
                XX_TEST_EXPECT_TRUE(timerSet(instT->hostView(), interfaceTimer, &bad) == nullptr);
            }

            // 30.2 一次性定时器: 触发恰好一次 (间隔低于下限时按 50ms 处理)
            // - 等触发与等"不再触发"都改成有界条件等待, 不靠固定 sleep 掐点
            {
                counter.ticks = 0;
                auto  spec    = makeSpec(10, 0, false);
                auto* oneShot = timerSet(instT->hostView(), interfaceTimer, &spec);
                XX_TEST_EXPECT_TRUE(oneShot != nullptr);
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                    return counter.ticks >= 1;
                }, 5000));
                XX_TEST_EXPECT_EQ(counter.ticks, 1);
                XX_TEST_EXPECT_FALSE(co_await waitUntil([&] {
                    return counter.ticks != 1;
                }, 150));                                             // 不再触发
                timerCancel(instT->hostView(), interfaceTimer, oneShot); // 已结束: 幂等
            }

            // 30.3 周期定时器: repeat 次数上限到达后自动停止
            {
                counter.ticks  = 0;
                auto  spec     = makeSpec(50, 3, false);
                auto* periodic = timerSet(instT->hostView(), interfaceTimer, &spec);
                XX_TEST_EXPECT_TRUE(periodic != nullptr);
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                    return counter.ticks >= 3;
                }, 5000));
                XX_TEST_EXPECT_EQ(counter.ticks, 3);
                XX_TEST_EXPECT_FALSE(co_await waitUntil([&] {
                    return counter.ticks != 3;
                }, 200)); // 到上限后不再触发
            }

            // 30.4 区域可见性门控 (is_visible + pause_when_hidden)
            {
                XX_TEST_EXPECT_EQ(timerIsVisible(instT->hostView(), interfaceTimer, "example_plugin.panel"), 0);
                counter.ticks = 0;
                auto  spec    = makeSpec(50, 0, true); // 不可见 → 跳过回调 (计时继续)
                auto* hidden  = timerSet(instT->hostView(), interfaceTimer, &spec);
                XX_TEST_EXPECT_TRUE(hidden != nullptr);
                // 不可见期间等满一个窗口, 计数仍为 0
                XX_TEST_EXPECT_FALSE(co_await waitUntil([&] {
                    return counter.ticks != 0;
                }, 160));

                mgrT->reportRegionVisible("example_plugin.panel", true);
                XX_TEST_EXPECT_EQ(timerIsVisible(instT->hostView(), interfaceTimer, "example_plugin.panel"), 1);
                XX_TEST_EXPECT_TRUE(mgrT->isRegionVisible("example_plugin.panel"));
                // 可见性变化不影响已在计时的一次性定时器: 它会在下一次到期时回调
                counter.ticks = 0;
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                    return counter.ticks >= 1;
                }, 5000));
                XX_TEST_EXPECT_EQ(counter.ticks, 1);
                // 再次上报相同值: 不做任何事 (值变化才更新)
                mgrT->reportRegionVisible("example_plugin.panel", true);
                XX_TEST_EXPECT_TRUE(mgrT->regionVisibility().at("example_plugin.panel"));
                // 不可见时取消 (cancel_timer 任何时候都有效)
                counter.ticks  = 0;
                auto  spec2    = makeSpec(50, 5, false);
                auto* cancelMe = timerSet(instT->hostView(), interfaceTimer, &spec2);
                XX_TEST_EXPECT_TRUE(cancelMe != nullptr);
                timerCancel(instT->hostView(), interfaceTimer, cancelMe);
                timerCancel(instT->hostView(), interfaceTimer, cancelMe); // 重复取消幂等
                XX_TEST_EXPECT_FALSE(co_await waitUntil([&] {
                    return counter.ticks != 0;
                }, 200)); // 取消后不再回调
            }

            // 30.5 动画等级门控: Disabled 时拒绝注册 (插件据返回值降级)
            {
                mgrT->setAnimationEnabled(false);
                XX_TEST_EXPECT_FALSE(mgrT->animationEnabled());
                auto spec = makeSpec(50, 0, false);
                XX_TEST_EXPECT_TRUE(timerSet(instT->hostView(), interfaceTimer, &spec) == nullptr);
                mgrT->setAnimationEnabled(true);
                auto ok = timerSet(instT->hostView(), interfaceTimer, &spec);
                XX_TEST_EXPECT_TRUE(ok != nullptr);
                timerCancel(instT->hostView(), interfaceTimer, ok);
            }

            // 30.6 单实例数量上限 (超出返回 NULL, 插件自行降级)
            {
                std::vector<AgentxxTimer*> timers;
                for (size_t i = 0; i < 8; ++i) {
                    auto  spec = makeSpec(1000, 0, false);
                    auto* t    = timerSet(instT->hostView(), interfaceTimer, &spec);
                    if (t) {
                        timers.push_back(t);
                    }
                }
                XX_TEST_EXPECT_EQ(timers.size(), size_t{8});
                auto spec = makeSpec(1000, 0, false);
                XX_TEST_EXPECT_TRUE(timerSet(instT->hostView(), interfaceTimer, &spec) == nullptr);
                for (auto* t : timers) {
                    timerCancel(instT->hostView(), interfaceTimer, t);
                }
            }

            // 30.7 生命周期: 卸载后定时器全部取消 (卸载会等待尚未返回的回调结束)
            {
                counter.ticks = 0;
                auto  spec    = makeSpec(50, 100, false);
                auto* live    = timerSet(instT->hostView(), interfaceTimer, &spec);
                XX_TEST_EXPECT_TRUE(live != nullptr);
                XX_TEST_EXPECT_TRUE(co_await mgrT->unloadAsync("example_plugin"));
                XX_TEST_EXPECT_EQ(instT->timers.size(), size_t{0});
                const int afterUnload = counter.ticks;
                XX_TEST_EXPECT_FALSE(co_await waitUntil([&] {
                    return counter.ticks != afterUnload;
                }, 200)); // 不再有回调
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 30. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 30. threw an unknown exception" << std::endl;
    }

    // ---- 31. 快捷键表 (agentxx.client.keybind): 注册/冲突/派发/注销/生命周期 ----
    try {
        auto mgrK = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        mgrK->setUiAdapter(std::make_shared<MockPluginUiAdapter>());
        auto instK = co_await mgrK->loadNativeAsync(findExamplePluginPath());
        XX_TEST_EXPECT_TRUE(instK != nullptr);
        auto interfaceKey = agentxx::plugin::queryInterface<AgentxxClientKeybindInterface>(
            instK->hostView(),
            AGENTXX_INTERFACE_CLIENT_KEYBIND
        );
        XX_TEST_EXPECT_TRUE(interfaceKey != nullptr);
        if (instK && interfaceKey) {
            XX_TEST_EXPECT_EQ(interfaceKey->version, AGENTXX_INTERFACE_CLIENT_KEYBIND_VERSION);

            struct KeyCounter {
                int hits = 0;
            } keyCounter;

            auto makeSpec = [&](std::string_view keys, std::string_view desc) {
                AgentxxKeybindSpec spec{};
                spec.version = 1;
                spec.keys    = agentxx::plugin::PluginStringView::from(keys.data(), keys.size());
                spec.description
                    = agentxx::plugin::PluginStringView::from(desc.data(), desc.size());
                spec.on_keybind = [](void* ud) {
                    ++static_cast<KeyCounter*>(ud)->hits;
                };
                spec.user_data = &keyCounter;
                return spec;
            };

            // 31.1 键位规范化: 别名/顺序/大小写统一; 非法键位拒绝
            {
                XX_TEST_EXPECT_EQ(
                    agentxx::plugin::normalizeKeybindSpec("  Control + Alt + K "),
                    std::string{"ctrl+alt+k"}
                );
                XX_TEST_EXPECT_EQ(
                    agentxx::plugin::normalizeKeybindSpec("shift+ctrl+F9"),
                    std::string{"ctrl+shift+f9"}
                );
                XX_TEST_EXPECT_EQ(
                    agentxx::plugin::normalizeKeybindSpec("cmd+space"),
                    std::string{"super+space"}
                );
                XX_TEST_EXPECT_EQ(
                    agentxx::plugin::normalizeKeybindSpec("return"),
                    std::string{"enter"}
                );
                // 无修饰键的可打印字符不参与匹配; 未知修饰键/主键/空段非法
                XX_TEST_EXPECT_TRUE(agentxx::plugin::normalizeKeybindSpec("k").empty());
                XX_TEST_EXPECT_TRUE(agentxx::plugin::normalizeKeybindSpec("ctrl+").empty());
                XX_TEST_EXPECT_TRUE(agentxx::plugin::normalizeKeybindSpec("ctrl++k").empty());
                XX_TEST_EXPECT_TRUE(agentxx::plugin::normalizeKeybindSpec("hyper+k").empty());
                XX_TEST_EXPECT_TRUE(agentxx::plugin::normalizeKeybindSpec("ctrl+f99").empty());
                XX_TEST_EXPECT_TRUE(agentxx::plugin::normalizeKeybindSpec("ctrl").empty());
            }

            // 31.2 注册/查询/派发/注销
            {
                auto  spec = makeSpec("ctrl+alt+k", "test keybind");
                auto* bind = keybindRegister(instK->hostView(), interfaceKey, &spec);
                XX_TEST_EXPECT_TRUE(bind != nullptr);
                XX_TEST_EXPECT_TRUE(mgrK->hasKeybind("ctrl+alt+k"));
                XX_TEST_EXPECT_FALSE(mgrK->hasKeybind("ctrl+alt+j"));
                {
                    auto list = mgrK->keybinds();
                    XX_TEST_EXPECT_EQ(list.size(), size_t{1});
                    if (!list.empty()) {
                        XX_TEST_EXPECT_EQ(list[0].keys, std::string{"ctrl+alt+k"});
                        XX_TEST_EXPECT_EQ(list[0].plugin, std::string{"example_plugin"});
                        XX_TEST_EXPECT_EQ(list[0].description, std::string{"test keybind"});
                    }
                }
                // list_keybinds 表接口 (JSON)
                {
                    const std::string json = keybindList(instK->hostView(), interfaceKey);
                    XX_TEST_EXPECT_TRUE(!json.empty());
                    XX_TEST_EXPECT_TRUE(json.find("ctrl+alt+k") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(json.find("example_plugin") != std::string::npos);
                }
                // 冲突: 同键位重复注册 (同实例或跨实例) 一律拒绝
                auto dup = makeSpec("ctrl+alt+k", "dup");
                XX_TEST_EXPECT_TRUE(
                    keybindRegister(instK->hostView(), interfaceKey, &dup) == nullptr
                );

                keyCounter.hits = 0;
                mgrK->postKeybindInvocation("ctrl+alt+k");
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                    return keyCounter.hits >= 1;
                }, 5000));
                XX_TEST_EXPECT_EQ(keyCounter.hits, 1);
                // 未注册的键位不会派发
                mgrK->postKeybindInvocation("ctrl+alt+j");
                XX_TEST_EXPECT_FALSE(co_await waitUntil([&] {
                    return keyCounter.hits != 1;
                }, 150));

                keybindUnregister(instK->hostView(), interfaceKey, bind);
                XX_TEST_EXPECT_FALSE(mgrK->hasKeybind("ctrl+alt+k"));
                XX_TEST_EXPECT_EQ(mgrK->keybinds().size(), size_t{0});
                mgrK->postKeybindInvocation("ctrl+alt+k");
                XX_TEST_EXPECT_FALSE(co_await waitUntil([&] {
                    return keyCounter.hits != 1;
                }, 150));                                              // 已注销: 不再回调
                keybindUnregister(instK->hostView(), interfaceKey, bind);  // 重复注销幂等
            }

            // 31.3 非法键位注册被拒绝
            {
                auto bad = makeSpec("q", "no modifier");
                XX_TEST_EXPECT_TRUE(
                    keybindRegister(instK->hostView(), interfaceKey, &bad) == nullptr
                );
                auto bad2 = makeSpec("ctrl+nosuchkey", "bad key");
                XX_TEST_EXPECT_TRUE(
                    keybindRegister(instK->hostView(), interfaceKey, &bad2) == nullptr
                );
            }

            // 31.4 卸载: 注册表移除 (按键不再派发)
            {
                auto  spec = makeSpec("ctrl+shift+p", "unload case");
                auto* bind = keybindRegister(instK->hostView(), interfaceKey, &spec);
                XX_TEST_EXPECT_TRUE(bind != nullptr);
                XX_TEST_EXPECT_TRUE(mgrK->hasKeybind("ctrl+shift+p"));
                keyCounter.hits = 0;
                XX_TEST_EXPECT_TRUE(co_await mgrK->unloadAsync("example_plugin"));
                XX_TEST_EXPECT_FALSE(mgrK->hasKeybind("ctrl+shift+p"));
                mgrK->postKeybindInvocation("ctrl+shift+p");
                co_await sleepMs(50);
                XX_TEST_EXPECT_EQ(keyCounter.hits, 0);
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 31. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 31. threw an unknown exception" << std::endl;
    }

    // ---- 31.5 快捷键冲突记录 (注册受阻于已占用键位: 记录 + 生命周期清理) ----
    try {
        /// 暴露 createInstance / detachDomainRegistrations 的测试管理器
        /// (伪实例只需要实例名与"禁用/卸载"生命周期入口)
        struct ConflictTestManager : agentxx::plugin::ClientPluginManager {
            using ClientPluginManager::ClientPluginManager;
            using ClientPluginManager::createInstance;
            using ClientPluginManager::detachDomainRegistrations;
        };

        auto mgrC = std::make_shared<ConflictTestManager>(ex);
        mgrC->setUiAdapter(std::make_shared<MockPluginUiAdapter>());
        auto owner = mgrC->createInstance("conflict_owner");
        auto other = mgrC->createInstance("conflict_other");

        auto makeBind = [](std::string_view keys, std::string_view desc) {
            AgentxxKeybindSpec spec{};
            spec.version     = 1;
            spec.keys        = agentxx::plugin::PluginStringView::from(keys.data(), keys.size());
            spec.description = agentxx::plugin::PluginStringView::from(desc.data(), desc.size());
            spec.on_keybind  = [](void*) {};
            return spec;
        };

        // 占用方注册成功: 无冲突
        auto  specOwner = makeBind("ctrl+alt+k", "owner bind");
        auto* bindOwner = mgrC->registerKeybind(owner.get(), &specOwner);
        XX_TEST_EXPECT_TRUE(bindOwner != nullptr);
        XX_TEST_EXPECT_TRUE(mgrC->uiRegistrySnapshot()->keybindConflicts.empty());

        // 同插件重复注册同一键位: 拒绝但不记冲突 (不是跨插件冲突)
        auto specSelfDup = makeBind("ctrl+alt+k", "self dup");
        XX_TEST_EXPECT_TRUE(mgrC->registerKeybind(owner.get(), &specSelfDup) == nullptr);
        XX_TEST_EXPECT_TRUE(mgrC->uiRegistrySnapshot()->keybindConflicts.empty());

        // 跨插件占用: 记一条冲突 (请求方 / 占用方)
        auto specOther = makeBind("ctrl+alt+k", "other bind");
        XX_TEST_EXPECT_TRUE(mgrC->registerKeybind(other.get(), &specOther) == nullptr);
        {
            auto snap = mgrC->uiRegistrySnapshot();
            XX_TEST_EXPECT_EQ(snap->keybindConflicts.size(), size_t{1});
            if (snap->keybindConflicts.size() == 1) {
                XX_TEST_EXPECT_EQ(snap->keybindConflicts[0].keys, std::string{"ctrl+alt+k"});
                XX_TEST_EXPECT_EQ(snap->keybindConflicts[0].plugin, std::string{"conflict_other"});
                XX_TEST_EXPECT_EQ(snap->keybindConflicts[0].owner, std::string{"conflict_owner"});
            }
        }
        // 同一 (键位, 请求方) 重复尝试只保留一条
        auto specOtherAgain = makeBind("ctrl+alt+k", "other bind again");
        XX_TEST_EXPECT_TRUE(mgrC->registerKeybind(other.get(), &specOtherAgain) == nullptr);
        XX_TEST_EXPECT_EQ(mgrC->uiRegistrySnapshot()->keybindConflicts.size(), size_t{1});

        // 占用方注销键位: 键位空出, 冲突记录随之消失, 请求方此时可以注册成功
        mgrC->unregisterKeybind(owner.get(), bindOwner);
        XX_TEST_EXPECT_TRUE(mgrC->uiRegistrySnapshot()->keybindConflicts.empty());
        auto  specOtherTake = makeBind("ctrl+alt+k", "other take over");
        auto* bindOther     = mgrC->registerKeybind(other.get(), &specOtherTake);
        XX_TEST_EXPECT_TRUE(bindOther != nullptr);
        XX_TEST_EXPECT_EQ(mgrC->uiRegistrySnapshot()->keybindConflicts.size(), size_t{0});

        // 反向占用: 前占用方此时成为请求方
        auto specOwnerLose = makeBind("ctrl+alt+k", "owner lose");
        XX_TEST_EXPECT_TRUE(mgrC->registerKeybind(owner.get(), &specOwnerLose) == nullptr);
        XX_TEST_EXPECT_EQ(mgrC->uiRegistrySnapshot()->keybindConflicts.size(), size_t{1});

        // 占用方被移除 (插件禁用/卸载): 键位空出 + 冲突记录清空
        mgrC->detachDomainRegistrations(other.get());
        XX_TEST_EXPECT_TRUE(mgrC->uiRegistrySnapshot()->keybindConflicts.empty());
        XX_TEST_EXPECT_EQ(mgrC->uiRegistrySnapshot()->keybinds.size(), size_t{0});

        // 请求方被移除: 记录作废 (重新启用后由插件 start 事务重新尝试)
        auto specOtherBack = makeBind("ctrl+alt+k", "other back");
        XX_TEST_EXPECT_TRUE(mgrC->registerKeybind(other.get(), &specOtherBack) != nullptr);
        auto specOwnerAgain = makeBind("ctrl+alt+k", "owner again");
        XX_TEST_EXPECT_TRUE(mgrC->registerKeybind(owner.get(), &specOwnerAgain) == nullptr);
        XX_TEST_EXPECT_EQ(mgrC->uiRegistrySnapshot()->keybindConflicts.size(), size_t{1});
        mgrC->detachDomainRegistrations(owner.get()); // 只移除请求方
        XX_TEST_EXPECT_TRUE(mgrC->uiRegistrySnapshot()->keybindConflicts.empty());
        XX_TEST_EXPECT_EQ(mgrC->uiRegistrySnapshot()->keybinds.size(), size_t{1}); // 占用方键位仍在
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 31.5 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 31.5 threw an unknown exception" << std::endl;
    }

    // ---- 32. UI 描述体积上限 (1 MiB: 入口拒绝 + 注册表不变) ----
    try {
        auto mgrCap = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        mgrCap->setUiAdapter(std::make_shared<MockPluginUiAdapter>());
        auto instCap = co_await mgrCap->loadNativeAsync(findExamplePluginPath());
        XX_TEST_EXPECT_TRUE(instCap != nullptr);
        auto* interfaceUi = agentxx::plugin::queryInterface<PluginxxUiInterface>(
            instCap->hostView(),
            AGENTXX_INTERFACE_UI
        );
        XX_TEST_EXPECT_TRUE(interfaceUi != nullptr);
        if (instCap && interfaceUi) {
            // 超大内容: 单条 JSON 超过 1 MiB (主程序在入口处直接拒绝, 不解析不落快照)
            const std::string huge = std::string{"{\"items\":[{\"kind\":\"text\",\"text\":\""}
                                     + std::string(1024 * 1024 + 64, 'x') + "\"}]}";
            XX_TEST_EXPECT_TRUE(huge.size() > agentxx::plugin::kUiJsonMaxBytes);

            // 用 example_plugin 自己注册的面板内容 (它 start 时已注册并推过一份)
            const std::string panelId{"example_plugin.panel"};
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                auto snap = mgrCap->uiContentSnapshot();
                return snap != nullptr
                    && snap->contentOf(agentxx::plugin::kClientUiSlotPanel, panelId) != nullptr;
            }));

            // 正常大小先推一次: 后续"拒绝"要与这次的内容对比
            const std::string small{R"({"blocks":[{"kind":"text","text":"ok"}]})"};
            XX_TEST_EXPECT_EQ(uiPushContent(instCap->hostView(), interfaceUi, panelId, small), 0);
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                auto snap = mgrCap->uiContentSnapshot();
                if (!snap) {
                    return false;
                }
                const auto* c = snap->contentOf(agentxx::plugin::kClientUiSlotPanel, panelId);
                return c != nullptr && c->json == small;
            }));

            XX_TEST_EXPECT_TRUE(uiPushContent(instCap->hostView(), interfaceUi, panelId, huge) != 0);

            // 内容保持为上一次成功推送 (拒绝不留半截状态)
            {
                auto snap = mgrCap->uiContentSnapshot();
                XX_TEST_EXPECT_TRUE(snap != nullptr);
                if (snap) {
                    const auto* found = snap->contentOf(
                        agentxx::plugin::kClientUiSlotPanel,
                        panelId
                    );
                    XX_TEST_EXPECT_TRUE(found != nullptr);
                    if (found != nullptr) {
                        XX_TEST_EXPECT_EQ(found->json, small);
                    }
                }
            }
        }
        // 收尾: 卸载实例 (管理器析构时不留待关闭的实例)
        XX_TEST_EXPECT_TRUE(co_await mgrCap->unloadAsync("example_plugin"));
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 32. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 32. threw an unknown exception" << std::endl;
    }

    // ---- 33. 定时器同周期合并: 回调未返回时到期的那几次不排队追补 ----
    //
    // 用**独立 io_context 并由本线程驱动**: 回调在插件执行线程上阻塞 370ms (不是
    // 周期的整数倍, 让阻塞结束落在两个到期点之间), 若借用测试共享的 io 上下文会推迟
    // 其它模块尚未处理的事件 (影响与本用例无关的时序); 用额外线程则需要处理停机,
    // 这里直接在主线程 run_for 驱动。
    try {
        using clk = std::chrono::steady_clock;

        /// 回调观测: 触发次数 / 是否已经阻塞过 / "两个回调几乎同时开始"的次数
        ///
        /// 合并生效时回调之间至少隔一个周期; 未合并 (追赶式补发) 时积压的那几次会在
        /// 阻塞结束后连着跑 —— 相邻两次开始的间隔几乎为 0。
        struct Probe {
            std::atomic<int>     ticks{0};
            std::atomic<bool>    blocked{false};
            std::atomic<int>     burst{0};       ///< 相邻两次开始间隔 < 20ms 的次数
            std::atomic<int64_t> lastStartMs{0}; ///< 上次开始时刻 (steady_clock 毫秒)
        } probe;

        asio::io_context ioT;
        auto             work = asio::make_work_guard(ioT);

        auto mgrC = std::make_shared<agentxx::plugin::ClientPluginManager>(ioT.get_executor());
        mgrC->setUiAdapter(std::make_shared<MockPluginUiAdapter>());

        std::atomic<bool> loaded{false};
        asio::co_spawn(
            ioT,
            keepAliveRun([&]() -> asio::awaitable<void> {
                auto instC = co_await mgrC->loadNativeAsync(findExamplePluginPath());
                if (!instC) {
                    co_return;
                }
                auto* interfaceTimerC = agentxx::plugin::queryInterface<AgentxxClientTimerInterface>(
                    instC->hostView(),
                    AGENTXX_INTERFACE_CLIENT_TIMER
                );
                if (interfaceTimerC == nullptr) {
                    co_return;
                }
                // 周期定时器 (interval=50ms): 第一次回调占住插件执行线程 370ms ——
                // 期间每次到期的周期触发都被跳过 (不排队追补), 回调返回后从下一个
                // 周期继续
                AgentxxTimerSpec periodic{};
                periodic.version     = 1;
                periodic.interval_ms = 50;
                periodic.repeat      = 100; // 周期 (上限远大于本用例观测窗口)
                periodic.on_timer    = [](void* ud) {
                    auto* p = static_cast<Probe*>(ud);
                    p->ticks.fetch_add(1);
                    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                              clk::now().time_since_epoch()
                    )
                                              .count();
                    const int64_t prev = p->lastStartMs.exchange(nowMs);
                    if (prev != 0 && nowMs - prev < 20) {
                        // 两次回调几乎同时开始: 这是被追补的那一批
                        p->burst.fetch_add(1);
                    }
                    if (!p->blocked.load()) {
                        // 第一次: 占住插件执行线程 370ms (远大于 50ms 周期)
                        std::this_thread::sleep_for(std::chrono::milliseconds{370});
                        p->blocked.store(true);
                    }
                };
                periodic.user_data = &probe;
                (void)timerSet(instC->hostView(), interfaceTimerC, &periodic);
                loaded.store(true);
            }),
            asio::detached
        );

        // 主线程驱动 io 事件: 让定时器按各自周期触发 (阻塞回调也在此发生)
        // 窗口取 1500ms: 首个回调要在插件执行线程上阻塞 370ms, 之后才恢复周期; 机器
        // 负载高 (并行构建/其它用例) 时 700ms 只够 2~3 次, 断言会随负载抖动
        {
            const auto deadline = clk::now() + std::chrono::milliseconds{1500};
            while (clk::now() < deadline) {
                ioT.run_for(std::chrono::milliseconds{20});
            }
        }
        XX_TEST_EXPECT_TRUE(loaded.load());
        XX_TEST_EXPECT_TRUE(probe.blocked.load());
        // 合并生效: 阻塞期间到期的触发被丢弃, 回调之间至少隔一个周期
        // (未合并时积压的那几次会在阻塞结束后连着跑 → burst > 0)
        XX_TEST_EXPECT_EQ(probe.burst.load(), 0);
        // 定时器仍然活着并持续触发 (合并不等于停摆)
        XX_TEST_EXPECT_TRUE(probe.ticks.load() >= 4);

        // 收尾: 卸载实例 (等待尚未返回的回调结束), 之后不再有待处理事件
        std::atomic<bool> unloadedTimer{false};
        asio::co_spawn(
            ioT,
            keepAliveRun([&]() -> asio::awaitable<void> {
                unloadedTimer.store(co_await mgrC->unloadAsync("example_plugin"));
            }),
            asio::detached
        );
        {
            const auto deadline = clk::now() + std::chrono::milliseconds{2000};
            while (clk::now() < deadline && !unloadedTimer.load()) {
                ioT.run_for(std::chrono::milliseconds{20});
            }
        }
        XX_TEST_EXPECT_TRUE(unloadedTimer.load());
        work.reset();
        ioT.run(); // 释放剩余事件 (无待处理事件时立即返回)
        mgrC.reset();
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 33. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 33. threw an unknown exception" << std::endl;
    }

        // ---- 34. JS 脚本作为 client 插件: 工具行特化渲染由脚本提供 ----
    //
    // 加载顺序 = 依赖顺序: 先 JS 引擎 (client 入口), 再 example_js (它的 client
    // 入口把 plugin.js 交给引擎执行)。脚本用 `agentxx.side` 判定跑在 client 侧,
    // 注册 `js_hello` 的渲染器; 内容由脚本回调给出 (io 线程 → JS 线程同步桥)。
    try {
        auto mgrJs    = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto adapterJs = std::make_shared<MockPluginUiAdapter>();
        mgrJs->setUiAdapter(adapterJs);

        auto jsEngine = co_await mgrJs->loadNativeAsync(findPluginPath("agentxx_javascript_engine"));
        XX_TEST_EXPECT_TRUE(jsEngine != nullptr);
        if (jsEngine) {
            auto jsShell = co_await mgrJs->loadNativeAsync(findPluginPath("example_js"));
            XX_TEST_EXPECT_TRUE(jsShell != nullptr);
            if (jsShell) {
                // 注册表: 脚本注册的渲染项已生效 (显示名来自脚本)
                {
                    auto                                        reg = mgrJs->uiRegistrySnapshot();
                    const agentxx::plugin::ClientToolRenderReg* hit = nullptr;
                    for (const auto& r : reg->toolRenderers) {
                        if (r.toolName == "js_hello") {
                            hit = &r;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(hit != nullptr);
                    if (hit) {
                        XX_TEST_EXPECT_EQ(hit->plugin, std::string{"example_js"});
                        XX_TEST_EXPECT_EQ(hit->displayName, std::string{"JS Hello"});
                        XX_TEST_EXPECT_TRUE(hit->binding != nullptr);
                        XX_TEST_EXPECT_TRUE(
                            hit->binding != nullptr && hit->binding->generate != nullptr
                        );
                    }
                }

                // 折叠内容 (运行中 / 已完成): 两次内容不同 → 回调真的在执行
                auto runningJs = co_await renderToolAsync(
                    mgrJs,
                    "call-js-1",
                    "js_hello",
                    R"({"name":"Ada"})",
                    "",
                    false,
                    false,
                    80
                );
                XX_TEST_EXPECT_EQ(runningJs.displayName, std::string{"JS Hello"});
                XX_TEST_EXPECT_TRUE(runningJs.matched);
                XX_TEST_EXPECT_EQ(runningJs.summary, std::string{"greeting Ada..."});

                auto doneJs = co_await renderToolAsync(
                    mgrJs,
                    "call-js-2",
                    "js_hello",
                    R"({"name":"Ada"})",
                    R"({"greeting":"Hello, Ada!"})",
                    true,
                    false,
                    80
                );
                XX_TEST_EXPECT_EQ(doneJs.summary, std::string{"greeted Ada"});

                // 展开内容: items 由脚本给出 (第一项是标题)
                XX_TEST_EXPECT_TRUE(doneJs.items.is_array());
                XX_TEST_EXPECT_TRUE(doneJs.items.size() >= 2);
                if (doneJs.items.is_array() && doneJs.items.size() >= 2) {
                    XX_TEST_EXPECT_EQ(
                        doneJs.items[0].value("text", std::string{}),
                        std::string{"JS Hello (client side)"}
                    );
                    XX_TEST_EXPECT_EQ(
                        doneJs.items[1].value("text", std::string{}),
                        std::string{"target: Ada"}
                    );
                }

                // 只给了折叠内容的其它工具仍走默认渲染 (未注册 → 不命中)
                auto otherJs = co_await renderToolAsync(
                    mgrJs,
                    "call-js-3",
                    "js_async_wait",
                    "{}",
                    "{}",
                    true,
                    false,
                    80
                );
                XX_TEST_EXPECT_EQ(otherJs.displayName, std::string{"js_async_wait"});
                XX_TEST_EXPECT_TRUE(!otherJs.matched);

                // 展示面: 状态栏 / Info 栏 / 面板 / 命令 (脚本注册插槽上的内容)
                {
                    // 内容先由主程序问一次 (脚本的 generate 回它算好的那一份)
                    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                        auto snap = mgrJs->uiContentSnapshot();
                        if (!snap) {
                            return false;
                        }
                        const auto* status = snap->contentOf(
                            agentxx::plugin::kClientUiSlotStatus,
                            "js.demo"
                        );
                        return status != nullptr && status->hasResult;
                    }));
                    auto snap = mgrJs->uiContentSnapshot();
                    XX_TEST_EXPECT_TRUE(snap != nullptr);
                    if (snap) {
                        const auto* status = snap->contentOf(
                            agentxx::plugin::kClientUiSlotStatus,
                            "js.demo"
                        );
                        XX_TEST_EXPECT_TRUE(status != nullptr);
                        if (status != nullptr) {
                            XX_TEST_EXPECT_TRUE(
                                status->json.find("js: ready") != std::string::npos
                            );
                        }
                        const auto* info = snap->contentOf(
                            agentxx::plugin::kClientUiSlotInfo,
                            "js.demo.info"
                        );
                        XX_TEST_EXPECT_TRUE(info != nullptr);
                        if (info != nullptr) {
                            XX_TEST_EXPECT_EQ(info->title, std::string{"JS Demo"});
                        }
                        const auto* panel = snap->contentOf(
                            agentxx::plugin::kClientUiSlotPanel,
                            "js.demo.panel"
                        );
                        XX_TEST_EXPECT_TRUE(panel != nullptr);
                        if (panel != nullptr) {
                            XX_TEST_EXPECT_EQ(panel->title, std::string{"JS Demo"});
                        }
                    }
                    XX_TEST_EXPECT_TRUE(mgrJs->hasCommand("jsdemo"));
                }

                // 命令: 脚本 execute 返回动作 JSON; 脚本里的 showToast 是表调用
                // (JS 线程 → io 线程), 稍后才到达 —— 等它一下再断言
                {
                    const int before = adapterJs->toastCount();
                    mgrJs->invokeCommand("jsdemo", "{}");
                    for (int i = 0; i < 500 && adapterJs->toastCount() == before; ++i) {
                        co_await sleepMs(4);
                    }
                    XX_TEST_EXPECT_EQ(adapterJs->toastCount(), before + 1);
                    XX_TEST_EXPECT_EQ(adapterJs->lastToast(), std::string{"hello from JS"});
                }

                // 快捷键: 派发后脚本推一份新的状态栏内容
                mgrJs->postKeybindInvocation("ctrl+alt+j");
                XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                    auto snap = mgrJs->uiContentSnapshot();
                    if (!snap) {
                        return false;
                    }
                    const auto* status = snap->contentOf(
                        agentxx::plugin::kClientUiSlotStatus,
                        "js.demo"
                    );
                    return status != nullptr
                        && status->json.find("js: key 1") != std::string::npos;
                }));

                // 按钮动作: 面板 button 派发 → 脚本回调 (fire-and-forget)
                {
                    const int before = adapterJs->toastCount();
                    mgrJs->dispatchAction("example_js", "js.demo.panel", "js.demo.hello", "{}");
                    for (int i = 0; i < 60 && adapterJs->toastCount() == before; ++i) {
                        co_await sleepMs(5);
                    }
                    XX_TEST_EXPECT_EQ(adapterJs->toastCount(), before + 1);
                    XX_TEST_EXPECT_EQ(
                        adapterJs->lastToast(),
                        std::string{"JS action: js.demo.hello"}
                    );
                }

                // 定时器: 主程序驱动 (60ms × 2; 区域不可见时顺延, 这里先上报可见)
                mgrJs->reportRegionVisible("js.demo.info", true);
                {
                    bool fired = false;
                    for (int i = 0; i < 120 && !fired; ++i) {
                        co_await sleepMs(10);
                        auto snap = mgrJs->uiContentSnapshot();
                        if (!snap) {
                            continue;
                        }
                        const auto* info = snap->contentOf(
                            agentxx::plugin::kClientUiSlotInfo,
                            "js.demo.info"
                        );
                        if (info != nullptr && info->json.find("timer tick 2") != std::string::npos) {
                            fired = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(fired);
                }

                // 注销与查询入口: 快捷键回调里调表 (投递式, io 线程不在等, 不会互等)
                {
                    const int before = adapterJs->toastCount();
                    mgrJs->postKeybindInvocation("ctrl+alt+u");
                    for (int i = 0; i < 100 && adapterJs->toastCount() == before; ++i) {
                        co_await sleepMs(5);
                    }
                    XX_TEST_EXPECT_EQ(adapterJs->toastCount(), before + 1);
                    // listKeybinds() 拿到数组 (本例两个键位), isRegionVisible 前面已上报
                    XX_TEST_EXPECT_TRUE(
                        adapterJs->lastToast().rfind("cleanup: binds=", 0) == 0
                    );
                    XX_TEST_EXPECT_TRUE(
                        adapterJs->lastToast().find("visible=true") != std::string::npos
                    );
                    // 状态栏 / Info 栏 / 面板三份内容与另一个键位都已注销
                    auto snap      = mgrJs->uiContentSnapshot();
                    bool hasStatus = snap != nullptr
                        && snap->contentOf(agentxx::plugin::kClientUiSlotStatus, "js.demo") != nullptr;
                    bool hasInfo = snap != nullptr
                        && snap->contentOf(agentxx::plugin::kClientUiSlotInfo, "js.demo.info")
                               != nullptr;
                    bool hasPanel = snap != nullptr
                        && snap->contentOf(agentxx::plugin::kClientUiSlotPanel, "js.demo.panel")
                               != nullptr;
                    XX_TEST_EXPECT_TRUE(!hasStatus);
                    XX_TEST_EXPECT_TRUE(!hasInfo);
                    XX_TEST_EXPECT_TRUE(!hasPanel);
                    XX_TEST_EXPECT_TRUE(!mgrJs->hasKeybind("ctrl+alt+j"));
                    XX_TEST_EXPECT_TRUE(mgrJs->hasKeybind("ctrl+alt+u"));
                }

                // 网络: 要结果的动作给 Promise (`net.info` / `netCall`), 结果经 toast 补上
                // - 表入口是异步操作约定: 命令回调只同步返回一句"探测中"
                // - 命令动作由脚本异步交回 (JS 线程 → io 线程), 先等第一条 toast
                {
                    const int before = adapterJs->toastCount();
                    mgrJs->invokeCommand("jsnet", "{}");
                    for (int i = 0; i < 100 && adapterJs->toastCount() == before; ++i) {
                        co_await sleepMs(5);
                    }
                    XX_TEST_EXPECT_TRUE(adapterJs->toastCount() >= before + 1);
                    // 第二条来自 Promise 链 (`netInfo` → `netCall` 失败也按 `ok` 回)
                    for (int i = 0; i < 300
                         && adapterJs->lastToast().rfind("net info ok=", 0) != 0;
                         ++i) {
                        co_await sleepMs(10);
                    }
                    XX_TEST_EXPECT_TRUE(adapterJs->toastCount() >= before + 2);
                    XX_TEST_EXPECT_TRUE(
                        adapterJs->lastToast().rfind("net info ok=true", 0) == 0
                    );
                    // 未知 op 是参数层错误, 脚本侧只看 `ok`
                    XX_TEST_EXPECT_TRUE(
                        adapterJs->lastToast().find("bogus ok=false") != std::string::npos
                    );
                }

                // 网络: 回环往返 (脚本起服务 + 静态路由 → netFetch → Promise 回 JS 线程)
                {
                    const int before = adapterJs->toastCount();
                    mgrJs->dispatchAction("example_js", "js.demo.net", "fetch", "{}");
                    for (int i = 0; i < 300 && adapterJs->toastCount() == before; ++i) {
                        co_await sleepMs(10);
                    }
                    XX_TEST_EXPECT_EQ(adapterJs->toastCount(), before + 1);
                    XX_TEST_EXPECT_TRUE(
                        adapterJs->lastToast().rfind("net fetch: ok=true status=200", 0) == 0
                    );
                    XX_TEST_EXPECT_TRUE(
                        adapterJs->lastToast().find("hello-from-js-client") != std::string::npos
                    );
                }

                // 通用表: 插件清单 / 自身信息 / 配置 / 广播声明-发布-读-结束
                {
                    const int before = adapterJs->toastCount();
                    mgrJs->dispatchAction("example_js", "js.demo.sdk", "probe", "{}");
                    for (int i = 0; i < 100 && adapterJs->toastCount() == before; ++i) {
                        co_await sleepMs(5);
                    }
                    XX_TEST_EXPECT_EQ(adapterJs->toastCount(), before + 1);
                    const std::string sdkToast = adapterJs->lastToast();
                    XX_TEST_EXPECT_TRUE(sdkToast.rfind("sdk: plugins=", 0) == 0);
                    XX_TEST_EXPECT_TRUE(sdkToast.find(" self=example_js") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(sdkToast.find(" read=true") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(sdkToast.find(" ended=true") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(sdkToast.find(" afterEnd=true") != std::string::npos);
                    // 第一轮: 脚本自己的订阅还没收到过值
                    XX_TEST_EXPECT_TRUE(sdkToast.find(" echo=0 ends=0") != std::string::npos);
                    // 能力行 (client 侧登记为进程级行): 登记 → 调用 → 注销 一轮跑通
                    XX_TEST_EXPECT_TRUE(
                        sdkToast.find(" cap=true/pong/client") != std::string::npos
                    );
                    // JSON 辅助 (`agentxx.json`): 取顶层字符串字段
                    XX_TEST_EXPECT_TRUE(sdkToast.find(" json=v") != std::string::npos);

                    // 第二轮: 上一轮的 publish / end 已经派发到脚本订阅 (回调在 JS 线程)
                    // - 同一频道多个订阅各收一次; 流结束回调 (onEnd) 也到一次
                    for (int i = 0; i < 100; ++i) {
                        co_await sleepMs(5);
                        if (adapterJs->toastCount() > before) {
                            break;
                        }
                    }
                    mgrJs->dispatchAction("example_js", "js.demo.sdk", "probe", "{}");
                    for (int i = 0; i < 100 && adapterJs->toastCount() == before + 1; ++i) {
                        co_await sleepMs(5);
                    }
                    XX_TEST_EXPECT_EQ(adapterJs->toastCount(), before + 2);
                    const std::string sdkToast2 = adapterJs->lastToast();
                    XX_TEST_EXPECT_TRUE(sdkToast2.find(" echo=1 ends=1") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(
                        sdkToast2.find(" cap=true/pong/client") != std::string::npos
                    );
                }

                // 禁用 → 注册项与缓存一齐移除; 启用 → start 重跑脚本重新注册
                co_await mgrJs->disable("example_js");
                {
                    auto reg    = mgrJs->uiRegistrySnapshot();
                    bool exists = false;
                    for (const auto& r : reg->toolRenderers) {
                        if (r.toolName == "js_hello") {
                            exists = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(!exists);
                }
                co_await mgrJs->enable("example_js");
                bool restored = false;
                for (int i = 0; i < 200 && !restored; ++i) {
                    co_await sleepMs(5);
                    auto reg = mgrJs->uiRegistrySnapshot();
                    for (const auto& r : reg->toolRenderers) {
                        if (r.toolName == "js_hello" && r.displayName == "JS Hello") {
                            restored = true;
                        }
                    }
                }
                XX_TEST_EXPECT_TRUE(restored);
                // 重新注册后的回调照样可用 (新实例 + 新的脚本函数)。
                // - enable 后脚本顶层还在跑: 它每做一次展示项注册都要在主程序 io 线程执行
                //   (ioCallSyncKeep), 这期间 JS 线程正卡在等主程序 (`jsHostCallDepth_ > 0`),
                //   同步桥按设计直接放弃 → 这一次渲染回退默认内容 (真实界面下一帧会再请求)
                // - 失败的渲染会写一份“未命中”缓存, 同 tool_call_id + 同参数不会重试,
                //   所以这里用新的 id 重试到脚本跑完
                std::string againSummary;
                for (int i = 0; i < 60 && againSummary.empty(); ++i) {
                    if (i > 0) {
                        co_await sleepMs(10);
                    }
                    auto againJs = co_await renderToolAsync(
                        mgrJs,
                        "call-js-4-" + std::to_string(i),
                        "js_hello",
                        R"({"name":"Bob"})",
                        "",
                        false,
                        false,
                        80
                    );
                    againSummary = againJs.summary;
                }
                XX_TEST_EXPECT_EQ(againSummary, std::string{"greeting Bob..."});

                // 卸载 example_js → 脚本注册的渲染项随之消失
                XX_TEST_EXPECT_TRUE(co_await mgrJs->unloadAsync("example_js"));
                {
                    auto reg  = mgrJs->uiRegistrySnapshot();
                    bool exists = false;
                    for (const auto& r : reg->toolRenderers) {
                        if (r.toolName == "js_hello") {
                            exists = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(!exists);
                }
            }
            // 引擎最后卸载 (example_js 依赖它, 必须先卸)
            XX_TEST_EXPECT_TRUE(co_await mgrJs->unloadAsync("agentxx_javascript_engine"));
        }
        mgrJs.reset();
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 34. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 34. threw an unknown exception" << std::endl;
    }

    // ---- 34b. 形态注册表: 第二个运行器接管预置 `js` ----
    //
    // `js` 是主程序预置的形态位置 (不带实现): 引擎插件以 `overrideBuiltin` 登记同名形态后
    // 才算有运行器; 撤销后回到“位置”本身。动态库形态 (`native`) 不允许插件接管。
    // 未登记的形态按动态库处理 (框架不知道它是怎么编的)。
    try {
        auto mgrKind = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto& kinds  = mgrKind->kindRegistry();

        const auto* jsBuiltin = kinds.find("js");
        XX_TEST_EXPECT_TRUE(jsBuiltin != nullptr);
        XX_TEST_EXPECT_TRUE(jsBuiltin->frameworkOwned());
        const int32_t jsVersion = jsBuiltin->interfaceVersion;
        const int32_t jsMin     = jsBuiltin->minInterfaceVersion;

        // 1. `native` 是动态库形态: 即使写了 overrideBuiltin 也不给接管
        {
            pluginxx::PluginxxKindSpec spec;
            spec.kind           = "native";
            spec.provider       = "alt_runner";
            spec.loadCapability = "plugin.alt_runner.load";
            std::string err;
            XX_TEST_EXPECT_TRUE(!kinds.registerKind(spec, /*overrideBuiltin=*/true, err));
            XX_TEST_EXPECT_TRUE(err.find("native-library") != std::string::npos);
        }

        // 2. 不写 overrideBuiltin 时不能被接管
        {
            pluginxx::PluginxxKindSpec spec;
            spec.kind                = "js";
            spec.provider            = "alt_runner";
            spec.loadCapability      = "plugin.alt_runner.load";
            spec.interfaceVersion    = 99;
            spec.minInterfaceVersion = 99;
            std::string err;
            XX_TEST_EXPECT_TRUE(!kinds.registerKind(spec, /*overrideBuiltin=*/false, err));
            XX_TEST_EXPECT_TRUE(err.find("overrideBuiltin") != std::string::npos);
        }

        // 3. 接管后由该插件提供, 接口代次对沿用自带声明 (不让接管者改)
        {
            pluginxx::PluginxxKindSpec spec;
            spec.kind                = "js";
            spec.provider            = "alt_runner";
            spec.loadCapability      = "plugin.alt_runner.load";
            spec.unloadCapability    = "plugin.alt_runner.unload";
            spec.interfaceVersion    = 99;
            spec.minInterfaceVersion = 99;
            std::string err;
            XX_TEST_EXPECT_TRUE(kinds.registerKind(spec, /*overrideBuiltin=*/true, err));
            const auto* taken = kinds.find("js");
            XX_TEST_EXPECT_TRUE(taken != nullptr);
            if (taken) {
                XX_TEST_EXPECT_EQ(taken->provider, std::string{"alt_runner"});
                XX_TEST_EXPECT_TRUE(taken->builtin);
                XX_TEST_EXPECT_TRUE(!taken->frameworkOwned());
                XX_TEST_EXPECT_EQ(taken->interfaceVersion, jsVersion);
                XX_TEST_EXPECT_EQ(taken->minInterfaceVersion, jsMin);
                XX_TEST_EXPECT_EQ(taken->loadCapability, std::string{"plugin.alt_runner.load"});
            }
            // 别的插件不能再抢已经被接管的形态
            pluginxx::PluginxxKindSpec other;
            other.kind           = "js";
            other.provider       = "other_runner";
            other.loadCapability = "plugin.other_runner.load";
            std::string otherErr;
            XX_TEST_EXPECT_TRUE(!kinds.registerKind(other, /*overrideBuiltin=*/true, otherErr));
            XX_TEST_EXPECT_TRUE(otherErr.find("alt_runner") != std::string::npos);
        }

        // 4. 撤销后回到自带实现
        {
            std::string err;
            XX_TEST_EXPECT_TRUE(kinds.unregisterKind("js", "alt_runner", err));
            const auto* back = kinds.find("js");
            XX_TEST_EXPECT_TRUE(back != nullptr);
            XX_TEST_EXPECT_TRUE(back->frameworkOwned());
        }

        // 5. 未登记的形态: 按动态库处理 (宁可要求够新的接口版本)
        XX_TEST_EXPECT_TRUE(kinds.find("no_such_kind") == nullptr);
        XX_TEST_EXPECT_TRUE(kinds.requiresPluginAbi("no_such_kind"));
        XX_TEST_EXPECT_TRUE(!kinds.requiresPluginAbi("js"));

        mgrKind.reset();
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 34b. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 34b. threw an unknown exception" << std::endl;
    }

    // ---- 35. 声明式界面: 声明项 + 内容 (生成 / 推送 / 重新生成 / 停用撤销) ----
    //
    // 校验的是主程序这一层: 注册表 (快照) / 生成结果与版本号 / 失败保留上一份 /
    // 生成慢时注册与快照不等待 / 停用后整批撤销。
    try {
        auto mgrUi     = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto adapterUi = std::make_shared<MockPluginUiAdapter>();
        mgrUi->setUiAdapter(adapterUi);
        auto instGen = co_await mgrUi->loadNativeAsync(path);
        XX_TEST_EXPECT_TRUE(instGen != nullptr);
        if (instGen) {
            auto probe = std::make_unique<UiGenProbe>();

            // 声明项: 状态栏上的一个位置 (数据里带 align / order)
            {
                PluginxxUiEntrySpec entry{};
                entry.version     = 1;
                entry.struct_size = sizeof(PluginxxUiEntrySpec);
                const std::string itemId = "sys";
                const std::string type   = "status";
                const std::string data   = R"({"align":1,"order":7})";
                entry.item_id   = PluginxxStringView{itemId.data(), itemId.size()};
                entry.type      = PluginxxStringView{type.data(), type.size()};
                entry.data_json = PluginxxStringView{data.data(), data.size()};
                entry.order     = 7;
                XX_TEST_EXPECT_EQ(
                    mgrUi->registerUiEntry(instGen.get(), &entry),
                    PLUGINXX_RESULT_OK
                );
                auto snap = mgrUi->uiContentSnapshot();
                const auto* view = snap ? snap->entryOf("agentxx.client.status", "sys") : nullptr;
                XX_TEST_EXPECT_TRUE(view != nullptr);
                if (view) {
                    XX_TEST_EXPECT_EQ(view->order, 7);
                    XX_TEST_EXPECT_TRUE(view->dataJson.find("\"align\"") != std::string::npos);
                }
                // 未知插槽拒绝
                PluginxxUiEntrySpec bad = entry;
                const std::string   badType = "no_such_slot";
                bad.type = PluginxxStringView{badType.data(), badType.size()};
                XX_TEST_EXPECT_EQ(
                    mgrUi->registerUiEntry(instGen.get(), &bad),
                    PLUGINXX_RESULT_ERROR_NOT_DECLARED
                );
            }

            // 内容: 同一 id 放在 status 插槽上 (依赖 state 变量)
            {
                PluginxxUiContentSpec spec{};
                spec.version     = 1;
                spec.struct_size = sizeof(PluginxxUiContentSpec);
                const std::string id   = "sys";
                const std::string slot = "status";
                const std::string deps = R"(["agentxx.client.state"])";
                spec.id        = PluginxxStringView{id.data(), id.size()};
                spec.slot      = PluginxxStringView{slot.data(), slot.size()};
                spec.deps_json = PluginxxStringView{deps.data(), deps.size()};
                spec.generate  = &testUiGenerate;
                spec.user_data = probe.get();
                XX_TEST_EXPECT_EQ(
                    mgrUi->registerUiContent(instGen.get(), &spec),
                    PLUGINXX_RESULT_OK
                );
                const bool generated = co_await waitUntil([&]() {
                    auto snap = mgrUi->uiContentSnapshot();
                    const auto* c = snap
                                        ? snap->contentOf("agentxx.client.status", "sys")
                                        : nullptr;
                    return c != nullptr && c->hasResult;
                });
                XX_TEST_EXPECT_TRUE(generated);
                auto snap = mgrUi->uiContentSnapshot();
                const auto* c = snap ? snap->contentOf("agentxx.client.status", "sys") : nullptr;
                XX_TEST_EXPECT_TRUE(c != nullptr);
                if (c) {
                    XX_TEST_EXPECT_TRUE(c->json.find("n=1") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(c->rev >= 1);
                    // 声明的变量进了生成上下文 (state 里带 sessionId)
                    XX_TEST_EXPECT_TRUE(c->data.find("sessionId") != std::string::npos);
                }
                const int revAfterFirst = c ? c->rev : 0;


                // 主动推送: 不等生成函数, 版本号 +1 且内容换成推来的那份
                const int32_t pushed = mgrUi->pushUiContent(
                    instGen.get(),
                    "sys",
                    R"({"json":{"blocks":[{"kind":"Text","text":"pushed"}]}})"
                );
                XX_TEST_EXPECT_EQ(pushed, PLUGINXX_RESULT_OK);
                {
                    auto snap2 = mgrUi->uiContentSnapshot();
                    const auto* c2 = snap2
                                         ? snap2->contentOf("agentxx.client.status", "sys")
                                         : nullptr;
                    XX_TEST_EXPECT_TRUE(c2 != nullptr);
                    if (c2) {
                        XX_TEST_EXPECT_TRUE(c2->json.find("pushed") != std::string::npos);
                        XX_TEST_EXPECT_EQ(c2->rev, revAfterFirst + 1);
                    }
                }

                // 属性绑定: 插件发广播后框架自己重算属性, 不需要插件重发界面 JSON
                {
                    const std::string boundJson =
                        R"JSON({"json":{"vars":{"m":"plugin.testmod.state"},"blocks":[)JSON"
                        R"JSON({"kind":"Text","text":{"$bind":"coalesce(lookup(m.items,\"id\",\"a\").n, \"静止\")"}},)JSON"
                        R"JSON({"kind":"Collapse","id":"c1","title":"行走","expanded":false,)JSON"
                        R"JSON("loading":{"$bind":"lookup(m.items,\"id\",\"a\").running == true"}}]}})JSON";
                    XX_TEST_EXPECT_EQ(
                        mgrUi->pushUiContent(instGen.get(), "sys", boundJson),
                        PLUGINXX_RESULT_OK
                    );
                    // 还没收到广播: 表达式取不到值, 用 coalesce 的另一支
                    {
                        auto        s = mgrUi->uiContentSnapshot();
                        const auto* b = s ? s->contentOf("agentxx.client.status", "sys") : nullptr;
                        XX_TEST_EXPECT_TRUE(b != nullptr);
                        if (b) {
                            XX_TEST_EXPECT_TRUE(b->json.find("静止") != std::string::npos);
                            XX_TEST_EXPECT_TRUE(
                                b->json.find("\"loading\":true") == std::string::npos
                            );
                            // 没有在跑的动画: 界面不用按帧重绘
                            XX_TEST_EXPECT_FALSE(b->hasAnimation);
                        }
                    }
                    // 插件发布广播: 框架重新求值, 内容跟着变
                    agentxx::agent::WirePluginData modData;
                    modData.topic = "plugin.testmod.state";
                    modData.data  = R"({"items":[{"id":"a","n":5,"running":true}]})";
                    mgrUi->onPluginData(modData);
                    {
                        auto        s = mgrUi->uiContentSnapshot();
                        const auto* b = s ? s->contentOf("agentxx.client.status", "sys") : nullptr;
                        XX_TEST_EXPECT_TRUE(b != nullptr);
                        if (b) {
                            XX_TEST_EXPECT_TRUE(b->json.find("\"text\":5") != std::string::npos);
                            XX_TEST_EXPECT_TRUE(
                                b->json.find("\"loading\":true") != std::string::npos
                            );
                            // 折叠分组进入 loading: 界面要按帧重绘
                            XX_TEST_EXPECT_TRUE(b->hasAnimation);
                        }
                    }
                    // 无关的频道不触发重算
                    const std::string before = [&] {
                        auto        s = mgrUi->uiContentSnapshot();
                        const auto* b = s ? s->contentOf("agentxx.client.status", "sys") : nullptr;
                        return b != nullptr ? b->json : std::string{};
                    }();
                    agentxx::agent::WirePluginData other;
                    other.topic = "plugin.other.state";
                    other.data  = R"({"items":[{"id":"a","n":9,"running":false}]})";
                    mgrUi->onPluginData(other);
                    {
                        auto        s = mgrUi->uiContentSnapshot();
                        const auto* b = s ? s->contentOf("agentxx.client.status", "sys") : nullptr;
                        XX_TEST_EXPECT_TRUE(b != nullptr);
                        if (b) {
                            XX_TEST_EXPECT_EQ(b->json, before);
                        }
                    }
                }

                // `follow: false`: 值变了不触发重算与通知, 但下次重算时读当前值（不冻结）
                {
                    const std::string id     = "bind";
                    const std::string slot   = "status";
                    auto              docProbe = std::make_unique<UiDocProbe>();
                    docProbe->doc             = R"JSON({"broadcasts":{"a":"plugin.test_bind.a",)JSON"
                            R"JSON("b":"plugin.test_bind.b"},"blocks":[)JSON"
                            R"JSON({"kind":"Text","text":{"$bind":"a.value"}},)JSON"
                            R"JSON({"kind":"Text","text":{"$bind":{"expr":"b.value","follow":false}}}]})JSON";
                    const std::string deps = "[]";
                    PluginxxUiContentSpec spec{};
                    spec.version           = 1;
                    spec.struct_size       = sizeof(PluginxxUiContentSpec);
                    spec.id                = PluginxxStringView{id.data(), id.size()};
                    spec.slot              = PluginxxStringView{slot.data(), slot.size()};
                    spec.deps_json         = PluginxxStringView{deps.data(), deps.size()};
                    spec.generate          = &testFixedDocGenerate;
                    spec.user_data         = docProbe.get();
                    XX_TEST_EXPECT_EQ(
                        mgrUi->registerUiContent(instGen.get(), &spec),
                        PLUGINXX_RESULT_OK
                    );
                    const auto textOf = [&mgrUi]() {
                        auto        s = mgrUi->uiContentSnapshot();
                        const auto* c = s ? s->contentOf("agentxx.client.status", "bind") : nullptr;
                        return c != nullptr ? c->json : std::string{};
                    };
                    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return !textOf().empty(); }));

                    // 两条都先给个初值: follow 的那条不是 live, 要等一次 live 重算才读它
                    mgrUi->publishClientChannelValue(
                        "plugin.test_bind.b",
                        R"({"value":"off"})"
                    );
                    const int beforeFollow = adapterUi->contentUpdated();
                    mgrUi->publishClientChannelValue(
                        "plugin.test_bind.a",
                        R"({"value":7})"
                    );
                    XX_TEST_EXPECT_TRUE(
                        co_await waitUntil([&] { return textOf().find("\"text\":7") != std::string::npos; })
                    );
                    XX_TEST_EXPECT_TRUE(textOf().find("off") != std::string::npos);
                    XX_TEST_EXPECT_TRUE(adapterUi->contentUpdated() > beforeFollow);

                    // 同一个值再来一次: 求值结果没变, 不通知界面
                    const int afterFirst = adapterUi->contentUpdated();
                    mgrUi->publishClientChannelValue(
                        "plugin.test_bind.a",
                        R"({"value":7})"
                    );
                    co_await sleepMs(20);
                    XX_TEST_EXPECT_EQ(adapterUi->contentUpdated(), afterFirst);

                    // follow: false 的那条不触发（既不重算也不通知）, 快照里还是旧值
                    mgrUi->publishClientChannelValue(
                        "plugin.test_bind.b",
                        R"({"value":"on"})"
                    );
                    co_await sleepMs(20);
                    XX_TEST_EXPECT_EQ(adapterUi->contentUpdated(), afterFirst);
                    XX_TEST_EXPECT_TRUE(textOf().find("off") != std::string::npos);

                    // 但下一次重算会读它的当前值: 不冻结
                    mgrUi->publishClientChannelValue(
                        "plugin.test_bind.a",
                        R"({"value":8})"
                    );
                    XX_TEST_EXPECT_TRUE(
                        co_await waitUntil([&] { return textOf().find("\"text\":8") != std::string::npos; })
                    );
                    XX_TEST_EXPECT_TRUE(textOf().find("on") != std::string::npos);

                    // 撤销: 登记与远端需求一并退回
                    XX_TEST_EXPECT_EQ(
                        mgrUi->unregisterUiContent(instGen.get(), "bind"),
                        PLUGINXX_RESULT_OK
                    );
                }

                // 值变化只重画引用到它的内容: 没引用的不通知界面
                {
                    const std::string slot = "status";
                    auto              loudProbe  = std::make_unique<UiDocProbe>();
                    loudProbe->doc = R"JSON({"broadcasts":{"a":"plugin.test_bind.a"},)JSON"
                                     R"JSON("blocks":[{"kind":"Text","text":{"$bind":"a.value"}}]})JSON";
                    auto quietProbe  = std::make_unique<UiDocProbe>();
                    quietProbe->doc = R"JSON({"blocks":[{"kind":"Text","text":"static"}]})JSON";
                    const std::string noDeps = "[]";
                    const auto        registerOne = [&](const std::string&  id,
                                               UiDocProbe*          probe) {
                        PluginxxUiContentSpec spec{};
                        spec.version     = 1;
                        spec.struct_size = sizeof(PluginxxUiContentSpec);
                        spec.id          = PluginxxStringView{id.data(), id.size()};
                        spec.slot        = PluginxxStringView{slot.data(), slot.size()};
                        spec.deps_json   = PluginxxStringView{noDeps.data(), noDeps.size()};
                        spec.generate    = &testFixedDocGenerate;
                        spec.user_data   = probe;
                        return mgrUi->registerUiContent(instGen.get(), &spec);
                    };
                    XX_TEST_EXPECT_EQ(
                        registerOne("loud", loudProbe.get()),
                        PLUGINXX_RESULT_OK
                    );
                    XX_TEST_EXPECT_EQ(
                        registerOne("quiet", quietProbe.get()),
                        PLUGINXX_RESULT_OK
                    );
                    const auto fitted = co_await waitUntil([&mgrUi] {
                        auto        s = mgrUi->uiContentSnapshot();
                        const auto* l
                            = s ? s->contentOf("agentxx.client.status", "loud") : nullptr;
                        const auto* q
                            = s ? s->contentOf("agentxx.client.status", "quiet") : nullptr;
                        return l != nullptr && q != nullptr && l->hasResult && q->hasResult;
                    });
                    XX_TEST_EXPECT_TRUE(fitted);
                    co_await sleepMs(30);
                    // 快照条目共享：没变的条目在前后两份快照里是同一个对象
                    std::shared_ptr<const agentxx::plugin::ClientUiSnapshot> snapBefore;
                    const agentxx::plugin::ClientUiContentView* loudPtrBefore  = nullptr;
                    const agentxx::plugin::ClientUiContentView* quietPtrBefore = nullptr;
                    {
                        auto s = mgrUi->uiContentSnapshot();
                        snapBefore = s;
                        loudPtrBefore
                            = s ? s->contentOf("agentxx.client.status", "loud") : nullptr;
                        quietPtrBefore
                            = s ? s->contentOf("agentxx.client.status", "quiet") : nullptr;
                    }
                    // 快照里的视图拷贝（指针只在快照活着时有效）
                    const auto viewOf = [&mgrUi](const std::string& id) {
                        auto        s = mgrUi->uiContentSnapshot();
                        const auto* c = s ? s->contentOf("agentxx.client.status", id) : nullptr;
                        return c != nullptr ? *c : agentxx::plugin::ClientUiContentView{};
                    };
                    const auto loudBefore  = viewOf("loud");
                    const auto quietBefore = viewOf("quiet");
                    const int updatesBefore = adapterUi->contentUpdated();
                    mgrUi->publishClientChannelValue(
                        "plugin.test_bind.a",
                        R"({"value":11})"
                    );
                    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                        return adapterUi->contentUpdated() > updatesBefore;
                    }));
                    co_await sleepMs(30);
                    XX_TEST_EXPECT_EQ(adapterUi->contentUpdated(), updatesBefore + 1);
                    XX_TEST_EXPECT_EQ(adapterUi->lastContentId(), std::string{"loud"});
                    {
                        auto        s = mgrUi->uiContentSnapshot();
                        const auto* l
                            = s ? s->contentOf("agentxx.client.status", "loud") : nullptr;
                        const auto* q
                            = s ? s->contentOf("agentxx.client.status", "quiet") : nullptr;
                        XX_TEST_EXPECT_TRUE(l != nullptr && q != nullptr);
                        XX_TEST_EXPECT_TRUE(s != nullptr && s != snapBefore);
                        if (l != nullptr) {
                            XX_TEST_EXPECT_TRUE(l->json.find("11") != std::string::npos);
                            // 值变了但内容版本没变：文档版本要变（界面靠它重建，不用指针）
                            XX_TEST_EXPECT_EQ(l->rev, loudBefore.rev);
                            XX_TEST_EXPECT_TRUE(l->documentVersion != loudBefore.documentVersion);
                            // 变了的条目换了一份对象
                            XX_TEST_EXPECT_TRUE(l != loudPtrBefore);
                        }
                        if (q != nullptr) {
                            XX_TEST_EXPECT_TRUE(q->json.find("static") != std::string::npos);
                            // 没引用的内容文档没变：版本与文档版本都不动，条目还是同一个对象
                            XX_TEST_EXPECT_EQ(q->documentVersion, quietBefore.documentVersion);
                            XX_TEST_EXPECT_TRUE(q == quietPtrBefore);
                        }
                    }
                    XX_TEST_EXPECT_EQ(
                        mgrUi->unregisterUiContent(instGen.get(), "loud"),
                        PLUGINXX_RESULT_OK
                    );
                    XX_TEST_EXPECT_EQ(
                        mgrUi->unregisterUiContent(instGen.get(), "quiet"),
                        PLUGINXX_RESULT_OK
                    );
                }

                // `{"var": …}` 与字符串插值: 与 `$bind` 同一套取值路径
                {
                    const std::string id   = "vars";
                    const std::string slot = "status";
                    auto              varProbe = std::make_unique<UiDocProbe>();
                    varProbe->doc = R"JSON({"broadcasts":{"name":"plugin.test_var.name",)JSON"
                        R"JSON("index":"plugin.test_var.index"},"blocks":[)JSON"
                        R"JSON({"kind":"Text","text":{"var":"name","default":"未命名"}},)JSON"
                        R"JSON({"kind":"Text","text":"第 {index} 首 / {n}"}]})JSON";
                    const std::string deps
                        = R"(["plugin.test_var.name","plugin.test_var.index"])";
                    PluginxxUiContentSpec spec{};
                    spec.version     = 1;
                    spec.struct_size = sizeof(PluginxxUiContentSpec);
                    spec.id          = PluginxxStringView{id.data(), id.size()};
                    spec.slot        = PluginxxStringView{slot.data(), slot.size()};
                    spec.deps_json   = PluginxxStringView{deps.data(), deps.size()};
                    spec.generate    = &testFixedDocGenerate;
                    spec.user_data   = varProbe.get();
                    XX_TEST_EXPECT_EQ(
                        mgrUi->registerUiContent(instGen.get(), &spec),
                        PLUGINXX_RESULT_OK
                    );
                    const auto varsTextOf = [&mgrUi]() {
                        auto        s = mgrUi->uiContentSnapshot();
                        const auto* c = s ? s->contentOf("agentxx.client.status", "vars") : nullptr;
                        return c != nullptr ? c->json : std::string{};
                    };
                    // 还没收到广播: `var` 用 default, 插值里的值 id 换成空串
                    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                        return varsTextOf().find("未命名") != std::string::npos;
                    }));
                    XX_TEST_EXPECT_TRUE(varsTextOf().find("第 ") != std::string::npos);
                    // `{n}` 不是值 id: 原样保留给 TextValue 的占位替换
                    XX_TEST_EXPECT_TRUE(varsTextOf().find("{n}") != std::string::npos);

                    mgrUi->publishClientChannelValue("plugin.test_var.name", R"("晴天")");
                    mgrUi->publishClientChannelValue("plugin.test_var.index", R"(3)");
                    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                        return varsTextOf().find("晴天") != std::string::npos;
                    }));
                    XX_TEST_EXPECT_TRUE(varsTextOf().find("第 3 首") != std::string::npos);
                    XX_TEST_EXPECT_EQ(
                        mgrUi->unregisterUiContent(instGen.get(), "vars"),
                        PLUGINXX_RESULT_OK
                    );
                }

                // 生成输入命中: 再请插件生成一次（界面不等, 只保留最新）
                {
                    const std::string id   = "tick";
                    const std::string slot = "status";
                    auto              tickProbe = std::make_unique<UiDocProbe>();
                    tickProbe->doc = R"JSON({"blocks":[{"kind":"Text","text":"tick"}]})JSON";
                    const std::string deps = R"(["plugin.test_bind.tick"])";
                    PluginxxUiContentSpec spec{};
                    spec.version     = 1;
                    spec.struct_size = sizeof(PluginxxUiContentSpec);
                    spec.id          = PluginxxStringView{id.data(), id.size()};
                    spec.slot        = PluginxxStringView{slot.data(), slot.size()};
                    spec.deps_json   = PluginxxStringView{deps.data(), deps.size()};
                    spec.generate    = &testFixedDocGenerate;
                    spec.user_data   = tickProbe.get();
                    XX_TEST_EXPECT_EQ(
                        mgrUi->registerUiContent(instGen.get(), &spec),
                        PLUGINXX_RESULT_OK
                    );
                    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                        return tickProbe->calls.load() >= 1;
                    }));
                    const int callsBefore = tickProbe->calls.load();
                    mgrUi->publishClientChannelValue("plugin.test_bind.tick", R"({"n":1})");
                    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                        return tickProbe->calls.load() > callsBefore;
                    }));
                    XX_TEST_EXPECT_EQ(
                        mgrUi->unregisterUiContent(instGen.get(), "tick"),
                        PLUGINXX_RESULT_OK
                    );
                }

                // 最短刷新间隔: 窗口内的变化只留最新一份, 到点补一次
                {
                    const std::string id        = "throttled";
                    const std::string slot      = "status";
                    auto              thrProbe  = std::make_unique<UiDocProbe>();
                    thrProbe->doc = R"JSON({"blocks":[{"kind":"Text","text":"t"}]})JSON";
                    const std::string deps = R"(["plugin.test_throttle.tick"])";
                    PluginxxUiContentSpec spec{};
                    spec.version         = 1;
                    spec.struct_size     = sizeof(PluginxxUiContentSpec);
                    spec.id              = PluginxxStringView{id.data(), id.size()};
                    spec.slot            = PluginxxStringView{slot.data(), slot.size()};
                    spec.deps_json       = PluginxxStringView{deps.data(), deps.size()};
                    spec.generate        = &testFixedDocGenerate;
                    spec.user_data       = thrProbe.get();
                    // 窗口给得宽一点: 机器卡顿时也不会把两次变化当成两次请求
                    spec.min_interval_ms = 600;
                    XX_TEST_EXPECT_EQ(
                        mgrUi->registerUiContent(instGen.get(), &spec),
                        PLUGINXX_RESULT_OK
                    );
                    XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                        return thrProbe->calls.load() >= 1;
                    }));
                    // 窗口内连着变两次: 只留最新一份待发
                    mgrUi->publishClientChannelValue(
                        "plugin.test_throttle.tick",
                        R"({"n":1})"
                    );
                    mgrUi->publishClientChannelValue(
                        "plugin.test_throttle.tick",
                        R"({"n":2})"
                    );
                    co_await sleepMs(100);
                    XX_TEST_EXPECT_EQ(thrProbe->calls.load(), 1);
                    // 到点后补一次 (不补两次)
                    XX_TEST_EXPECT_TRUE(co_await waitUntil(
                        [&] { return thrProbe->calls.load() >= 2; },
                        5000
                    ));
                    co_await sleepMs(300);
                    XX_TEST_EXPECT_EQ(thrProbe->calls.load(), 2);
                    XX_TEST_EXPECT_EQ(
                        mgrUi->unregisterUiContent(instGen.get(), "throttled"),
                        PLUGINXX_RESULT_OK
                    );
                }

                // 远端需求: 本端没有的广播名字交给端点去要, 撤销后退订
                {
                    const std::string id   = "remote";
                    const std::string slot = "status";
                    auto              remoteProbe = std::make_unique<UiDocProbe>();
                    remoteProbe->doc = R"JSON({"broadcasts":{"r":"plugin.test_remote.value"},)JSON"
                                       R"JSON("blocks":[{"kind":"Text","text":{"$bind":"r.value"}}]})JSON";
                    const std::string deps = "[]";
                    PluginxxUiContentSpec spec{};
                    spec.version     = 1;
                    spec.struct_size = sizeof(PluginxxUiContentSpec);
                    spec.id          = PluginxxStringView{id.data(), id.size()};
                    spec.slot        = PluginxxStringView{slot.data(), slot.size()};
                    spec.deps_json   = PluginxxStringView{deps.data(), deps.size()};
                    spec.generate    = &testFixedDocGenerate;
                    spec.user_data   = remoteProbe.get();
                    XX_TEST_EXPECT_EQ(
                        mgrUi->registerUiContent(instGen.get(), &spec),
                        PLUGINXX_RESULT_OK
                    );
                    const bool asked = co_await waitUntil([&] {
                        return adapterUi->watchRequested().contains("plugin.test_remote.value");
                    });
                    XX_TEST_EXPECT_TRUE(asked);
                    XX_TEST_EXPECT_EQ(
                        mgrUi->unregisterUiContent(instGen.get(), "remote"),
                        PLUGINXX_RESULT_OK
                    );
                    XX_TEST_EXPECT_TRUE(
                        !adapterUi->watchRequested().contains("plugin.test_remote.value")
                    );
                }

                // 按当前变量重新生成: 生成函数再跑一次, 内容回到它给的那份
                XX_TEST_EXPECT_EQ(mgrUi->updateUiSlot(instGen.get(), "status", "[]"), PLUGINXX_RESULT_OK);
                const bool regenerated = co_await waitUntil([&]() {
                    auto s = mgrUi->uiContentSnapshot();
                    const auto* item = s ? s->contentOf("agentxx.client.status", "sys") : nullptr;
                    return item != nullptr && item->json.find("n=2") != std::string::npos;
                });
                XX_TEST_EXPECT_TRUE(regenerated);
            }

            // 失败: 保留上一份内容, 不把界面清空
            {
                auto badProbe  = std::make_unique<UiGenProbe>();
                badProbe->fail = true;
                PluginxxUiContentSpec spec{};
                spec.version     = 1;
                spec.struct_size = sizeof(PluginxxUiContentSpec);
                const std::string id   = "bad";
                const std::string slot = "status";
                spec.id        = PluginxxStringView{id.data(), id.size()};
                spec.slot      = PluginxxStringView{slot.data(), slot.size()};
                spec.generate  = &testUiGenerate;
                spec.user_data = badProbe.get();
                XX_TEST_EXPECT_EQ(
                    mgrUi->registerUiContent(instGen.get(), &spec),
                    PLUGINXX_RESULT_OK
                );
                const bool tried = co_await waitUntil([&]() {
                    return badProbe->calls.load() + 0 >= 0; // 失败不会加 calls, 只看下面的状态
                }, 200);
                (void)tried;
                co_await sleepMs(80);
                auto snap = mgrUi->uiContentSnapshot();
                const auto* c = snap ? snap->contentOf("agentxx.client.status", "bad") : nullptr;
                XX_TEST_EXPECT_TRUE(c != nullptr);
                if (c) {
                    XX_TEST_EXPECT_TRUE(!c->hasResult); // 失败不写入内容
                }
            }

            // 生成慢: 注册 / 快照都不等它 (界面拿上一份或空白), 结果稍后到
            {
                auto slowProbe    = std::make_unique<UiGenProbe>();
                slowProbe->delayMs = 200;
                PluginxxUiContentSpec spec{};
                spec.version     = 1;
                spec.struct_size = sizeof(PluginxxUiContentSpec);
                const std::string id   = "slow";
                const std::string slot = "status";
                spec.id        = PluginxxStringView{id.data(), id.size()};
                spec.slot      = PluginxxStringView{slot.data(), slot.size()};
                spec.generate  = &testUiGenerate;
                spec.user_data = slowProbe.get();
                const auto begin = std::chrono::steady_clock::now();
                XX_TEST_EXPECT_EQ(
                    mgrUi->registerUiContent(instGen.get(), &spec),
                    PLUGINXX_RESULT_OK
                );
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - begin
                ).count();
                XX_TEST_EXPECT_TRUE(elapsedMs < 100); // 没等那 200 ms
                {
                    auto snap = mgrUi->uiContentSnapshot();
                    const auto* c = snap ? snap->contentOf("agentxx.client.status", "slow") : nullptr;
                    XX_TEST_EXPECT_TRUE(c != nullptr);
                    if (c) {
                        XX_TEST_EXPECT_TRUE(!c->hasResult);
                    }
                }
                const bool arrived = co_await waitUntil([&]() {
                    auto s = mgrUi->uiContentSnapshot();
                    const auto* item = s ? s->contentOf("agentxx.client.status", "slow") : nullptr;
                    return item != nullptr && item->hasResult;
                }, 3000);
                XX_TEST_EXPECT_TRUE(arrived);
            }

            // 停用: 声明项 / 内容 / 自建插槽一起撤销
            {
                PluginxxUiSlotSpec slotSpec{};
                slotSpec.version     = 1;
                slotSpec.struct_size = sizeof(PluginxxUiSlotSpec);
                const std::string slotId = "plugin.example_plugin.ui.card";
                const std::string kind   = "insert";
                slotSpec.id   = PluginxxStringView{slotId.data(), slotId.size()};
                slotSpec.kind = PluginxxStringView{kind.data(), kind.size()};
                XX_TEST_EXPECT_EQ(
                    mgrUi->defineUiSlot(instGen.get(), &slotSpec),
                    PLUGINXX_RESULT_OK
                );
                {
                    auto snap = mgrUi->uiContentSnapshot();
                    bool found = false;
                    if (snap) {
                        for (const auto& s : snap->slots) {
                            if (s->id == slotId) {
                                found = true;
                            }
                        }
                    }
                    XX_TEST_EXPECT_TRUE(found);
                }
                // 只要求 `plugin.` 根: 第二段不是本插件 id 也接受
                const std::string otherId = "plugin.other.ui.card";
                PluginxxUiSlotSpec other = slotSpec;
                other.id = PluginxxStringView{otherId.data(), otherId.size()};
                XX_TEST_EXPECT_EQ(
                    mgrUi->defineUiSlot(instGen.get(), &other),
                    PLUGINXX_RESULT_OK
                );

                XX_TEST_EXPECT_TRUE(co_await mgrUi->disable("example_plugin"));
                auto snap = mgrUi->uiContentSnapshot();
                XX_TEST_EXPECT_TRUE(snap != nullptr);
                if (snap) {
                    bool anyContent = false;
                    for (const auto& c : snap->contents) {
                        if (c->plugin == "example_plugin") {
                            anyContent = true;
                        }
                    }
                    bool anyEntry = false;
                    for (const auto& e : snap->entries) {
                        if (e->plugin == "example_plugin") {
                            anyEntry = true;
                        }
                    }
                    bool anySlot = false;
                    for (const auto& s : snap->slots) {
                        if (s->plugin == "example_plugin") {
                            anySlot = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(!anyContent);
                    XX_TEST_EXPECT_TRUE(!anyEntry);
                    XX_TEST_EXPECT_TRUE(!anySlot);
                }
                XX_TEST_EXPECT_TRUE(co_await mgrUi->unloadAsync("example_plugin", std::chrono::seconds{5}));
            }
        }
        mgrUi.reset();
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35. threw an unknown exception" << std::endl;
    }

    // ---- 35b. 面板位置按挂载生成: 没挂上不请求, 挂上后请求一次, 撤下后不再请求 ----
    //
    // 面板是侧边栏里按 tab 打开的内容: 没打开时不请插件生成（省掉生成与求值）；
    // 同一位置可以有多个挂载点（引用计数），最后一个撤下才取消激活。
    try {
        auto mgrMount     = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto adapterMount = std::make_shared<MockPluginUiAdapter>();
        mgrMount->setUiAdapter(adapterMount);
        auto instMount = co_await mgrMount->loadNativeAsync(path);
        XX_TEST_EXPECT_TRUE(instMount != nullptr);
        if (instMount) {
            auto boardProbe = std::make_unique<UiDocProbe>();
            boardProbe->doc = R"JSON({"blocks":[{"kind":"Text","text":"board"}]})JSON";
            const std::string id   = "board";
            const std::string slot = "panel";
            const std::string deps = R"(["plugin.test_panel.tick"])";
            PluginxxUiContentSpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(PluginxxUiContentSpec);
            spec.id          = PluginxxStringView{id.data(), id.size()};
            spec.slot        = PluginxxStringView{slot.data(), slot.size()};
            spec.deps_json   = PluginxxStringView{deps.data(), deps.size()};
            spec.generate    = &testFixedDocGenerate;
            spec.user_data   = boardProbe.get();
            XX_TEST_EXPECT_EQ(
                mgrMount->registerUiContent(instMount.get(), &spec),
                PLUGINXX_RESULT_OK
            );
            const auto boardOf = [&mgrMount]() {
                auto        s = mgrMount->uiContentSnapshot();
                return s ? s->contentOf(agentxx::plugin::kClientUiSlotPanel, "board") : nullptr;
            };

            // 没挂上（面板 tab 没打开）: 注册不请插件生成，快照里也没有结果
            co_await sleepMs(80);
            XX_TEST_EXPECT_EQ(boardProbe->calls.load(), 0);
            XX_TEST_EXPECT_TRUE(boardOf() != nullptr);
            XX_TEST_EXPECT_TRUE(boardOf() != nullptr && !boardOf()->hasResult);
            // 输入值变了也不生成（挂上时再按当前值请求）
            mgrMount->publishClientChannelValue("plugin.test_panel.tick", R"({"n":1})");
            co_await sleepMs(80);
            XX_TEST_EXPECT_EQ(boardProbe->calls.load(), 0);

            // 挂上: 按当前值请求一次，结果进快照
            mgrMount->attachUiSlot(agentxx::plugin::kClientUiSlotPanel);
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return boardProbe->calls.load() >= 1; }));
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                const auto* c = boardOf();
                return c != nullptr && c->hasResult;
            }));
            XX_TEST_EXPECT_EQ(boardProbe->calls.load(), 1);
            // 挂上之后输入值变化会重新生成
            mgrMount->publishClientChannelValue("plugin.test_panel.tick", R"({"n":2})");
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return boardProbe->calls.load() >= 2; }));

            // 引用计数: 挂两次撤一次仍然激活（值变化照样重新生成）
            mgrMount->attachUiSlot(agentxx::plugin::kClientUiSlotPanel);
            mgrMount->detachUiSlot(agentxx::plugin::kClientUiSlotPanel);
            co_await sleepMs(40);
            const int callsBeforeThird = boardProbe->calls.load();
            mgrMount->publishClientChannelValue("plugin.test_panel.tick", R"({"n":3})");
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                return boardProbe->calls.load() > callsBeforeThird;
            }));

            // 最后一次撤下: 不再订阅值变化，输入变了也不请求；上一份内容留在快照里
            mgrMount->detachUiSlot(agentxx::plugin::kClientUiSlotPanel);
            co_await sleepMs(40);
            const int callsAfterDetach = boardProbe->calls.load();
            mgrMount->publishClientChannelValue("plugin.test_panel.tick", R"({"n":4})");
            co_await sleepMs(80);
            XX_TEST_EXPECT_EQ(boardProbe->calls.load(), callsAfterDetach);
            XX_TEST_EXPECT_TRUE(boardOf() != nullptr && boardOf()->hasResult);

            // 重新挂上: 再按当前值请求一次
            mgrMount->attachUiSlot(agentxx::plugin::kClientUiSlotPanel);
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                return boardProbe->calls.load() > callsAfterDetach;
            }));

            XX_TEST_EXPECT_EQ(
                mgrMount->unregisterUiContent(instMount.get(), "board"),
                PLUGINXX_RESULT_OK
            );
            XX_TEST_EXPECT_TRUE(
                co_await mgrMount->unloadAsync("example_plugin", std::chrono::seconds{5})
            );
        }
        mgrMount.reset();
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35b. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35b. threw an unknown exception" << std::endl;
    }

    // ---- 35c. 按插槽的内容通道: 激活快照 / 增量推送 / 作用域 / 选中 / 路由 / 候选 ----
    //
    // 跨进程界面 (FFI) 的用法: 激活给整份条目, 之后只收变了的条目; 没激活的插槽不推。
    try {
        auto mgrStream     = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto adapterStream = std::make_shared<MockPluginUiAdapter>();
        mgrStream->setUiAdapter(adapterStream);
        auto instStream = co_await mgrStream->loadNativeAsync(path);
        XX_TEST_EXPECT_TRUE(instStream != nullptr);
        if (instStream) {
            auto boardProbe = std::make_unique<UiDocProbe>();
            boardProbe->doc = R"JSON({"blocks":[{"kind":"Text","text":"board"}]})JSON";
            const std::string id   = "board";
            const std::string slot = "panel";
            const std::string deps = R"(["plugin.test_panel.tick"])";
            PluginxxUiContentSpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(PluginxxUiContentSpec);
            spec.id          = PluginxxStringView{id.data(), id.size()};
            spec.slot        = PluginxxStringView{slot.data(), slot.size()};
            spec.deps_json   = PluginxxStringView{deps.data(), deps.size()};
            spec.generate    = &testFixedDocGenerate;
            spec.user_data   = boardProbe.get();
            XX_TEST_EXPECT_EQ(
                mgrStream->registerUiContent(instStream.get(), &spec),
                PLUGINXX_RESULT_OK
            );
            const std::string panelSlot = std::string{agentxx::plugin::kClientUiSlotPanel};
            const std::string fullId    = "plugin.example_plugin.board";
            // 面板里还有插件自己注册的一份 (example_plugin.panel): 条目与候选都按内容全名找
            const auto findItem = [](const utilxx_base::Json& items,
                                     const std::string&       itemId) -> const utilxx_base::Json* {
                if (!items.is_array()) {
                    return nullptr;
                }
                for (const auto& item : items) {
                    if (item.is_object() && item.value("itemId", std::string{}) == itemId) {
                        return &item;
                    }
                }
                return nullptr;
            };

            // 没激活: 内容变化不推增量 (面板按挂载才激活)
            mgrStream->publishClientChannelValue("plugin.test_panel.tick", R"({"n":1})");
            co_await sleepMs(60);
            XX_TEST_EXPECT_EQ(adapterStream->slotChangedCount(), 0);

            // 激活: 这次给整份条目与句柄; 之后的变化只推增量
            auto actSink = std::make_shared<SlotOpSink>();
            mgrStream->activateUiSlot(
                slot,
                {},
                utilxx_base::Json::object(),
                utilxx_base::Json::object(),
                0,
                actSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return actSink->finished(); }, 3000));
            const utilxx_base::Json activation = actSink->value();
            XX_TEST_EXPECT_TRUE(activation.value("valid", false));
            XX_TEST_EXPECT_EQ(activation.value("slot", std::string{}), panelSlot);
            const auto handle = activation.value("handle", int64_t{0});
            XX_TEST_EXPECT_TRUE(handle > 0);
            XX_TEST_EXPECT_EQ(activation.value("slotVersion", int64_t{0}), int64_t{1});
            const auto issuedItems = activation.value("items", utilxx_base::Json::array());
            // 面板里两份内容: 插件自带的那份与这里注册的 board
            XX_TEST_EXPECT_EQ(issuedItems.size(), size_t{2});
            const auto* issuedBoard = findItem(issuedItems, fullId);
            XX_TEST_EXPECT_TRUE(issuedBoard != nullptr);
            if (issuedBoard != nullptr) {
                XX_TEST_EXPECT_EQ(issuedBoard->value("id", std::string{}), id);
                XX_TEST_EXPECT_EQ(
                    issuedBoard->value("plugin", std::string{}),
                    std::string{"example_plugin"}
                );
                XX_TEST_EXPECT_EQ(issuedBoard->value("slot", std::string{}), panelSlot);
                XX_TEST_EXPECT_TRUE(issuedBoard->contains("order"));
                XX_TEST_EXPECT_TRUE(issuedBoard->value("seq", int64_t{0}) > 0);
                XX_TEST_EXPECT_TRUE(issuedBoard->contains("rev"));
                XX_TEST_EXPECT_TRUE(issuedBoard->contains("documentVersion"));
                XX_TEST_EXPECT_TRUE(issuedBoard->contains("hasAnimation"));
            }

            // 激活后: 生成结果到达 -> 推一条增量 (激活时按整个插槽请求一次, 两份内容都重新生成了)
            XX_TEST_EXPECT_TRUE(
                co_await waitUntil([&] { return adapterStream->slotChangedCount() >= 1; }, 3000)
            );
            {
                const auto deltas = adapterStream->slotDeltas();
                XX_TEST_EXPECT_TRUE(!deltas.empty());
                if (!deltas.empty()) {
                    const auto delta = utilxx_base::Json::parse(deltas.back());
                    XX_TEST_EXPECT_EQ(delta.value("slot", std::string{}), panelSlot);
                    XX_TEST_EXPECT_TRUE(delta.value("slotVersion", int64_t{0}) > int64_t{1});
                    const auto items = delta.value("items", utilxx_base::Json::array());
                    XX_TEST_EXPECT_EQ(items.size(), size_t{2});
                    const auto* board = findItem(items, fullId);
                    XX_TEST_EXPECT_TRUE(board != nullptr);
                    if (board != nullptr) {
                        XX_TEST_EXPECT_TRUE(board->value("hasContent", false));
                        XX_TEST_EXPECT_TRUE(board->value("hasResult", false));
                        const std::string jsonText = board->value("json", std::string{});
                        XX_TEST_EXPECT_TRUE(jsonText.find("board") != std::string::npos);
                    }
                    XX_TEST_EXPECT_EQ(
                        delta.value("removed", utilxx_base::Json::array()).size(),
                        size_t{0}
                    );
                }
            }

            // 值变化 -> 插件重新生成 -> 再推一条增量
            const int  deltasBefore = adapterStream->slotChangedCount();
            const int  callsBefore  = boardProbe->calls.load();
            mgrStream->publishClientChannelValue("plugin.test_panel.tick", R"({"n":2})");
            XX_TEST_EXPECT_TRUE(co_await waitUntil(
                [&] {
                    return boardProbe->calls.load() > callsBefore
                        && adapterStream->slotChangedCount() > deltasBefore;
                },
                3000
            ));

            // 改作用域: 有效句柄返回 true; 不存在的句柄返回 false
            auto scopeSink = std::make_shared<SlotOpSink>();
            mgrStream->updateUiSlotScope(
                static_cast<std::uint64_t>(handle),
                true,
                utilxx_base::Json{{"n", 10}},
                false,
                utilxx_base::Json::object(),
                scopeSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return scopeSink->finished(); }, 3000));
            XX_TEST_EXPECT_TRUE(scopeSink->value().value("valid", false));
            auto badScopeSink = std::make_shared<SlotOpSink>();
            mgrStream->updateUiSlotScope(
                999999,
                true,
                utilxx_base::Json::object(),
                false,
                utilxx_base::Json::object(),
                badScopeSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return badScopeSink->finished(); }, 3000));
            XX_TEST_EXPECT_TRUE(!badScopeSink->value().value("valid", true));

            // 注册候选: 还没生成也能列出来 (名称 / 排序 / 输入 / 刷新间隔)
            auto regSink = std::make_shared<SlotOpSink>();
            mgrStream->listUiSlotRegistrations("panel", regSink->fn());
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return regSink->finished(); }, 3000));
            const utilxx_base::Json regResult  = regSink->value();
            XX_TEST_EXPECT_EQ(regResult.value("slot", std::string{}), panelSlot);
            const auto candidates = regResult.value("items", utilxx_base::Json::array());
            // 按 order 与注册顺序列: 面板里两份候选 (插件自带的与 board)
            XX_TEST_EXPECT_EQ(candidates.size(), size_t{2});
            const auto* boardCandidate = findItem(candidates, fullId);
            XX_TEST_EXPECT_TRUE(boardCandidate != nullptr);
            if (boardCandidate != nullptr) {
                XX_TEST_EXPECT_EQ(boardCandidate->value("id", std::string{}), id);
                XX_TEST_EXPECT_EQ(
                    boardCandidate->value("plugin", std::string{}),
                    std::string{"example_plugin"}
                );
                XX_TEST_EXPECT_EQ(boardCandidate->value("order", 0), 0);
                XX_TEST_EXPECT_TRUE(boardCandidate->value("seq", int64_t{0}) > 0);
                XX_TEST_EXPECT_EQ(boardCandidate->value("minIntervalMs", 0), 0);
                const auto inputs = boardCandidate->value("inputs", utilxx_base::Json::array());
                XX_TEST_EXPECT_EQ(inputs.size(), size_t{1});
                if (!inputs.empty()) {
                    XX_TEST_EXPECT_EQ(
                        inputs[0].get<std::string>(),
                        std::string{"plugin.test_panel.tick"}
                    );
                }
                XX_TEST_EXPECT_TRUE(boardCandidate->value("rev", int64_t{0}) >= 1);
            }

            // 选中与路由: 短名解析成全名, 空串 = 都不选
            auto selSink = std::make_shared<SlotOpSink>();
            mgrStream->setUiSlotSelected("panel", "board", selSink->fn());
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return selSink->finished(); }, 3000));
            XX_TEST_EXPECT_EQ(selSink->value().value("slot", std::string{}), panelSlot);
            XX_TEST_EXPECT_EQ(selSink->value().value("selected", std::string{}), fullId);
            auto clearSink = std::make_shared<SlotOpSink>();
            mgrStream->setUiSlotSelected("panel", "", clearSink->fn());
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return clearSink->finished(); }, 3000));
            XX_TEST_EXPECT_EQ(clearSink->value().value("selected", std::string{}), std::string{});
            auto routeSink = std::make_shared<SlotOpSink>();
            mgrStream->setUiSlotRoute("panel", "/songs", routeSink->fn());
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return routeSink->finished(); }, 3000));
            XX_TEST_EXPECT_EQ(routeSink->value().value("slot", std::string{}), panelSlot);
            XX_TEST_EXPECT_EQ(
                routeSink->value().value("route", std::string{}),
                std::string{"/songs"}
            );

            // 嵌套激活: 父句柄不存在时不可用 (valid=false, 没有条目, 版本 0)
            auto nestedSink = std::make_shared<SlotOpSink>();
            mgrStream->activateUiSlot(
                slot,
                {},
                utilxx_base::Json::object(),
                utilxx_base::Json::object(),
                999999,
                nestedSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return nestedSink->finished(); }, 3000));
            XX_TEST_EXPECT_TRUE(!nestedSink->value().value("valid", true));
            XX_TEST_EXPECT_EQ(
                nestedSink->value().value("items", utilxx_base::Json::array()).size(),
                size_t{0}
            );
            XX_TEST_EXPECT_EQ(nestedSink->value().value("slotVersion", int64_t{1}), int64_t{0});

            // 取消激活: 不再推增量; 重复取消给空插槽, 不报错
            auto deactSink = std::make_shared<SlotOpSink>();
            mgrStream->deactivateUiSlot(static_cast<std::uint64_t>(handle), deactSink->fn());
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return deactSink->finished(); }, 3000));
            XX_TEST_EXPECT_EQ(deactSink->value().value("slot", std::string{}), panelSlot);
            const int deltasAfterDeactivate = adapterStream->slotChangedCount();
            mgrStream->publishClientChannelValue("plugin.test_panel.tick", R"({"n":3})");
            co_await sleepMs(80);
            XX_TEST_EXPECT_EQ(adapterStream->slotChangedCount(), deltasAfterDeactivate);
            auto againSink = std::make_shared<SlotOpSink>();
            mgrStream->deactivateUiSlot(static_cast<std::uint64_t>(handle), againSink->fn());
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return againSink->finished(); }, 3000));
            XX_TEST_EXPECT_EQ(againSink->value().value("slot", std::string{}), std::string{});

            XX_TEST_EXPECT_EQ(
                mgrStream->unregisterUiContent(instStream.get(), "board"),
                PLUGINXX_RESULT_OK
            );
            XX_TEST_EXPECT_TRUE(
                co_await mgrStream->unloadAsync("example_plugin", std::chrono::seconds{5})
            );
        }
        mgrStream.reset();
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35c. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35c. threw an unknown exception" << std::endl;
    }

    // ---- 35d. 作用域进文档 + 每次激活自己的版本号 ----
    //
    // - `activate` / `update_scope` 给的 args 与 values 在文档里也读得到
    //   (`scope:agentxx.slot.args` 与自定义 `scope:agentxx.<名字>`): 与生成上下文一致;
    // - `slotVersion` 按句柄各自计数: 一次激活的快照是 1, 之后这个句柄每收一条增量 +1;
    //   重新激活是新句柄, 自己的版本从 1 重新起。
    try {
        auto mgrScope     = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto adapterScope = std::make_shared<MockPluginUiAdapter>();
        mgrScope->setUiAdapter(adapterScope);
        auto instScope = co_await mgrScope->loadNativeAsync(path);
        XX_TEST_EXPECT_TRUE(instScope != nullptr);
        if (instScope) {
            auto scopeProbe = std::make_unique<UiDocProbe>();
            scopeProbe->doc = R"JSON({"blocks":[)JSON"
                R"JSON({"kind":"Text","text":{"var":"scope:agentxx.slot.args"}},)JSON"
                R"JSON({"kind":"Text","text":{"var":"scope:agentxx.mine"}},)JSON"
                R"JSON({"kind":"Text","text":{"var":"scope:agentxx.plugin"}}]})JSON";
            const std::string id     = "scope_doc";
            const std::string slot   = "panel";
            const std::string deps   = "[]";
            const std::string fullId = "plugin.example_plugin.scope_doc";
            PluginxxUiContentSpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(PluginxxUiContentSpec);
            spec.id          = PluginxxStringView{id.data(), id.size()};
            spec.slot        = PluginxxStringView{slot.data(), slot.size()};
            spec.deps_json   = PluginxxStringView{deps.data(), deps.size()};
            spec.generate    = &testFixedDocGenerate;
            spec.user_data   = scopeProbe.get();
            XX_TEST_EXPECT_EQ(
                mgrScope->registerUiContent(instScope.get(), &spec),
                PLUGINXX_RESULT_OK
            );
            // 增量里这个内容的求值文本里有某段文字吗 (从新到旧找)
            const auto itemJsonContains = [&](const std::string& needle) {
                const std::vector<std::string> deltas = adapterScope->slotDeltas();
                for (auto it = deltas.rbegin(); it != deltas.rend(); ++it) {
                    const utilxx_base::Json delta = utilxx_base::Json::parse(*it);
                    const utilxx_base::Json items
                        = delta.value("items", utilxx_base::Json::array());
                    if (!items.is_array()) {
                        continue;
                    }
                    for (const auto& item : items) {
                        if (item.is_object() && item.value("itemId", std::string{}) == fullId
                            && item.value("json", std::string{}).find(needle)
                                   != std::string::npos) {
                            return true;
                        }
                    }
                }
                return false;
            };
            const auto latestSlotVersion = [&]() {
                const std::vector<std::string> deltas = adapterScope->slotDeltas();
                if (deltas.empty()) {
                    return int64_t{0};
                }
                return utilxx_base::Json::parse(deltas.back()).value("slotVersion", int64_t{0});
            };

            // 激活时带上 args 与 values: 求值后的文档里两段都读得到
            auto firstSink = std::make_shared<SlotOpSink>();
            mgrScope->activateUiSlot(
                slot,
                {},
                utilxx_base::Json{{"label", "from-args"}},
                utilxx_base::Json{{"scope:agentxx.mine", "from-values"}},
                0,
                firstSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return firstSink->finished(); }, 3000));
            const utilxx_base::Json firstActivation = firstSink->value();
            XX_TEST_EXPECT_TRUE(firstActivation.value("valid", false));
            const auto firstHandle = firstActivation.value("handle", int64_t{0});
            XX_TEST_EXPECT_TRUE(firstHandle > 0);
            const auto firstVersion = firstActivation.value("slotVersion", int64_t{0});
            XX_TEST_EXPECT_EQ(firstVersion, int64_t{1});
            XX_TEST_EXPECT_TRUE(co_await waitUntil(
                [&] { return itemJsonContains("from-args"); },
                3000
            ));
            XX_TEST_EXPECT_TRUE(itemJsonContains("from-values"));
            XX_TEST_EXPECT_TRUE(itemJsonContains("example_plugin"));

            // 改作用域: 文档跟着变
            const auto versionBeforeUpdate = latestSlotVersion();
            auto       scopeSink            = std::make_shared<SlotOpSink>();
            mgrScope->updateUiSlotScope(
                static_cast<std::uint64_t>(firstHandle),
                true,
                utilxx_base::Json{{"label", "next-args"}},
                false,
                utilxx_base::Json::object(),
                scopeSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return scopeSink->finished(); }, 3000));
            XX_TEST_EXPECT_TRUE(scopeSink->value().value("valid", false));
            XX_TEST_EXPECT_TRUE(co_await waitUntil(
                [&] { return itemJsonContains("next-args"); },
                3000
            ));
            XX_TEST_EXPECT_TRUE(latestSlotVersion() > versionBeforeUpdate);

            // 取消后再激活同一插槽: 新句柄自己的版本从 1 重新起 (按句柄各自计数)
            auto deactSink = std::make_shared<SlotOpSink>();
            mgrScope->deactivateUiSlot(static_cast<std::uint64_t>(firstHandle), deactSink->fn());
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return deactSink->finished(); }, 3000));
            auto secondSink = std::make_shared<SlotOpSink>();
            mgrScope->activateUiSlot(
                slot,
                {},
                utilxx_base::Json::object(),
                utilxx_base::Json::object(),
                0,
                secondSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return secondSink->finished(); }, 3000));
            const utilxx_base::Json secondActivation = secondSink->value();
            XX_TEST_EXPECT_TRUE(secondActivation.value("valid", false));
            XX_TEST_EXPECT_EQ(secondActivation.value("slotVersion", int64_t{0}), int64_t{1});
            const auto secondHandle = secondActivation.value("handle", int64_t{0});
            XX_TEST_EXPECT_TRUE(secondHandle > firstHandle);
            auto       lastSink     = std::make_shared<SlotOpSink>();
            mgrScope->deactivateUiSlot(static_cast<std::uint64_t>(secondHandle), lastSink->fn());
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return lastSink->finished(); }, 3000));

            XX_TEST_EXPECT_EQ(
                mgrScope->unregisterUiContent(instScope.get(), id),
                PLUGINXX_RESULT_OK
            );
            XX_TEST_EXPECT_TRUE(
                co_await mgrScope->unloadAsync("example_plugin", std::chrono::seconds{5})
            );
        }
        mgrScope.reset();
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35d. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35d. threw an unknown exception" << std::endl;
    }

    // ---- 35e. 同一插槽的两个挂载点各用自己句柄的作用域 ----
    //
    // 同一插槽激活两次、args 不同: 两次的条目文档各按自己的句柄求值（互不覆盖）;
    // 增量按句柄推（载荷带 `handle`）、`slotVersion` 也是每个句柄自己的;
    // 改一个句柄的作用域只推它的增量，另一个句柄的文档不变。
    try {
        auto mgrTwo     = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        auto adapterTwo = std::make_shared<MockPluginUiAdapter>();
        mgrTwo->setUiAdapter(adapterTwo);
        auto instTwo = co_await mgrTwo->loadNativeAsync(path);
        XX_TEST_EXPECT_TRUE(instTwo != nullptr);
        if (instTwo) {
            auto twoProbe = std::make_unique<UiDocProbe>();
            twoProbe->doc = R"JSON({"blocks":[)JSON"
                R"JSON({"kind":"Text","text":{"var":"scope:agentxx.slot.args"}}]})JSON";
            const std::string id     = "scope_two";
            const std::string slot   = "panel";
            const std::string deps   = "[]";
            const std::string fullId = "plugin.example_plugin.scope_two";
            PluginxxUiContentSpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(PluginxxUiContentSpec);
            spec.id          = PluginxxStringView{id.data(), id.size()};
            spec.slot        = PluginxxStringView{slot.data(), slot.size()};
            spec.deps_json   = PluginxxStringView{deps.data(), deps.size()};
            spec.generate    = &testFixedDocGenerate;
            spec.user_data   = twoProbe.get();
            XX_TEST_EXPECT_EQ(
                mgrTwo->registerUiContent(instTwo.get(), &spec),
                PLUGINXX_RESULT_OK
            );
            // 这个句柄收到的条目里，有带这段文字的 json 吗
            const auto handleHasJson = [&](int64_t handle, const std::string& needle) {
                const std::vector<std::string> deltas = adapterTwo->slotDeltas();
                for (const auto& text : deltas) {
                    const utilxx_base::Json delta = utilxx_base::Json::parse(text);
                    if (delta.value("handle", int64_t{0}) != handle) {
                        continue;
                    }
                    const utilxx_base::Json items
                        = delta.value("items", utilxx_base::Json::array());
                    for (const auto& item : items) {
                        if (item.is_object() && item.value("itemId", std::string{}) == fullId
                            && item.value("json", std::string{}).find(needle)
                                   != std::string::npos) {
                            return true;
                        }
                    }
                }
                return false;
            };
            const auto handleDeltaCount = [&](int64_t handle) {
                int count = 0;
                for (const auto& text : adapterTwo->slotDeltas()) {
                    if (utilxx_base::Json::parse(text).value("handle", int64_t{0}) == handle) {
                        ++count;
                    }
                }
                return count;
            };
            const auto latestHandleVersion = [&](int64_t handle) {
                int64_t version = 0;
                for (const auto& text : adapterTwo->slotDeltas()) {
                    const utilxx_base::Json delta = utilxx_base::Json::parse(text);
                    if (delta.value("handle", int64_t{0}) == handle) {
                        version = std::max(version, delta.value("slotVersion", int64_t{0}));
                    }
                }
                return version;
            };

            // 第一个挂载点: args 是 from-a
            auto firstSink = std::make_shared<SlotOpSink>();
            mgrTwo->activateUiSlot(
                slot,
                {},
                utilxx_base::Json{{"label", "from-a"}},
                utilxx_base::Json::object(),
                0,
                firstSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return firstSink->finished(); }, 3000));
            const utilxx_base::Json firstAct
                = firstSink->value();
            XX_TEST_EXPECT_TRUE(firstAct.value("valid", false));
            const auto handleA = firstAct.value("handle", int64_t{0});
            XX_TEST_EXPECT_TRUE(handleA > 0);
            // 每个句柄自己的版本从 1 开始
            XX_TEST_EXPECT_EQ(firstAct.value("slotVersion", int64_t{0}), int64_t{1});
            XX_TEST_EXPECT_TRUE(
                co_await waitUntil([&] { return handleHasJson(handleA, "from-a"); }, 3000)
            );

            // 第二个挂载点: args 是 from-b（自己的版本也从 1 起）
            auto secondSink = std::make_shared<SlotOpSink>();
            mgrTwo->activateUiSlot(
                slot,
                {},
                utilxx_base::Json{{"label", "from-b"}},
                utilxx_base::Json::object(),
                0,
                secondSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return secondSink->finished(); }, 3000));
            const utilxx_base::Json secondAct
                = secondSink->value();
            XX_TEST_EXPECT_TRUE(secondAct.value("valid", false));
            const auto handleB = secondAct.value("handle", int64_t{0});
            XX_TEST_EXPECT_TRUE(handleB > 0 && handleB != handleA);
            XX_TEST_EXPECT_EQ(secondAct.value("slotVersion", int64_t{0}), int64_t{1});
            // 第二个挂载点激活时快照里就该带着自己的作用域求值结果
            // （内容已生成过）；若还没带上就等增量
            if (const utilxx_base::Json items
                = secondAct.value("items", utilxx_base::Json::array());
                items.is_array()) {
                for (const auto& item : items) {
                    if (item.is_object() && item.value("itemId", std::string{}) == fullId
                        && item.value("json", std::string{}).find("from-b")
                               != std::string::npos) {
                        // 第二个挂载点的快照带 from-b 时, 第一个挂载点的增量里不应有 from-b
                        XX_TEST_EXPECT_TRUE(!handleHasJson(handleA, "from-b"));
                        break;
                    }
                }
            }
            // 第二个挂载点收到自己的增量（激活时按整个插槽请一次生成）
            XX_TEST_EXPECT_TRUE(
                co_await waitUntil([&] { return handleHasJson(handleB, "from-b"); }, 3000)
            );
            // 两个挂载点的文档不串：各自只见到自己的 args
            XX_TEST_EXPECT_TRUE(!handleHasJson(handleA, "from-b"));
            XX_TEST_EXPECT_TRUE(!handleHasJson(handleB, "from-a"));
            XX_TEST_EXPECT_TRUE(latestHandleVersion(handleB) > int64_t{1});

            // 改第二个挂载点的作用域: 只推它的增量，第一个挂载点的条目没变不推
            const int deltasOfABefore = handleDeltaCount(handleA);
            auto      scopeBSink      = std::make_shared<SlotOpSink>();
            mgrTwo->updateUiSlotScope(
                static_cast<std::uint64_t>(handleB),
                true,
                utilxx_base::Json{{"label", "next-b"}},
                false,
                utilxx_base::Json::object(),
                scopeBSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return scopeBSink->finished(); }, 3000));
            XX_TEST_EXPECT_TRUE(scopeBSink->value().value("valid", false));
            XX_TEST_EXPECT_TRUE(
                co_await waitUntil([&] { return handleHasJson(handleB, "next-b"); }, 3000)
            );
            XX_TEST_EXPECT_EQ(handleDeltaCount(handleA), deltasOfABefore);
            XX_TEST_EXPECT_TRUE(!handleHasJson(handleA, "next-b"));

            // 改第一个挂载点的作用域: 只推它的增量
            const int deltasOfBBefore = handleDeltaCount(handleB);
            auto      scopeASink      = std::make_shared<SlotOpSink>();
            mgrTwo->updateUiSlotScope(
                static_cast<std::uint64_t>(handleA),
                true,
                utilxx_base::Json{{"label", "next-a"}},
                false,
                utilxx_base::Json::object(),
                scopeASink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return scopeASink->finished(); }, 3000));
            XX_TEST_EXPECT_TRUE(scopeASink->value().value("valid", false));
            XX_TEST_EXPECT_TRUE(
                co_await waitUntil([&] { return handleHasJson(handleA, "next-a"); }, 3000)
            );
            XX_TEST_EXPECT_EQ(handleDeltaCount(handleB), deltasOfBBefore);
            XX_TEST_EXPECT_TRUE(!handleHasJson(handleB, "next-a"));

            // 取消一个挂载点: 另一个的文档不受影响，也没有新的增量
            auto deactASink = std::make_shared<SlotOpSink>();
            mgrTwo->deactivateUiSlot(
                static_cast<std::uint64_t>(handleA),
                deactASink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return deactASink->finished(); }, 3000));
            XX_TEST_EXPECT_EQ(
                deactASink->value().value("slot", std::string{}),
                std::string{agentxx::plugin::kClientUiSlotPanel}
            );
            const int deltasAfterDeactA = adapterTwo->slotChangedCount();
            auto      scopeB2Sink       = std::make_shared<SlotOpSink>();
            mgrTwo->updateUiSlotScope(
                static_cast<std::uint64_t>(handleB),
                true,
                utilxx_base::Json{{"label", "last-b"}},
                false,
                utilxx_base::Json::object(),
                scopeB2Sink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return scopeB2Sink->finished(); }, 3000));
            XX_TEST_EXPECT_TRUE(
                co_await waitUntil([&] { return handleHasJson(handleB, "last-b"); }, 3000)
            );
            XX_TEST_EXPECT_TRUE(adapterTwo->slotChangedCount() > deltasAfterDeactA);
            auto deactBSink = std::make_shared<SlotOpSink>();
            mgrTwo->deactivateUiSlot(
                static_cast<std::uint64_t>(handleB),
                deactBSink->fn()
            );
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] { return deactBSink->finished(); }, 3000));

            XX_TEST_EXPECT_EQ(
                mgrTwo->unregisterUiContent(instTwo.get(), id),
                PLUGINXX_RESULT_OK
            );
            XX_TEST_EXPECT_TRUE(
                co_await mgrTwo->unloadAsync("example_plugin", std::chrono::seconds{5})
            );
        }
        mgrTwo.reset();
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35e. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 35e. threw an unknown exception" << std::endl;
    }

    // ---- 36. 工具行内容: 注册一份内容 = 该工具名的行渲染 (按调用各生成一份) ----
    try {
        // 前面的用例已经把 example_plugin 卸载了, 这里重新加载一份来做注册
        auto toolInst = co_await mgr->loadNativeAsync(path);
        XX_TEST_EXPECT_TRUE(toolInst != nullptr);
        if (toolInst) {
            const std::string id      = "demo_tool_row";
            const std::string slot    = "tool";
            const std::string data    = R"({"tool":"demo_tool","displayName":"Demo"})";
            const std::string deps    = "[]"; // 这次调用的数据全在 args.tool 里

            PluginxxUiEntrySpec entry{};
            entry.version     = 1;
            entry.struct_size = sizeof(PluginxxUiEntrySpec);
            entry.item_id     = PluginxxStringView{id.data(), id.size()};
            entry.type        = PluginxxStringView{slot.data(), slot.size()}; // 短名 = agentxx.client.tool
            entry.data_json   = PluginxxStringView{data.data(), data.size()};
            XX_TEST_EXPECT_EQ(mgr->registerUiEntry(toolInst.get(), &entry), PLUGINXX_RESULT_OK);

            PluginxxUiContentSpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(PluginxxUiContentSpec);
            spec.id          = PluginxxStringView{id.data(), id.size()};
            spec.slot        = PluginxxStringView{slot.data(), slot.size()};
            spec.deps_json   = PluginxxStringView{deps.data(), deps.size()};
            spec.generate    = &testToolRowGenerate;
            XX_TEST_EXPECT_EQ(mgr->registerUiContent(toolInst.get(), &spec), PLUGINXX_RESULT_OK);

            // 显示名来自声明项 data (UI 线程同步可读)
            {
                auto regName = mgr->uiRegistrySnapshot();
                XX_TEST_EXPECT_EQ(
                    std::string{agentxx::plugin::toolDisplayNameFor(regName.get(), {}, "demo_tool")},
                    std::string{"Demo"}
                );
            }

            auto cache = mgr->toolRenderCache();
            const auto renderOnce
                = [&](agentxx::plugin::ClientToolRenderPart part,
                      const std::string&                     callId) -> asio::awaitable<std::shared_ptr<const agentxx::plugin::ClientToolRenderEntry>> {
                agentxx::plugin::ClientToolRenderRequest req;
                req.toolCallId = callId;
                req.toolName   = "demo_tool";
                req.argsJson   = R"({"q":"hello"})";
                req.resultText = "done";
                req.part       = part;
                req.isFinished = true;
                req.maxWidth   = 60;
                const std::string key = agentxx::plugin::ClientToolRenderRequest::keyFor(
                    callId,
                    "demo_tool",
                    part
                );
                const uint64_t hash = req.inputHash();
                mgr->requestToolRender(req);
                for (int i = 0; i < 500 && !cache->lookup(key, hash); ++i) {
                    co_await sleepMs(1);
                }
                co_return cache->lookup(key, hash);
            };

            // 折叠头: 内容是一块 Text, 主程序取纯文本作为那一行
            {
                g_toolRowContexts.clear();
                const auto  hit = co_await renderOnce(
                    agentxx::plugin::ClientToolRenderPart::Collapsed,
                    "tool_row_call_1"
                );
                XX_TEST_EXPECT_TRUE(hit != nullptr);
                if (hit != nullptr) {
                    XX_TEST_EXPECT_TRUE(hit->matched);
                    XX_TEST_EXPECT_EQ(hit->text, std::string{"summary line"});
                    XX_TEST_EXPECT_EQ(hit->plugin, std::string{"example_plugin"});
                }
                // 上下文 = 声明过的广播 + 作用域（工具数据在 `args.tool`）
                XX_TEST_EXPECT_EQ(g_toolRowContexts.size(), size_t{1});
                if (!g_toolRowContexts.empty()) {
                    const auto ctx = utilxx_base::Json::parse(g_toolRowContexts.front());
                    XX_TEST_EXPECT_TRUE(ctx.contains("args"));
                    XX_TEST_EXPECT_TRUE(ctx.contains("values"));
                    XX_TEST_EXPECT_TRUE(ctx.contains("data"));
                    XX_TEST_EXPECT_FALSE(ctx.contains("local"));
                    const auto values = ctx.find("values");
                    XX_TEST_EXPECT_TRUE(values != ctx.end() && values->is_object());
                    if (values != ctx.end() && values->is_object()) {
                        XX_TEST_EXPECT_EQ(
                            values->value(std::string{"scope:agentxx.part"}, std::string{}),
                            std::string{"summary"}
                        );
                    }
                    const auto args = ctx.find("args");
                    XX_TEST_EXPECT_TRUE(args != ctx.end() && args->is_object());
                    if (args != ctx.end() && args->is_object()) {
                        // 工具名 / 参数 / 结果 / 宽度都在 `args.tool` 里
                        XX_TEST_EXPECT_TRUE(args->contains("tool"));
                    }
                    // 没有声明的广播不出现在上下文里
                    XX_TEST_EXPECT_FALSE(ctx.contains("agentxx.client.tool.name"));
                }
            }

            // 展开体: 内容里的 blocks 作为展开块
            {
                const auto  hit = co_await renderOnce(
                    agentxx::plugin::ClientToolRenderPart::Expanded,
                    "tool_row_call_1"
                );
                XX_TEST_EXPECT_TRUE(hit != nullptr);
                if (hit != nullptr) {
                    XX_TEST_EXPECT_TRUE(hit->matched);
                    XX_TEST_EXPECT_TRUE(hit->items.is_array());
                    XX_TEST_EXPECT_EQ(hit->items.size(), size_t{1});
                    XX_TEST_EXPECT_TRUE(hit->items.dump().find("body") != std::string::npos);
                }
            }

            // 另一次调用各算一份 (同一内容, 不同调用不互相覆盖)
            {
                const auto  first = co_await renderOnce(
                    agentxx::plugin::ClientToolRenderPart::Collapsed,
                    "tool_row_call_2"
                );
                XX_TEST_EXPECT_TRUE(first != nullptr);
                const auto  firstCall = cache->lookup(
                    agentxx::plugin::ClientToolRenderRequest::keyFor(
                        "tool_row_call_1",
                        "demo_tool",
                        agentxx::plugin::ClientToolRenderPart::Collapsed
                    ),
                    agentxx::plugin::ClientToolRenderRequest::hashInputs(
                        "demo_tool",
                        "{\"q\":\"hello\"}",
                        "done",
                        true,
                        false,
                        60
                    )
                );
                XX_TEST_EXPECT_TRUE(firstCall != nullptr);
            }

            // 撤销内容 → 渲染器跟着摘 (显示名回退空串, 请求不再命中)
            XX_TEST_EXPECT_EQ(
                mgr->unregisterUiContent(toolInst.get(), id),
                PLUGINXX_RESULT_OK
            );
            {
                auto regGone = mgr->uiRegistrySnapshot();
                XX_TEST_EXPECT_TRUE(
                    agentxx::plugin::toolDisplayNameFor(regGone.get(), {}, "demo_tool").empty()
                );
            }
            XX_TEST_EXPECT_EQ(
                mgr->unregisterUiEntry(toolInst.get(), id),
                PLUGINXX_RESULT_OK
            );
        }
        XX_TEST_EXPECT_TRUE(
            co_await mgr->unloadAsync("example_plugin", std::chrono::seconds{5})
        );
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 36. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 36. threw an unknown exception" << std::endl;
    }

    // ---- 22. overlay 绑定: 打开时求值、广播命中就地更新 ----
    try {
        auto exInst = co_await mgr->loadNativeAsync(findExamplePluginPath());
        XX_TEST_EXPECT_TRUE(exInst != nullptr);
        if (exInst) {
            const auto ui     = agentxx::plugin::ClientInterfaces::query(exInst->hostView()).clientUi;
            auto       exHost = exInst->hostView();
            XX_TEST_EXPECT_TRUE(ui != nullptr && ui->open_overlay != nullptr);
            if (ui && ui->open_overlay) {
                const std::string topic = "plugin.example_plugin.volume";
                // 先给一条初值: 打开时就应该读到它（不需要插件先读一次）
                mgr->publishClientChannelValue(topic, R"({"value":10,"name":"kitchen"})");

                const std::string payload = R"JSON({
                    "broadcasts": { "vol": "plugin.example_plugin.volume" },
                    "data": { "cid": "living-room" },
                    "blocks": [
                        { "kind": "Text", "text": { "$bind": "vol.value" } },
                        { "kind": "Text", "text": { "$bind": "data.cid" } },
                        { "kind": "Text", "text": { "var": "scope:agentxx.plugin" } }
                    ]
                })JSON";
                AgentxxOverlaySpec spec{};
                spec.version      = 1;
                spec.kind         = AGENTXX_OVERLAY_CUSTOM;
                spec.payload      = agentxx::plugin::PluginStringView::from(payload.data(), payload.size());
                spec.options_json = agentxx::plugin::PluginStringView::fromCstr("{\"size\":\"large\"}");
                const int openBefore = adapter->overlayOpenCount();
                XX_TEST_EXPECT_EQ(uiOpenOverlay(exHost, ui, &spec), 0);
                XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), openBefore + 1);
                XX_TEST_EXPECT_EQ(adapter->lastOverlayType(), AGENTXX_OVERLAY_CUSTOM);
                {
                    auto resolved = utilxx_base::Json::parse(adapter->lastOverlayPayload());
                    XX_TEST_EXPECT_TRUE(resolved.contains("blocks"));
                    XX_TEST_EXPECT_EQ(resolved["blocks"].size(), size_t{3});
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(resolved["blocks"][0]),
                        std::string{"10"}
                    );
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(resolved["blocks"][1]),
                        std::string{"living-room"}
                    );
                    // 这份界面的信息在 `scope:agentxx.*`
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(resolved["blocks"][2]),
                        std::string{"example_plugin"}
                    );
                    // 求值后不再带广播表（客户端不需要它）
                    XX_TEST_EXPECT_FALSE(resolved.contains("broadcasts"));
                }

                // 广播变化 → 就地更新一次（不重开弹窗）
                int updateBefore = adapter->overlayUpdateCount();
                mgr->publishClientChannelValue(topic, R"({"value":20,"name":"kitchen"})");
                XX_TEST_EXPECT_EQ(adapter->overlayUpdateCount(), updateBefore + 1);
                XX_TEST_EXPECT_EQ(adapter->lastOverlayUpdatePlugin(), "example_plugin");
                {
                    auto updated = utilxx_base::Json::parse(adapter->lastOverlayUpdatePayload());
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(updated["blocks"][0]),
                        std::string{"20"}
                    );
                }
                // 结果版本从打开时的 1 起算, 内容真变了才 +1
                XX_TEST_EXPECT_EQ(adapter->lastOverlayUpdateRev(), uint64_t{2});
                XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), openBefore + 1);

                // 值没变 → 不通知界面 (版本也不动)
                updateBefore = adapter->overlayUpdateCount();
                mgr->publishClientChannelValue(topic, R"({"value":20,"name":"kitchen"})");
                XX_TEST_EXPECT_EQ(adapter->overlayUpdateCount(), updateBefore);
                XX_TEST_EXPECT_EQ(adapter->lastOverlayUpdateRev(), uint64_t{2});

                // 关掉之后再来广播: 不再回调（也不重开）
                const int closeBefore = adapter->overlayCloseCount();
                uiCloseOverlay(exHost, ui);
                XX_TEST_EXPECT_EQ(adapter->overlayCloseCount(), closeBefore + 1);
                updateBefore = adapter->overlayUpdateCount();
                mgr->publishClientChannelValue(topic, R"({"value":30})");
                XX_TEST_EXPECT_EQ(adapter->overlayUpdateCount(), updateBefore);
                XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), openBefore + 1);

                // 坏 JSON → 返回错误（以前是 OK 但界面什么都不显示）
                AgentxxOverlaySpec badJson{};
                badJson.version = 1;
                badJson.kind    = AGENTXX_OVERLAY_CUSTOM;
                badJson.payload = agentxx::plugin::PluginStringView::fromCstr("{not json");
                XX_TEST_EXPECT_TRUE(uiOpenOverlay(exHost, ui, &badJson) != 0);

                // 打开 A 再打开 B: A 的登记被清, A 的广播不再更新
                XX_TEST_EXPECT_EQ(uiOpenOverlay(exHost, ui, &spec), 0);
                const std::string other = R"JSON({
                    "broadcasts": { "vol": "agentxx.client.ready" },
                    "blocks": [ { "kind": "Text", "text": { "$bind": "vol.sessionId" } } ]
                })JSON";
                AgentxxOverlaySpec otherSpec{};
                otherSpec.version = 1;
                otherSpec.kind    = AGENTXX_OVERLAY_CUSTOM;
                otherSpec.payload = agentxx::plugin::PluginStringView::from(other.data(), other.size());
                XX_TEST_EXPECT_EQ(uiOpenOverlay(exHost, ui, &otherSpec), 0);
                updateBefore = adapter->overlayUpdateCount();
                mgr->publishClientChannelValue(topic, R"({"value":40})");
                XX_TEST_EXPECT_EQ(adapter->overlayUpdateCount(), updateBefore);

                // 插件卸载: 登记清掉
                XX_TEST_EXPECT_TRUE(co_await mgr->unloadAsync("example_plugin"));
                updateBefore = adapter->overlayUpdateCount();
                mgr->publishClientChannelValue(
                    "agentxx.client.ready",
                    R"({"sessionId":"s2"})"
                );
                XX_TEST_EXPECT_EQ(adapter->overlayUpdateCount(), updateBefore);
                // 客户端回报"已经关掉了": 已清空的登记不受影响（不崩）
                mgr->notifyOverlayDismissed("example_plugin");
            }
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 22. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 22. threw an unknown exception" << std::endl;
    }

    // ---- 37. 工具装饰: 绑定广播后就地重算（不重开、结果不变不通知） ----
    try {
        auto decorInst = co_await mgr->loadNativeAsync(findExamplePluginPath());
        XX_TEST_EXPECT_TRUE(decorInst != nullptr);
        if (decorInst) {
            auto       decorHost = decorInst->hostView();
            const auto ui        = agentxx::plugin::ClientInterfaces::query(decorHost).clientUi;
            XX_TEST_EXPECT_TRUE(ui != nullptr && ui->update_tool_decor != nullptr);
            if (ui && ui->update_tool_decor) {
                const std::string vol   = "plugin.example_plugin.volume";
                const std::string scale = "plugin.example_plugin.scale";
                const std::string muted = "plugin.example_plugin.muted";
                mgr->publishClientChannelValue(vol, R"({"value":10})");
                mgr->publishClientChannelValue(scale, R"({"value":1})");
                mgr->publishClientChannelValue(muted, R"({"value":5})");

                // A 读 vol, B 读 scale: 两次调用的装饰互不影响
                const std::string decorA = R"JSON({
                    "title": "Volume",
                    "summary": "vol",
                    "broadcasts": { "vol": "plugin.example_plugin.volume" },
                    "data": { "cid": "living-room" },
                    "items": [
                        { "kind": "Text", "text": { "$bind": "vol.value" } },
                        { "kind": "Text", "text": { "$bind": "data.cid" } }
                    ]
                })JSON";
                const std::string decorB = R"JSON({
                    "broadcasts": { "scale": "plugin.example_plugin.scale" },
                    "items": [ { "kind": "Text", "text": { "$bind": "scale.value" } } ]
                })JSON";
                XX_TEST_EXPECT_EQ(uiUpdateToolDecor(decorHost, ui, "call_decor_a", decorA), 0);
                XX_TEST_EXPECT_EQ(uiUpdateToolDecor(decorHost, ui, "call_decor_b", decorB), 0);

                uint64_t revA = 0;
                uint64_t revB = 0;
                {
                    // 注册时就按当前值求值一次; 原文留着（重算用它，不拿上次结果当输入）
                    auto reg = mgr->uiRegistrySnapshot();
                    for (const auto& d : reg->toolDecors) {
                        if (d.toolCallId == "call_decor_a") {
                            revA = d.rev;
                            XX_TEST_EXPECT_EQ(d.items.size(), size_t{2});
                            XX_TEST_EXPECT_EQ(
                        uiTextOf(d.items[0]),
                        std::string{"10"}
                    );
                            XX_TEST_EXPECT_EQ(
                                uiTextOf(d.items[1]),
                                std::string{"living-room"}
                            );
                            XX_TEST_EXPECT_TRUE(d.rawItems[0]["text"].is_object());
                            XX_TEST_EXPECT_EQ(
                                d.topics.live,
                                std::vector<std::string>{vol}
                            );
                        }
                        if (d.toolCallId == "call_decor_b") {
                            revB = d.rev;
                            XX_TEST_EXPECT_EQ(
                                d.topics.live,
                                std::vector<std::string>{scale}
                            );
                        }
                    }
                }
                XX_TEST_EXPECT_TRUE(revA != 0 && revB != 0);

                // 广播命中: 只重算 A 一次并通知界面, B 不动
                int before = adapter->toolDecorUpdated();
                mgr->publishClientChannelValue(vol, R"({"value":42})");
                XX_TEST_EXPECT_EQ(adapter->toolDecorUpdated(), before + 1);
                XX_TEST_EXPECT_EQ(adapter->lastDecorToolCallId(), std::string{"call_decor_a"});
                {
                    auto reg = mgr->uiRegistrySnapshot();
                    for (const auto& d : reg->toolDecors) {
                        if (d.toolCallId == "call_decor_a") {
                            XX_TEST_EXPECT_EQ(
                                uiTextOf(d.items[0]),
                                std::string{"42"}
                            );
                            XX_TEST_EXPECT_TRUE(d.rev != revA);
                        }
                        if (d.toolCallId == "call_decor_b") {
                            XX_TEST_EXPECT_EQ(d.rev, revB);
                        }
                    }
                }

                // 值没变: 求值结果相同 → 不通知界面
                before = adapter->toolDecorUpdated();
                mgr->publishClientChannelValue(vol, R"({"value":42})");
                XX_TEST_EXPECT_EQ(adapter->toolDecorUpdated(), before);

                // 另一条广播只叫醒 B
                mgr->publishClientChannelValue(scale, R"({"value":7})");
                XX_TEST_EXPECT_EQ(adapter->toolDecorUpdated(), before + 1);
                XX_TEST_EXPECT_EQ(adapter->lastDecorToolCallId(), std::string{"call_decor_b"});

                // 界面渲染路径读的是求值后的 items
                {
                    auto reg   = mgr->uiRegistrySnapshot();
                    auto cache = mgr->toolRenderCache();
                    auto shown = agentxx::plugin::renderClientToolExpanded(
                        reg.get(),
                        cache.get(),
                        "call_decor_a",
                        "demo_tool",
                        "{}",
                        "",
                        true,
                        false,
                        80
                    );
                    XX_TEST_EXPECT_TRUE(shown.isDecor);
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(shown.items[0]),
                        std::string{"42"}
                    );
                }

                // `follow: false`: 这条广播不触发重算（但仍在 all 里, 取值不冻结）
                const std::string decorC = R"JSON({
                    "broadcasts": { "vol": "plugin.example_plugin.muted" },
                    "items": [ { "kind": "Text", "text": {
                        "$bind": { "expr": "vol.value", "follow": false }
                    } } ]
                })JSON";
                XX_TEST_EXPECT_EQ(uiUpdateToolDecor(decorHost, ui, "call_decor_c", decorC), 0);
                {
                    auto reg = mgr->uiRegistrySnapshot();
                    for (const auto& d : reg->toolDecors) {
                        if (d.toolCallId != "call_decor_c") {
                            continue;
                        }
                        XX_TEST_EXPECT_TRUE(d.topics.live.empty());
                        XX_TEST_EXPECT_EQ(d.topics.all, std::vector<std::string>{muted});
                    }
                }
                before = adapter->toolDecorUpdated();
                mgr->publishClientChannelValue(muted, R"({"value":6})");
                XX_TEST_EXPECT_EQ(adapter->toolDecorUpdated(), before);

                // 撤销装饰后不再被叫醒
                XX_TEST_EXPECT_EQ(
                    uiUpdateToolDecor(decorHost, ui, "call_decor_a", std::string{}),
                    0
                );
                before = adapter->toolDecorUpdated();
                mgr->publishClientChannelValue(vol, R"({"value":123})");
                XX_TEST_EXPECT_EQ(adapter->toolDecorUpdated(), before);
            }
        }
        XX_TEST_EXPECT_TRUE(
            co_await mgr->unloadAsync("example_plugin", std::chrono::seconds{5})
        );
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 37. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 37. threw an unknown exception" << std::endl;
    }

    // ---- 38. 工具行: 结果带绑定 → 广播命中后失效并重新生成 ----
    try {
        auto rowInst = co_await mgr->loadNativeAsync(findExamplePluginPath());
        XX_TEST_EXPECT_TRUE(rowInst != nullptr);
        if (rowInst) {
            const std::string vol = "plugin.example_plugin.volume";
            mgr->publishClientChannelValue(vol, R"({"value":10})");

            ToolRowBindProbe probe;
            probe.topic = vol;
            probe.field = "value";

            const std::string rowId  = "bind_tool_row";
            const std::string slot   = "tool";
            const std::string rowData = R"({"tool":"bind_tool","displayName":"Bind"})";
            const std::string deps    = "[]";
            PluginxxUiEntrySpec entry{};
            entry.version     = 1;
            entry.struct_size = sizeof(PluginxxUiEntrySpec);
            entry.item_id     = PluginxxStringView{rowId.data(), rowId.size()};
            entry.type        = PluginxxStringView{slot.data(), slot.size()};
            entry.data_json   = PluginxxStringView{rowData.data(), rowData.size()};
            XX_TEST_EXPECT_EQ(mgr->registerUiEntry(rowInst.get(), &entry), PLUGINXX_RESULT_OK);

            PluginxxUiContentSpec rowSpec{};
            rowSpec.version     = 1;
            rowSpec.struct_size = sizeof(PluginxxUiContentSpec);
            rowSpec.id          = PluginxxStringView{rowId.data(), rowId.size()};
            rowSpec.slot        = PluginxxStringView{slot.data(), slot.size()};
            rowSpec.deps_json   = PluginxxStringView{deps.data(), deps.size()};
            rowSpec.generate    = &testToolRowBindGenerate;
            rowSpec.user_data   = &probe;
            XX_TEST_EXPECT_EQ(mgr->registerUiContent(rowInst.get(), &rowSpec), PLUGINXX_RESULT_OK);

            auto         cache  = mgr->toolRenderCache();
            const std::string callId = "tool_row_bind_1";
            const auto part = agentxx::plugin::ClientToolRenderPart::Collapsed;
            const std::string key = agentxx::plugin::ClientToolRenderRequest::keyFor(
                callId,
                "bind_tool",
                part
            );
            const uint64_t runningHash = agentxx::plugin::ClientToolRenderRequest::hashInputs(
                "bind_tool",
                "{}",
                "",
                false,
                false,
                70
            );
            const uint64_t doneHash = agentxx::plugin::ClientToolRenderRequest::hashInputs(
                "bind_tool",
                "{}",
                "done",
                true,
                false,
                70
            );
            const auto renderOnce = [&]() -> asio::awaitable<
                std::shared_ptr<const agentxx::plugin::ClientToolRenderEntry>> {
                agentxx::plugin::ClientToolRenderRequest req;
                req.toolCallId = callId;
                req.toolName   = "bind_tool";
                req.argsJson   = "{}";
                req.part       = part;
                req.maxWidth   = 70;
                mgr->requestToolRender(req);
                for (int i = 0; i < 500 && !cache->lookup(key, runningHash); ++i) {
                    co_await sleepMs(1);
                }
                co_return cache->lookup(key, runningHash);
            };

            const auto first = co_await renderOnce();
            XX_TEST_EXPECT_TRUE(first != nullptr);
            if (first) {
                XX_TEST_EXPECT_EQ(first->text, std::string{"10"});
                XX_TEST_EXPECT_EQ(first->toolCallId, callId);
                XX_TEST_EXPECT_EQ(first->toolName, std::string{"bind_tool"});
                // 条目记住读的广播（`follow` 默认 true）
                XX_TEST_EXPECT_EQ(first->topics.live, std::vector<std::string>{vol});
            }

            // 广播命中: 条目失效 + 通知界面重绘（界面下一帧重新请求生成）
            const int renderBefore = adapter->toolRenderUpdated();
            mgr->publishClientChannelValue(vol, R"({"value":77})");
            XX_TEST_EXPECT_EQ(adapter->toolRenderUpdated(), renderBefore + 1);
            XX_TEST_EXPECT_EQ(adapter->lastRenderToolCallId(), callId);
            XX_TEST_EXPECT_TRUE(cache->lookup(key, runningHash) == nullptr);

            // 再请求一次: 拿到新值
            const auto second = co_await renderOnce();
            XX_TEST_EXPECT_TRUE(second != nullptr);
            if (second) {
                XX_TEST_EXPECT_EQ(second->text, std::string{"77"});
            }

            // 展开体: 文档里的 `args.tool` 读到的是这次调用的数据
            {
                const auto expandedPart = agentxx::plugin::ClientToolRenderPart::Expanded;
                const std::string expandedKey = agentxx::plugin::ClientToolRenderRequest::keyFor(
                    callId,
                    "bind_tool",
                    expandedPart
                );
                const uint64_t expandedHash
                    = agentxx::plugin::ClientToolRenderRequest::hashInputs(
                        "bind_tool",
                        "{}",
                        "done",
                        true,
                        false,
                        70
                    );
                agentxx::plugin::ClientToolRenderRequest expandedReq;
                expandedReq.toolCallId = callId;
                expandedReq.toolName   = "bind_tool";
                expandedReq.argsJson   = "{}";
                expandedReq.resultText = "done";
                expandedReq.part       = expandedPart;
                expandedReq.isFinished = true;
                expandedReq.maxWidth   = 70;
                mgr->requestToolRender(expandedReq);
                for (int i = 0; i < 500 && !cache->lookup(expandedKey, expandedHash); ++i) {
                    co_await sleepMs(1);
                }
                const auto expanded = cache->lookup(expandedKey, expandedHash);
                XX_TEST_EXPECT_TRUE(expanded != nullptr);
                if (expanded && expanded->items.is_array() && expanded->items.size() >= 2) {
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(expanded->items[1]),
                        std::string{"bind_tool"}
                    );
                }
            }

            // 进行中的请求作废: 结果还没回来就失效 → 晚到的那份被丢掉
            probe.delayMs = 120;
            agentxx::plugin::ClientToolRenderRequest slowReq;
            slowReq.toolCallId = callId;
            slowReq.toolName   = "bind_tool";
            slowReq.argsJson   = "{}";
            slowReq.resultText = "done";
            slowReq.part       = part;
            slowReq.isFinished = true;
            slowReq.maxWidth   = 70;
            mgr->requestToolRender(slowReq);
            for (int i = 0; i < 500 && !mgr->toolRenderInFlight(key, doneHash); ++i) {
                co_await sleepMs(1);
            }
            XX_TEST_EXPECT_TRUE(mgr->toolRenderInFlight(key, doneHash));
            mgr->publishClientChannelValue(vol, R"({"value":88})");
            for (int i = 0; i < 800 && mgr->toolRenderInFlight(key, doneHash); ++i) {
                co_await sleepMs(1);
            }
            XX_TEST_EXPECT_FALSE(mgr->toolRenderInFlight(key, doneHash));
            XX_TEST_EXPECT_TRUE(cache->lookup(key, doneHash) == nullptr);
            probe.delayMs = 0;

            XX_TEST_EXPECT_EQ(
                mgr->unregisterUiContent(rowInst.get(), rowId),
                PLUGINXX_RESULT_OK
            );
            XX_TEST_EXPECT_EQ(
                mgr->unregisterUiEntry(rowInst.get(), rowId),
                PLUGINXX_RESULT_OK
            );
        }
        XX_TEST_EXPECT_TRUE(
            co_await mgr->unloadAsync("example_plugin", std::chrono::seconds{5})
        );
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 38. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 38. threw an unknown exception" << std::endl;
    }

    // ---- 39. 示例插件: 命令打开绑定弹窗 / 写绑定装饰 (kit 写法) ----
    try {
        auto cmdInst = co_await mgr->loadNativeAsync(findExamplePluginPath());
        XX_TEST_EXPECT_TRUE(cmdInst != nullptr);
        if (cmdInst) {
            // 先把会话状态发成一个固定值: 两条命令都绑它, 断言才有确定值
            mgr->publishClientChannelValue(
                std::string{agentxx::plugin::broadcasts::ClientState},
                R"({"sessionId":"sess-test","connState":"testing","startupProgress":""})"
            );
            // 弹窗: 绑主程序自己的 `agentxx.client.state`, 常量放在 `data`
            const int openBefore = adapter->overlayOpenCount();
            mgr->postCommandInvocation("example_overlay", "{}");
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                return adapter->overlayOpenCount() > openBefore;
            }));
            XX_TEST_EXPECT_EQ(adapter->lastOverlayType(), AGENTXX_OVERLAY_CUSTOM);
            {
                auto payload = utilxx_base::Json::parse(adapter->lastOverlayPayload());
                XX_TEST_EXPECT_TRUE(payload.contains("blocks"));
                if (payload.contains("blocks")) {
                    XX_TEST_EXPECT_EQ(payload["blocks"].size(), size_t{5});
                    // `$bind` 已按当前值求值
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(payload["blocks"][1]),
                        std::string{"testing"}
                    );
                    // `{"var": …}` 取作用域里的插件名
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(payload["blocks"][2]),
                        std::string{"example_plugin"}
                    );
                    // 字符串插值（带成员路径的作用域 id）
                    XX_TEST_EXPECT_TRUE(
                        uiTextOf(payload["blocks"][3]).find("弹窗 Example") != std::string::npos
                    );
                    // `data` 读的是插件给的常量
                    XX_TEST_EXPECT_TRUE(
                        uiTextOf(payload["blocks"][4]).find("data 里的常量")
                        != std::string::npos
                    );
                }
            }

            // 装饰: 展开体绑同一条广播, `data` 带这次调用的 id
            mgr->postCommandInvocation("example_decor", R"({"toolCallId":"call_from_command"})");
            XX_TEST_EXPECT_TRUE(co_await waitUntil([&] {
                auto reg = mgr->uiRegistrySnapshot();
                for (const auto& d : reg->toolDecors) {
                    if (d.toolCallId == "call_from_command") {
                        return true;
                    }
                }
                return false;
            }));
            {
                auto reg = mgr->uiRegistrySnapshot();
                for (const auto& d : reg->toolDecors) {
                    if (d.toolCallId != "call_from_command") {
                        continue;
                    }
                    XX_TEST_EXPECT_EQ(d.plugin, std::string{"example_plugin"});
                    XX_TEST_EXPECT_EQ(
                        d.topics.live,
                        std::vector<std::string>{std::string{agentxx::plugin::broadcasts::ClientState}}
                    );
                    XX_TEST_EXPECT_EQ(d.items.size(), size_t{2});
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(d.items[0]),
                        std::string{"testing"}
                    );
                    XX_TEST_EXPECT_EQ(
                        uiTextOf(d.items[1]),
                        std::string{"call_from_command"}
                    );
                }
            }
        }
        XX_TEST_EXPECT_TRUE(
            co_await mgr->unloadAsync("example_plugin", std::chrono::seconds{5})
        );
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 39. threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 39. threw an unknown exception" << std::endl;
    }

    // ---- 会话 id 是值广播: 文档绑它, 切会话后就地重算 ----
    try {
        auto sessInst = co_await mgr->loadNativeAsync(findExamplePluginPath());
        XX_TEST_EXPECT_TRUE(sessInst != nullptr);
        if (sessInst) {
            auto       sessHost = sessInst->hostView();
            const auto ui       = agentxx::plugin::ClientInterfaces::query(sessHost).clientUi;
            const std::string sessPayload = R"JSON({
                "broadcasts": { "sess": "agentxx.client.session.id" },
                "blocks": [ { "kind": "Text", "text": { "var": "sess" } } ]
            })JSON";
            AgentxxOverlaySpec sessSpec{};
            sessSpec.version = 1;
            sessSpec.kind    = AGENTXX_OVERLAY_CUSTOM;
            sessSpec.payload = agentxx::plugin::PluginStringView::from(
                sessPayload.data(),
                sessPayload.size()
            );
            mgr->onSessionSwitched("sess-test");
            const int sessOpenBefore = adapter->overlayOpenCount();
            XX_TEST_EXPECT_TRUE(uiOpenOverlay(sessHost, ui, &sessSpec) == 0);
            XX_TEST_EXPECT_EQ(adapter->overlayOpenCount(), sessOpenBefore + 1);
            XX_TEST_EXPECT_TRUE(
                adapter->lastOverlayPayload().find("sess-test") != std::string::npos
            );

            // 切会话: 值广播随之发布, 弹窗按新值重算
            const int sessUpdateBefore = adapter->overlayUpdateCount();
            mgr->onSessionSwitched("sess-alpha");
            XX_TEST_EXPECT_EQ(adapter->overlayUpdateCount(), sessUpdateBefore + 1);
            XX_TEST_EXPECT_TRUE(
                adapter->lastOverlayUpdatePayload().find("sess-alpha") != std::string::npos
            );
            uiCloseOverlay(sessHost, ui);
            XX_TEST_EXPECT_TRUE(
                co_await mgr->unloadAsync("example_plugin", std::chrono::seconds{5})
            );
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 会话 threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 会话 threw an unknown exception" << std::endl;
    }

    // ---- 模型名与主题是值广播: 主程序一推, 绑定它的内容就重算 ----
    try {
        auto themeInst = co_await mgr->loadNativeAsync(findExamplePluginPath());
        XX_TEST_EXPECT_TRUE(themeInst != nullptr);
        if (themeInst) {
            auto       themeHost = themeInst->hostView();
            const auto themeUi   = agentxx::plugin::ClientInterfaces::query(themeHost).clientUi;
            const std::string themePayload = R"JSON({
                "broadcasts": {
                    "model": "agentxx.client.model.name",
                    "theme": "agentxx.client.ui.theme"
                },
                "blocks": [
                    { "kind": "Text", "text": { "var": "model" } },
                    { "kind": "Text", "text": { "var": "theme" } }
                ]
            })JSON";
            AgentxxOverlaySpec themeSpec{};
            themeSpec.version = 1;
            themeSpec.kind    = AGENTXX_OVERLAY_CUSTOM;
            themeSpec.payload = agentxx::plugin::PluginStringView::from(
                themePayload.data(),
                themePayload.size()
            );
            XX_TEST_EXPECT_TRUE(uiOpenOverlay(themeHost, themeUi, &themeSpec) == 0);

            const int modelBefore = adapter->overlayUpdateCount();
            mgr->setModelName("test-model");
            XX_TEST_EXPECT_EQ(adapter->overlayUpdateCount(), modelBefore + 1);
            XX_TEST_EXPECT_TRUE(
                adapter->lastOverlayUpdatePayload().find("test-model") != std::string::npos
            );
            // 值没变不重发
            mgr->setModelName("test-model");
            XX_TEST_EXPECT_EQ(adapter->overlayUpdateCount(), modelBefore + 1);

            const int themeBefore = adapter->overlayUpdateCount();
            mgr->setUiTheme("light");
            XX_TEST_EXPECT_EQ(adapter->overlayUpdateCount(), themeBefore + 1);
            XX_TEST_EXPECT_TRUE(
                adapter->lastOverlayUpdatePayload().find("light") != std::string::npos
            );

            uiCloseOverlay(themeHost, themeUi);
            XX_TEST_EXPECT_TRUE(
                co_await mgr->unloadAsync("example_plugin", std::chrono::seconds{5})
            );
        }
    } catch (const std::exception& e) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 模型名与主题是值广播: threw: " << e.what() << std::endl;
    } catch (...) {
        ++g_client_plugin_failed;
        TEST_FAIL << "[client_plugins] section 模型名与主题是值广播: threw an unknown exception" << std::endl;
    }

    co_return TestResult{g_client_plugin_passed, g_client_plugin_failed};

}
} // namespace test
} // namespace agentxx
