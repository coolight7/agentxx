/// libexample_js_execute_command.so —— JS 执行工具插件的 C++ 壳
/// 仿 example_js / agentxx_execute_command 结构：
/// - 本体为 C++ 插件，entry 指向 libexample_js_execute_command.so
/// - start 阶段经 interpreter.js 能力把同目录 plugin.js 交给 QuickJS 引擎执行
/// - plugin.js 内注册 example_js_execute_command 工具（仿照 agentxx_execute_command）
///
/// 实例生命周期: create 只构造, start 加载脚本, stop 停止脚本执行
/// - create: 只构造上下文 (查询接口表 + 解析自身路径), 不注册、不启动线程;
/// - start:  校验 "interpreter.js" 能力后加载脚本, 脚本注册的工具属于本实例;
/// - stop:   通知引擎卸载脚本 (撤销脚本注册), 引擎不可用时只记录;
/// - destroy: 只释放本地状态, 不再调用主程序接口。
#include "agentxx/plugin/api/plugin_api.h"
#include "agentxx/plugin/api/plugin_guard.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"

#include "fmt/format.h"
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

/// JS 引擎声明的能力全名 (引擎以短名 `interpreter.js` 声明, 主程序补全成
/// `plugin.<插件 id>.<名字>`; 调用方必须写全名)
constexpr const char* kInterpreterCapability
    = "plugin.agentxx_javascript_engine.interpreter.js";

/// 插件实例上下文 (继承 [agentxx::plugin::PluginBase]: attachHost / spawn / log 由 SDK 提供)
struct ShellCtx : public agentxx::plugin::PluginBase {
    std::string name;
    std::string dir;
    std::string scriptPath;
    /// 脚本是否已由引擎加载 (load 成功后置位, stop 撤销; 仅在实例协程任务里访问)
    bool scriptLoaded = false;
};

void shellLog(const ShellCtx* ctx, int level, const std::string& msg) {
    if (ctx && ctx->host && ctx->iface.log && ctx->iface.log->log) {
        auto sv = agentxx::plugin::PluginStringView::from(msg.data(), msg.size());
        ctx->iface.log->log(ctx->host, level, &sv);
    }
}

std::string dirOf(const std::string& path) {
    auto pos = path.find_last_of("/\\");
    return pos == std::string::npos ? "." : path.substr(0, pos);
}

bool fileExists(const std::string& p) {
    std::error_code ec;
    return std::filesystem::exists(p, ec);
}

/// 拼接 JSON 转义后的字符串字段 (经主程序 json 接口表, 避免路径/名称转义错误)
/// - 转义逻辑统一在 SDK (见 agentxx::plugin::jsonEscape), 此处仅固定本插件的调用形态
std::string jsonEscapedString(const ShellCtx& ctx, const std::string& value) {
    return agentxx::plugin::jsonEscape(ctx.host, ctx.iface.json, value);
}

/// "interpreter.js" 能力调用参数: {"op": "load", "name": <插件名>, "path": <脚本路径>}
std::string scriptArgsJson(const ShellCtx& ctx) {
    return fmt::format(
        "{{\"op\":\"load\",\"name\":{},\"path\":{}}}",
        jsonEscapedString(ctx, ctx.name),
        jsonEscapedString(ctx, ctx.scriptPath)
    );
}

/// 提交脚本加载: 把 load 交给 "interpreter.js" 能力 (协程; 失败抛 std::runtime_error)
static asio::awaitable<void> loadScriptAsync(ShellCtx& ctx) {
    if (!ctx.iface.capabilities || !ctx.iface.capabilities->invoke_capability) {
        throw std::runtime_error(
            "example_js_execute_command create: host lacks capabilities interface"
        );
    }
    if (ctx.scriptPath.empty() || !fileExists(ctx.scriptPath)) {
        throw std::runtime_error(
            "example_js_execute_command create: plugin.js not found next to the plugin "
            "library"
        );
    }
    shellLog(&ctx, 2, fmt::format("example_js_execute_command: loading script {}", ctx.scriptPath));
    const std::string args = scriptArgsJson(ctx);
    auto              r    = co_await pluginxx::asyncTableOp(
        ctx,
        co_await asio::this_coro::executor,
        [&ctx, args](PluginxxOperatorCallback cb, void* ud, PluginxxString* err)
            -> PluginxxOperatorHandle* {
            auto capSv  = agentxx::plugin::PluginStringView::fromCstr(kInterpreterCapability);
            auto argsSv = agentxx::plugin::PluginStringView::from(args.data(), args.size());
            return ctx.iface.capabilities->invoke_capability(
                ctx.host,
                nullptr,
                &capSv,
                &argsSv,
                0,
                -1,
                cb,
                ud,
                err
            );
        }
    );
    if (!r.accepted()) {
        throw std::runtime_error(
            r.startError.empty() ? std::string("load script async dispatch failed")
                                 : std::move(r.startError)
        );
    }
    if (!r.ok()) {
        throw std::runtime_error(
            r.text().empty() ? std::string("script load failed") : std::string{r.text()}
        );
    }
    ctx.scriptLoaded = true;
    if (!r.text().empty()) {
        shellLog(&ctx, 2, fmt::format("example_js_execute_command: loaded tools {}", r.text()));
    }
}
/// 从 `get_own_info` 的 JSON 里取插件名与库路径, 定位同目录 plugin.js
/// - `return` 空串 = 成功; 非空 = 失败原因
std::string resolveOwnInfo(ShellCtx& ctx, const std::string& infoJson) {
    const auto& iface = ctx.iface;
    if (!iface.json || !iface.json->json_get_string) {
        return "host lacks json interface";
    }
    auto infoSv = agentxx::plugin::PluginStringView::from(infoJson.data(), infoJson.size());
    auto field  = [&](const char* key) -> std::string {
        PluginxxString v{nullptr, 0};
        auto           keySv = agentxx::plugin::PluginStringView::fromCstr(key);
        iface.json->json_get_string(ctx.host, &infoSv, &keySv, &v);
        if (!v.data) {
            return {};
        }
        std::string s(v.data, static_cast<size_t>(v.size));
        agentxx::plugin::PluginString::free(ctx.host, &v);
        return s;
    };
    std::string libPath = field("path");
    ctx.name            = field("name");
    if (ctx.name.empty() || libPath.empty()) {
        return "own info has no name/path";
    }
    ctx.dir = dirOf(libPath);
    {
        std::error_code ec;
        if (std::filesystem::is_directory(libPath, ec)) {
            ctx.dir = libPath;
        }
    }
    ctx.scriptPath = fmt::format("{}/plugin.js", ctx.dir);
    if (!fileExists(ctx.scriptPath)) {
        auto pos = ctx.dir.find_last_of("/\\");
        if (pos != std::string::npos) {
            std::string parent = ctx.dir.substr(0, pos);
            if (fileExists(fmt::format("{}/plugin.js", parent))) {
                ctx.dir        = parent;
                ctx.scriptPath = fmt::format("{}/plugin.js", parent);
            }
        }
    }
    // 按 get_own_info 推导的 plugin.js 不存在时不再猜其它目录: 插件安装目录必须完整
    return {};
}

/// 首次加载的准备: 读自身清单定位脚本, 再让引擎加载 (协程; 失败抛 std::runtime_error)
static asio::awaitable<void> shellSetupAsync(ShellCtx& ctx) {
    if (ctx.scriptPath.empty()) {
        auto r = co_await pluginxx::asyncTableOp(
            ctx,
            co_await asio::this_coro::executor,
            [&ctx](PluginxxOperatorCallback cb, void* ud, PluginxxString* err)
                -> PluginxxOperatorHandle* {
                if (!ctx.iface.plugins || !ctx.iface.plugins->get_own_info) {
                    return nullptr;
                }
                return ctx.iface.plugins->get_own_info(ctx.host, cb, ud, err);
            }
        );
        if (!r.accepted()) {
            throw std::runtime_error(
                r.startError.empty() ? std::string("get_own_info was not accepted")
                                     : std::move(r.startError)
            );
        }
        if (!r.ok()) {
            throw std::runtime_error(
                r.text().empty() ? std::string("get_own_info rejected") : std::string{r.text()}
            );
        }
        if (r.text().empty()) {
            throw std::runtime_error("get_own_info returned empty");
        }
        const std::string reason = resolveOwnInfo(ctx, std::string{r.text()});
        if (!reason.empty()) {
            throw std::runtime_error(fmt::format("own info unavailable: {}", reason));
        }
    }
    co_await loadScriptAsync(ctx);
}

} // namespace

extern "C" PLUGINXX_EXPORT int32_t agentxx_agent_plugin_get_info(PluginxxInfo* out) {
    return agentxx::plugin::detail::fillAgentPluginInfo(
        out,
        "example_js_execute_command",
        "1.0.0",
        "Execute JavaScript code (JS equivalent of bash command) via QuickJS"
    );
}

/// create: 首次构造上下文 (查接口表), 然后读自身清单定位同目录 plugin.js 并把它
/// 交给引擎执行; 可重入: 再次 create 只重跑脚本加载。
///
/// **create 跑在插件执行线程上**, 期间不能同步等接口表 (会被拒), 所以自身清单读取
/// 与脚本加载两步都是“提交 + 完成回调”。
static void jsShellAgentStart(ShellCtx&, const PluginxxOperatorNotify*, PluginxxString*);

extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_create(
    const PluginxxHost*           host,
    void**                        plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    agentxx::plugin::detail::createCtxEntry<ShellCtx>(
        host,
        plugin_ctx,
        notify,
        err,
        "example_js_execute_command",
        [](ShellCtx& ctx) -> std::string {
            const auto& iface = ctx.iface;
            if (!iface.capabilities || !iface.plugins || !iface.json || !iface.log) {
                return "example_js_execute_command: host lacks capabilities/plugins/json/log";
            }
            return {};
        },
        [](ShellCtx& c, const PluginxxOperatorNotify* n, PluginxxString* e) {
            jsShellAgentStart(c, n, e);
        }
    );
}


/// 注册事务 (create 的实际内容): 首次读自身清单定位脚本, 再让引擎加载
/// - 两步都经协程 (`asyncTableOp`) 调表, 完成通知经 `finishLater` 异步发出
static void
    jsShellAgentStart(ShellCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString* error) {
    auto fail = [&](const std::string& msg) {
        if (error) {
            agentxx::plugin::PluginString::set(ctx.host, error, msg);
        }
        if (notify && notify->done) {
            auto sv = agentxx::plugin::PluginStringView::from(msg.data(), msg.size());
            notify->done(notify->host_ud, PLUGINXX_OPERATOR_FAILED, &sv);
        }
    };
    if (!notify || !notify->done) {
        fail("example_js_execute_command create: notify required");
        return;
    }
    if (ctx.scriptLoaded) {
        // 重复 create (幂等): 脚本已由本实例加载
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
        return;
    }
    auto       later  = agentxx::plugin::finishLater(notify);
    const bool queued = ctx.spawn([later](ShellCtx& c, agentxx::plugin::OpCtl&)
                                      -> asio::awaitable<void> {
        try {
            co_await shellSetupAsync(c);
            later.ok();
        } catch (const std::exception& e) {
            shellLog(&c, 4, fmt::format("example_js_execute_command: create failed: {}", e.what()));
            later.failed(e.what());
        } catch (...) {
            later.failed("example_js_execute_command: unknown exception");
        }
        co_return;
    });
    if (!queued) {
        fail("example_js_execute_command create: host cannot queue tasks");
    }
}

/// stop 事务: 通知引擎卸载脚本 (撤销脚本注册的工具/订阅/定时器)
/// - 引擎已停用/卸载时卸载调用失败: 只记录, stop 仍按成功收尾
/// - 卸载为提交式调用, 结果经协程流程收回后才交回完成通知
static void    jsShellAgentStop(ShellCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    if (!notify || !notify->done) {
        return;
    }
    if (!ctx.scriptLoaded) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
        return;
    }
    ctx.scriptLoaded = false;
    if (!ctx.iface.capabilities || !ctx.iface.capabilities->invoke_capability) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
        return;
    }
    auto              later = agentxx::plugin::finishLater(notify);
    const std::string args  = fmt::format(
        "{{\"op\":\"unload\",\"name\":{}}}",
        jsonEscapedString(ctx, ctx.name)
    );
    const bool queued
        = ctx.spawn([later, args](ShellCtx& c, agentxx::plugin::OpCtl&) -> asio::awaitable<void> {
              auto r = co_await pluginxx::asyncTableOp(
                  c,
                  co_await asio::this_coro::executor,
                  [&c, args](PluginxxOperatorCallback cb, void* ud, PluginxxString* err)
                      -> PluginxxOperatorHandle* {
                      auto capSv = agentxx::plugin::PluginStringView::fromCstr(
                          kInterpreterCapability
                      );
                      auto argsSv = agentxx::plugin::PluginStringView::from(
                          args.data(),
                          args.size()
                      );
                      return c.iface.capabilities->invoke_capability(
                          c.host,
                          nullptr,
                          &capSv,
                          &argsSv,
                          0,
                          -1,
                          cb,
                          ud,
                          err
                      );
                  }
              );
              if (!r.ok()) {
                  shellLog(
                      &c,
                      3,
                      fmt::format(
                          "example_js_execute_command: interpreter unload failed: {}",
                          !r.text().empty() ? std::string{r.text()}
                                            : (r.startError.empty() ? std::string("?")
                                                                    : r.startError)
                      )
                  );
              }
              later.ok();
              co_return;
          });
    if (!queued) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

AGENTXX_AGENT_PLUGIN_LIFECYCLE_EXPORT(
    ShellCtx,
    jsShellAgentStop, nullptr, nullptr)

extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_destroy(
    void*                         plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    agentxx::plugin::detail::destroyCtxEntry<ShellCtx>(
        plugin_ctx,
        notify,
        err,
        [](ShellCtx* ctx) { delete ctx; }
    );
}
