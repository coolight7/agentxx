/// test_plugin_resources —— 插件会话资源扩展测试 (plugin_api v8)
///
/// 覆盖:
/// - 清单资源段解析: plugin.yaml 的 skill / memory / mcp 段, 相对路径解析
/// - 主配置 yaml 优先: skill / memory / mcp 冲突时拒绝
/// - 运行时注册: vtable register/unregister_skill_dir 与 get_own_resources
///   快照, 以及 MCP 注册 / 冲突 / 幂等注销
/// - 声明式资源: entry 成功后应用 → 中间件列表 / componentInfo / 所有权快照;
///   disable 移除生效状态但留下记录 → enable 恢复; 卸载全部清除
/// - 加载失败 → 声明资源不生效 ("失败不生效"语义)
#include "agentxx-test/plugin/test_plugin_resources.h"
#include "agentxx-test/fixtures/plugin_thread_fixture.h"
#include "agentxx-test/fixtures/table_op.h"

#include "agentxx/agent/prompt_sources.h"
#include "agentxx/agent/resource_applier.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/middlewares/memory_file.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/skill.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/plugin_framework.h"
#include "agentxx/plugin/plugin_interfaces.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/plugin_sides.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_res_passed = 0;
int g_res_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_res_passed
#define XX_TEST_FAILED g_res_failed

namespace agentxx {
namespace test {

/// 定位示例插件库目录 (与 test_plugins 同策略: exe 同目录优先, cwd 回退)
static std::string findExamplePluginDir() {
    namespace fs = std::filesystem;
    std::error_code       ec;
    std::vector<fs::path> candidates;
    if (auto exeDir = executableDir()) {
        candidates.push_back(*exeDir / "plugins" / "example_plugin");
    }
    candidates.push_back(fs::current_path(ec) / "plugins" / "example_plugin");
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
    return {};
}

static bool writeTextFile(const std::filesystem::path& p, std::string_view content) {
    std::error_code ec;
    auto            parent = p.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) {
        return false;
    }
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    return static_cast<bool>(f);
}

/// 拷贝示例插件动态库到目标文件 (返回是否成功)
/// - 目标名按 Linux 习惯书写 (.so), 与 manifest entry 一致; Windows/macOS 下
///   按平台修正扩展名 (.dll/.dylib), 与 lib 端 resolvePluginEntryPath 的
///   入口按平台改写文件名的结果保持一致, 否则 Windows 下按 .dll 查找会因文件不存在而
///   LoadLibrary 报 error 126
static bool copyExampleLib(const std::filesystem::path& target) {
    namespace fs       = std::filesystem;
    auto            ex = findExamplePluginDir();
    std::error_code ec;
    if (ex.empty()) {
        return false;
    }
    // 按平台改写后的目标扩展名 (manifest 按 Linux 书写, 见 resolvePluginEntryPath)
    auto dst = target.string();
#if XX_IS_WIN_D
    if (dst.ends_with(".so")) {
        dst.replace(dst.size() - 3, 3, ".dll");
    }
#elif XX_IS_MACOS_D
    if (dst.ends_with(".so")) {
        dst.replace(dst.size() - 3, 3, ".dylib");
    }
#endif
    for (fs::directory_iterator it(ex, ec), end; it != end; it.increment(ec)) {
        auto ext = it->path().extension().string();
        if (ext == ".so" || ext == ".dll" || ext == ".dylib") {
            fs::copy_file(it->path(), dst, fs::copy_options::overwrite_existing, ec);
            return !ec;
        }
    }
    return false;
}

static asio::awaitable<void> sleepMs(int ms) {
    auto timer
        = asio::steady_timer(co_await asio::this_coro::executor, std::chrono::milliseconds{ms});
    co_await timer.async_wait(asio::use_awaitable);
}

static bool contains(const std::vector<std::string>& v, const std::string& s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}

asio::awaitable<TestResult> run_plugin_resource_tests() {
    namespace fs = std::filesystem;
    g_res_passed = 0;
    g_res_failed = 0;

    // ---- 环境准备: 最小 AgentContext + 中间件 + 资源应用器 (io 线程) ----
    auto ctx                     = std::make_shared<agentxx::agent::AgentContext>();
    ctx->agentConfig             = std::make_shared<agentxx::agent::AgentConfig>();
    ctx->middlewareHandleContext = std::make_shared<agentxx::middleware::MiddlewareContext>();
    ctx->bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
    ctx->toolRegistry  = std::make_shared<agentxx::plugin::ToolRegistry>();
    ctx->pluginManager = std::make_shared<agentxx::plugin::PluginManager>(ctx);
    ctx->pluginManager->setIoExecutor(co_await asio::this_coro::executor);
    // 生产同款线程模型: 插件代码跑在插件执行线程上, 阻塞工具与 dlopen 走工作池
    agentxx::test::PluginThreadFixture threads;
    XX_TEST_EXPECT_TRUE(threads.start("agentxx-test-resources"));
    threads.attach(*ctx->pluginManager);
    // 建立挂载: 之后加载的插件挂到本 agent (运行期新加载的自动挂上)
    ctx->pluginMount = co_await ctx->pluginManager->mountAgentAsync(ctx);

    auto skillMw = std::make_shared<agentxx::middleware::SkillMiddlewareHandle>(
        std::vector<std::string>{},
        ctx
    );
    auto memMw = std::make_shared<agentxx::middleware::MemoryFileMiddlewareHandle>(
        std::vector<std::string>{},
        ctx
    );
    // 不挂 handles 栈: 本测试直接断言中间件内部列表与所有权快照, 无需参与轮次
    auto applier = std::make_shared<agentxx::agent::AgentResourceApplier>(
        ctx,
        co_await asio::this_coro::executor,
        skillMw,
        memMw
    );
    ctx->resourceApplier = applier;

    // 临时工作目录 (进程内唯一; 结束时清理)
    // 注: 先 weakly_canonical 解析软链 (macOS /var -> /private/var),
    //     否则与资源应用器 (内部 canonical) 记录的所有权路径不一致
    auto tmpRoot
        = fs::temp_directory_path()
          / ("agentxx_res_test_"
             + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    tmpRoot = fs::weakly_canonical(tmpRoot, ec);
    fs::remove_all(tmpRoot, ec);
    fs::create_directories(tmpRoot, ec);

    /// 实例名由插件 get_info 决定 (manifest name 仅用于依赖检查/排序)
    const std::string ownerName = "example_plugin";

    // ================= 清单资源段解析 =================
    TEST_INFO << "manifest resources parsing" << std::endl;
    {
        auto dir = tmpRoot / "manifest_ok";
        fs::create_directories(dir / "skills", ec);
        writeTextFile(dir / "notes.md", "x");
        writeTextFile(
            dir / "plugin.yaml",
            R"yaml(name: mres
entry: libmres.so
depends:
resources:
  - type: skill
    path: skills
  - type: memory
    path: notes.md
  - type: mcp
    args:
      namespace: mt
      url: https://a.example.com/sse
      timeout: 7
interfaces:
  require:
    - agentxx.agent.core
    - agentxx.client.panel
  optional:
    - agentxx.client.toast
)yaml"
        );
        std::string                      name, entry;
        std::vector<std::string>         depends, optDepends;
        plugin::PluginManifestResources  res;
        plugin::PluginManifestInterfaces interfaces;
        XX_TEST_EXPECT_TRUE(
            plugin::parsePluginManifest(dir, name, entry, depends, optDepends, &res, &interfaces)
        );
        XX_TEST_EXPECT_EQ(name, "mres");
        // 条目按书写顺序保留; path 已按插件目录解析为绝对路径, 其余字段进 argsJson
        XX_TEST_EXPECT_TRUE(res.entries.size() == 3);
        if (res.entries.size() == 3) {
            XX_TEST_EXPECT_EQ(res.entries[0].type, std::string{"skill"});
            XX_TEST_EXPECT_EQ(res.entries[0].path, (dir / "skills").lexically_normal().string());
            XX_TEST_EXPECT_TRUE(res.entries[0].argsJson.empty());
            XX_TEST_EXPECT_EQ(res.entries[1].type, std::string{"memory"});
            XX_TEST_EXPECT_EQ(res.entries[1].path, (dir / "notes.md").lexically_normal().string());
            XX_TEST_EXPECT_EQ(res.entries[2].type, std::string{"mcp"});
            XX_TEST_EXPECT_TRUE(res.entries[2].path.empty());
            XX_TEST_EXPECT_TRUE(
                res.entries[2].argsJson.find("\"namespace\":\"mt\"") != std::string::npos
            );
            XX_TEST_EXPECT_TRUE(
                res.entries[2].argsJson.find("https://a.example.com/sse") != std::string::npos
            );
            XX_TEST_EXPECT_TRUE(res.entries[2].argsJson.find("\"timeout\":7") != std::string::npos);
        }

        // ---- 兼容旧写法: 顶层 skill/memory/mcp 段统一成同 type 条目 ----
        {
            auto legacyDir = tmpRoot / "manifest_legacy";
            fs::create_directories(legacyDir / "skills", ec);
            writeTextFile(legacyDir / "notes.md", "x");
            writeTextFile(
                legacyDir / "plugin.yaml",
                R"yaml(name: mlegacy
entry: libmlegacy.so
skill:
  - skills
memory:
  - notes.md
mcp:
  - namespace: lt
    url: https://b.example.com/sse
    timeout: 3
)yaml"
            );
            std::string                     lname, lentry;
            std::vector<std::string>        ldep, lopt;
            plugin::PluginManifestResources lres;
            XX_TEST_EXPECT_TRUE(
                plugin::parsePluginManifest(legacyDir, lname, lentry, ldep, lopt, &lres, nullptr)
            );
            XX_TEST_EXPECT_TRUE(lres.entries.size() == 3);
            if (lres.entries.size() == 3) {
                XX_TEST_EXPECT_EQ(lres.entries[0].type, std::string{"skill"});
                XX_TEST_EXPECT_EQ(
                    lres.entries[1].type,
                    std::string{"memory"}
                );
                XX_TEST_EXPECT_EQ(lres.entries[2].type, std::string{"mcp"});
                XX_TEST_EXPECT_TRUE(
                    lres.entries[2].argsJson.find("\"namespace\":\"lt\"") != std::string::npos
                );
                XX_TEST_EXPECT_TRUE(
                    lres.entries[2].argsJson.find("\"timeout\":3") != std::string::npos
                );
            }
        }
        // ---- 接口声明段解析 (接口协商; 见
        //      [plugin_interfaces.h](/agent/lib/include/agentxx/plugin/plugin_interfaces.h)) ----
        XX_TEST_EXPECT_TRUE(interfaces.require.size() == 2);
        XX_TEST_EXPECT_TRUE(contains(interfaces.require, "agentxx.agent.core"));
        XX_TEST_EXPECT_TRUE(contains(interfaces.require, "agentxx.client.panel"));
        XX_TEST_EXPECT_TRUE(interfaces.optional.size() == 1);
        if (interfaces.optional.size() == 1) {
            XX_TEST_EXPECT_EQ(interfaces.optional[0], std::string{"agentxx.client.toast"});
        }

        // ---- 前缀归属: agentxx.agent.* 仅 agent 侧关心, agentxx.client.* 仅 client 侧 ----
        XX_TEST_EXPECT_TRUE(plugin::sideCaresAboutInterface("agentxx.agent.core", true));
        XX_TEST_EXPECT_FALSE(plugin::sideCaresAboutInterface("agentxx.agent.core", false));
        XX_TEST_EXPECT_TRUE(plugin::sideCaresAboutInterface("agentxx.client.panel", false));
        XX_TEST_EXPECT_FALSE(plugin::sideCaresAboutInterface("agentxx.client.panel", true));
        XX_TEST_EXPECT_TRUE(plugin::sideCaresAboutInterface("vendor.custom", true));
        XX_TEST_EXPECT_TRUE(plugin::sideCaresAboutInterface("vendor.custom", false));

        // ---- 主程序支持集限制 (client 角度; v4 起主程序接口集为名字集合,
        //      位图映射已移除 —— 直接构造支持集) ----
        {
            plugin::InterfaceSet hostIf;
            hostIf.insert("agentxx.client.panel");
            hostIf.insert("agentxx.client.command");
            XX_TEST_EXPECT_TRUE(hostIf.contains("agentxx.client.panel"));
            XX_TEST_EXPECT_TRUE(hostIf.contains("agentxx.client.command"));
            XX_TEST_EXPECT_FALSE(hostIf.contains("agentxx.client.toast"));

            // 满足场景: require 中 agentxx.agent.* 被忽略 (client 角度), agentxx.client.panel
            // 受支持 → satisfied; 可选 agentxx.client.toast 缺失仅进 missingOptional
            auto r1 = plugin::checkInterfacesForSide(interfaces, hostIf, false);
            XX_TEST_EXPECT_TRUE(r1.satisfied);
            XX_TEST_EXPECT_TRUE(r1.missingRequired.empty());
            XX_TEST_EXPECT_TRUE(r1.missingOptional.size() == 1);
            XX_TEST_EXPECT_TRUE(r1.missingOptional[0] == "agentxx.client.toast");

            // 不满足场景: require 声明主程序不支持的接口 → 列出全部缺失项
            plugin::PluginManifestInterfaces unsat;
            unsat.require.push_back("agentxx.client.info_section"); // caps 未含
            unsat.require.push_back("vendor.custom");
            auto r1b = plugin::checkInterfacesForSide(unsat, hostIf, false);
            XX_TEST_EXPECT_TRUE(!r1b.satisfied);
            XX_TEST_EXPECT_TRUE(r1b.missingRequired.size() == 2);
            XX_TEST_EXPECT_TRUE(contains(r1b.missingRequired, "agentxx.client.info_section"));
            XX_TEST_EXPECT_TRUE(contains(r1b.missingRequired, "vendor.custom"));

            // agent 角度: agentxx.client.* 全部被忽略, agentxx.agent.core 受支持 → 满足
            // (agent 主程序支持集 = {agentxx.agent.core}, 见接口协商设计)
            plugin::InterfaceSet agentHostIf;
            agentHostIf.insert("agentxx.agent.core");
            auto r2 = plugin::checkInterfacesForSide(interfaces, agentHostIf, true);
            XX_TEST_EXPECT_TRUE(r2.satisfied && r2.missingRequired.empty());
            // vendor 前缀: 双方都检查 (agent 角度同样不满足)
            plugin::PluginManifestInterfaces vendorDecl;
            vendorDecl.require.push_back("vendor.custom");
            auto r3 = plugin::checkInterfacesForSide(vendorDecl, agentHostIf, true);
            XX_TEST_EXPECT_TRUE(!r3.satisfied);
        }

        // ---- 入口符号意图推导 ----
        {
            plugin::PluginManifestInterfaces d;
            d.require = {"agentxx.agent.core"};
            auto s1   = plugin::requiredEntrySides(d.require);
            XX_TEST_EXPECT_TRUE(s1.agentEntry && !s1.clientEntry);
            d.require = {"agentxx.client.panel", "agentxx.client.command"};
            auto s2   = plugin::requiredEntrySides(d.require);
            XX_TEST_EXPECT_TRUE(!s2.agentEntry && s2.clientEntry);
            d.require = {"vendor.x"};
            auto s3   = plugin::requiredEntrySides(d.require);
            XX_TEST_EXPECT_TRUE(s3.agentEntry && s3.clientEntry);
        }

        // ---- 端声明段 (`sides` 列表): 框架解析原文, agentxx 解释成 agent / client / 双端 ----
        {
            auto sidesDir = tmpRoot / "manifest_sides";
            fs::create_directories(sidesDir, ec);
            auto parseSides = [&](const std::string& yaml, plugin::PluginManifestSides& out) {
                writeTextFile(sidesDir / "plugin.yaml", yaml);
                std::string              nm, en;
                std::vector<std::string> dep, opt;
                return plugin::parsePluginManifest(
                    sidesDir,
                    nm,
                    en,
                    dep,
                    opt,
                    nullptr,
                    nullptr,
                    nullptr,
                    nullptr,
                    nullptr,
                    nullptr,
                    &out
                );
            };

            // 列表写法 `[agent, client]`: 两端都声明 (双端插件)
            plugin::PluginManifestSides sides;
            XX_TEST_EXPECT_TRUE(
                parseSides(
                    "name: msides\nentry: libmsides.so\nsides: [agent, client]\n",
                    sides
                )
            );
            XX_TEST_EXPECT_TRUE(sides.names.size() == 2);
            auto dBoth = plugin::parsePluginDeclaredSides(sides, "msides");
            XX_TEST_EXPECT_TRUE(dBoth.declared && dBoth.agent && dBoth.client);

            // 列表名字不区分大小写
            XX_TEST_EXPECT_TRUE(
                parseSides(
                    "name: msides\nentry: libmsides.so\nsides: [Agent, CLIENT]\n",
                    sides
                )
            );
            XX_TEST_EXPECT_TRUE(sides.names.size() == 2);
            auto dList = plugin::parsePluginDeclaredSides(sides, "msides");
            XX_TEST_EXPECT_TRUE(dList.declared && dList.agent && dList.client);

            // 只列 client: 允许 client 侧, 不在 agent 侧加载
            XX_TEST_EXPECT_TRUE(
                parseSides("name: msides\nentry: libmsides.so\nsides: [client]\n", sides)
            );
            auto dClient = plugin::parsePluginDeclaredSides(sides, "msides");
            XX_TEST_EXPECT_TRUE(dClient.declared && !dClient.agent && dClient.client);

            // 不认识的取值 (`both` / `server`): 记警告并忽略, 一项都没认出按未声明处理
            XX_TEST_EXPECT_TRUE(
                parseSides(
                    "name: msides\nentry: libmsides.so\nsides: [both, server]\n",
                    sides
                )
            );
            XX_TEST_EXPECT_TRUE(sides.names.size() == 2);
            auto dUnknown = plugin::parsePluginDeclaredSides(sides, "msides");
            XX_TEST_EXPECT_TRUE(!dUnknown.declared && !dUnknown.agent && !dUnknown.client);

            // 同一列表里混写认识的与不认识的: 只取认识的
            XX_TEST_EXPECT_TRUE(
                parseSides(
                    "name: msides\nentry: libmsides.so\nsides: [server, agent]\n",
                    sides
                )
            );
            auto dMixed = plugin::parsePluginDeclaredSides(sides, "msides");
            XX_TEST_EXPECT_TRUE(dMixed.declared && dMixed.agent && !dMixed.client);

            // 标量写法不是列表: 记警告并忽略, 按未声明处理
            XX_TEST_EXPECT_TRUE(
                parseSides("name: msides\nentry: libmsides.so\nsides: agent\n", sides)
            );
            XX_TEST_EXPECT_TRUE(sides.empty());
            auto dScalar = plugin::parsePluginDeclaredSides(sides, "msides");
            XX_TEST_EXPECT_TRUE(!dScalar.declared && !dScalar.agent && !dScalar.client);

            // 没写 sides: 未声明 (加载时按导出的入口符号判断)
            XX_TEST_EXPECT_TRUE(
                parseSides("name: msides\nentry: libmsides.so\n", sides)
            );
            XX_TEST_EXPECT_TRUE(sides.empty());
            auto dNone = plugin::parsePluginDeclaredSides(sides, "msides");
            XX_TEST_EXPECT_TRUE(!dNone.declared && !dNone.agent && !dNone.client);
        }
    }

    // ================= 主配置 yaml 优先 =================
    TEST_INFO << "main yaml priority on conflicts" << std::endl;
    {
        auto conflictDir = tmpRoot / "yaml_conflict";
        fs::create_directories(conflictDir, ec);
        auto memPath = (tmpRoot / "yaml_mem.md").lexically_normal().string();
        ctx->agentConfig->skillDirPaths.push_back(conflictDir.string());
        ctx->agentConfig->memoryFilePaths.push_back(memPath);

        std::string err;
        XX_TEST_EXPECT_FALSE(applier->addSkillDir("p_conflict", conflictDir.string(), err));
        XX_TEST_EXPECT_FALSE(applier->addMemoryFile("p_conflict", memPath, err));
        auto snap = applier->ownedBy("p_conflict");
        XX_TEST_EXPECT_TRUE(snap.skillDirs.empty() && snap.memoryFiles.empty());

        agentxx::agent::McpServerConfig mc;
        mc.url = "https://yaml.example";
        // 主配置里的命名空间已规范化过 (`agentxx.<名字>`), 冲突判断用全名
        ctx->agentConfig->mcpServerUrls["agentxx.yaml_ns"] = mc;
        XX_TEST_EXPECT_FALSE(applier->addMcpServer("p_conflict", "yaml_ns", mc, err));

        // 还原主配置 (后续测试依赖空配置)
        ctx->agentConfig->skillDirPaths.clear();
        ctx->agentConfig->memoryFilePaths.clear();
        ctx->agentConfig->mcpServerUrls.clear();
    }

    // ================= 运行时注册: agentxx.agent.resources 接口表 + MCP 注册/冲突/注销
    // =================
    TEST_INFO << "runtime registration via agentxx.agent.resources iface + mcp lifecycle"
              << std::endl;
    {
        auto hostDir = tmpRoot / "hostplug";
        fs::create_directories(hostDir, ec);
        XX_TEST_EXPECT_TRUE(copyExampleLib(hostDir / "libtest_host.so"));
        writeTextFile(
            hostDir / "plugin.yaml",
            "name: res_host\nentry: libtest_host.so\ndepends:\n"
        );

        auto inst = co_await ctx->pluginManager->loadPluginAsync(hostDir.string());
        XX_TEST_EXPECT_TRUE(inst != nullptr);
        if (!inst) {
            co_return TestResult{g_res_passed, g_res_failed};
        }
        XX_TEST_EXPECT_EQ(inst->name, ownerName);
        // v2 起 agent 级接口带引用: 用本实例所在管理器的挂载标识造一份
        PluginxxScopeRef scopeRef{};
        scopeRef.struct_size = sizeof(PluginxxScopeRef);
        scopeRef.id          = agentxx::plugin::PluginStringView::from(
            ctx->pluginMount->agentId()
        );
        scopeRef.seq = ctx->pluginMount->mountSeq();
        const auto res3 = agentxx::plugin::AgentInterfaces::query(inst->hostView()).resources;
        XX_TEST_EXPECT_TRUE(res3 != nullptr && res3->register_skill_dir != nullptr);

        // ---- 运行时注册 skill 目录 (冻结后应拒绝: 仅 yaml 与初始化时追加生效) ----
        // 表成员是异步约定: 每个调用都用阻塞形态在同一个栈上等结果
        auto resOk = [&](auto&& start) {
            return agentxx::test::tableOpWait(
                       inst->hostView(),
                       nullptr,
                       nullptr,
                       std::forward<decltype(start)>(start),
                       std::chrono::milliseconds{5000}
                   )
                .ok();
        };
        auto runtimeSkill = tmpRoot / "runtime_skills";
        fs::create_directories(runtimeSkill, ec);
        // 路径文本先落到具名变量: `path.string()` 返回临时串, 取 c_str() 会悬空
        const std::string runtimeSkillText = runtimeSkill.string();
        auto skillSv = agentxx::plugin::PluginStringView::fromCstr(runtimeSkillText.c_str());
        bool rc      = res3
                           && resOk([&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                                  return res3->register_skill_dir(
                                      inst->hostView(),
                                      &scopeRef,
                                      &skillSv,
                                      cb,
                                      ud,
                                      err
                                  );
                              });
        XX_TEST_EXPECT_FALSE(rc); // 初始化后不再接受注册
        XX_TEST_EXPECT_FALSE(contains(skillMw->skillDirPathList(), runtimeSkill.string()));

        // ---- 快照 JSON (get_own_resources) - 运行时 skill 未注册故不含 ----
        std::string ownJson;
        if (res3 && res3->get_own_resources) {
            auto op = agentxx::test::tableOpWait(
                inst->hostView(),
                nullptr,
                nullptr,
                [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return res3->get_own_resources(inst->hostView(), &scopeRef, cb, ud, err);
                },
                std::chrono::milliseconds{5000}
            );
            ownJson.assign(op.text());
        }
        XX_TEST_EXPECT_FALSE(ownJson.empty());
        XX_TEST_EXPECT_TRUE(ownJson.find("runtime_skills") == std::string::npos);

        // ---- 重复注册亦拒绝 (冻结) ----
        rc = res3
                 && resOk([&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        return res3->register_skill_dir(
                            inst->hostView(),
                            &scopeRef,
                            &skillSv,
                            cb,
                            ud,
                            err
                        );
                    });
        XX_TEST_EXPECT_FALSE(rc);

        // ---- 注销亦拒绝 (冻结) ----
        rc = res3
             && resOk([&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return res3->unregister_skill_dir(
                        inst->hostView(),
                        &scopeRef,
                        &skillSv,
                        cb,
                        ud,
                        err
                    );
                });
        XX_TEST_EXPECT_FALSE(rc);
        XX_TEST_EXPECT_FALSE(contains(skillMw->skillDirPathList(), runtimeSkill.string()));
        rc = res3
             && resOk([&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return res3->unregister_skill_dir(
                        inst->hostView(),
                        &scopeRef,
                        &skillSv,
                        cb,
                        ud,
                        err
                    );
                });
        XX_TEST_EXPECT_FALSE(rc);

        // ---- MCP 注册亦拒绝 (冻结) ----
        const char* mcpSpec = R"({"namespace":"t_mcp","url":"http://127.0.0.1:9/sse","timeout":3})";
        auto        mcpSpecSv = agentxx::plugin::PluginStringView::fromCstr(mcpSpec);
        rc = res3
             && resOk([&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return res3->register_mcp_server(
                        inst->hostView(),
                        &scopeRef,
                        &mcpSpecSv,
                        cb,
                        ud,
                        err
                    );
                });
        XX_TEST_EXPECT_FALSE(rc);
        co_await sleepMs(150);
        {
            std::string j2;
            if (res3 && res3->get_own_resources) {
                auto op = agentxx::test::tableOpWait(
                    inst->hostView(),
                    nullptr,
                    nullptr,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        return res3->get_own_resources(inst->hostView(), &scopeRef, cb, ud, err);
                    },
                    std::chrono::milliseconds{5000}
                );
                j2.assign(op.text());
            }
            XX_TEST_EXPECT_FALSE(j2.empty());
            XX_TEST_EXPECT_TRUE(j2.find("t_mcp") == std::string::npos);
        }

        // ---- 主配置命名空间冲突 → 拒绝 (冻结亦拒绝) ----
        agentxx::agent::McpServerConfig ycfg;
        ycfg.url                                            = "https://yaml.example";
        ctx->agentConfig->mcpServerUrls["agentxx.yaml_ns2"] = ycfg;
        const char* specConflict   = R"({"namespace":"yaml_ns2","url":"https://z"})";
        auto        specConflictSv = agentxx::plugin::PluginStringView::fromCstr(specConflict);
        rc = res3
             && resOk([&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return res3->register_mcp_server(
                        inst->hostView(),
                        &scopeRef,
                        &specConflictSv,
                        cb,
                        ud,
                        err
                    );
                });
        XX_TEST_EXPECT_FALSE(rc);

        // ---- 其他 owner 抢注同名命名空间: 因 t_mcp 未注册(冻结)故可成功 ----
        agentxx::agent::McpServerConfig anyCfg;
        anyCfg.url         = "http://127.0.0.1:9";
        anyCfg.toolTimeout = std::chrono::milliseconds{10};
        std::string err;
        XX_TEST_EXPECT_TRUE(applier->addMcpServer("other_owner", "t_mcp", anyCfg, err));
        // 清理 other_owner 的 t_mcp 以免影响后续
        applier->removeMcpServer("other_owner", "t_mcp");

        // ---- 注销亦拒绝 (未注册且冻结) ----
        auto tmcpSv = agentxx::plugin::PluginStringView::fromCstr("t_mcp");
        rc          = res3
                          && resOk([&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                                 return res3->unregister_mcp_server(
                                     inst->hostView(),
                                     &scopeRef,
                                     &tmcpSv,
                                     cb,
                                     ud,
                                     err
                                 );
                             });
        XX_TEST_EXPECT_FALSE(rc);
        auto snapAfter = applier->ownedBy(ownerName);
        XX_TEST_EXPECT_FALSE(contains(snapAfter.mcpNamespaces, "agentxx.t_mcp"));

        co_await ctx->pluginManager->unloadAsync(ownerName);
        XX_TEST_EXPECT_TRUE(ctx->pluginManager->find(ownerName) == nullptr);
    }

    // ================= 声明式资源: 应用/disable-enable/卸载清理 =================
    TEST_INFO << "declarative resources apply/disable/enable/unload" << std::endl;
    {
        auto declDir = tmpRoot / "declplug";
        fs::create_directories(declDir / "skills/hello", ec);
        fs::create_directories(declDir / "assets", ec);
        writeTextFile(
            declDir / "skills/hello/SKILL.md",
            "---\nname: hello-x\ndescription: demo\n---\n# hi\n"
        );
        writeTextFile(declDir / "assets/NOTES.md", "# notes\n");
        XX_TEST_EXPECT_TRUE(copyExampleLib(declDir / "libdecl.so"));
        writeTextFile(
            declDir / "plugin.yaml",
            R"yaml(name: declp
entry: libdecl.so
depends:
skill:
  - skills
memory:
  - assets/NOTES.md
mcp:
  - namespace: t_decl
    url: http://127.0.0.1:9/sse
    timeout: 3
)yaml"
        );

        auto absSkill = (declDir / "skills").lexically_normal().string();
        auto absMem   = (declDir / "assets/NOTES.md").lexically_normal().string();

        auto inst = co_await ctx->pluginManager->loadPluginAsync(declDir.string());
        XX_TEST_EXPECT_TRUE(inst != nullptr);
        if (!inst) {
            co_return TestResult{g_res_passed, g_res_failed};
        }

        // ---- 应用断言: 所有权快照 / 中间件列表 / componentInfo ----
        auto snap = applier->ownedBy(ownerName);
        XX_TEST_EXPECT_TRUE(contains(snap.skillDirs, absSkill));
        XX_TEST_EXPECT_TRUE(contains(snap.memoryFiles, absMem));
        XX_TEST_EXPECT_TRUE(contains(snap.mcpNamespaces, "agentxx.t_decl"));
        XX_TEST_EXPECT_TRUE(contains(skillMw->skillDirPathList(), absSkill));
        XX_TEST_EXPECT_TRUE(contains(memMw->memoryFilePathList(), absMem));
        XX_TEST_EXPECT_TRUE(contains(ctx->appendComponentInfo.skills, absSkill));
        XX_TEST_EXPECT_TRUE(contains(ctx->appendComponentInfo.memoryFiles, absMem));

        // ---- disable: 拆挂载 → 资源与所有权记录一并移除 ----
        // (v2: 资源是挂载级实体; 重新启用时由插件 mount 过程按清单/回调重新声明)
        co_await ctx->pluginManager->disable(ownerName);
        for (int i = 0; i < 200 && !applier->ownedBy(ownerName).skillDirs.empty(); ++i) {
            co_await sleepMs(5); ///< 拆挂载投递到 IO 线程执行 (记录随之移除)
        }
        XX_TEST_EXPECT_FALSE(contains(skillMw->skillDirPathList(), absSkill));
        XX_TEST_EXPECT_FALSE(contains(memMw->memoryFilePathList(), absMem));
        snap = applier->ownedBy(ownerName);
        XX_TEST_EXPECT_TRUE(snap.skillDirs.empty());

        // ---- enable: 重新挂载 → 资源按清单重新生效 ----
        co_await ctx->pluginManager->enable(ownerName);
        for (int i = 0; i < 200 && !contains(skillMw->skillDirPathList(), absSkill); ++i) {
            co_await sleepMs(5);
        }
        XX_TEST_EXPECT_TRUE(contains(skillMw->skillDirPathList(), absSkill));
        XX_TEST_EXPECT_TRUE(contains(memMw->memoryFilePathList(), absMem));

        // ---- unload: 全部清除 (detachAll → removeAllOwned) ----
        auto ok = co_await ctx->pluginManager->unloadAsync(ownerName);
        XX_TEST_EXPECT_TRUE(ok);
        snap = applier->ownedBy(ownerName);
        XX_TEST_EXPECT_TRUE(
            snap.skillDirs.empty() && snap.memoryFiles.empty() && snap.mcpNamespaces.empty()
        );
        XX_TEST_EXPECT_FALSE(contains(skillMw->skillDirPathList(), absSkill));
        XX_TEST_EXPECT_FALSE(contains(memMw->memoryFilePathList(), absMem));
        XX_TEST_EXPECT_FALSE(contains(ctx->appendComponentInfo.skills, absSkill));
        XX_TEST_EXPECT_FALSE(contains(ctx->appendComponentInfo.memoryFiles, absMem));
    }

    // ================= 加载失败 → 声明资源不生效 =================
    TEST_INFO << "load failure keeps declared resources unapplied" << std::endl;
    {
        auto failDir = tmpRoot / "failplug";
        fs::create_directories(failDir / "skills", ec);
        writeTextFile(
            failDir / "plugin.yaml",
            R"yaml(name: failp
entry: libmissing.so
depends:
skill:
  - skills
memory:
  - notes.md
mcp:
  - namespace: t_fail
    url: http://127.0.0.1:9/sse
)yaml"
        );
        auto beforeSkills = skillMw->skillDirPathList();
        auto inst         = co_await ctx->pluginManager->loadPluginAsync(failDir.string());
        XX_TEST_EXPECT_TRUE(inst == nullptr);
        auto snap = applier->ownedBy("failp");
        XX_TEST_EXPECT_TRUE(
            snap.skillDirs.empty() && snap.memoryFiles.empty() && snap.mcpNamespaces.empty()
        );
        XX_TEST_EXPECT_TRUE(skillMw->skillDirPathList() == beforeSkills); // 未被污染
    }

    // ================= 记忆文件过大警告: 不截断, 不改变注入方式 =================
    // 记忆文件每轮整份注入系统提示词, 超出阈值时只告警提示用户精简:
    // 内容照原样注入, 中间件不截断也不换注入方式
    TEST_INFO << "oversize memory file warning" << std::endl;
    {
        const auto limit     = agentxx::middleware::MemoryFileMiddlewareHandle::kOversizeWarnChars;
        auto       bigPath   = tmpRoot / "big_memory.md";
        auto       smallPath = tmpRoot / "small_memory.md";
        const std::string bigContent(limit + 32, 'a');
        writeTextFile(bigPath, bigContent);
        writeTextFile(smallPath, "small memory");

        auto memHandle = std::make_shared<agentxx::middleware::MemoryFileMiddlewareHandle>(
            std::vector<std::string>{bigPath.string(), smallPath.string()},
            ctx
        );

        // 段落文本由来源注册表持有 (不再经 graphData 通道): 刷新一次后按来源取
        const std::string sessionId = "mem_oversize_test";
        XX_TEST_EXPECT_TRUE(ctx->promptSources != nullptr);
        agentxx::agent::PromptRefreshContext refreshCtx;
        refreshCtx.sessionId = sessionId;
        co_await ctx->promptSources->ensureFresh(sessionId, refreshCtx);

        // 只有超限文件被记录
        const auto& oversize = memHandle->oversizeMemoryFiles();
        XX_TEST_EXPECT_EQ(oversize.size(), size_t{1});
        if (!oversize.empty()) {
            XX_TEST_EXPECT_EQ(oversize[0].first, bigPath.string());
            XX_TEST_EXPECT_EQ(oversize[0].second, bigContent.size());
        }
        // 内容未被截断: 稳定段里仍带整份文件 (随 system 消息进稳定前缀)
        const auto injected = ctx->promptSources->sectionText(
            agentxx::middleware::MemoryFileMiddlewareHandle::kSectionKey,
            sessionId
        );
        XX_TEST_EXPECT_FALSE(injected.empty());
        XX_TEST_EXPECT_TRUE(injected.find(bigContent) != std::string::npos);

        // 释放中间件: 来源一并撤销 (build 里捕获了 this)
        memHandle.reset();
        XX_TEST_EXPECT_FALSE(ctx->promptSources->removeSource(
            agentxx::middleware::MemoryFileMiddlewareHandle::kSectionKey,
            agentxx::middleware::MemoryFileMiddlewareHandle::kSectionOwner
        ));
    }

    // 清理临时目录并等待后台协程收尾
    ctx->resourceApplier.reset();
    ctx->pluginManager.reset();
    ctx.reset();
    threads.stop();
    fs::remove_all(tmpRoot, ec);
    co_await sleepMs(100);

    co_return TestResult{g_res_passed, g_res_failed};
}

} // namespace test
} // namespace agentxx
