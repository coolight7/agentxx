#include "agentxx-test/plugin/test_screen_capture.h"
#include "agentxx/agent/context.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/util/tool_result.h"
#include "utilxx_base/json.h"
#include <asio/use_awaitable.hpp>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_sc_passed = 0;
int g_sc_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_sc_passed
#define XX_TEST_FAILED g_sc_failed

namespace agentxx {
namespace test {

#if XX_IS_WIN_D

namespace {

/// 定位 agentxx_screen_capture 插件目录
static std::string findScreenCapturePluginPath() {
    std::error_code                    ec;
    std::vector<std::filesystem::path> candidates;
    candidates.push_back(std::filesystem::current_path(ec) / "plugins" / "agentxx_screen_capture");
    wchar_t buf[4096];
    DWORD   n = ::GetModuleFileNameW(nullptr, buf, 4096);
    if (n > 0 && n < 4096) {
        int len = ::WideCharToMultiByte(
            CP_UTF8,
            0,
            buf,
            static_cast<int>(n),
            nullptr,
            0,
            nullptr,
            nullptr
        );
        if (len > 0) {
            std::string exe(static_cast<size_t>(len), '\0');
            ::WideCharToMultiByte(
                CP_UTF8,
                0,
                buf,
                static_cast<int>(n),
                exe.data(),
                len,
                nullptr,
                nullptr
            );
            candidates.push_back(
                std::filesystem::path(exe).parent_path() / "plugins" / "agentxx_screen_capture"
            );
        }
    }
    for (const auto& c : candidates) {
        if (std::filesystem::is_directory(c, ec)) {
            return c.string();
        }
    }
    return "plugins/agentxx_screen_capture"; // 让加载失败暴露日志
}

/// 定位 agentxx_computer_use 插件目录 (依赖 agentxx_screen_capture)
static std::string findComputerUsePluginPath() {
    std::error_code                    ec;
    std::vector<std::filesystem::path> candidates;
    candidates.push_back(std::filesystem::current_path(ec) / "plugins" / "agentxx_computer_use");
    wchar_t buf[4096];
    DWORD   n = ::GetModuleFileNameW(nullptr, buf, 4096);
    if (n > 0 && n < 4096) {
        int len = ::WideCharToMultiByte(
            CP_UTF8,
            0,
            buf,
            static_cast<int>(n),
            nullptr,
            0,
            nullptr,
            nullptr
        );
        if (len > 0) {
            std::string exe(static_cast<size_t>(len), '\0');
            ::WideCharToMultiByte(
                CP_UTF8,
                0,
                buf,
                static_cast<int>(n),
                exe.data(),
                len,
                nullptr,
                nullptr
            );
            candidates.push_back(
                std::filesystem::path(exe).parent_path() / "plugins" / "agentxx_computer_use"
            );
        }
    }
    for (const auto& c : candidates) {
        if (std::filesystem::is_directory(c, ec)) {
            return c.string();
        }
    }
    return "plugins/agentxx_computer_use"; // 让加载失败暴露日志
}

} // namespace

#endif // XX_IS_WIN_D

asio::awaitable<agentxx::test::TestResult>
    run_screen_capture_tests(std::weak_ptr<agentxx::agent::AgentContext> /*agentContext*/) {
    g_sc_passed = 0;
    g_sc_failed = 0;

#if XX_IS_WIN_D
    // ---- 1. 构造 AgentContext ----
    auto ctx                     = std::make_shared<agentxx::agent::AgentContext>();
    ctx->agentConfig             = std::make_shared<agentxx::agent::AgentConfig>();
    ctx->middlewareHandleContext = std::make_shared<agentxx::middleware::MiddlewareContext>();
    ctx->toolRegistry            = std::make_shared<agentxx::plugin::ToolRegistry>();
    ctx->pluginManager           = std::make_shared<agentxx::plugin::PluginManager>(ctx);
    ctx->pluginManager->setIoExecutor(co_await asio::this_coro::executor);

    // dataDir: 插件 entry 经 get_config 读取, 创建 {dataDir}/captures 作为
    // 截图 PNG 写入磁盘目录 (save_images=true 时 image_path 指向此目录)。
    // 唯一化目录名避免多进程/多次运行互相干扰。
    const auto tmpDataDir
        = std::filesystem::temp_directory_path()
          / ("agentxx_test_screen_capture_"
             + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code fsEc;
    std::filesystem::remove_all(tmpDataDir, fsEc);
    std::filesystem::create_directories(tmpDataDir, fsEc);
    ctx->agentConfig->dataDir = tmpDataDir.string();

    // ---- 2. 加载 agentxx_screen_capture 插件 (独立) ----
    auto path = findScreenCapturePluginPath();
    XX_TEST_EXPECT_TRUE(path.find("agentxx_screen_capture") != std::string::npos);
    auto inst = co_await ctx->pluginManager->loadPluginAsync(path);
    XX_TEST_EXPECT_TRUE(inst != nullptr);
    if (!inst) {
        co_return TestResult{g_sc_passed, g_sc_failed};
    }
    XX_TEST_EXPECT_EQ(inst->name, "agentxx_screen_capture");
    // 工具注册在挂载回调里做 (一插件加载多 agent 挂载): 加载后必须挂载本 agent
    ctx->pluginMount = co_await ctx->pluginManager->mountAgentAsync(ctx);
    XX_TEST_EXPECT_TRUE(ctx->pluginMount != nullptr);
    XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("agentxx_screen_capture"));
    XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("agentxx_get_screen_frames"));
    // 独立插件不注册 ui_control 工具 (已从 computer_use 拆分)
    XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("agentxx_ui_control_keyboard_mouse"));

    // 截图工具调用: 成败看状态, 失败时正文只是错误内容
    // (不再是 `{"ok":false,"error":...}` 这样的 JSON —— 那种包装会让调用方只想看文本)
    // 无桌面会话/无法捕获时按失败状态走, 不强行解析 JSON
    auto callCapture
        = [ctx](utilxx_base::Json args) -> asio::awaitable<agentxx::util::ToolResult> {
        auto tool = ctx->toolRegistry->find("agentxx_screen_capture");
        XX_TEST_EXPECT_TRUE(tool != nullptr);
        if (!tool) {
            co_return agentxx::util::ToolResult::fail("agentxx_screen_capture not registered");
        }
        co_return co_await tool->execute_async(args);
    };

    // ---- 3. get_screen_count ----
    int screenCount = 0;
    {
        const auto r
            = co_await callCapture(utilxx_base::Json{{"command", "get_screen_count"}});
        XX_TEST_EXPECT_TRUE(r.status == agentxx::util::ToolStatus::Ok);
        if (r.status == agentxx::util::ToolStatus::Ok) {
            auto j = utilxx_base::Json::parse(r.text);
            XX_TEST_EXPECT_EQ(j["ok"].get<bool>(), true);
            screenCount = j["count"].get<int>();
            XX_TEST_EXPECT_TRUE(screenCount > 0);
        } else {
            std::cerr << "[screen_capture] get_screen_count failed: " << r.text << std::endl;
        }
    }

    // ---- 4. capture_all (元信息, 不写入磁盘图片) ----
    {
        const auto r = co_await callCapture(utilxx_base::Json{
            {"command",     "capture_all"},
            {"save_images", false        },
        });
        if (r.status != agentxx::util::ToolStatus::Ok) {
            // 环境抓不到画面 (无桌面会话等): 终态失败, 正文给原因
            XX_TEST_EXPECT_TRUE(r.text.find("capture") != std::string::npos);
        } else {
            auto j = utilxx_base::Json::parse(r.text);
            XX_TEST_EXPECT_EQ(j["ok"].get<bool>(), true);
            XX_TEST_EXPECT_TRUE(j["frames"].size() > 0);
            const auto& f0 = j["frames"][0];
            XX_TEST_EXPECT_TRUE(f0["width"].get<int>() > 0);
            XX_TEST_EXPECT_TRUE(f0["height"].get<int>() > 0);
            // save_images=false: 不写入磁盘, 无 image_path; 像素也永不进消息
            XX_TEST_EXPECT_FALSE(f0.contains("image_path"));
            XX_TEST_EXPECT_FALSE(f0.contains("pixels_base64"));
        }
    }

    // ---- 5. 默认不传 command (默认 capture_all) + save_images 写入磁盘 PNG ----
    {
        const auto r = co_await callCapture(utilxx_base::Json{{"save_images", true}});
        if (r.status != agentxx::util::ToolStatus::Ok) {
            XX_TEST_EXPECT_TRUE(r.text.find("capture") != std::string::npos);
        } else {
            auto j = utilxx_base::Json::parse(r.text);
            XX_TEST_EXPECT_EQ(j["ok"].get<bool>(), true);
            XX_TEST_EXPECT_EQ(j["frames"].size(), static_cast<size_t>(screenCount));
            for (size_t i = 0; i < j["frames"].size(); ++i) {
                const auto& f = j["frames"][i];
                XX_TEST_EXPECT_TRUE(f["width"].get<int>() > 0);
                XX_TEST_EXPECT_TRUE(f["height"].get<int>() > 0);
                // 新约定: 捕获像素经 WIC 编码 PNG 写入到 {dataDir}/captures/,
                // 结果仅含元信息 + 文件路径 (pixel_bytes 为原始像素字节数),
                // 像素数据永不进入会话消息
                XX_TEST_EXPECT_TRUE(f["pixel_bytes"].get<int64_t>() > 0);
                XX_TEST_EXPECT_FALSE(f.contains("pixels_base64"));
                XX_TEST_EXPECT_TRUE(f.contains("image_path"));
                if (f.contains("image_path")) {
                    auto imgPath = f["image_path"].get<std::string>();
                    XX_TEST_EXPECT_TRUE(std::filesystem::exists(imgPath));
                    XX_TEST_EXPECT_TRUE(std::filesystem::file_size(imgPath) > 0);
                }
            }
        }
    }

    // ---- 6. capture_screen (指定屏幕下标 0) ----
    {
        const auto r = co_await callCapture(utilxx_base::Json{
            {"command",      "capture_screen"},
            {"screen_index", 0               },
            {"save_images",  false           },
        });
        if (r.status != agentxx::util::ToolStatus::Ok) {
            // 部分环境拿不到指定屏幕的画面: 终态失败, 正文写原因
            XX_TEST_EXPECT_TRUE(r.text.find("capture_screen failed") != std::string::npos);
        } else {
            auto j = utilxx_base::Json::parse(r.text);
            XX_TEST_EXPECT_EQ(j["ok"].get<bool>(), true);
            XX_TEST_EXPECT_EQ(j["frames"].size(), 1u);
            const auto& f0 = j["frames"][0];
            XX_TEST_EXPECT_EQ(f0["screen_index"].get<int>(), 0);
            XX_TEST_EXPECT_TRUE(f0["width"].get<int>() > 0);
            XX_TEST_EXPECT_TRUE(f0["height"].get<int>() > 0);
        }
    }

    // ---- 7. capture_screen (越界屏幕下标): 终态失败 + 可读原因 ----
    {
        const auto r = co_await callCapture(utilxx_base::Json{
            {"command",      "capture_screen"},
            {"screen_index", 99999           }
        });
        XX_TEST_EXPECT_TRUE(r.status == agentxx::util::ToolStatus::Failed);
        XX_TEST_EXPECT_TRUE(r.text.find("capture_screen failed") != std::string::npos);
    }

    // ---- 8. agentxx_computer_use 依赖验证: 缺依赖时加载失败 ----
    {
        auto cuPath = findComputerUsePluginPath();
        XX_TEST_EXPECT_TRUE(cuPath.find("agentxx_computer_use") != std::string::npos);
        // 当前已加载 screen_capture, 依赖满足, 应加载成功 (依赖检查通过)
        auto cuInst = co_await ctx->pluginManager->loadPluginAsync(cuPath);
        XX_TEST_EXPECT_TRUE(cuInst != nullptr);
        if (cuInst) {
            XX_TEST_EXPECT_EQ(cuInst->name, "agentxx_computer_use");
            // 新加载的插件同样要靠挂载才会注册工具
            ctx->pluginMount = co_await ctx->pluginManager->mountAgentAsync(ctx);
            XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("agentxx_ui_control_keyboard_mouse"));
            // 参数 schema 必须与实际入参一致: 顶层是 `commands` 数组 (不是 `actions`),
            // action 枚举与 ui_control.cpp 的处理表逐项相同
            utilxx_base::Json schema;
            bool              hasSchema
                = ctx->toolRegistry->parametersOf("agentxx_ui_control_keyboard_mouse", schema);
            XX_TEST_EXPECT_TRUE(hasSchema);
            if (hasSchema) {
                const std::vector<std::string> expectedActions = {
                    "mouse_move",
                    "mouse_click",
                    "mouse_double_click",
                    "mouse_scroll",
                    "mouse_drag",
                    "key_press",
                    "key_down",
                    "key_up",
                    "key_combo",
                    "key_type",
                    "wait",
                    "get_cursor_pos",
                    "get_screen_size",
                };
                XX_TEST_EXPECT_TRUE(schema.is_object());
                XX_TEST_EXPECT_FALSE(schema.contains("actions"));
                const auto& props = schema["properties"];
                XX_TEST_EXPECT_TRUE(props.is_object());
                XX_TEST_EXPECT_TRUE(props.contains("commands"));
                XX_TEST_EXPECT_TRUE(props.contains("interval_ms"));
                XX_TEST_EXPECT_EQ(
                    schema["required"].get<std::vector<std::string>>(),
                    std::vector<std::string>{"commands"}
                );
                const auto& commands = props["commands"];
                XX_TEST_EXPECT_EQ(commands["type"].get<std::string>(), std::string{"array"});
                const auto& items = commands["items"];
                XX_TEST_EXPECT_TRUE(items.is_object());
                XX_TEST_EXPECT_EQ(
                    items["required"].get<std::vector<std::string>>(),
                    std::vector<std::string>{"action"}
                );
                const auto& action = items["properties"]["action"];
                XX_TEST_EXPECT_EQ(
                    action["enum"].get<std::vector<std::string>>(),
                    expectedActions
                );
                // 其余字段都是执行体读的参数名 (旧的 clicks / amount / delay_ms 已删除)
                for (const char* name : {"x",
                                         "y",
                                         "x1",
                                         "y1",
                                         "x2",
                                         "y2",
                                         "delta",
                                         "key",
                                         "keys",
                                         "text",
                                         "button",
                                         "ms",
                                         "durationMs"}) {
                    XX_TEST_EXPECT_TRUE(items["properties"].contains(name));
                }
                XX_TEST_EXPECT_FALSE(items["properties"].contains("clicks"));
                XX_TEST_EXPECT_FALSE(items["properties"].contains("amount"));
                XX_TEST_EXPECT_FALSE(items["properties"].contains("delay_ms"));
            }
        }
        // 卸载 screen_capture 时级联卸载依赖它的 computer_use (依赖方先卸载)
        co_await ctx->pluginManager->unloadAsync("agentxx_screen_capture");
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("agentxx_screen_capture"));
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("agentxx_get_screen_frames"));
        XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("agentxx_ui_control_keyboard_mouse"));
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_screen_capture") == nullptr);
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find("agentxx_computer_use") == nullptr);
    }

    // 清理临时 dataDir (上方已断言截图 PNG 存在)
    std::filesystem::remove_all(tmpDataDir, fsEc);
#else
    TEST_SKIP << "agentxx_screen_capture (screen_capture) 仅支持 Windows 平台" << std::endl;
#endif

    co_return TestResult{g_sc_passed, g_sc_failed};
}

} // namespace test
} // namespace agentxx
