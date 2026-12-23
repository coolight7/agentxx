/// agentxx_screen_capture —— 屏幕捕获插件 (Windows)
#include "fmt/format.h"
#include "screen_capture.h"
#include "screen_capture_plugin.h"
#include "utilxx_base/json.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace agentxx_screen_capture_plugin;

namespace agentxx_screen_capture_plugin {

struct ScreenCapturePluginCtx;

struct ScreenCaptureHolder {
    bool startStreaming(int frameRate);
    void stopStreaming();

    agentxx_screen_capture_plugin::ScreenCapture capture_;
    ScreenCapturePluginCtx*                      ctx = nullptr;
};

struct ScreenCapturePluginCtx : public agentxx::plugin::PluginBase {
    std::string                          captures_dir;
    std::unique_ptr<ScreenCaptureHolder> holder;

    ~ScreenCapturePluginCtx() override {
        if (holder) {
            holder->capture_.shutdown();
        }
    }
};

inline bool ScreenCaptureHolder::startStreaming(int frameRate) {
    if (!ctx || !ctx->host || !ctx->iface.broadcasts || !ctx->iface.broadcasts->publish_broadcast) {
        return false;
    }
    return capture_.startStreaming(
        frameRate,
        [ctx = this->ctx](const std::vector<agentxx_screen_capture_plugin::ScreenFrame>& frames) {
            try {
                if (!ctx || !ctx->host || !ctx->iface.broadcasts || !ctx->iface.broadcasts->publish_broadcast) {
                    return;
                }
                for (const auto& frame : frames) {
                    // 用 Json 生成广播正文: 屏幕名带引号/反斜杠时也能正确转义
                    utilxx_base::Json item = utilxx_base::Json::object();
                    item["width"]          = frame.width;
                    item["height"]         = frame.height;
                    item["offset_x"]       = frame.offsetX;
                    item["offset_y"]       = frame.offsetY;
                    item["screen_index"]   = frame.screenIndex;
                    item["screen_name"]    = frame.screenName;
                    item["is_primary"]     = frame.isPrimary;
                    item["pixel_bytes"]    = static_cast<int64_t>(frame.pixelData.size());
                    std::string payload    = item.dump();
                    auto topicSv
                        = agentxx::plugin::PluginStringView::fromCstr("plugin.agentxx_screen_capture.frame"
                        );
                    auto payloadSv
                        = agentxx::plugin::PluginStringView::from(payload.data(), payload.size());
                    agentxx::plugin::publishPluginBroadcastNoWait(ctx->host, ctx->iface.broadcasts, topicSv, payloadSv);
                }
            } catch (...) {
            }
        }
    );
}

inline void ScreenCaptureHolder::stopStreaming() {
    capture_.stopStreaming();
}

static std::string buildCapturePath(ScreenCapturePluginCtx& ctx, int screenIndex) {
    const auto now = std::chrono::system_clock::now();
    const auto tt  = std::chrono::system_clock::to_time_t(now);
    const auto millis
        = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count()
          % 1000;
    std::tm tm{};
#if XX_IS_WIN_D
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    return fmt::format(
        "{}/capture_{:04d}{:02d}{:02d}_{:02d}{:02d}{:02d}_{:03d}_{}.png",
        ctx.captures_dir,
        tm.tm_year + 1900,
        tm.tm_mon + 1,
        tm.tm_mday,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec,
        static_cast<int>(millis),
        screenIndex
    );
}

static utilxx_base::Json frameToJson(
    ScreenCapturePluginCtx&                           ctx,
    const agentxx_screen_capture_plugin::ScreenFrame& f,
    bool                                              saveImages
) {
    utilxx_base::Json j = utilxx_base::Json::object();
    j["width"]          = f.width;
    j["height"]         = f.height;
    j["offset_x"]       = f.offsetX;
    j["offset_y"]       = f.offsetY;
    j["screen_index"]   = f.screenIndex;
    j["screen_name"]    = f.screenName;
    j["is_primary"]     = f.isPrimary;
    j["pixel_bytes"]    = static_cast<int64_t>(f.pixelData.size());
    if (saveImages && !f.pixelData.empty() && !ctx.captures_dir.empty()) {
        std::string path = buildCapturePath(ctx, f.screenIndex);
        if (ctx.holder->capture_.saveFramePng(f, path)) {
            j["image_path"]   = path;
            j["image_format"] = "png";
        } else {
            j["image_error"] = "failed to save png";
        }
    }
    return j;
}

static agentxx::plugin::ToolResult framesResult(
    ScreenCapturePluginCtx&                                        ctx,
    const std::vector<agentxx_screen_capture_plugin::ScreenFrame>& frames,
    bool                                                           saveImages
) {
    if (frames.empty()) {
        return agentxx::plugin::ToolResult::fail("capture failed: no frames returned");
    }
    utilxx_base::Json arr          = utilxx_base::Json::array();
    int               saveAttempts = 0;
    int               saveFailures = 0;
    for (const auto& f : frames) {
        utilxx_base::Json item = frameToJson(ctx, f, saveImages);
        if (item.contains("image_error")) {
            ++saveAttempts;
            ++saveFailures;
        } else if (item.contains("image_path")) {
            ++saveAttempts;
        }
        arr.push_back(std::move(item));
    }
    if (saveAttempts > 0 && saveFailures == saveAttempts) {
        // 要存图却一张也没写成: 按失败返回, 不再报 ok
        return agentxx::plugin::ToolResult::fail(
            fmt::format("capture failed: could not save png for {} frame(s)", saveFailures)
        );
    }
    utilxx_base::Json j = utilxx_base::Json::object();
    j["ok"]             = saveFailures == 0;
    if (saveFailures > 0) {
        j["error"] = fmt::format(
            "failed to save png for {}/{} frame(s)",
            saveFailures,
            saveAttempts
        );
    }
    j["frames"] = arr;
    return agentxx::plugin::ToolResult::ok(j.dump());
}

static const char* kScreenCaptureDefaultDepict
    = "Capture screen frames or control streaming on Windows: capture all screens, mouse screen, or a specific screen; "
      "get screen count; start/stop streaming (streamed frames are pushed as plugin events to topic 'plugin.agentxx_screen_capture.frame'). "
      "Captured frames are saved as PNG files under the plugin data directory 'captures/' folder; "
      "the result only contains frame metadata (size/offset/screen) plus the image file path — "
      "pixel data never enters the conversation.";

/// 注册截图工具 (**协程形态**): schema/提示词读取与工具注册都是“提交 + `co_await`”
static asio::awaitable<void>
    registerScreenCaptureTool(ScreenCapturePluginCtx& ctx, agentxx::plugin::AgentRef ref) {
    auto schemaBuilder = co_await agentxx::plugin::schemaOfAsync(ctx, "agentxx_screen_capture");
    auto schema
        = schemaBuilder
              .enumString(
                  "command",
                  "Operation to perform: capture_all (default), capture_mouse, capture_screen, get_screen_count, start_streaming, stop_streaming.",
                  {"capture_all",
                   "capture_mouse",
                   "capture_screen",
                   "get_screen_count",
                   "start_streaming",
                   "stop_streaming"}
              )
              .integer(
                  "screen_index",
                  "Optional 0-based screen index for capture_screen (or default capture when specified)."
              )
              .integer(
                  "frame_rate",
                  "Target frame rate (1-30) for start_streaming. Default: 5.",
                  false,
                  5
              )
              .boolean(
                  "save_images",
                  "Save each captured frame as a PNG file under the plugin data directory 'captures/' folder and return its file path. Pixels never enter the conversation. Default: true.",
                  false,
                  true
              )
              .build();

    auto        p      = co_await agentxx::plugin::toolPromptOfAsync(ctx, "agentxx_screen_capture");
    std::string depict = p.depict.empty() ? kScreenCaptureDefaultDepict : p.depict;

    co_await agentxx::plugin::toolAsync(
        ctx,
        ref,
        "agentxx_screen_capture",
        depict,
        schema,
        agentxx::plugin::onWorkerAsync([](ScreenCapturePluginCtx& c, std::string_view args_json)
            -> agentxx::plugin::ToolResult {
            agentxx::plugin::ArgReader args(args_json);
            if (!args.ok()) {
                throw std::runtime_error(args.errorMessage());
            }

            ScreenCaptureHolder& capture    = *c.holder;
            std::string          command    = args.value("command", std::string{});
            bool                 saveImages = args.value("save_images", true);
            int64_t              idx        = args.value("screen_index", int64_t{-1});
            int64_t              fr         = args.value("frame_rate", int64_t{5});

            if (command.empty()) {
                command = (idx >= 0) ? "capture_screen" : "capture_all";
            }

            if (command == "capture_all") {
                auto frames = capture.capture_.captureAllScreens();
                return framesResult(c, frames, saveImages);
            }

            if (command == "capture_screen") {
                int  target = (idx >= 0) ? static_cast<int>(idx) : 0;
                auto frame  = capture.capture_.captureScreen(target);
                if (frame.pixelData.empty()) {
                    return agentxx::plugin::ToolResult::fail(
                        "capture_screen failed: invalid screen index or capture error"
                    );
                }
                std::vector<agentxx_screen_capture_plugin::ScreenFrame> frames;
                frames.push_back(std::move(frame));
                return framesResult(c, frames, saveImages);
            }

            if (command == "capture_mouse") {
                auto frame = capture.capture_.captureMouseScreen();
                if (frame.pixelData.empty()) {
                    return agentxx::plugin::ToolResult::fail("capture_mouse failed");
                }
                std::vector<agentxx_screen_capture_plugin::ScreenFrame> frames;
                frames.push_back(std::move(frame));
                return framesResult(c, frames, saveImages);
            }

            if (command == "get_screen_count") {
                utilxx_base::Json j = utilxx_base::Json::object();
                j["ok"]             = true;
                j["count"]          = capture.capture_.getScreenCount();
                return agentxx::plugin::ToolResult::ok(j.dump());
            }

            if (command == "start_streaming") {
                int               rate      = std::clamp(static_cast<int>(fr), 1, 30);
                bool              ok        = capture.startStreaming(rate);
                bool              streaming = capture.capture_.isStreaming();
                utilxx_base::Json j         = utilxx_base::Json::object();
                j["ok"]                     = ok;
                j["streaming"]              = streaming;
                j["frame_rate"]             = rate;
                return agentxx::plugin::ToolResult::ok(j.dump());
            }

            if (command == "stop_streaming") {
                capture.stopStreaming();
                utilxx_base::Json j = utilxx_base::Json::object();
                j["ok"]             = true;
                j["streaming"]      = false;
                return agentxx::plugin::ToolResult::ok(j.dump());
            }

            return agentxx::plugin::ToolResult::fail(
                "unknown command: use capture_all / capture_screen / capture_mouse / "
                "get_screen_count / start_streaming / stop_streaming"
            );
        }),
        0,
        AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY
    );
}

} // namespace agentxx_screen_capture_plugin

/// ==================== 生命周期 (create 只构造, start 进程级, mount 注册, stop 撤销) ====================

static void screenCaptureAgentStart( 
    ScreenCapturePluginCtx&       ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    ctx.holder      = std::make_unique<ScreenCaptureHolder>();
    ctx.holder->ctx = &ctx;

    // 主程序配置要问 io 线程: 交给协程等 (插件执行线程上不等), 完事后再放行 start
    auto later = pluginxx::finishLater(notify);
    if (!later.active()) {
        return;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        // 主程序没有 tasks 表 (旧版): 不能 spawn, 跳过取配置直接放行
        later.ok();
        later.provider();
        return;
    }
    ctx.spawn([later](ScreenCapturePluginCtx& c, pluginxx::OpCtl&) -> asio::awaitable<void> {
        // 截图写入磁盘目录: 插件自己的数据目录下的 captures/ (主程序加载时就建好目录)
        // 空 = 没有数据目录 (不写入磁盘), 截图结果只给元数据
        const std::string dataDir = co_await c.dataDirAsync();
        if (!dataDir.empty()) {
            namespace fs              = std::filesystem;
            fs::path        targetDir = fs::path(dataDir) / "captures";
            std::error_code ec;
            fs::create_directories(targetDir, ec);
            if (!ec) {
                c.captures_dir = targetDir.string();
            }
        }
        later.ok();
        co_return;
    });
    later.provider();
    return;
}

static void* screenCaptureAgentMount(
    ScreenCapturePluginCtx&            ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    err
) {
    if (!ctx.iface.tools || !ctx.iface.tools->register_tool) {
        agentxx::plugin::PluginString::set(ctx.host, err, "tools iface unavailable");
        return nullptr;
    }
    if (!notify) {
        agentxx::plugin::PluginString::set(ctx.host, err, "screen_capture mount: notify required");
        return nullptr;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        agentxx::plugin::PluginString::set(
            ctx.host,
            err,
            "screen_capture mount: host has no pluginxx.tasks (spawn unavailable)"
        );
        return nullptr;
    }
    auto later = agentxx::plugin::finishLater(notify);
    // 工具注册交给协程: schema/提示词读取与注册逐条 co_await, 全部生效后再放行挂载
    const agentxx::plugin::AgentRef agentRef(*spec);
    ctx.spawn(
        [later, agentRef](ScreenCapturePluginCtx& c, agentxx::plugin::OpCtl&) -> asio::awaitable<void> {
            try {
                co_await registerScreenCaptureTool(c, agentRef);
                later.ok();
            } catch (const std::exception& e) {
                later.failed(e.what());
            }
            co_return;
        }
    );
    return later.provider();
}

static void screenCaptureAgentUnmount( 
    ScreenCapturePluginCtx&,
    void*,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

/// stop: 本插件不持有自管线程/定时器, 只上报完成 (主程序负责撤销注册)
static void screenCaptureAgentStop(
    ScreenCapturePluginCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

AGENTXX_AGENT_PLUGIN_EXPORT(
    ScreenCapturePluginCtx,
    "agentxx_screen_capture",
    "1.0.0",
    "Screen capture and streaming on Windows (DXGI Desktop Duplication with GDI fallback)",
    screenCaptureAgentStart,
    screenCaptureAgentStop,
    screenCaptureAgentMount,
    screenCaptureAgentUnmount
);
