#include "agentxx-test/core/test_filesystem_tools.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx/agent/context.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "agentxx/util/tool_args_fix.h"
#include "utilxx_base/env.h"
#include <neograph/types.h>
// 原 lib 内置工具已迁移至 agentxx_filesystem 插件 (同名同行为); 测试直测
// 插件同一实现 (filesystem_impl.h), 保证插件行为与测试覆盖一致
#include "agentxx/event/event_bus.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/tool_result_frame.h"
#include "agentxx_filesystem/agentxx_fs_plugin.h" // 渲染摘要 helper (diffStatTextOfSegments)
#include "agentxx_filesystem/filesystem_impl.h"
#include "utilxx_base/string_util.h"
#include <asio/co_spawn.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_fs_passed = 0;
int g_fs_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_fs_passed
#define XX_TEST_FAILED g_fs_failed

/// 测试 facade: 插件实现体现在返回带状态的结果 (agentxx::util::ToolResult),
/// 这里转成"模型读到的文本"再交给断言 —— 文本断言与改动前保持一致;
/// 需要判断成败时另直调实现体看 `status` (见状态断言用例)
namespace agentxx_fs_test {

inline std::string fileListExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& isCanceled = nullptr,
    const ::agentxx_fs_plugin::PathFilterFn& pathFilter = nullptr
) {
    return agentxx::test::displayText(
        ::agentxx_fs_plugin::fileListExecute(a, w, isCanceled, pathFilter)
    );
}

inline std::string fileGlobExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& isCanceled = nullptr,
    const ::agentxx_fs_plugin::PathFilterFn& pathFilter = nullptr
) {
    return agentxx::test::displayText(
        ::agentxx_fs_plugin::fileGlobExecute(a, w, isCanceled, pathFilter)
    );
}

inline std::string fileGrepExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& isCanceled = nullptr,
    const ::agentxx_fs_plugin::PathFilterFn& pathFilter = nullptr
) {
    return agentxx::test::displayText(
        ::agentxx_fs_plugin::fileGrepExecute(a, w, isCanceled, pathFilter)
    );
}

inline std::string fileReadExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& isCanceled = nullptr
) {
    return agentxx::test::displayText(::agentxx_fs_plugin::fileReadExecute(a, w, isCanceled));
}

inline ::agentxx::util::ToolResult fileReadMediaExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& isCanceled = nullptr
) {
    return ::agentxx_fs_plugin::fileReadMediaExecute(a, w, isCanceled);
}

inline std::string fileWriteExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& isCanceled = nullptr
) {
    return agentxx::test::displayText(::agentxx_fs_plugin::fileWriteExecute(a, w, isCanceled));
}

inline std::string fileEditExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& isCanceled = nullptr
) {
    return agentxx::test::displayText(::agentxx_fs_plugin::fileEditExecute(a, w, isCanceled));
}

inline std::string fileMoveExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& /*isCanceled*/ = nullptr
) {
    return agentxx::test::displayText(::agentxx_fs_plugin::fileMoveExecute(a, w));
}

inline std::string fileCopyExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& /*isCanceled*/ = nullptr
) {
    return agentxx::test::displayText(::agentxx_fs_plugin::fileCopyExecute(a, w));
}

inline std::string fileRemoveExecute(
    const utilxx_base::Json& a,
    const std::string&       w,
    const ::agentxx_fs_plugin::IsCanceledFn& /*isCanceled*/ = nullptr
) {
    return agentxx::test::displayText(::agentxx_fs_plugin::fileRemoveExecute(a, w));
}

inline asio::awaitable<std::string>
    fileReadExecuteAsync(const utilxx_base::Json& a, const std::string& w) {
    co_return agentxx::test::displayText(co_await ::agentxx_fs_plugin::fileReadExecuteAsync(a, w));
}

inline asio::awaitable<std::string>
    fileWriteExecuteAsync(const utilxx_base::Json& a, const std::string& w) {
    co_return agentxx::test::displayText(co_await ::agentxx_fs_plugin::fileWriteExecuteAsync(a, w));
}

inline asio::awaitable<std::string>
    fileEditExecuteAsync(const utilxx_base::Json& a, const std::string& w) {
    co_return agentxx::test::displayText(co_await ::agentxx_fs_plugin::fileEditExecuteAsync(a, w));
}

} // namespace agentxx_fs_test

namespace {

/// 删除路径 (存在才删, 忽略错误): 用例起点清理用
void removeQuiet(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path{path}, ec);
}

/// 路径是否存在 (悬空的符号链接也算)
bool fsPathExists(const std::string& path) {
    std::error_code ec;
    auto            p = std::filesystem::path{path};
    return std::filesystem::exists(p, ec) || std::filesystem::is_symlink(p, ec);
}

/// 写文本文件 (父目录缺失时创建)
void writeTextFileQuiet(const std::string& path, const std::string& text) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path{path}.parent_path(), ec);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << text;
}

} // namespace

namespace agentxx {
namespace tools {

/// 会话工作目录解析 (原工具经 AgentContext; 与插件 get_session_work_dir 同源):
/// ctx 未加载时回退进程 cwd, 相对路径用例语义不变
inline std::string testResolvedWorkDir(const std::weak_ptr<agentxx::agent::AgentContext>& ctx) {
    if (auto p = ctx.lock()) {
        if (p->agentConfig) {
            auto dir = p->agentConfig->resolvedWorkDir();
            if (!dir.empty()) {
                return dir;
            }
        }
    }
    return std::filesystem::current_path().generic_string();
}

/// 测试适配: 原工具类的同名薄包装 (execute_async 直调插件实现;
/// impl 的取消回调传 nullptr 等价无取消支持, 与原单测语义一致)
#define AGENTXX_TEST_FS_TOOL(NAME, IMPL_FN, TOOL_NAME, DEPICT)                               \
    struct NAME {                                                                            \
        std::weak_ptr<agentxx::agent::AgentContext> ctx;                                     \
        explicit NAME(std::weak_ptr<agentxx::agent::AgentContext> c) :                       \
            ctx(std::move(c)) {}                                                             \
        neograph::ChatTool get_definition() const {                                          \
            return {TOOL_NAME, DEPICT, {}};                                                  \
        }                                                                                    \
        asio::awaitable<std::string> execute_async(const utilxx_base::Json& args) const {    \
            co_return ::agentxx_fs_test::IMPL_FN(args, testResolvedWorkDir(ctx), nullptr);     \
        }                                                                                    \
    };

/// 协程版测试适配 (read/write/edit): 直调插件 *ExecuteAsync 协程执行体 ——
/// 插件运行时经 poll 寄生驱动在实例 PollLoop 上 spawn (asio stream_file 真
/// 异步文件 I/O), 测试在主程序 io_context 上直接 co_await 同一实现, 覆盖一致
#define AGENTXX_TEST_FS_TOOL_ASYNC(NAME, IMPL_ASYNC_FN, TOOL_NAME, DEPICT)                         \
    struct NAME {                                                                                  \
        std::weak_ptr<agentxx::agent::AgentContext> ctx;                                           \
        explicit NAME(std::weak_ptr<agentxx::agent::AgentContext> c) :                             \
            ctx(std::move(c)) {}                                                                   \
        neograph::ChatTool get_definition() const {                                                \
            return {TOOL_NAME, DEPICT, {}};                                                        \
        }                                                                                          \
        asio::awaitable<std::string> execute_async(const utilxx_base::Json& args) const {          \
            co_return co_await ::agentxx_fs_test::IMPL_ASYNC_FN(args, testResolvedWorkDir(ctx)); \
        }                                                                                          \
    };

AGENTXX_TEST_FS_TOOL(
    FileSystemListTool,
    fileListExecute,
    "agentxx_filesystem_list",
    R"(List files and directories at a given path, output is multi-line text similar to `ls -l`, one entry per line: `type size last-modified-time path`.)"
)
AGENTXX_TEST_FS_TOOL_ASYNC(
    FilesystemReadTextFileTool,
    fileReadExecuteAsync,
    "agentxx_filesystem_read",
    R"(Read a text file (e.g. .txt, .md, .json, .log, source code) and return its contents.)"
)
AGENTXX_TEST_FS_TOOL_ASYNC(
    FilesystemWriteFileTool,
    fileWriteExecuteAsync,
    "agentxx_filesystem_write",
    "Create a new file or overwrite an existing file with the given content."
)
AGENTXX_TEST_FS_TOOL_ASYNC(
    FilesystemEditTextFileTool,
    fileEditExecuteAsync,
    "agentxx_filesystem_edit",
    R"(Perform exact string replacement in a text file (e.g. *.txt, *.md, *.cpp, *.h).)"
)
AGENTXX_TEST_FS_TOOL(
    FilesystemGlobTool,
    fileGlobExecute,
    "agentxx_filesystem_glob",
    "Find files and directories matching glob patterns."
)
AGENTXX_TEST_FS_TOOL(
    FilesystemGrepTool,
    fileGrepExecute,
    "agentxx_filesystem_grep",
    R"(Search file contents using text or regular expressions.)"
)
AGENTXX_TEST_FS_TOOL(
    FilesystemMoveTool,
    fileMoveExecute,
    "agentxx_filesystem_move",
    R"(Move or rename a file or directory.)"
)
AGENTXX_TEST_FS_TOOL(
    FilesystemCopyTool,
    fileCopyExecute,
    "agentxx_filesystem_copy",
    R"(Copy a file or directory to another path.)"
)
AGENTXX_TEST_FS_TOOL(
    FilesystemRemoveTool,
    fileRemoveExecute,
    "agentxx_filesystem_remove",
    R"(Delete a file or directory.)"
)

#undef AGENTXX_TEST_FS_TOOL
#undef AGENTXX_TEST_FS_TOOL_ASYNC

} // namespace tools
} // namespace agentxx

namespace agentxx {
namespace test {

const std::string testDir
    = (std::filesystem::temp_directory_path() / "agentxx_test_filesystem").generic_string();

/// 计算 testDir 相对当前工作目录的路径 (供"相对路径解析"测试使用)。
/// 注意: Windows 上 temp 目录 (通常 C:) 与测试进程工作目录可能跨盘,
/// 此时 MSVC 的 std::filesystem::relative 会返回空路径 (跨盘无相对路径)。
/// 空则回退为绝对路径 (工具对绝对路径同样支持, 不影响验证目标),
/// 避免测试在跨盘环境下误报失败。
std::string testDirRelativeToCwd() {
    auto rel    = std::filesystem::relative(testDir, std::filesystem::current_path());
    auto relStr = rel.generic_string();
    return relStr.empty() ? testDir : relStr;
}

void setupTestDir() {
    namespace fs = std::filesystem;
    if (fs::exists(testDir)) {
        fs::remove_all(testDir);
    }
    fs::create_directories(testDir);

    std::ofstream f1(testDir + "/test1.txt");
    f1 << "line1\nline2\nline3\nline4\nline5\n";
    f1.close();

    std::ofstream f2(testDir + "/test2.txt");
    f2 << "hello world\nthis is a test file\n";
    f2.close();

    fs::create_directory(testDir + "/subdir");
    std::ofstream f3(testDir + "/subdir/subtest.txt");
    f3 << "subdir file content\n";
    f3.close();
}

void cleanupTestDir() {
    std::filesystem::remove_all(testDir);
}

asio::awaitable<void>
    test_list_file_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto def  = tool.get_definition();
    if (def.name == "agentxx_filesystem_list") {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool::get_definition() name correct" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_list_file_empty_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", ""}
    };
    auto result = co_await tool.execute_async(args);
    if (utilxx_base::isIgnoreCaseContains(result, "error")) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool returns error for empty path" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool should return error for empty "
                     "path, got: "
                  << result << std::endl;
    }
    co_return;
}

asio::awaitable<void> test_list_file_basic(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", testDir}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos
        && result.find("subdir") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool lists directory contents" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool listing failed, got: " << result << " path: " << testDir
                  << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_list_file_recursive(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",      testDir},
        {"recursive", true   },
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("subtest.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool recursive lists subdirectories" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool recursive listing failed, got: " << result
                  << " path: " << testDir << std::endl;
    }
    co_return;
}

asio::awaitable<void> test_list_file_limit(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",  testDir},
        {"limit", 1      },
    };
    auto result = co_await tool.execute_async(args);
    // ls 风格多行文本: 限制条目数即限制行数
    size_t lineCount = 0;
    for (size_t i = 0; i < result.size(); i++) {
        if (result[i] == '\n') {
            lineCount++;
        }
    }
    if (lineCount <= 1) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool respects limit parameter" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool limit failed, got: " << result << std::endl;
    }
    co_return;
}

/// 取消: 列表工具给出 canceled 终态, 正文只写原因
/// - 回归背景: 取消/超时曾作为 `[Error: ...]` 行拼进条目列表, 整次调用仍报"成功"
asio::awaitable<void>
    test_list_canceled_status(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto args = utilxx_base::Json{
        {"path", testDir}
    };
    auto result = ::agentxx_fs_plugin::fileListExecute(
        args,
        agentxx::tools::testResolvedWorkDir(agentContext),
        /*isCanceled=*/[]() -> bool { return true; }
    );
    if (result.status == agentxx::util::ToolStatus::Canceled
        && result.text.starts_with("Canceled while listing")
        && result.text.find("[Error") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool reports canceled status" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool canceled status wrong, text: " << result.text << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_list_file_info_fields(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", testDir}
    };
    auto result = co_await tool.execute_async(args);
    // ls 风格: 每行应包含类型标识 (drwx/-rw-/lrwx/??????), 大小列, 时间列, 路径
    if (result.find("test1.txt") != std::string::npos
        && (result.find("-rw-") != std::string::npos || result.find("drwx") != std::string::npos
            || result.find("lrwx") != std::string::npos
            || result.find("??????") != std::string::npos)
        && result.find("20") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool returns ls-style lines with type, size, time, path"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool ls-style output missing fields, got: " << result
                  << std::endl;
    }
    co_return;
}

/// 相对路径应自动转换为绝对路径 (基于进程当前工作目录) 再处理。
/// 不修改进程 CWD: 计算 testDir 相对当前工作目录的路径传入, 工具内部解析后应能正确列出。
asio::awaitable<void>
    test_list_file_relative_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool    = agentxx::tools::FileSystemListTool{agentContext};
    auto relPath = testDirRelativeToCwd();
    auto args    = utilxx_base::Json{
           {"path", relPath}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos
        && result.find("subdir") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool resolves relative path to absolute" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool relative path failed, got: " << result
                  << " relPath: " << relPath << std::endl;
    }
    co_return;
}

/// 构造绑定指定会话工作目录的独立 AgentContext (work_dir 相关测试专用)
/// - 不依赖共享 agentContext: 验证工具以 AgentConfig::resolvedWorkDir 为
///   相对路径基准时, 结果与进程 cwd 无关 (嵌入场景单进程多 agent 实例
///   各自绑定独立项目目录的核心语义)
static std::shared_ptr<agentxx::agent::AgentContext> makeWorkDirContext(const std::string& dir) {
    auto ctx                  = std::make_shared<agentxx::agent::AgentContext>();
    ctx->agentConfig          = std::make_shared<agentxx::agent::AgentConfig>();
    ctx->agentConfig->workDir = dir;
    return ctx;
}

/// resolvedWorkDir 纯函数校验: workDir 非空原样返回; 为空回退进程 cwd
asio::awaitable<void> test_resolved_workdir(std::weak_ptr<agentxx::agent::AgentContext>) {
    auto cfgWith     = std::make_shared<agentxx::agent::AgentConfig>();
    cfgWith->workDir = "/tmp/proj-a";
    XX_TEST_EXPECT_EQ(cfgWith->resolvedWorkDir(), std::string{"/tmp/proj-a"});

    auto cfgEmpty = std::make_shared<agentxx::agent::AgentConfig>();
    XX_TEST_EXPECT_EQ(
        cfgEmpty->resolvedWorkDir(),
        std::filesystem::current_path().generic_string()
    );
    co_return;
}

/// AgentContext::getSessionWorkDir 统一入口的会话级优先级链:
/// worktree 绑定 > 会话工作目录覆写 > AgentConfig::workDir / 进程 cwd
/// - 各会话覆写彼此独立 (session 引用 workdir 独立的核心语义);
///   清除后回退 agent 级配置
asio::awaitable<void> test_session_workdir_priority(std::weak_ptr<agentxx::agent::AgentContext>) {
    auto ctx         = std::make_shared<agentxx::agent::AgentContext>();
    ctx->agentConfig = std::make_shared<agentxx::agent::AgentConfig>();

    // 未做任何会话级设置: 回退 agent 配置 (workDir 非空原样返回)
    ctx->agentConfig->workDir = "/tmp/proj-a";
    XX_TEST_EXPECT_EQ(ctx->getSessionWorkDir("s1"), std::string{"/tmp/proj-a"});

    // 会话覆写生效且会话间独立
    ctx->setSessionWorkDir("s1", "/tmp/proj-b");
    XX_TEST_EXPECT_EQ(ctx->getSessionWorkDir("s1"), std::string{"/tmp/proj-b"});
    XX_TEST_EXPECT_EQ(ctx->getSessionWorkDir("s2"), std::string{"/tmp/proj-a"});

    // 空串覆写等价清除; 清除后回退 agent 级配置
    ctx->setSessionWorkDir("s1", "");
    XX_TEST_EXPECT_EQ(ctx->getSessionWorkDir("s1"), std::string{"/tmp/proj-a"});
    ctx->setSessionWorkDir("s1", "/tmp/proj-c");
    ctx->clearSessionWorkDir("s1");
    XX_TEST_EXPECT_EQ(ctx->getSessionWorkDir("s1"), std::string{"/tmp/proj-a"});

    // worktree 绑定优先于覆写与配置 (Session 未绑定 io 线程时允许初始化写入)
    auto session = ctx->sessions->getOrCreate("s3");
    ctx->setSessionWorkDir("s3", "/tmp/proj-d");
    session->setWorktreeBinding(agentxx::agent::WorktreeBinding{
        .name     = "wt",
        .path     = "/tmp/repo/.agentxx/agent/worktrees/wt",
        .branch   = "agentxx/wt-wt",
        .repoRoot = "/tmp/repo",
    });
    XX_TEST_EXPECT_EQ(
        ctx->getSessionWorkDir("s3"),
        std::string{"/tmp/repo/.agentxx/agent/worktrees/wt"}
    );

    // 未知会话 id 同样回退 agent 级配置
    XX_TEST_EXPECT_EQ(ctx->getSessionWorkDir("nonexistent"), std::string{"/tmp/proj-a"});
    co_return;
}

/// 相对路径应以会话工作目录 (workDir) 而非进程 cwd 为基准:
/// 绑定 workDir=testDir 后传 "." (解析到工作目录自身), 应列出其下文件;
/// 进程 cwd 与 testDir 无关, 解析错误时将得到空/错误结果而非目录内容
asio::awaitable<void>
    test_list_relative_path_with_workdir(std::weak_ptr<agentxx::agent::AgentContext>) {
    auto ctx  = makeWorkDirContext(testDir);
    auto tool = agentxx::tools::FileSystemListTool{ctx};
    auto args = utilxx_base::Json{
        {"path", "."}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos
        && result.find("subdir") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool resolves relative path against workDir" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool workDir relative path failed, got: " << result
                  << std::endl;
    }
    co_return;
}

/// 相对路径读取: 以 workDir 为基准找到文件 (workDir ≠ 进程 cwd)
asio::awaitable<void> test_read_relative_with_workdir(std::weak_ptr<agentxx::agent::AgentContext>) {
    auto ctx  = makeWorkDirContext(testDir);
    auto tool = agentxx::tools::FilesystemReadTextFileTool{ctx};
    auto args = utilxx_base::Json{
        {"path", "subdir/subtest.txt"}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("subdir file content") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemReadTextFileTool resolves relative path against workDir"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemReadTextFileTool workDir relative read failed, got: " << result
                  << std::endl;
    }
    co_return;
}

/// 相对 glob 模式: 以 workDir 为基准展开后匹配
asio::awaitable<void>
    test_glob_relative_pattern_with_workdir(std::weak_ptr<agentxx::agent::AgentContext>) {
    auto ctx  = makeWorkDirContext(testDir);
    auto tool = agentxx::tools::FilesystemGlobTool{ctx};
    auto args = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({"*.txt"})},
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos
        && result.find("subtest.txt") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool expands relative pattern against workDir" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool workDir relative pattern failed, got: " << result
                  << std::endl;
    }
    co_return;
}

/// `~` 前缀应展开为用户主目录。为不污染用户目录, 在主目录下创建临时文件验证后删除。
asio::awaitable<void>
    test_list_file_tilde_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
#if XX_IS_WIN_D
    auto homeOpt = utilxx_base::ApplicationEnv::instance().get("USERPROFILE");
#else
    auto homeOpt = utilxx_base::ApplicationEnv::instance().get("HOME");
#endif
    if (!homeOpt || homeOpt->empty()) {
        g_fs_passed++;
        TEST_PASS << "skip tilde test: no home env" << std::endl;
        co_return;
    }
    auto homeFile = std::filesystem::path{*homeOpt} / "agentxx_list_tilde_probe.txt";
    {
        std::ofstream f(homeFile);
        f << "tilde probe\n";
    }
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", "~/agentxx_list_tilde_probe.txt"}
    };
    auto result = co_await tool.execute_async(args);
    std::filesystem::remove(homeFile);
    if (result.find("agentxx_list_tilde_probe.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool expands ~ to home directory" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool tilde expansion failed, got: " << result << std::endl;
    }
    co_return;
}

/// 通配模式 `*`: 展开匹配到的条目本身 (等价 `ls -d`), 不展开匹配到的目录
asio::awaitable<void>
    test_list_glob_star_pattern(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", testDir + "/*.txt"}
    };
    auto result = co_await tool.execute_async(args);
    // 非递归: `*.txt` 只匹配 testDir 当前层, 不含 subdir/subtest.txt
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos
        && result.find("subtest.txt") == std::string::npos
        && result.find("-rw-") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool expands `*` wildcard to matched entries" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool `*` wildcard listing failed, got: " << result << std::endl;
    }
    co_return;
}

/// 通配模式 `?`: 匹配单个字符
asio::awaitable<void>
    test_list_glob_question_mark(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", testDir + "/test?.txt"}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos
        && result.find("subtest.txt") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool expands `?` wildcard to matched entries" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool `?` wildcard listing failed, got: " << result << std::endl;
    }
    co_return;
}

/// 通配模式 `**`: 递归匹配任意目录深度 (与 glob 工具一致, 不递归时 `*.txt` 只匹配当前层)
asio::awaitable<void>
    test_list_glob_recursive_segment(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", testDir + "/**/*.txt"}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos
        && result.find("subtest.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool expands `**` wildcard recursively" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool `**` wildcard listing failed, got: " << result
                  << std::endl;
    }

    // `**` 单独使用: 匹配目录自身与其下全部层级
    auto allArgs = utilxx_base::Json{
        {"path", testDir + "/**"}
    };
    auto allResult = co_await tool.execute_async(allArgs);
    if (allResult.find("subdir/") != std::string::npos
        && allResult.find("subtest.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool `**` lists directories and files" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool `**` full listing failed, got: " << allResult << std::endl;
    }
    co_return;
}

/// 通配匹配到目录 + recursive = true: 目录条目本身与其内容都被列出
asio::awaitable<void>
    test_list_glob_dir_recursive(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",      testDir + "/sub*"},
        {"recursive", true             },
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("subdir/") != std::string::npos
        && result.find("subtest.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool expands matched directories when recursive" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool wildcard recursive expand failed, got: " << result
                  << std::endl;
    }

    // `**` 已覆盖全部后代, 再叠加 recursive 时同一条目只应出现一次 (按路径去重)
    auto dupArgs = utilxx_base::Json{
        {"path",      testDir + "/**"},
        {"recursive", true           },
    };
    auto dupResult  = co_await tool.execute_async(dupArgs);
    int  subtestHit = 0;
    for (size_t pos = dupResult.find("subtest.txt"); pos != std::string::npos;
         pos        = dupResult.find("subtest.txt", pos + 1)) {
        subtestHit++;
    }
    if (subtestHit == 1) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool dedups wildcard matches combined with recursive"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool wildcard recursive dedup failed (hits=" << subtestHit
                  << "), got: " << dupResult << std::endl;
    }
    co_return;
}

/// 通配模式的相对路径同样以 workDir 为基准展开
asio::awaitable<void>
    test_list_glob_relative_with_workdir(std::weak_ptr<agentxx::agent::AgentContext>) {
    auto ctx  = makeWorkDirContext(testDir);
    auto tool = agentxx::tools::FileSystemListTool{ctx};
    auto args = utilxx_base::Json{
        {"path", "*.txt"}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos
        && result.find("subtest.txt") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool expands relative wildcard against workDir" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool workDir relative wildcard failed, got: " << result
                  << std::endl;
    }
    co_return;
}

/// 通配无匹配: 返回错误说明而非 "Path not exist" 混淆
asio::awaitable<void>
    test_list_glob_no_match(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", testDir + "/no_such_*.txt"}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("no match") != std::string::npos
        && result.find("no_such_*.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool reports no match for wildcard without hits" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool wildcard no-match message wrong, got: " << result
                  << std::endl;
    }
    co_return;
}

/// 通配匹配大小写敏感 (与 glob 工具一致)
asio::awaitable<void>
    test_list_glob_case_sensitive(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", testDir + "/*.TXT"}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("no match") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool wildcard match is case-sensitive" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool wildcard should be case-sensitive, got: " << result
                  << std::endl;
    }
    co_return;
}

/// 通配模式下 limit 同样限制输出条目总数 (多个匹配条目共用一个上限)
asio::awaitable<void> test_list_glob_limit(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",  testDir + "/*"},
        {"limit", 1             },
    };
    auto   result    = co_await tool.execute_async(args);
    size_t lineCount = 0;
    for (size_t i = 0; i < result.size(); i++) {
        if (result[i] == '\n') {
            lineCount++;
        }
    }
    if (lineCount <= 1) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool applies limit to wildcard results" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool wildcard limit failed, got: " << result << std::endl;
    }
    co_return;
}

/// 文件名本身含通配字符 (`[`): 通配无匹配时回退为字面路径处理
/// (与 shell "无匹配时保留模式原样" 一致, 保证含特殊字符的真实文件仍可列出)
asio::awaitable<void>
    test_list_glob_literal_fallback(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto literalFile = testDir + "/literal[1].txt";
    {
        std::ofstream f(literalFile);
        f << "literal fallback\n";
    }
    auto tool = agentxx::tools::FileSystemListTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", literalFile}
    };
    auto            result = co_await tool.execute_async(args);
    std::error_code ec;
    std::filesystem::remove(utilxx_base::utf8ToPath(literalFile), ec);
    if (result.find("literal[1].txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool falls back to literal path when no wildcard hit"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool literal fallback failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_read_text_file_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto def  = tool.get_definition();
    if (def.name == "agentxx_filesystem_read") {
        g_fs_passed++;
        TEST_PASS << "FilesystemReadTextFileTool::get_definition() name correct" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemReadTextFileTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_read_text_file_empty_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", ""}
    };
    try {
        auto result = co_await tool.execute_async(args);
        if (utilxx_base::isIgnoreCaseContains(result, "error")) {
            g_fs_passed++;
            TEST_PASS << "FilesystemReadTextFileTool returns error for empty path" << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemReadTextFileTool should return error for "
                         "empty path, got: "
                      << result << std::endl;
        }
    } catch (const std::exception& e) {
        if (utilxx_base::isIgnoreCaseContains(e.what(), "empty")) {
            g_fs_passed++;
            TEST_PASS << "FilesystemReadTextFileTool throws for empty path: " << e.what()
                      << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemReadTextFileTool unexpected exception for empty path: "
                      << e.what() << std::endl;
        }
    }
    co_return;
}

asio::awaitable<void>
    test_read_text_file_not_exist(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", testDir + "/nonexistent.txt"}
    };
    try {
        auto result = co_await tool.execute_async(args);
        if (utilxx_base::isIgnoreCaseContains(result, "error")
            && utilxx_base::isIgnoreCaseContains(result, "not exist")
            && !utilxx_base::isIgnoreCaseContains(result, "permission")) {
            g_fs_passed++;
            TEST_PASS
                << "FilesystemReadTextFileTool returns 'not exist' error for non-existent file"
                << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL
                << "FilesystemReadTextFileTool should return 'not exist' error for non-existent file, "
                   "got: "
                << result << std::endl;
        }
    } catch (const std::exception& e) {
        if (utilxx_base::isIgnoreCaseContains(e.what(), "not exist")
            && !utilxx_base::isIgnoreCaseContains(e.what(), "permission")) {
            g_fs_passed++;
            TEST_PASS << "FilesystemReadTextFileTool throws 'not exist' for non-existent file: "
                      << e.what() << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemReadTextFileTool unexpected exception for non-existent file: "
                      << e.what() << std::endl;
        }
    }

    // 测试带 offset / limit 读取不存在文件
    try {
        auto offsetArgs = utilxx_base::Json{
            {"path",   testDir + "/nonexistent.txt"},
            {"offset", 0                           },
            {"limit",  10                          },
        };
        auto result = co_await tool.execute_async(offsetArgs);
        if (utilxx_base::isIgnoreCaseContains(result, "not exist")
            && !utilxx_base::isIgnoreCaseContains(result, "permission")) {
            g_fs_passed++;
            TEST_PASS
                << "FilesystemReadTextFileTool with offset/limit returns 'not exist' for non-existent file"
                << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL
                << "FilesystemReadTextFileTool with offset/limit should return 'not exist', got: "
                << result << std::endl;
        }
    } catch (const std::exception& e) {
        if (utilxx_base::isIgnoreCaseContains(e.what(), "not exist")) {
            g_fs_passed++;
            TEST_PASS << "FilesystemReadTextFileTool with offset/limit throws 'not exist': "
                      << e.what() << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemReadTextFileTool with offset/limit unexpected exception: "
                      << e.what() << std::endl;
        }
    }

    // 测试同步版 fileReadExecute 读取不存在文件
    {
        auto syncResult = agentxx_fs_test::fileReadExecute(
            args,
            agentxx::tools::testResolvedWorkDir(agentContext)
        );
        if (utilxx_base::isIgnoreCaseContains(syncResult, "not exist")
            && !utilxx_base::isIgnoreCaseContains(syncResult, "permission")) {
            g_fs_passed++;
            TEST_PASS << "fileReadExecute (sync) returns 'not exist' for non-existent file"
                      << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "fileReadExecute (sync) should return 'not exist', got: " << syncResult
                      << std::endl;
        }
    }

    // 测试读取目录路径应返回目录错误而非权限错误
    try {
        auto dirArgs = utilxx_base::Json{
            {"path", testDir}
        };
        auto result = co_await tool.execute_async(dirArgs);
        if (utilxx_base::isIgnoreCaseContains(result, "directory")
            && !utilxx_base::isIgnoreCaseContains(result, "permission")) {
            g_fs_passed++;
            TEST_PASS
                << "FilesystemReadTextFileTool returns directory error when reading a directory"
                << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemReadTextFileTool should return directory error, got: " << result
                      << std::endl;
        }
    } catch (const std::exception& e) {
        if (utilxx_base::isIgnoreCaseContains(e.what(), "directory")) {
            g_fs_passed++;
            TEST_PASS << "FilesystemReadTextFileTool throws directory error: " << e.what()
                      << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemReadTextFileTool unexpected exception for directory: "
                      << e.what() << std::endl;
        }
    }

    co_return;
}

asio::awaitable<void>
    test_read_text_file_full(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", testDir + "/test1.txt"}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("line1") != std::string::npos && result.find("line5") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemReadTextFileTool reads full file content" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemReadTextFileTool full read failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_read_text_file_offset(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto offsetFile = testDir + "/offset_test.txt";
    {
        std::ofstream f(offsetFile);
        f << "aaaa\nbbbb\ncccc\ndddd\n";
    }
    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",   offsetFile},
        {"offset", 0         },
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("aaaa") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemReadTextFileTool respects offset=0" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemReadTextFileTool offset=0 failed, got: " << result << std::endl;
    }
    co_return;
}

/// 相对路径读取: 应自动转为绝对路径后成功读取
asio::awaitable<void>
    test_read_text_file_relative_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool    = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto relPath = testDirRelativeToCwd() + "/test1.txt";
    auto args    = utilxx_base::Json{
           {"path", relPath}
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("line1") != std::string::npos && result.find("line5") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemReadTextFileTool resolves relative path" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemReadTextFileTool relative path failed, got: " << result
                  << " relPath: " << relPath << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_read_text_file_limit(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",  testDir + "/offset_test.txt"},
        {"limit", 3                           },
    };
    auto result    = co_await tool.execute_async(args);
    auto lineCount = size_t{0};
    for (size_t i = 0; i < result.size(); i++) {
        if (result[i] == '\n') {
            lineCount++;
        }
    }
    if (lineCount <= 3) {
        g_fs_passed++;
        TEST_PASS << "FilesystemReadTextFileTool respects limit" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemReadTextFileTool limit failed, got " << lineCount << " lines"
                  << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_read_text_file_offset_and_limit(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",   testDir + "/offset_test.txt"},
        {"offset", 0                           },
        {"limit",  2                           },
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("aaaa") != std::string::npos && result.find("bbbb") != std::string::npos
        && result.find("cccc") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemReadTextFileTool respects both offset and limit" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemReadTextFileTool offset+limit failed, got: " << result << std::endl;
    }

    // 旧参数名 (`line_offset`/`line_limit`) 已统一为 `offset`/`limit`: 传入旧名按参数错误处理
    // (外层执行体转成 "[Error: ...]" 文本), 不能静默忽略 ——
    // 忽略会退化成读整个文件, 调用方却以为只读了指定区间
    {
        auto legacyArgs = utilxx_base::Json{
            {"path",        testDir + "/offset_test.txt"},
            {"line_offset", 0                           },
            {"line_limit",  2                           },
        };
        auto legacyResult = co_await tool.execute_async(legacyArgs);
        if (legacyResult.find("renamed") != std::string::npos
            && legacyResult.find("aaaa") == std::string::npos) {
            g_fs_passed++;
            TEST_PASS << "FilesystemReadTextFileTool rejects legacy line_offset/line_limit"
                      << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "legacy paging args not rejected, got: " << legacyResult << std::endl;
        }
    }
    co_return;
}

asio::awaitable<void>
    test_write_file_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemWriteFileTool{agentContext};
    auto def  = tool.get_definition();
    if (def.name == "agentxx_filesystem_write") {
        g_fs_passed++;
        TEST_PASS << "FilesystemWriteFileTool::get_definition() name correct" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemWriteFileTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_write_file_empty_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemWriteFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path", ""}
    };
    auto result = co_await tool.execute_async(args);
    if (utilxx_base::isIgnoreCaseContains(result, "error")) {
        g_fs_passed++;
        TEST_PASS << "FilesystemWriteFileTool returns error for empty path" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemWriteFileTool should return error for empty "
                     "path, got: "
                  << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_write_file_create(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool     = agentxx::tools::FilesystemWriteFileTool{agentContext};
    auto filePath = testDir + "/write_test.txt";
    auto args     = utilxx_base::Json{
            {"path",    filePath          },
            {"content", "hello write test"},
    };
    auto result = co_await tool.execute_async(args);
    if (result == "success") {
        if (std::filesystem::exists(filePath)) {
            std::ifstream in(filePath);
            std::string   content(
                (std::istreambuf_iterator<char>(in)),
                std::istreambuf_iterator<char>()
            );
            if (content == "hello write test") {
                g_fs_passed++;
                TEST_PASS << "FilesystemWriteFileTool creates and writes file" << std::endl;
            } else {
                g_fs_failed++;
                TEST_FAIL << "FilesystemWriteFileTool wrote wrong content: '" << content << "'"
                          << std::endl;
            }
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemWriteFileTool file not created" << std::endl;
        }
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemWriteFileTool write failed: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_write_file_no_overwrite_existing(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    auto tool     = agentxx::tools::FilesystemWriteFileTool{agentContext};
    auto filePath = testDir + "/test1.txt";
    auto args     = utilxx_base::Json{
            {"path",      filePath     },
            {"content",   "new content"},
            {"overwrite", false        },
    };
    try {
        auto result = co_await tool.execute_async(args);
        if (utilxx_base::isIgnoreCaseContains(result, "error")
            || utilxx_base::isIgnoreCaseContains(result, "already exist")) {
            g_fs_passed++;
            TEST_PASS << "FilesystemWriteFileTool returns error when file exists and "
                         "overwrite=false"
                      << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemWriteFileTool should return error when file exists and "
                         "overwrite=false, got: "
                      << result << std::endl;
        }
    } catch (const std::exception& e) {
        if (utilxx_base::isIgnoreCaseContains(e.what(), "already exist")) {
            g_fs_passed++;
            TEST_PASS << "FilesystemWriteFileTool throws when file exists and "
                         "overwrite=false: "
                      << e.what() << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemWriteFileTool unexpected exception when file exists and "
                         "overwrite=false: "
                      << e.what() << std::endl;
        }
    }
    co_return;
}

asio::awaitable<void>
    test_write_file_overwrite(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool     = agentxx::tools::FilesystemWriteFileTool{agentContext};
    auto filePath = testDir + "/overwrite_test.txt";
    {
        std::ofstream f(filePath);
        f << "original content\n";
    }
    auto args = utilxx_base::Json{
        {"path",      filePath             },
        {"content",   "overwritten content"},
        {"overwrite", true                 },
    };
    auto result = co_await tool.execute_async(args);
    if (result == "success") {
        std::ifstream in(filePath);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (content == "overwritten content") {
            g_fs_passed++;
            TEST_PASS << "FilesystemWriteFileTool overwrites file when "
                         "overwrite=true"
                      << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemWriteFileTool overwrite wrong content: '" << content << "'"
                      << std::endl;
        }
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemWriteFileTool overwrite failed: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_edit_text_file_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto def  = tool.get_definition();
    if (def.name == "agentxx_filesystem_edit") {
        g_fs_passed++;
        TEST_PASS << "FilesystemEditTextFileTool::get_definition() name correct" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemEditTextFileTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_edit_text_file_empty_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",    "" },
        {"old_str", "a"},
        {"new_str", "b"},
    };
    auto result = co_await tool.execute_async(args);
    if (utilxx_base::isIgnoreCaseContains(result, "error")) {
        g_fs_passed++;
        TEST_PASS << "FilesystemEditTextFileTool returns error for empty path" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemEditTextFileTool should return error for "
                     "empty path, got: "
                  << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_edit_text_file_empty_old_str(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",    testDir + "/test1.txt"},
        {"old_str", ""                    },
        {"new_str", "b"                   },
    };
    auto result = co_await tool.execute_async(args);
    if (utilxx_base::isIgnoreCaseContains(result, "error")) {
        g_fs_passed++;
        TEST_PASS << "FilesystemEditTextFileTool returns error for empty old_str" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemEditTextFileTool should return error for "
                     "empty old_str, got: "
                  << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_edit_text_file_single_replace(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto filePath = testDir + "/edit_test.txt";
    {
        std::ofstream f(filePath);
        f << "hello world\nfoo bar\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",    filePath     },
        {"old_str", "hello world"},
        {"new_str", "hi universe"},
    };
    auto result = co_await tool.execute_async(args);
    if (result == "success") {
        std::ifstream in(filePath);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (content.find("hi universe") != std::string::npos
            && content.find("hello world") == std::string::npos) {
            g_fs_passed++;
            TEST_PASS << "FilesystemEditTextFileTool single replace works" << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemEditTextFileTool single replace wrong "
                         "content: '"
                      << content << "'" << std::endl;
        }
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemEditTextFileTool single replace failed: " << result << std::endl;
    }
    co_return;
}

/// 每段只替换**第一处**匹配 (没有"替换全部"的模式: 要改多处就写多段)
asio::awaitable<void>
    test_edit_text_file_first_match_only(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto filePath = testDir + "/edit_first_match_test.txt";
    {
        std::ofstream f(filePath, std::ios::binary);
        f << "foo foo foo bar\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",    filePath},
        {"old_str", "foo"   },
        {"new_str", "baz"   },
    };
    auto result = co_await tool.execute_async(args);

    std::ifstream in(filePath, std::ios::binary);
    std::string   content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (result == "success" && content == "baz foo foo bar\n") {
        g_fs_passed++;
        TEST_PASS << "edit_text_file replaces only the first match" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file first-match-only failed: result='" << result << "' content='"
                  << content << "'" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_edit_text_file_no_match(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto filePath = testDir + "/edit_test.txt";
    auto tool     = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args     = utilxx_base::Json{
            {"path",    filePath                },
            {"old_str", "nonexistent_string_xyz"},
            {"new_str", "replacement"           },
    };
    try {
        auto result = co_await tool.execute_async(args);
        if (utilxx_base::isIgnoreCaseContains(result, "error")
            || utilxx_base::isIgnoreCaseContains(result, "no match")) {
            g_fs_passed++;
            TEST_PASS << "FilesystemEditTextFileTool returns error when no match found"
                      << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemEditTextFileTool should return error when no match found, "
                         "got: "
                      << result << std::endl;
        }
    } catch (const std::exception& e) {
        if (utilxx_base::isIgnoreCaseContains(e.what(), "no match")) {
            g_fs_passed++;
            TEST_PASS << "FilesystemEditTextFileTool throws when no match found: " << e.what()
                      << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "FilesystemEditTextFileTool unexpected exception when no match found: "
                      << e.what() << std::endl;
        }
    }
    co_return;
}

asio::awaitable<void>
    test_read_text_file_crlf(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto filePath = testDir + "/crlf_read_test.txt";
    {
        std::ofstream f(filePath, std::ios::binary);
        f << "alpha\r\nbeta\r\ngamma\r\n";
    }
    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};

    // 完整读取: 保留原始换行符 (CRLF 文件返回 CRLF 内容, 见插件注释:
    // read 保留原始内容、edit 规范化 LF 后匹配)
    auto args = utilxx_base::Json{
        {"path", filePath}
    };
    auto full     = co_await tool.execute_async(args);
    auto hasCRLF  = full.find("alpha\r\nbeta\r\ngamma\r\n") != std::string::npos;
    auto noBareLF = full.find("alpha\nbeta\ngamma\n") == std::string::npos;
    if (hasCRLF && noBareLF) {
        g_fs_passed++;
        TEST_PASS << "read_text_file preserves CRLF on full read" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "read_text_file CRLF full read failed, got: '" << full << "'" << std::endl;
    }

    // offset/limit 读取: 同样保留原始 `\r`
    auto args2 = utilxx_base::Json{
        {"path",   filePath},
        {"offset", 1       },
        {"limit",  1       },
    };
    auto part = co_await tool.execute_async(args2);
    auto partHasBeta
        = part.find("beta") != std::string::npos && part.find("alpha") == std::string::npos;
    if (partHasBeta) {
        g_fs_passed++;
        TEST_PASS << "read_text_file preserves CRLF on offset/limit read" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "read_text_file CRLF offset/limit read failed, got: '" << part << "'"
                  << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_edit_text_file_crlf_file(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    // CRLF 文件 + LF 形式的 old_str/new_str: 规范化后匹配成功, 写入磁盘统一为 LF
    auto filePath = testDir + "/crlf_edit_test.txt";
    {
        std::ofstream f(filePath, std::ios::binary);
        f << "hello world\r\nfoo bar\r\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",    filePath              },
        {"old_str", "hello world\nfoo bar"},
        {"new_str", "hi universe\nfoo bar"},
    };
    auto result = co_await tool.execute_async(args);
    if (result == "success") {
        std::ifstream in(filePath, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (content == "hi universe\nfoo bar\n") {
            g_fs_passed++;
            TEST_PASS << "edit_text_file matches LF old_str in CRLF file and writes LF"
                      << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "edit_text_file CRLF edit wrong content: '" << content << "'" << std::endl;
        }
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file CRLF edit failed: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_edit_text_file_lf_file_crlf_old(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    // LF 文件 + CRLF 形式的 old_str/new_str: 应匹配成功并保持文件为 LF
    auto filePath = testDir + "/lf_edit_crlf_old_test.txt";
    {
        std::ofstream f(filePath, std::ios::binary);
        f << "alpha\nbeta\ngamma\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",    filePath       },
        {"old_str", "alpha\r\nbeta"},
        {"new_str", "AA\r\nBB"     },
    };
    auto result = co_await tool.execute_async(args);
    if (result == "success") {
        std::ifstream in(filePath, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (content == "AA\nBB\ngamma\n") {
            g_fs_passed++;
            TEST_PASS << "edit_text_file matches CRLF old_str in LF file and keeps LF" << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "edit_text_file LF file CRLF old_str wrong content: '" << content << "'"
                      << std::endl;
        }
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file LF file CRLF old_str edit failed: " << result << std::endl;
    }
    co_return;
}

/// CRLF 文件 + LF 形式 old_str: 能匹配, 只替换第一处, 写入磁盘为 LF
asio::awaitable<void>
    test_edit_text_file_crlf_first_match(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto filePath = testDir + "/crlf_edit_first_test.txt";
    {
        std::ofstream f(filePath, std::ios::binary);
        f << "foo\r\nfoo\r\nfoo\r\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",    filePath},
        {"old_str", "foo"   },
        {"new_str", "baz"   },
    };
    auto result = co_await tool.execute_async(args);

    std::ifstream in(filePath, std::ios::binary);
    std::string   content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (result == "success" && content == "baz\nfoo\nfoo\n") {
        g_fs_passed++;
        TEST_PASS << "edit_text_file replaces first match on CRLF file and writes LF" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file CRLF first-match wrong: result='" << result << "' content='"
                  << content << "'" << std::endl;
    }
    co_return;
}

/// 读取文件全部内容 (二进制, 不做任何转换)
static std::string readAllBytes(const std::string& filePath) {
    std::ifstream in(filePath, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// 多段替换 (`edits` 数组) 的基本行为: 每段各替换一处, 一次调用改多处
asio::awaitable<void>
    test_edit_text_file_multi_segments(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto filePath = testDir + "/edit_segments_test.txt";
    {
        std::ofstream f(filePath, std::ios::binary);
        f << "alpha\r\nbeta\r\ngamma\r\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",  filePath},
        {"edits",
         utilxx_base::Json::array(
             {utilxx_base::Json{{"old_str", "alpha"}, {"new_str", "ALPHA"}},
              utilxx_base::Json{{"old_str", "beta\n"}, {"new_str", "BETA\n"}}}
         )                },
    };
    auto result = co_await tool.execute_async(args);
    // 结果文本: 单段与多段统一为 `success` (每段各替换一处, 无额外处数信息)
    if (result == "success") {
        g_fs_passed++;
        TEST_PASS << "edit_text_file multi segments result text correct" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file multi segments result text wrong: '" << result << "'"
                  << std::endl;
    }
    // CRLF 文件 + 第二段带 CRLF 的 LF 形式 old_str: 规范化后匹配, 写入磁盘为 LF
    const auto content = readAllBytes(filePath);
    if (content == "ALPHA\nBETA\ngamma\n") {
        g_fs_passed++;
        TEST_PASS << "edit_text_file multi segments applies every segment" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file multi segments wrong content: '" << content << "'"
                  << std::endl;
    }

    // 折叠头摘要: 两段增删行数求和 ("ALPHA" 替换一处 + "BETA" 替换一处)
    const auto segs = agentxx_fs_plugin::editSegmentsArg(args);
    const auto stat = agentxx_fs_plugin::diffStatTextOfSegments(segs);
    if (stat == "[+2 -2]") {
        g_fs_passed++;
        TEST_PASS << "diffStatTextOfSegments sums all segments" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "diffStatTextOfSegments wrong: '" << stat << "'" << std::endl;
    }
    co_return;
}

/// 多段替换按顺序生效: 后一段可以匹配前一段写进文件的文本
asio::awaitable<void> test_edit_text_file_multi_segments_sequential(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto filePath = testDir + "/edit_segments_seq_test.txt";
    {
        std::ofstream f(filePath);
        f << "foo\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",  filePath},
        {"edits",
         utilxx_base::Json::array(
             {utilxx_base::Json{{"old_str", "foo"}, {"new_str", "bar"}},
              utilxx_base::Json{{"old_str", "bar"}, {"new_str", "baz"}}}
         )                },
    };
    auto       result  = co_await tool.execute_async(args);
    const auto content = readAllBytes(filePath);
    if (result == "success" && content == "baz\n") {
        g_fs_passed++;
        TEST_PASS << "edit_text_file later segment matches text written by earlier segment"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file sequential segments failed: result='" << result
                  << "' content='" << content << "'" << std::endl;
    }
    co_return;
}

/// 任一段匹配不到: 整次调用失败且不写盘 (文件保持原样)
asio::awaitable<void> test_edit_text_file_multi_segments_atomic(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto filePath = testDir + "/edit_segments_atomic_test.txt";
    {
        // 二进制写入: 失败用例要按字节比对原内容 (文本模式会写成本地换行)
        std::ofstream f(filePath, std::ios::binary);
        f << "keep me\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",  filePath},
        {"edits",
         utilxx_base::Json::array(
             {utilxx_base::Json{{"old_str", "keep"}, {"new_str", "KEEP"}},
              utilxx_base::Json{{"old_str", "missing_text_xyz"}, {"new_str", "X"}}}
         )                },
    };
    auto       result = co_await tool.execute_async(args);
    const bool mentionsFailedSegment
        = result.find("[Error:") != std::string::npos && result.find("#2") != std::string::npos;
    const auto content = readAllBytes(filePath);
    if (mentionsFailedSegment && content == "keep me\n") {
        g_fs_passed++;
        TEST_PASS << "edit_text_file multi segments is all-or-nothing and names the failed item"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file multi segments atomicity failed: result='" << result
                  << "' content='" << content << "'" << std::endl;
    }
    co_return;
}

/// 多段替换: 同一段文本出现多次时, 每段也只替换**第一处**
asio::awaitable<void> test_edit_text_file_multi_segments_first_match(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto filePath = testDir + "/edit_segments_first_test.txt";
    {
        std::ofstream f(filePath, std::ios::binary);
        f << "a a a\nb b\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto args = utilxx_base::Json{
        {"path",  filePath},
        {"edits",
         utilxx_base::Json::array(
             {utilxx_base::Json{{"old_str", "a"}, {"new_str", "A"}},
              utilxx_base::Json{{"old_str", "b"}, {"new_str", "B"}}}
         )                },
    };
    const auto result  = co_await tool.execute_async(args);
    const auto content = readAllBytes(filePath);
    if (result == "success" && content == "A a a\nB b\n") {
        g_fs_passed++;
        TEST_PASS << "edit_text_file multi segments replace only the first match each" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file multi segments first-match failed: result='" << result
                  << "' content='" << content << "'" << std::endl;
    }
    co_return;
}

/// `edits` 的参数校验: 形状非法 / 段内缺字段 / 空段 / 与 old_str 同时给出 都报错
asio::awaitable<void>
    test_edit_text_file_edits_invalid_args(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    auto filePath = testDir + "/edit_segments_invalid_test.txt";
    {
        // 二进制写入: 失败用例要按字节比对原内容 (文本模式会写成本地换行)
        std::ofstream f(filePath, std::ios::binary);
        f << "abc\n";
    }
    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};

    /// 期望某组参数得到错误结果 (且文件保持原样)
    auto expectError
        = [&](const char* label, const utilxx_base::Json& args) -> asio::awaitable<void> {
        auto result = co_await tool.execute_async(args);
        if (result.find("[Error:") == 0) {
            g_fs_passed++;
            TEST_PASS << "edit_text_file rejects invalid args: " << label << std::endl;
        } else {
            g_fs_failed++;
            TEST_FAIL << "edit_text_file should reject invalid args (" << label << "), got: '"
                      << result << "'" << std::endl;
        }
        if (readAllBytes(filePath) != "abc\n") {
            g_fs_failed++;
            TEST_FAIL << "edit_text_file wrote file for invalid args: " << label << std::endl;
        }
        co_return;
    };

    co_await expectError(
        "edits empty array",
        utilxx_base::Json{
            {"path",  filePath                  },
            {"edits", utilxx_base::Json::array()}
    }
    );
    co_await expectError(
        "edits is a string",
        utilxx_base::Json{
            {"path",  filePath            },
            {"edits", "old_str -> new_str"}
    }
    );
    co_await expectError(
        "edits item is not an object",
        utilxx_base::Json{
            {"path",  filePath                       },
            {"edits", utilxx_base::Json::array({"a"})}
    }
    );
    co_await expectError(
        "edits item without old_str",
        utilxx_base::Json{
            {"path",  filePath                                                       },
            {"edits", utilxx_base::Json::array({utilxx_base::Json{{"new_str", "b"}}})}
    }
    );
    co_await expectError(
        "edits item without new_str",
        utilxx_base::Json{
            {"path",  filePath                                                       },
            {"edits", utilxx_base::Json::array({utilxx_base::Json{{"old_str", "a"}}})}
    }
    );
    co_await expectError(
        "both edits and old_str",
        utilxx_base::Json{
            {"path",    filePath                                                              },
            {"edits",
             utilxx_base::Json::array({utilxx_base::Json{{"old_str", "a"}, {"new_str", "b"}}})},
            {"old_str", "abc"                                                                 },
            {"new_str", "xyz"                                                                 },
    }
    );
    co_await expectError(
        "no replacement given",
        utilxx_base::Json{
            {"path", filePath}
    }
    );

    // `old_str` 与 `new_str` 相同的段不再是错误 (只给警告并跳过):
    // 全部段都相同时不读不写, 文件字节保持不变, 结果以 success 开头且带警告
    {
        auto result = co_await tool.execute_async(utilxx_base::Json{
            {"path",  filePath                                                                },
            {"edits",
             utilxx_base::Json::array({utilxx_base::Json{{"old_str", "a"}, {"new_str", "a"}}})}
        });
        XX_TEST_EXPECT_TRUE(result.starts_with("success"));
        XX_TEST_EXPECT_TRUE(result.find("[Warning:") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.find("#1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(readAllBytes(filePath) == "abc\n");
    }

    // 单个对象写法 (少写一层数组) 按单段处理: 与数组形态等价
    auto single = co_await tool.execute_async(utilxx_base::Json{
        {"path",  filePath                                                 },
        {"edits", utilxx_base::Json{{"old_str", "abc"}, {"new_str", "xyz"}}}
    });
    if (single == "success" && readAllBytes(filePath) == "xyz\n") {
        g_fs_passed++;
        TEST_PASS << "edit_text_file accepts single object `edits`" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file single object `edits` failed: '" << single << "'" << std::endl;
    }
    co_return;
}

/// `old_str` 与 `new_str` 相同的段只给警告, 不当作错误:
/// - 混合场景: 其余段照常应用, 警告指明未改动的是第几段
/// - 未改动段不要求在文件里能匹配到 (不报 `No match` 错误)
/// - 换行符规范化后才比较 (CRLF/LF 写法差异也算未改动)
/// - 单段旧写法 (old_str/new_str) 与数组写法一致
/// - 全部段都未改动时结果首行是 `success (no change)`, 文件字节保持原样
asio::awaitable<void> test_edit_text_file_unchanged_segment_warns(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto filePath = testDir + "/edit_unchanged_segment_test.txt";
    {
        std::ofstream f(filePath, std::ios::binary);
        f << "one\ntwo\nthree\n";
    }
    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};

    // 混合: #1 新旧相同 (且文件里根本没有 `zzz`), #2 真正替换
    {
        auto result = co_await tool.execute_async(utilxx_base::Json{
            {"path",  filePath                                                               },
            {"edits",
             utilxx_base::Json::array(
                 {
                     utilxx_base::Json{{"old_str", "zzz"}, {"new_str", "zzz"}},
                     utilxx_base::Json{{"old_str", "two"}, {"new_str", "TWO"}},
                 }
             )                                                                            }
        });
        XX_TEST_EXPECT_TRUE(result.starts_with("success"));
        XX_TEST_EXPECT_TRUE(result.find("[Error:") == std::string::npos);
        XX_TEST_EXPECT_TRUE(result.find("[Warning:") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.find("#1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.find("#2") == std::string::npos);
        XX_TEST_EXPECT_EQ(readAllBytes(filePath), std::string{"one\nTWO\nthree\n"});
    }

    // CRLF 的 old_str 与 LF 的 new_str: 规范化后相同 → 只警告, 文件不改写
    {
        auto result = co_await tool.execute_async(utilxx_base::Json{
            {"path",    filePath    },
            {"old_str", "one\r\n"},
            {"new_str", "one\n"  },
        });
        XX_TEST_EXPECT_TRUE(result.starts_with("success"));
        XX_TEST_EXPECT_TRUE(result.find("[Warning:") != std::string::npos);
        XX_TEST_EXPECT_EQ(readAllBytes(filePath), std::string{"one\nTWO\nthree\n"});
    }

    // 全部段都未改动: 首行标明没有实际修改, 警告列出全部段号
    {
        auto result = co_await tool.execute_async(utilxx_base::Json{
            {"path",  filePath                                                               },
            {"edits",
             utilxx_base::Json::array(
                 {
                     utilxx_base::Json{{"old_str", "one"}, {"new_str", "one"}},
                     utilxx_base::Json{{"old_str", "TWO"}, {"new_str", "TWO"}},
                 }
             )                                                                            }
        });
        XX_TEST_EXPECT_TRUE(result.starts_with("success (no change)"));
        XX_TEST_EXPECT_TRUE(result.find("#1 and #2") != std::string::npos);
        XX_TEST_EXPECT_EQ(readAllBytes(filePath), std::string{"one\nTWO\nthree\n"});
    }
    co_return;
}

/// 同步执行体与协程执行体对多段替换给出一致结果 (两条路径共用同一实现)
asio::awaitable<void> test_edit_text_file_multi_segments_sync_async_parity(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    const auto  workDir       = agentxx::tools::testResolvedWorkDir(agentContext);
    auto        syncFilePath  = testDir + "/edit_parity_sync.txt";
    auto        asyncFilePath = testDir + "/edit_parity_async.txt";
    const char* seed          = "one\ntwo\nthree\n";
    {
        std::ofstream f(syncFilePath);
        f << seed;
    }
    {
        std::ofstream f(asyncFilePath);
        f << seed;
    }

    auto makeArgs = [](const std::string& path) {
        return utilxx_base::Json{
            {"path",  path},
            {"edits",
             utilxx_base::Json::array(
                 {utilxx_base::Json{{"old_str", "one"}, {"new_str", "1"}},
                  utilxx_base::Json{{"old_str", "three"}, {"new_str", "3"}}}
             )            },
        };
    };

    auto syncResult  = agentxx_fs_test::fileEditExecute(makeArgs(syncFilePath), workDir);
    auto tool        = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto asyncResult = co_await tool.execute_async(makeArgs(asyncFilePath));

    if (syncResult == asyncResult && readAllBytes(syncFilePath) == readAllBytes(asyncFilePath)
        && readAllBytes(syncFilePath) == "1\ntwo\n3\n") {
        g_fs_passed++;
        TEST_PASS << "edit_text_file sync and async executors agree on multi segments" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit_text_file sync/async parity failed: sync='" << syncResult << "' async='"
                  << asyncResult << "'" << std::endl;
    }
    co_return;
}

/// `edits` 参数解析为替换段 (渲染侧读取同一份参数): 数组/单对象/旧写法 三种形态
asio::awaitable<void>
    test_edit_segments_arg_parsing(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    (void)agentContext;
    using agentxx_fs_plugin::editSegmentsArg;

    // 数组形态
    auto arrArgs = utilxx_base::Json{
        {"path",  "/a.txt"},
        {"edits",
         utilxx_base::Json::array(
             {utilxx_base::Json{{"old_str", "a"}, {"new_str", "b"}},
              utilxx_base::Json{{"old_str", "c"}, {"new_str", "d"}}}
         )                },
    };
    const auto arr = editSegmentsArg(arrArgs);
    XX_TEST_EXPECT_EQ(arr.size(), size_t{2});
    if (arr.size() == 2) {
        XX_TEST_EXPECT_EQ(arr[0].oldStr, std::string{"a"});
        XX_TEST_EXPECT_EQ(arr[0].newStr, std::string{"b"});
        XX_TEST_EXPECT_EQ(arr[1].oldStr, std::string{"c"});
        XX_TEST_EXPECT_EQ(arr[1].newStr, std::string{"d"});
    }

    // 单对象形态 (少写一层数组): 客户端直接拿到的已是数组 —— agent 写展示历史前
    // 按工具 schema 自愈过一次 (见 util::autoFixToolArgsTypes), 这里模拟同一步骤
    auto objArgs = utilxx_base::Json{
        {"path",  "/a.txt"                                             },
        {"edits", utilxx_base::Json{{"old_str", "a"}, {"new_str", "b"}}}
    };
    const auto editParams = utilxx_base::Json{
        {"type", "object"},
        {"properties",
         utilxx_base::Json{
             {"edits",
              utilxx_base::Json{
                  {"type", "array"},
                  {"items", utilxx_base::Json{{"type", "object"}}},
              }},
         }},
    };
    XX_TEST_EXPECT_TRUE(agentxx::util::autoFixToolArgsTypes(editParams, objArgs));
    const auto obj = editSegmentsArg(objArgs);
    XX_TEST_EXPECT_EQ(obj.size(), size_t{1});
    if (obj.size() == 1) {
        XX_TEST_EXPECT_EQ(obj[0].oldStr, std::string{"a"});
    }

    // 旧写法 (单段 old_str/new_str)
    auto legacyArgs = utilxx_base::Json{
        {"path",    "/a.txt"},
        {"old_str", "x"     },
        {"new_str", "y"     },
    };
    const auto legacy = editSegmentsArg(legacyArgs);
    XX_TEST_EXPECT_EQ(legacy.size(), size_t{1});
    if (legacy.size() == 1) {
        XX_TEST_EXPECT_EQ(legacy[0].oldStr, std::string{"x"});
        XX_TEST_EXPECT_EQ(legacy[0].newStr, std::string{"y"});
    }

    // 空参数 / 非对象: 空段列表 (调用方跳过摘要与 diff 片段)
    XX_TEST_EXPECT_EQ(editSegmentsArg(utilxx_base::Json::object()).size(), size_t{0});
    XX_TEST_EXPECT_EQ(editSegmentsArg(utilxx_base::Json{"x"}).size(), size_t{0});
    // 数组里的非对象元素跳过, 合法项照常取出
    auto mixedArgs = utilxx_base::Json{
        {"edits",
         utilxx_base::Json::array({"bad", utilxx_base::Json{{"old_str", "a"}, {"new_str", "b"}}})}
    };
    XX_TEST_EXPECT_EQ(editSegmentsArg(mixedArgs).size(), size_t{1});
    co_return;
}

asio::awaitable<void>
    test_glob_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};
    auto def  = tool.get_definition();
    if (def.name == "agentxx_filesystem_glob") {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool::get_definition() name correct" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_glob_empty_patterns(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};
    auto args = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array()},
    };
    auto result = co_await tool.execute_async(args);
    if (utilxx_base::isIgnoreCaseContains(result, "error")) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool returns error for empty file_patterns" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool should return error for empty "
                     "patterns, got: "
                  << result << std::endl;
    }
    co_return;
}

asio::awaitable<void> test_glob_find_files(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};
    auto args = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({testDir + "/*.txt"})},
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        || result.find("test2.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool finds files by pattern" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool glob failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void> test_glob_recursive(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};
    auto args = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({testDir + "/**/*.txt"})},
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("subtest.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool recursive glob finds subdirectory files" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool recursive glob failed, got: " << result << std::endl;
    }
    co_return;
}

/// 相对 glob 模式: 应自动转为绝对路径后匹配
asio::awaitable<void>
    test_glob_relative_pattern(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool   = agentxx::tools::FilesystemGlobTool{agentContext};
    auto relDir = testDirRelativeToCwd();
    auto args   = utilxx_base::Json{
          {"file_patterns", utilxx_base::Json::array({relDir + "/*.txt"})},
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool resolves relative pattern" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool relative pattern failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    auto def  = tool.get_definition();
    if (def.name == "agentxx_filesystem_grep") {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool::get_definition() name correct" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_empty_text_patterns(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    // text_patterns 与 regex_patterns 均为空: 应报错 (至少指定其一)
    auto args = utilxx_base::Json{
        {"text_patterns",  utilxx_base::Json::array()                    },
        {"regex_patterns", utilxx_base::Json::array()                    },
        {"file_patterns",  utilxx_base::Json::array({testDir + "/*.txt"})},
    };
    auto result = co_await tool.execute_async(args);
    if (utilxx_base::isIgnoreCaseContains(result, "error")) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool returns error for empty text_patterns" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool should return error for empty "
                     "text_patterns, got: "
                  << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_empty_file_patterns(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    auto args = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"hello"})},
        {"file_patterns", utilxx_base::Json::array()         },
    };
    auto result = co_await tool.execute_async(args);
    if (utilxx_base::isIgnoreCaseContains(result, "error")) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool returns error for empty file_patterns" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool should return error for empty "
                     "file_patterns, got: "
                  << result << std::endl;
    }
    co_return;
}

asio::awaitable<void> test_grep_text_search(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    // text_patterns 现为纯文本匹配 (开关已移除)
    auto args = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"hello"})           },
        {"file_patterns", utilxx_base::Json::array({testDir + "/*.txt"})},
        {"output_mode",   "files_with_matches"                          },
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test2.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool finds files containing text" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool text search failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_regex_search(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    // 正则搜索改由 regex_patterns 指定 (text_patterns 不再按正则解释)
    auto args = utilxx_base::Json{
        {"regex_patterns", utilxx_base::Json::array({"line[0-9]"})           },
        {"file_patterns",  utilxx_base::Json::array({testDir + "/test1.txt"})},
        {"output_mode",    "files_with_matches"                              },
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool regex search finds matches" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool regex search failed, got: " << result << std::endl;
    }
    co_return;
}

/// 双模式并集: text_patterns 与 regex_patterns 同时指定时, 结果应为两者并集
/// - 纯文本 "hello world" 仅命中 test2.txt; 正则 "line[0-9]" 仅命中 test1.txt;
///   同时搜索应两个文件都返回 (files_with_matches 模式单文件只输出一次)
asio::awaitable<void>
    test_grep_text_and_regex_union(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    auto args = utilxx_base::Json{
        {"text_patterns",  utilxx_base::Json::array({"hello world"})     },
        {"regex_patterns", utilxx_base::Json::array({"line[0-9]"})       },
        {"file_patterns",  utilxx_base::Json::array({testDir + "/*.txt"})},
        {"output_mode",    "files_with_matches"                          },
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") != std::string::npos
        && result.find("test2.txt") != std::string::npos
        && result.find("[Error:") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool text+regex union returns both files" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool text+regex union failed, got: " << result << std::endl;
    }
    co_return;
}

/// 双模式并集 + content: 同一文件同时被两种模式命中时组头只出现一次,
/// 同一行被两种模式命中时也只输出一次 (test2.txt 第 1 行 "hello world":
/// 文本 "hello" 与正则 "world" 均命中该行)
asio::awaitable<void>
    test_grep_text_and_regex_union_content(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    auto args = utilxx_base::Json{
        {"text_patterns",  utilxx_base::Json::array({"hello"})               },
        {"regex_patterns", utilxx_base::Json::array({"world"})               },
        {"file_patterns",  utilxx_base::Json::array({testDir + "/test2.txt"})},
        {"output_mode",    "content"                                         },
    };
    auto result = co_await tool.execute_async(args);
    // 文本 "hello" 与正则 "world" 都命中 test2.txt 第 1 行, 应只输出一行且组头一次
    size_t headerCount = 0;
    for (auto pos = result.find("test2.txt:\n"); pos != std::string::npos;
         pos      = result.find("test2.txt:\n", pos + 1)) {
        ++headerCount;
    }
    if (headerCount == 1 && result.find("\n1:hello world\n") != std::string::npos
        && result.find("[Error:") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool text+regex union content dedup works" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool text+regex union content failed, got: " << result
                  << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_content_mode(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    auto args = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"hello"})               },
        {"file_patterns", utilxx_base::Json::array({testDir + "/test2.txt"})},
        {"output_mode",   "content"                                         },
    };
    auto result = co_await tool.execute_async(args);
    // content 模式现在返回按文件分组的文本格式: 每文件组头 "{filepath}:" 仅出现一次,
    // 之后每行为 "行号:整行内容" (同 grep -n 且减少文件路径重复)
    // test2.txt 第 1 行是 "hello world", 应输出组头 ".../test2.txt:" 与行 "1:hello world"
    bool hasFileHeader = result.find("test2.txt:\n") != std::string::npos;
    bool hasMatchLine  = result.find("\n1:hello world\n") != std::string::npos;
    // 不应再出现旧的逐行路径前缀格式 (file:line:content)
    bool noLegacyFormat = result.find("test2.txt:1:") == std::string::npos;
    if (hasFileHeader && hasMatchLine && noLegacyFormat) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool content mode returns grouped-by-file format" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool content mode grouped format incorrect, got: " << result
                  << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_content_grouped_multi_files(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    // 多文件 content 模式: 每个文件应有独立的组头 "{filepath}:",
    // 且每个文件的组头仅出现一次 (减少路径重复), 各文件行归属自己的组头之下
    auto args = utilxx_base::Json{
        {"regex_patterns",     utilxx_base::Json::array({".*e.*"})           },
        {"file_patterns",      utilxx_base::Json::array({testDir + "/*.txt"})},
        {"output_mode",        "content"                                     },
        {"max_count_per_file", 1                                             },
    };
    auto result = co_await tool.execute_async(args);

    auto countSubstr = [](const std::string& text, std::string_view sub) -> size_t {
        size_t count = 0;
        for (auto pos = text.find(sub); pos != std::string::npos; pos = text.find(sub, pos + 1)) {
            ++count;
        }
        return count;
    };

    // test1.txt / test2.txt 均为非空文本且含字符 'e', 各应恰好输出一个组头
    size_t header1 = countSubstr(result, "test1.txt:\n");
    size_t header2 = countSubstr(result, "test2.txt:\n");
    if (header1 == 1 && header2 == 1) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool content mode groups output per file header" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool expected exactly one group header per file "
                     "(test1.txt=1, test2.txt=1), got "
                  << header1 << "/" << header2 << ", result: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_case_insensitive(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    // 搜索 "HELLO" (大写), case_sensitive=false 应匹配到 "hello world"
    auto args = utilxx_base::Json{
        {"text_patterns",  utilxx_base::Json::array({"HELLO"})               },
        {"file_patterns",  utilxx_base::Json::array({testDir + "/test2.txt"})},
        {"output_mode",    "files_with_matches"                              },
        {"case_sensitive", false                                             },
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test2.txt") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool case_insensitive search works" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool case_insensitive search failed, got: " << result
                  << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_case_sensitive_default(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    // 搜索 "HELLO" (大写), 默认 case_sensitive=true 不应匹配到 "hello world"
    auto args = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"HELLO"})               },
        {"file_patterns", utilxx_base::Json::array({testDir + "/test2.txt"})},
        {"output_mode",   "files_with_matches"                              },
    };
    auto result = co_await tool.execute_async(args);
    // 应该报错 (无匹配), 而不是返回 test2.txt
    if (result.find("test2.txt") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool default case_sensitive=true works" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool should not match with wrong case, got: " << result
                  << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_max_count_per_file(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    // test1.txt 有 line1~line5, 搜索 "line" 应匹配 5 次, 限制 max_count_per_file=2
    auto args = utilxx_base::Json{
        {"text_patterns",      utilxx_base::Json::array({"line"})                },
        {"file_patterns",      utilxx_base::Json::array({testDir + "/test1.txt"})},
        {"output_mode",        "files_with_matches"                              },
        {"max_count_per_file", 2                                                 },
    };
    auto result = co_await tool.execute_async(args);
    // 应输出 test1.txt:2 (限制为 2)
    if (result.find("test1.txt:2") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool max_count_per_file works" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool max_count_per_file failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_grep_context_lines(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    // test1.txt: line1\nline2\nline3\nline4\nline5\n
    // 搜索 "line3", context_lines=1, 应输出第 2,3,4 行
    auto args = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"line3"})               },
        {"file_patterns", utilxx_base::Json::array({testDir + "/test1.txt"})},
        {"output_mode",   "content"                                         },
        {"context_lines", 1                                                 },
    };
    auto result = co_await tool.execute_async(args);
    // 分组格式下组头 "{filepath}:" 仅一次; 匹配行用 `:` 分隔, 上下文行用 `-` 分隔
    // (同 grep -C), 行前缀不再重复文件路径
    bool hasFileHeader  = result.find("test1.txt:\n") != std::string::npos;
    bool hasMatchLine   = result.find("\n3:line3") != std::string::npos;
    bool hasContextPrev = result.find("\n2-line2") != std::string::npos;
    bool hasContextNext = result.find("\n4-line4") != std::string::npos;
    if (hasFileHeader && hasMatchLine && hasContextPrev && hasContextNext) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool context_lines works" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool context_lines failed, got: " << result << std::endl;
    }
    co_return;
}

/// grep 正则行首/行尾锚点: 与 grep -E 一样按行匹配, 不是只看整段文本的开头与结尾
asio::awaitable<void>
    test_grep_regex_line_anchors(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto dir = testDir + "/grep_line_anchors";
    removeQuiet(dir);
    writeTextFileQuiet(
        dir + "/doc.md",
        "intro line\n"
        "# Heading 1\n"
        "normal text\n"
        "## Heading 2\n"
        "### Heading 3\n"
        "#### Deep heading\n"
        "#no-space\n"
        "ends with a hash #\n"
        "last line\n"
    );
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};

    // ^#{1,3} : 只命中 1~3 个 # 开头且后跟空格的行 (第 2、4、5 行)
    auto levelContent = co_await tool.execute_async(utilxx_base::Json{
        {"regex_patterns", utilxx_base::Json::array({"^#{1,3} "})     },
        {"file_patterns",  utilxx_base::Json::array({dir + "/doc.md"})},
        {"output_mode",    "content"                                  },
    });
    const bool levelOk = levelContent.find("\n2:# Heading 1\n") != std::string::npos
                      && levelContent.find("\n4:## Heading 2\n") != std::string::npos
                      && levelContent.find("\n5:### Heading 3\n") != std::string::npos
                      && levelContent.find("Deep heading") == std::string::npos
                      && levelContent.find("#no-space") == std::string::npos;

    // ^#+ : 所有以 # 开头的行都命中 (第 2、4、5、6、7 行), 共 5 处
    auto hashCount = co_await tool.execute_async(utilxx_base::Json{
        {"regex_patterns", utilxx_base::Json::array({"^#+"})          },
        {"file_patterns",  utilxx_base::Json::array({dir + "/doc.md"})},
        {"output_mode",    "files_with_matches"                       },
    });
    const bool hashCountOk = hashCount.find("doc.md:5") != std::string::npos
                          && hashCount.find("[Error:") == std::string::npos;

    // heading$ : 行尾锚点也按行生效, 只命中第 6 行
    auto endAnchor = co_await tool.execute_async(utilxx_base::Json{
        {"regex_patterns", utilxx_base::Json::array({"heading$"})     },
        {"file_patterns",  utilxx_base::Json::array({dir + "/doc.md"})},
        {"output_mode",    "content"                                  },
    });
    const bool endOk = endAnchor.find("\n6:#### Deep heading\n") != std::string::npos
                    && endAnchor.find("Heading 1") == std::string::npos;

    if (levelOk && hashCountOk && endOk) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool regex line anchors match per line" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool regex line anchors failed, levelContent: "
                  << levelContent << " hashCount: " << hashCount << " endAnchor: " << endAnchor
                  << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

asio::awaitable<void> test_glob_type_filter(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};
    // 只匹配目录
    auto args = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({testDir + "/*"})},
        {"type",          "dir"                                     },
    };
    auto result = co_await tool.execute_async(args);
    // 应包含 subdir, 不应包含 test1.txt
    if (result.find("subdir") != std::string::npos
        && result.find("test1.txt") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool type filter works" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool type filter failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_glob_exclude_patterns(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};
    // 匹配所有 txt, 排除 test1.txt
    auto args = utilxx_base::Json{
        {"file_patterns",    utilxx_base::Json::array({testDir + "/*.txt"})    },
        {"exclude_patterns", utilxx_base::Json::array({testDir + "/test1.txt"})},
    };
    auto result = co_await tool.execute_async(args);
    // 应包含 test2.txt, 不应包含 test1.txt
    if (result.find("test2.txt") != std::string::npos
        && result.find("test1.txt") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool exclude_patterns works" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool exclude_patterns failed, got: " << result << std::endl;
    }
    co_return;
}

/// glob 路径匹配固定为大小写敏感 (case-insensitive 支持已移除):
/// 大写模式匹配小写文件应失败
asio::awaitable<void>
    test_glob_case_sensitive(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};
    // testDir 下只有小写 test1.txt, 大写模式应匹配不到 (大小写敏感)
    auto args = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({testDir + "/TEST1.TXT"})},
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test1.txt") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool path matching is case-sensitive" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool case-sensitive failed, got: " << result << std::endl;
    }
    co_return;
}

/// max_depth 过滤 (glob 库 static_prefix + path_depth):
/// `{testDir}/**/*.txt` 递归匹配, max_depth=1 时 subdir/subtest.txt (深度 2) 应被排除
asio::awaitable<void> test_glob_max_depth(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};
    auto args = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({testDir + "/**/*.txt"})},
        {"max_depth",     1                                                },
    };
    auto result = co_await tool.execute_async(args);
    // 顶层 test1.txt 应保留, subdir/subtest.txt 应被 max_depth 排除
    if (result.find("test1.txt") != std::string::npos
        && result.find("subtest.txt") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool max_depth excludes deeper entries" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool max_depth failed, got: " << result << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_glob_non_recursive(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};
    // 不含 `**` 的模式不应递归: *.txt 只匹配当前目录
    auto args = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({testDir + "/*.txt"})},
    };
    auto result = co_await tool.execute_async(args);
    // 应包含 test1.txt, test2.txt, 不应包含 subdir/subtest.txt
    if (result.find("test1.txt") != std::string::npos
        && result.find("subtest.txt") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool non-recursive glob does not descend into subdirs"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool non-recursive glob failed, got: " << result << std::endl;
    }
    co_return;
}

/// 回归测试: 工作协程快速失败 (file_patterns 无匹配) 时, 必须立即返回真实错误,
/// 而不能被 `workFuture || timer` 的 wait_for_one_success 语义拖到满超时才返回
asio::awaitable<void>
    test_grep_no_match_fail_fast(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    auto args = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"never_match_any_text"})     },
        {"file_patterns", utilxx_base::Json::array({testDir + "/no_such_dir/**"})},
        {"timeout",       60                                                     }, // 修复前会白等 60s
    };
    auto t0     = std::chrono::steady_clock::now();
    auto result = co_await tool.execute_async(args);
    auto ms     = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0
    )
                  .count();
    // 应返回真实错误而不是 "timed out", 且耗时远小于 timeout
    if (result.find("No match") != std::string::npos && ms < 10000) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool fail-fast returns real error in " << ms << " ms"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool should return real error immediately, got: " << result
                  << " elapsed: " << ms << " ms" << std::endl;
    }
    co_return;
}

/// 回归测试: `**/*` 模式会匹配到目录, grep 应跳过目录继续搜索文件, 而不是报错
asio::awaitable<void>
    test_grep_skip_directories(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    auto args = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"hello world"})    },
        {"file_patterns", utilxx_base::Json::array({testDir + "/**/*"})},
        {"output_mode",   "files_with_matches"                         },
    };
    auto result = co_await tool.execute_async(args);
    if (result.find("test2.txt") != std::string::npos
        && result.find("[Error:") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool skips directories in glob results" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool should skip dirs and search files, got: " << result
                  << std::endl;
    }
    co_return;
}

/// 内存压力测试: 循环多次调用 grep, 用于排查内存泄漏/堆损坏
asio::awaitable<void> test_grep_mem_stress(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    namespace fs = std::filesystem;
    // 构造较大测试目录: 100 个文件, 便于观察内存行为
    auto stressDir = testDir + "/stress";
    fs::create_directories(stressDir);
    for (int i = 0; i < 100; i++) {
        std::ofstream f(stressDir + "/f" + std::to_string(i) + ".txt");
        for (int j = 0; j < 10; j++) {
            f << "stress line token_" << i << " num " << j << "\n";
        }
    }
    fs::create_directories(stressDir + "/sub");
    for (int i = 0; i < 10; i++) {
        std::ofstream f(stressDir + "/sub/s" + std::to_string(i) + ".cpp");
        f << "int func" << i << "() { return " << i << "; }\n";
    }

    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};

    auto rssKB = []() -> long {
        std::ifstream f("/proc/self/status");
        std::string   line;
        while (std::getline(f, line)) {
            if (line.rfind("VmRSS:", 0) == 0) {
                return std::stol(line.substr(6));
            }
        }
        return -1;
    };

    // 正则 + files_with_matches
    auto args = utilxx_base::Json{
        {"regex_patterns", utilxx_base::Json::array({"token_\\d+", "func\\d+"})},
        {"file_patterns",  utilxx_base::Json::array({stressDir + "/**/*"})     },
    };
    auto rss0 = rssKB();
    for (int i = 0; i < 30; i++) {
        auto r = co_await tool.execute_async(args);
        if (r.empty()) {
            g_fs_failed++;
            TEST_FAIL << "grep stress regex iter " << i << " returned empty" << std::endl;
            co_return;
        }
    }
    auto rss1 = rssKB();

    // 纯文本 (AhoCorasick) + content 模式
    auto args2 = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"token_5", "func3"}) },
        {"file_patterns", utilxx_base::Json::array({stressDir + "/**/*"})},
        {"output_mode",   "content"                                      },
    };
    for (int i = 0; i < 30; i++) {
        auto r = co_await tool.execute_async(args2);
        if (r.empty()) {
            g_fs_failed++;
            TEST_FAIL << "grep stress plain iter " << i << " returned empty" << std::endl;
            co_return;
        }
    }
    auto rss2 = rssKB();

    TEST_INFO << "grep stress RSS: start=" << rss0 << "KB after_regex30=" << rss1
              << "KB after_plain30=" << rss2 << "KB" << std::endl;
    g_fs_passed++;
    TEST_PASS << "FilesystemGrepTool stress 60 iterations ok" << std::endl;
}

/// 回归测试: glob 遍历含 Unicode/GBK外字符的目录树 (如 "utf8_dir_ßµ™∃")
/// 验证 1) recursive glob 遍历不抛异常且无损保留 UTF-8 字符;
///      2) 非 ASCII 字面模式直接匹配该目录下的文件
asio::awaitable<void>
    test_glob_unicode_paths(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs    = std::filesystem;
    auto unicodeDir = testDir + "/utf8_glob_ßµ™∃";
    fs::create_directories(utilxx_base::utf8ToPath(unicodeDir));
    {
        std::ofstream f(utilxx_base::utf8ToPath(unicodeDir + "/sample.txt"));
        f << "unicode glob content\n";
    }

    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};

    // 1) 递归 glob: 应能遍历该目录且路径中包含 UTF-8 字符 (不抛异常)
    auto argsRec = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({testDir + "/**/*"})},
        {"limit",         0                                            },
    };
    auto resRec        = co_await tool.execute_async(argsRec);
    bool hasFile       = resRec.find("sample.txt") != std::string::npos;
    bool hasUnicodeDir = resRec.find("utf8_glob_ßµ™∃") != std::string::npos;

    // 2) 直接用含非 ASCII 字符的 pattern 匹配
    auto argsDirect = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({unicodeDir + "/*.txt"})},
    };
    auto resDirect      = co_await tool.execute_async(argsDirect);
    bool hasDirectMatch = resDirect.find("sample.txt") != std::string::npos;

    fs::remove_all(utilxx_base::utf8ToPath(unicodeDir));

    if (hasFile && hasUnicodeDir && hasDirectMatch) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool handles Unicode/non-GBK directory paths" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool Unicode path failed, resRec: " << resRec
                  << ", resDirect: " << resDirect << std::endl;
    }
    co_return;
}

/// 回归测试: grep 遍历含 Unicode/GBK外字符的目录树并检索文件内容
/// 验证 MSVC 下 fs::path 窄化不会抛 ERROR_NO_UNICODE_TRANSLATION
asio::awaitable<void>
    test_grep_unicode_path_and_content(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs    = std::filesystem;
    auto unicodeDir = testDir + "/utf8_grep_ßµ™∃";
    fs::create_directories(utilxx_base::utf8ToPath(unicodeDir));
    {
        std::ofstream f(utilxx_base::utf8ToPath(unicodeDir + "/target.txt"));
        f << "match_token_in_unicode_dir_12345\nother content\n";
    }

    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    auto args = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"match_token_in_unicode_dir"})},
        {"file_patterns", utilxx_base::Json::array({testDir + "/**/*"})           },
        {"output_mode",   "files_with_matches"                                    },
    };
    auto result   = co_await tool.execute_async(args);
    bool hasMatch = result.find("target.txt") != std::string::npos
                    && result.find("[Error:") == std::string::npos;

    fs::remove_all(utilxx_base::utf8ToPath(unicodeDir));

    if (hasMatch) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool searches inside Unicode/non-GBK directory paths"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool Unicode search failed, got: " << result << std::endl;
    }
    co_return;
}

/// 回归测试: grep 多 pattern 场景下单 pattern 失败/无匹配被 catchError 隔离,
/// 其余有效 pattern 仍能正常命中
asio::awaitable<void>
    test_grep_multi_pattern_fault_tolerance(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};
    // 传入两个 pattern: 一个是指向不存在目录的 pattern, 另一个是指向有效文件的 pattern
    auto args = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"hello world"})                               },
        {"file_patterns",
         utilxx_base::Json::array({testDir + "/no_such_sub_dir/**/*.txt", testDir + "/test2.txt"})},
        {"output_mode",   "files_with_matches"                                                    },
    };
    auto result = co_await tool.execute_async(args);
    // 有效 pattern (test2.txt) 应正常命中并返回, 不应因前一个 pattern 为空或报错而整体失败
    if (result.find("test2.txt") != std::string::npos
        && result.find("[Error:") == std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool multi-pattern fault tolerance (catchError) works"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool multi-pattern fault tolerance failed, got: " << result
                  << std::endl;
    }
    co_return;
}

/// 中文/UTF-8 路径测试: list 工具遍历含中文的目录与子目录
asio::awaitable<void>
    test_list_file_chinese_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs    = std::filesystem;
    auto chineseDir = testDir + "/中文测试目录_列表";
    auto subDir     = chineseDir + "/子目录_一级";
    fs::create_directories(utilxx_base::utf8ToPath(subDir));
    {
        std::ofstream f1(utilxx_base::utf8ToPath(chineseDir + "/中文文件_一.txt"));
        f1 << "文件1内容\n";
    }
    {
        std::ofstream f2(utilxx_base::utf8ToPath(subDir + "/深层中文文件.txt"));
        f2 << "深层内容\n";
    }

    auto tool = agentxx::tools::FileSystemListTool{agentContext};

    // 1) 非递归列出
    auto argsNonRec = utilxx_base::Json{
        {"path",      chineseDir},
        {"recursive", false     }
    };
    auto resNonRec = co_await tool.execute_async(argsNonRec);
    bool hasFile1  = resNonRec.find("中文文件_一.txt") != std::string::npos;
    bool hasSubDir = resNonRec.find("子目录_一级") != std::string::npos;
    bool noSubFile = resNonRec.find("深层中文文件.txt") == std::string::npos;

    // 2) 递归列出
    auto argsRec = utilxx_base::Json{
        {"path",      chineseDir},
        {"recursive", true      }
    };
    auto resRec     = co_await tool.execute_async(argsRec);
    bool hasSubFile = resRec.find("深层中文文件.txt") != std::string::npos;

    fs::remove_all(utilxx_base::utf8ToPath(chineseDir));

    if (hasFile1 && hasSubDir && noSubFile && hasSubFile) {
        g_fs_passed++;
        TEST_PASS << "FileSystemListTool handles Chinese/UTF-8 path listing" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FileSystemListTool Chinese path listing failed, resNonRec: " << resNonRec
                  << ", resRec: " << resRec << std::endl;
    }
    co_return;
}

/// 中文/UTF-8 路径测试: read 工具读取含中文路径的文本文件 (全部 + offset/limit)
asio::awaitable<void>
    test_read_text_file_chinese_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs    = std::filesystem;
    auto chineseDir = testDir + "/中文测试目录_读取";
    fs::create_directories(utilxx_base::utf8ToPath(chineseDir));
    auto filePath = chineseDir + "/读取测试文件_中文.txt";
    {
        std::ofstream f(utilxx_base::utf8ToPath(filePath));
        f << "第一行中文数据\n第二行关键内容\n第三行结束行\n";
    }

    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};

    // 1) 全部读取 (异步/stream_file)
    auto argsFull = utilxx_base::Json{
        {"path", filePath}
    };
    auto resFull = co_await tool.execute_async(argsFull);
    bool fullOk  = resFull.find("第一行中文数据") != std::string::npos
                  && resFull.find("第三行结束行") != std::string::npos;

    // 2) 分段读取 (offset + limit)
    auto argsSlice = utilxx_base::Json{
        {"path",   filePath},
        {"offset", 1       },
        {"limit",  1       }
    };
    auto resSlice = co_await tool.execute_async(argsSlice);
    bool sliceOk  = resSlice.find("第二行关键内容") != std::string::npos
                   && resSlice.find("第一行中文数据") == std::string::npos;

    // 3) 同步执行体直测
    auto resSyncFull  = agentxx_fs_test::fileReadExecute(argsFull, testDir);
    auto resSyncSlice = agentxx_fs_test::fileReadExecute(argsSlice, testDir);
    bool syncOk       = resSyncFull.find("第一行中文数据") != std::string::npos
                  && resSyncSlice.find("第二行关键内容") != std::string::npos;

    fs::remove_all(utilxx_base::utf8ToPath(chineseDir));

    if (fullOk && sliceOk && syncOk) {
        g_fs_passed++;
        TEST_PASS << "FilesystemReadTextFileTool handles Chinese/UTF-8 path reading" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemReadTextFileTool Chinese path reading failed, resFull: " << resFull
                  << ", resSlice: " << resSlice << std::endl;
    }
    co_return;
}

/// 中文/UTF-8 路径测试: write 工具在多层中文路径下创建与覆盖文件
asio::awaitable<void>
    test_write_file_chinese_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs    = std::filesystem;
    auto chineseDir = testDir + "/中文测试目录_写入/多层子目录";
    auto filePath   = chineseDir + "/新建中文文件.txt";

    auto tool = agentxx::tools::FilesystemWriteFileTool{agentContext};

    // 1) 首次创建: 自动创建多层中文父目录
    auto argsCreate = utilxx_base::Json{
        {"path",      filePath                 },
        {"content",   "中文内容第一版\n"},
        {"overwrite", false                    }
    };
    auto resCreate = co_await tool.execute_async(argsCreate);
    bool createOk  = (resCreate == "success") && fs::exists(utilxx_base::utf8ToPath(filePath));

    // 2) overwrite=false 再次写入应报错
    bool noOverwriteThrew = false;
    try {
        auto out = co_await tool.execute_async(argsCreate);
        if (utilxx_base::isIgnoreCaseContains(out, "error")
            || utilxx_base::isIgnoreCaseContains(out, "already exist")) {
            noOverwriteThrew = true;
        }
    } catch (const std::exception& e) {
        noOverwriteThrew = utilxx_base::isIgnoreCaseContains(e.what(), "already exist")
                           || utilxx_base::isIgnoreCaseContains(e.what(), "error");
        if (!noOverwriteThrew) {
            TEST_FAIL << "unexpected exception on overwrite=false: " << e.what() << std::endl;
        }
    } catch (...) {
        // 非标准异常不算通过
        noOverwriteThrew = false;
    }

    // 3) overwrite=true 成功覆盖
    auto argsOverwrite = utilxx_base::Json{
        {"path",      filePath                    },
        {"content",   "覆盖后的中文内容\n"},
        {"overwrite", true                        }
    };
    auto resOverwrite = co_await tool.execute_async(argsOverwrite);
    bool overwriteOk  = (resOverwrite == "success");

    // 验证文件内容
    std::string readContent;
    {
        std::ifstream in(utilxx_base::utf8ToPath(filePath));
        readContent
            = std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    bool contentOk = readContent.find("覆盖后的中文内容") != std::string::npos;

    // 4) 同步版 write 直测
    auto syncFilePath = chineseDir + "/同步写入文件.txt";
    auto syncArgs     = utilxx_base::Json{
            {"path",      syncFilePath          },
            {"content",   "同步中文写入\n"},
            {"overwrite", true                  }
    };
    auto syncRes = agentxx_fs_test::fileWriteExecute(syncArgs, testDir);
    bool syncOk  = (syncRes == "success") && fs::exists(utilxx_base::utf8ToPath(syncFilePath));

    fs::remove_all(utilxx_base::utf8ToPath(testDir + "/中文测试目录_写入"));

    if (createOk && noOverwriteThrew && overwriteOk && contentOk && syncOk) {
        g_fs_passed++;
        TEST_PASS << "FilesystemWriteFileTool handles Chinese/UTF-8 path writing" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemWriteFileTool Chinese path write failed, createOk: " << createOk
                  << ", noOverwriteThrew: " << noOverwriteThrew << ", overwriteOk: " << overwriteOk
                  << ", contentOk: " << contentOk << ", syncOk: " << syncOk << std::endl;
    }
    co_return;
}

/// 中文/UTF-8 路径测试: edit 工具在中文路径下做单处/多处替换
asio::awaitable<void>
    test_edit_text_file_chinese_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs    = std::filesystem;
    auto chineseDir = testDir + "/中文测试目录_编辑";
    fs::create_directories(utilxx_base::utf8ToPath(chineseDir));
    auto filePath = chineseDir + "/编辑目标文件_中文.txt";
    {
        std::ofstream f(utilxx_base::utf8ToPath(filePath));
        f << "前缀行\n目标旧字符串_AAA\n中间行\n目标旧字符串_AAA\n后缀行\n";
    }

    auto tool = agentxx::tools::FilesystemEditTextFileTool{agentContext};

    // 1) 单处替换
    auto argsSingle = utilxx_base::Json{
        {"path",    filePath                   },
        {"old_str", "目标旧字符串_AAA"   },
        {"new_str", "已替换新字符串_BBB"}
    };
    auto resSingle = co_await tool.execute_async(argsSingle);
    bool singleOk  = (resSingle == "success");

    // 2) 再替换剩余的一处 (每段只替换第一处)
    auto argsMulti = utilxx_base::Json{
        {"path",    filePath                   },
        {"old_str", "目标旧字符串_AAA"   },
        {"new_str", "已替换新字符串_CCC"}
    };
    auto resMulti = co_await tool.execute_async(argsMulti);
    bool multiOk  = (resMulti == "success");

    // 验证文件最终内容
    std::string readContent;
    {
        std::ifstream in(utilxx_base::utf8ToPath(filePath));
        readContent
            = std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    bool contentOk = readContent.find("已替换新字符串_BBB") != std::string::npos
                     && readContent.find("已替换新字符串_CCC") != std::string::npos
                     && readContent.find("目标旧字符串_AAA") == std::string::npos;

    // 3) 同步版 edit 直测
    auto syncArgs = utilxx_base::Json{
        {"path",    filePath                   },
        {"old_str", "已替换新字符串_BBB"},
        {"new_str", "同步替换新内容"    }
    };
    auto syncRes = agentxx_fs_test::fileEditExecute(syncArgs, testDir);
    bool syncOk  = (syncRes == "success");

    fs::remove_all(utilxx_base::utf8ToPath(chineseDir));

    if (singleOk && multiOk && contentOk && syncOk) {
        g_fs_passed++;
        TEST_PASS << "FilesystemEditTextFileTool handles Chinese/UTF-8 path editing" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemEditTextFileTool Chinese path edit failed, resSingle: " << resSingle
                  << ", resMulti: " << resMulti << ", contentOk: " << contentOk
                  << ", syncOk: " << syncOk << std::endl;
    }
    co_return;
}

/// 中文/UTF-8 路径测试: glob 工具匹配中文目录和中文文件名
asio::awaitable<void>
    test_glob_chinese_paths(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs    = std::filesystem;
    auto chineseDir = testDir + "/中文测试目录_通配符/子目录_中文";
    fs::create_directories(utilxx_base::utf8ToPath(chineseDir));
    {
        std::ofstream f1(utilxx_base::utf8ToPath(chineseDir + "/文档_一.txt"));
        f1 << "content1\n";
        std::ofstream f2(utilxx_base::utf8ToPath(chineseDir + "/文档_二.log"));
        f2 << "content2\n";
    }

    auto tool = agentxx::tools::FilesystemGlobTool{agentContext};

    // 1) 递归 pattern 匹配中文目录下的 .txt
    auto argsRec = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({testDir + "/中文测试目录_通配符/**/*.txt"})},
    };
    auto resRec = co_await tool.execute_async(argsRec);
    bool recOk  = resRec.find("文档_一.txt") != std::string::npos
                 && resRec.find("文档_二.log") == std::string::npos;

    // 2) 直接用含中文的 pattern 匹配
    auto argsDirect = utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({chineseDir + "/*"})},
    };
    auto resDirect = co_await tool.execute_async(argsDirect);
    bool directOk  = resDirect.find("文档_一.txt") != std::string::npos
                    && resDirect.find("文档_二.log") != std::string::npos;

    fs::remove_all(utilxx_base::utf8ToPath(testDir + "/中文测试目录_通配符"));

    if (recOk && directOk) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGlobTool handles Chinese/UTF-8 pattern and path matching"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGlobTool Chinese path matching failed, resRec: " << resRec
                  << ", resDirect: " << resDirect << std::endl;
    }
    co_return;
}

/// 中文/UTF-8 路径测试: grep 工具在中文路径与中文内容下搜索
asio::awaitable<void>
    test_grep_chinese_path_and_content(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs    = std::filesystem;
    auto chineseDir = testDir + "/中文测试目录_检索";
    fs::create_directories(utilxx_base::utf8ToPath(chineseDir));
    auto filePath = chineseDir + "/检索目标_中文.txt";
    {
        std::ofstream f(utilxx_base::utf8ToPath(filePath));
        f << "首行无用数据\n检索特征码_中文关键字_98765\n末行结束\n";
    }

    auto tool = agentxx::tools::FilesystemGrepTool{agentContext};

    // 1) files_with_matches 文本搜索
    auto argsFwm = utilxx_base::Json{
        {"text_patterns", utilxx_base::Json::array({"检索特征码_中文关键字"})},
        {"file_patterns", utilxx_base::Json::array({chineseDir + "/*.txt"})            },
        {"output_mode",   "files_with_matches"                                         }
    };
    auto resFwm = co_await tool.execute_async(argsFwm);
    bool fwmOk  = resFwm.find("检索目标_中文.txt") != std::string::npos
                 && resFwm.find("[Error:") == std::string::npos;

    // 2) content 模式正则搜索
    auto argsContent = utilxx_base::Json{
        {"regex_patterns", utilxx_base::Json::array({R"(检索特征码_中文关键字_\d+)"})},
        {"file_patterns",  utilxx_base::Json::array({testDir + "/**/*.txt"})                   },
        {"output_mode",    "content"                                                           }
    };
    auto resContent = co_await tool.execute_async(argsContent);
    bool contentOk  = resContent.find("检索目标_中文.txt") != std::string::npos
                     && resContent.find("检索特征码_中文关键字_98765") != std::string::npos;

    fs::remove_all(utilxx_base::utf8ToPath(chineseDir));

    if (fwmOk && contentOk) {
        g_fs_passed++;
        TEST_PASS << "FilesystemGrepTool handles Chinese/UTF-8 path and content search"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "FilesystemGrepTool Chinese path/content search failed, resFwm: " << resFwm
                  << ", resContent: " << resContent << std::endl;
    }
    co_return;
}

/// 同步回退路径测试: 模拟"文件异步 I/O 不可用"的环境 —— 经
/// utilxx_base::setAsyncFileIoSupported(false) 强制关闭后, read/write/edit 的
/// 协程执行体应回退同步实现 (编译期无 asio 文件 I/O, 或运行环境 io_uring 被
/// seccomp 拦截时的实际路径), 且产出与自动探测路径完全一致。
/// 关闭只作用于本测试作用域, 结束时恢复自动探测
asio::awaitable<void> test_sync_fallback_without_async_file_io(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    namespace fs = std::filesystem;
    auto dirPath = testDir + "/同步兜底测试目录";
    fs::create_directories(utilxx_base::utf8ToPath(dirPath));
    auto filePath = dirPath + "/sync_fallback.txt";

    auto writeTool = agentxx::tools::FilesystemWriteFileTool{agentContext};
    auto readTool  = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto editTool  = agentxx::tools::FilesystemEditTextFileTool{agentContext};

    auto writeArgs = utilxx_base::Json{
        {"path",      filePath                                     },
        {"content",   "同步兜底第一行\n目标旧字符串\n"},
        {"overwrite", true                                         }
    };
    auto readArgs = utilxx_base::Json{
        {"path", filePath}
    };
    auto readPartArgs = utilxx_base::Json{
        {"path",   filePath},
        {"offset", 1       },
        {"limit",  1       }
    };
    auto editArgs = utilxx_base::Json{
        {"path",    filePath               },
        {"old_str", "目标旧字符串"   },
        {"new_str", "已替换新字符串"}
    };

    // 记录一段完整 写→读→改→读 的输出 (供两种路径比对)
    struct RunResult {
        std::string writeRes;
        std::string readRes;
        std::string readPartRes;
        std::string editRes;
        std::string finalContent;
    };

    auto runOnce = [&]() -> asio::awaitable<RunResult> {
        RunResult r;
        r.writeRes    = co_await writeTool.execute_async(writeArgs);
        r.readRes     = co_await readTool.execute_async(readArgs);
        r.readPartRes = co_await readTool.execute_async(readPartArgs);
        r.editRes     = co_await editTool.execute_async(editArgs);
        std::ifstream in{utilxx_base::utf8ToPath(filePath)};
        r.finalContent
            = std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        co_return r;
    };

    RunResult syncRun;
    // 关闭前的自动探测结果 (首次调用即触发探测并缓存, 供恢复后比对)
    const bool autoDetected = utilxx_base::isAsyncFileIoSupported();
    {
        /// 作用域内强制关闭文件异步 I/O, 退出时 (含异常) 恢复自动探测
        struct ScopedDisableAsyncFileIo {
            ScopedDisableAsyncFileIo() {
                utilxx_base::setAsyncFileIoSupported(false);
            }

            ~ScopedDisableAsyncFileIo() {
                utilxx_base::resetAsyncFileIoSupported();
            }
        } scopedDisable;

        XX_TEST_EXPECT_FALSE(utilxx_base::isAsyncFileIoSupported());
        syncRun = co_await runOnce();
        XX_TEST_EXPECT_FALSE(utilxx_base::isAsyncFileIoSupported());
    }
    // 作用域结束恢复自动探测: 判断结果回到探测值, 不再被强制关闭
    XX_TEST_EXPECT_EQ(utilxx_base::isAsyncFileIoSupported(), autoDetected);

    // 同步回退路径本身必须可用且行为正确
    bool syncOk = syncRun.writeRes.find("success") != std::string::npos
                  && syncRun.readRes.find("同步兜底第一行") != std::string::npos
                  && syncRun.readPartRes.find("目标旧字符串") != std::string::npos
                  && syncRun.editRes == "success"
                  && syncRun.finalContent.find("已替换新字符串") != std::string::npos
                  && syncRun.finalContent.find("目标旧字符串") == std::string::npos;

    // 自动探测路径 (本机可用则为真异步实现) 与同步回退路径产出应完全一致
    auto autoRun = co_await runOnce();
    bool sameOk  = autoRun.writeRes == syncRun.writeRes && autoRun.readRes == syncRun.readRes
                  && autoRun.readPartRes == syncRun.readPartRes
                  && autoRun.editRes == syncRun.editRes
                  && autoRun.finalContent == syncRun.finalContent;

    fs::remove_all(utilxx_base::utf8ToPath(dirPath));

    if (syncOk && sameOk) {
        g_fs_passed++;
        TEST_PASS << "Filesystem tools sync fallback (async file io disabled) matches async path"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "Filesystem tools sync fallback failed, syncOk: " << syncOk
                  << ", sameOk: " << sameOk << ", syncRead: " << syncRun.readRes
                  << ", autoRead: " << autoRun.readRes << std::endl;
    }
    co_return;
}

/// 插件真实调用基本功能检查: dlopen agentxx_filesystem .so, 经主程序 PluginManager/
/// op_driver 完整流程执行 —— 覆盖单测直测 impl 纯函数覆盖不到的接线层:
///   - read/write/edit: poll 寄生驱动三件套 (PolledToolShim start→poll 步进
///     →done 上报; asio stream_file 异步文件 I/O 在寄生 loop 上推进)
///   - list/grep: offload线程池适配异步接口
/// 会话工作目录经主程序 get_session_work_dir 接口注入 (绑定 testDir), 同时覆盖
/// work_dir 接口表加载; 插件未构建 (无 .so 产物) 时优雅跳过
asio::awaitable<void> test_plugin_real_link() {
    namespace fs = std::filesystem;

    // 定位插件库目录 (与 test_plugins 同模式: exe 同目录优先, cwd 回退)
    std::error_code       ec;
    std::vector<fs::path> candidates;
    if (auto exeDir = executableDir()) {
        candidates.push_back(*exeDir / "plugins" / "agentxx_filesystem");
    }
    candidates.push_back(fs::current_path(ec) / "plugins" / "agentxx_filesystem");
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
    std::string pluginDir;
    for (const auto& c : candidates) {
        if (fs::is_directory(c, ec) && hasLibFile(c)) {
            pluginDir = c.string();
            break;
        }
    }
    if (pluginDir.empty()) {
        g_fs_passed++;
        TEST_INFO << "plugin real-link skipped (agentxx_filesystem .so not found)" << std::endl;
        co_return;
    }

    // 构造最小 AgentContext (io 线程环境, 与 test_plugins/库内无锁模型一致)
    auto linkCtx                     = std::make_shared<agentxx::agent::AgentContext>();
    linkCtx->agentConfig             = std::make_shared<agentxx::agent::AgentConfig>();
    linkCtx->agentConfig->workDir    = testDir; ///< 相对路径基准经主程序接口注入
    linkCtx->middlewareHandleContext = std::make_shared<agentxx::middleware::MiddlewareContext>();
    linkCtx->bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
    linkCtx->toolRegistry  = std::make_shared<agentxx::plugin::ToolRegistry>();
    linkCtx->pluginManager = std::make_shared<agentxx::plugin::PluginManager>(linkCtx);
    linkCtx->pluginManager->setIoExecutor(co_await asio::this_coro::executor);
    // 建立挂载: 之后加载的插件挂到本 agent (运行期新加载的自动挂上)
    linkCtx->pluginMount = co_await linkCtx->pluginManager->mountAgentAsync(linkCtx);

    auto inst = co_await linkCtx->pluginManager->loadPluginAsync(pluginDir);
    XX_TEST_EXPECT_TRUE(inst != nullptr);
    if (!inst) {
        g_fs_passed++;
        TEST_INFO << "plugin real-link skipped (loadPluginAsync failed)" << std::endl;
        co_return;
    }

    // 七工具全部注册
    for (const char* name :
         {"agentxx_filesystem_list",
          "agentxx_filesystem_read",
          "agentxx_filesystem_read_media",
          "agentxx_filesystem_write",
          "agentxx_filesystem_edit",
          "agentxx_filesystem_glob",
          "agentxx_filesystem_grep"}) {
        XX_TEST_EXPECT_TRUE(linkCtx->toolRegistry->contains(name));
    }

    // 工具没注册时返回空串 (与声明值不等 => 记失败), 不去解引用空指针
    auto toolFlag = [&](const char* name, const char* key) -> std::string {
        auto tool = linkCtx->toolRegistry->find(name);
        if (!tool) {
            return {};
        }
        auto it = tool->extra.find(key);
        return it == tool->extra.end() ? std::string{} : it->second;
    };

    // 验证 list/glob/grep 启用了 autoSummaryOutput (经 flags 传入 ToolcallNode 自动截断压缩):
    // 三个工具输出可能很大, 超过 [AgentConfig::toolcallSummaryLimitOutputLength] 时由主程序压缩
    // (原文经 share_store 卸载, 见 kReadOnlyFlags)
    XX_TEST_EXPECT_EQ(
        toolFlag("agentxx_filesystem_glob", "autoSummaryOutput"),
        std::string{"true"}
    );
    XX_TEST_EXPECT_EQ(
        toolFlag("agentxx_filesystem_grep", "autoSummaryOutput"),
        std::string{"true"}
    );
    XX_TEST_EXPECT_EQ(
        toolFlag("agentxx_filesystem_list", "autoSummaryOutput"),
        std::string{"true"}
    );
    // read 自带 offset/limit 分页参数, 读多少行由调用方决定:
    // 注册时只声明并行安全 (见 kReadFlags), 结果不做自动摘要, 原样交给调用方
    XX_TEST_EXPECT_EQ(
        toolFlag("agentxx_filesystem_read", "autoSummaryOutput"),
        std::string{"false"}
    );

    // read 的参数名: 分页参数统一为 `offset`/`limit` (与调用方习惯一致)
    // - 参数名与描述都取自注册进注册表的定义: 描述来自主程序提示词表
    //   (AgentPrompt::toolPrompt), 两侧 key 不一致时描述会变空, 故一并校对
    {
        auto readTool = linkCtx->toolRegistry->find("agentxx_filesystem_read");
        XX_TEST_EXPECT_TRUE(readTool != nullptr);
        if (readTool) {
            auto        def    = readTool->get_definition();
            auto        params = agentxx::util::fromNeographJson(def.parameters);
            const auto& props  = params["properties"];
            XX_TEST_EXPECT_TRUE(props.contains("offset"));
            XX_TEST_EXPECT_TRUE(props.contains("limit"));
            XX_TEST_EXPECT_FALSE(props.contains("line_offset"));
            XX_TEST_EXPECT_FALSE(props.contains("line_limit"));
            XX_TEST_EXPECT_TRUE(!props["offset"]["description"].get<std::string>().empty());
            XX_TEST_EXPECT_TRUE(!props["limit"]["description"].get<std::string>().empty());
        }
    }

    // 重复调用检查 (repeatCallCheck; 对应注册 flags 里的
    // AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK): list/read/read_media/glob/grep/write 启用
    // (主程序在连续同名同参调用达阈值时询问用户), edit 不启用
    for (const char* name :
         {"agentxx_filesystem_list",
          "agentxx_filesystem_read",
          "agentxx_filesystem_read_media",
          "agentxx_filesystem_glob",
          "agentxx_filesystem_grep",
          "agentxx_filesystem_write"}) {
        XX_TEST_EXPECT_EQ(toolFlag(name, "repeatCallCheck"), std::string{"true"});
    }
    XX_TEST_EXPECT_EQ(
        toolFlag("agentxx_filesystem_edit", "repeatCallCheck"),
        std::string{"false"}
    );

    // 经 ToolRegistry 完整流程执行 (op_driver 驱动插件三件套); sessionId 注入
    // thread_id → 会话工作目录解析流程
    auto callTool
        = [&](const char* name, const utilxx_base::Json& args) -> asio::awaitable<std::string> {
        auto tool = linkCtx->toolRegistry->find(name);
        if (!tool) {
            co_return "[Error] tool not found";
        }
        auto merged         = args;
        merged["sessionId"] = "t_fs_link";
        co_return (co_await tool->execute_async(merged)).text;
    };

    // write (polled): 相对路径以主程序 workDir 为基准创建文件
    {
        auto out = co_await callTool(
            "agentxx_filesystem_write",
            utilxx_base::Json{
                {"path",      "link_smoke.txt"},
                {"content",   "alpha\nbeta\n" },
                {"overwrite", false           },
        }
        );
        XX_TEST_EXPECT_EQ(out, std::string{"success"});
        XX_TEST_EXPECT_TRUE(fs::exists(testDir + "/link_smoke.txt"));
    }

    // read (polled): 完整读取 + offset/limit 分段
    {
        auto out = co_await callTool(
            "agentxx_filesystem_read",
            utilxx_base::Json{
                {"path", "link_smoke.txt"}
        }
        );
        XX_TEST_EXPECT_TRUE(
            out.find("alpha") != std::string::npos && out.find("beta") != std::string::npos
        );
        auto part = co_await callTool(
            "agentxx_filesystem_read",
            utilxx_base::Json{
                {"path",   "link_smoke.txt"},
                {"offset", 1               },
                {"limit",  1               }
        }
        );
        XX_TEST_EXPECT_TRUE(
            part.find("beta") != std::string::npos && part.find("alpha") == std::string::npos
        );
    }

    // edit (polled): 替换并写入磁盘
    {
        auto out = co_await callTool(
            "agentxx_filesystem_edit",
            utilxx_base::Json{
                {"path",    "link_smoke.txt"},
                {"old_str", "beta"          },
                {"new_str", "gamma"         }
        }
        );
        XX_TEST_EXPECT_EQ(out, std::string{"success"});
        std::ifstream in(testDir + "/link_smoke.txt");
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        XX_TEST_EXPECT_EQ(content, std::string{"alpha\ngamma\n"});
    }

    // list offload线程池适配异步接口: 列出目录内容
    {
        auto out = co_await callTool(
            "agentxx_filesystem_list",
            utilxx_base::Json{
                {"path", "."}
        }
        );
        XX_TEST_EXPECT_TRUE(out.find("link_smoke.txt") != std::string::npos);
    }

    // list offload线程池适配异步接口: 通配模式 (`*`) 展开后列出匹配条目
    {
        auto out = co_await callTool(
            "agentxx_filesystem_list",
            utilxx_base::Json{
                {"path", "*.txt"}
        }
        );
        XX_TEST_EXPECT_TRUE(out.find("link_smoke.txt") != std::string::npos);
        // 通配只匹配当前层: subdir 内的文件不出现在结果里
        XX_TEST_EXPECT_TRUE(out.find("subtest.txt") == std::string::npos);
    }

    // grep offload线程池适配异步接口: 文本搜索命中
    {
        auto out = co_await callTool(
            "agentxx_filesystem_grep",
            utilxx_base::Json{
                {"text_patterns", utilxx_base::Json::array({"gamma"})},
                {"file_patterns", utilxx_base::Json::array({"*.txt"})},
                {"output_mode",   "files_with_matches"               }
        }
        );
        XX_TEST_EXPECT_TRUE(out.find("link_smoke.txt") != std::string::npos);
    }

    // 中文路径完整流程测试 (write -> read -> edit -> list -> grep)
    {
        auto outW = co_await callTool(
            "agentxx_filesystem_write",
            utilxx_base::Json{
                {"path",      "中文目录_真实流程/中文文件.txt"},
                {"content",   "中文流程数据_初始版本\n"         },
                {"overwrite", false                                       },
        }
        );
        XX_TEST_EXPECT_EQ(outW, std::string{"success"});
        XX_TEST_EXPECT_TRUE(
            fs::exists(utilxx_base::utf8ToPath(testDir + "/中文目录_真实流程/中文文件.txt"))
        );

        auto outR = co_await callTool(
            "agentxx_filesystem_read",
            utilxx_base::Json{
                {"path", "中文目录_真实流程/中文文件.txt"}
        }
        );
        XX_TEST_EXPECT_TRUE(outR.find("中文流程数据_初始版本") != std::string::npos);

        auto outE = co_await callTool(
            "agentxx_filesystem_edit",
            utilxx_base::Json{
                {"path",    "中文目录_真实流程/中文文件.txt"},
                {"old_str", "初始版本"                              },
                {"new_str", "更新版本"                              }
        }
        );
        XX_TEST_EXPECT_EQ(outE, std::string{"success"});

        auto outL = co_await callTool(
            "agentxx_filesystem_list",
            utilxx_base::Json{
                {"path", "中文目录_真实流程/*.txt"}
        }
        );
        XX_TEST_EXPECT_TRUE(outL.find("中文文件.txt") != std::string::npos);

        auto outG = co_await callTool(
            "agentxx_filesystem_grep",
            utilxx_base::Json{
                {"text_patterns", utilxx_base::Json::array({"更新版本"})                   },
                {"file_patterns", utilxx_base::Json::array({"中文目录_真实流程/*.txt"})},
                {"output_mode",   "files_with_matches"                                         }
        }
        );
        XX_TEST_EXPECT_TRUE(outG.find("中文文件.txt") != std::string::npos);

        fs::remove_all(utilxx_base::utf8ToPath(testDir + "/中文目录_真实流程"), ec);
    }

    // read_media (blocking): 读取测试图片并验证返回结果包含正确信息
    // 同时验证多模态附件经插件 ABI 的两段通道完整到达: 正文在 `text`,
    // 附件在 `attachments` (不再是 JSON 信封)
    {
        auto imgPath = testDir + "/media_smoke.png";
        writeTextFileQuiet(imgPath, "fake png content\n");
        auto mediaTool = linkCtx->toolRegistry->find("agentxx_filesystem_read_media");
        XX_TEST_EXPECT_TRUE(mediaTool != nullptr);
        if (mediaTool) {
            auto merged         = utilxx_base::Json{{"path", "media_smoke.png"}};
            merged["sessionId"] = "t_fs_link";
            auto res            = co_await mediaTool->execute_async(merged);
            XX_TEST_EXPECT_TRUE(res.isOk());
            XX_TEST_EXPECT_TRUE(res.text.find("Loaded image media file") != std::string::npos);
            XX_TEST_EXPECT_TRUE(res.text.find("media_smoke.png") != std::string::npos);
            XX_TEST_EXPECT_EQ(res.attachments.size(), size_t{1});
            if (!res.attachments.empty()) {
                XX_TEST_EXPECT_EQ(res.attachments[0].mimeType, std::string{"image/png"});
                XX_TEST_EXPECT_TRUE(
                    res.attachments[0].pathOrUrl.find("media_smoke.png") != std::string::npos
                );
            }
        }
        removeQuiet(imgPath);
    }

    // 卸载 (寄生 loop)
    auto okUnload = co_await linkCtx->pluginManager->unloadAsync("agentxx_filesystem");
    XX_TEST_EXPECT_TRUE(okUnload);

    fs::remove(testDir + "/link_smoke.txt", ec);
}

/// 回归测试: 规模上限 (数量太多导致的内存/时间爆炸)
/// 背景: 一次 `file_patterns = agent/**/*` 会展开 389397 个文件 (其中
/// third_party 367089 / build 21771, 合计约 36GB), 而同一会话其余调用的模式
/// 合计只有 512 个文件 —— 规模需要可预期地上限约束。
/// 覆盖:
/// - grep `max_files`: 到限即停止收集文件, 保留已收集文件继续搜索, 结果首行给出
///   `[Note]` (提示还有更多文件未搜索)
/// - grep `max_file_size_mb`: 超大文件跳过并在结果末尾给出 `[Note]`
/// - glob `max_files`: 到限即停止遍历, 保留已匹配结果并在首行给出 `[Note]`
/// - list `max_files`: 超限截断并在输出首行给出 `[Note]`
asio::awaitable<void>
    test_scan_scale_limits(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs               = std::filesystem;
    const std::string limitDir = testDir + "/scale_limit";
    if (fs::exists(limitDir)) {
        fs::remove_all(limitDir);
    }
    fs::create_directories(limitDir);
    // 30 个小文件 (各含 small_token) + 1 个 4KB 大文件 (含 big_token)
    for (int i = 0; i < 30; ++i) {
        std::ofstream f(limitDir + "/small" + std::to_string(i) + ".txt");
        f << "small_token line " << i << "\n";
    }
    {
        std::ofstream big(limitDir + "/big.txt");
        big << "big_token\n";
        big << std::string(4096, 'x') << "\n";
    }

    const auto workDir   = agentxx::tools::testResolvedWorkDir(agentContext);
    bool       allPassed = true;

    /// 统计输出中的"路径行"数量 (排除 `[Note]`/`[Error` 前缀行)
    auto countPathLines = [](std::string_view text) -> size_t {
        size_t count = 0;
        for (auto line : utilxx_base::strSplit(text, '\n')) {
            if (line.empty() || line.starts_with("[Note]") || line.starts_with("[Error")) {
                continue;
            }
            ++count;
        }
        return count;
    };

    /// 输出是否以提示行开头
    auto startsWithNote = [](std::string_view text) -> bool {
        return text.starts_with("[Note]");
    };

    // ① glob max_files: 到限停止遍历, 保留已匹配结果 + 首行提示
    {
        auto args = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/**/*"})},
            {"max_files",     10                                            },
        };
        auto result     = agentxx_fs_test::fileGlobExecute(args, workDir);
        auto pathCount  = countPathLines(result);
        bool hasNote    = startsWithNote(result) && result.find("max_files") != std::string::npos;
        bool erasedNote = result.find("[Error]") == std::string::npos;
        if (false == (hasNote && erasedNote && pathCount == 10)) {
            allPassed = false;
            TEST_FAIL << "FilesystemGlobTool should stop at `max_files` and keep matches, got: "
                      << result.substr(0, 200) << std::endl;
        } else {
            TEST_PASS << "FilesystemGlobTool stops at `max_files` with a leading note" << std::endl;
        }
    }

    // ② glob max_files = 0 (不限): 全部匹配, 无提示
    {
        auto args = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/**/*"})},
            {"max_files",     0                                             },
        };
        auto result    = agentxx_fs_test::fileGlobExecute(args, workDir);
        auto pathCount = countPathLines(result);
        if (pathCount != 31 || startsWithNote(result)) {
            allPassed = false;
            TEST_FAIL << "FilesystemGlobTool should list all matches when `max_files` = 0, got "
                      << pathCount << " lines: " << result.substr(0, 200) << std::endl;
        } else {
            TEST_PASS << "FilesystemGlobTool lists all matches when `max_files` = 0" << std::endl;
        }
    }

    // ③ glob max_files 未触发 (匹配数少于上限): 无提示, 结果完整
    {
        auto args = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/*.txt"})},
            {"max_files",     100                                            },
        };
        auto result    = agentxx_fs_test::fileGlobExecute(args, workDir);
        auto pathCount = countPathLines(result);
        if (pathCount != 31 || startsWithNote(result)) {
            allPassed = false;
            TEST_FAIL << "FilesystemGlobTool should not truncate under `max_files`, got "
                      << pathCount << " lines: " << result.substr(0, 200) << std::endl;
        } else {
            TEST_PASS << "FilesystemGlobTool keeps full result under `max_files`" << std::endl;
        }
    }

    // ④ grep max_files: 到限停止收集文件, 已收集文件照常搜索 + 首行提示
    {
        auto args = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/**/*"})},
            {"text_patterns", utilxx_base::Json::array({"small_token"})     },
            {"max_files",     10                                            },
        };
        auto result  = agentxx_fs_test::fileGrepExecute(args, workDir);
        bool hasNote = startsWithNote(result) && result.find("max_files") != std::string::npos;
        bool ok      = hasNote && countPathLines(result) > 0;
        if (false == ok) {
            allPassed = false;
            TEST_FAIL << "FilesystemGrepTool should scan the collected files and note the "
                         "`max_files` cutoff, got: "
                      << result.substr(0, 200) << std::endl;
        } else {
            TEST_PASS << "FilesystemGrepTool scans collected files with a leading `max_files` note"
                      << std::endl;
        }
    }

    // ⑤ grep max_files 未触发: 正常返回, 无提示
    {
        auto args = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/**/*"})},
            {"text_patterns", utilxx_base::Json::array({"small_token"})     },
            {"max_files",     100                                           },
        };
        auto result = agentxx_fs_test::fileGrepExecute(args, workDir);
        if (result.find("small0.txt") == std::string::npos || startsWithNote(result)) {
            allPassed = false;
            TEST_FAIL << "FilesystemGrepTool should scan normally under `max_files`, got: "
                      << result.substr(0, 200) << std::endl;
        } else {
            TEST_PASS << "FilesystemGrepTool scans normally under `max_files`" << std::endl;
        }
    }

    // ⑥ grep 到限且已收集文件都无匹配: 正文说明"遍历提前停止", 不误报为"无匹配"
    //    - 无匹配本身不再是错误 (没有 `[Error` 前缀), 但正文必须讲清"可能漏搜"
    {
        auto args = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/**/*"})},
            {"text_patterns", utilxx_base::Json::array({"no_such_token"})   },
            {"max_files",     10                                            },
        };
        auto result = agentxx_fs_test::fileGrepExecute(args, workDir);
        bool ok     = result.find("max_files") != std::string::npos
                  && result.find("stopped early") != std::string::npos
                  && result.find("[Error") == std::string::npos;
        if (false == ok) {
            allPassed = false;
            TEST_FAIL << "FilesystemGrepTool no-match text should mention the `max_files` cutoff "
                         "without being an error, got: "
                      << result.substr(0, 200) << std::endl;
        } else {
            TEST_PASS << "FilesystemGrepTool no-match text mentions the `max_files` cutoff"
                      << std::endl;
        }
    }

    // ⑦ grep max_file_size_mb: 大文件跳过并给出 [Note] (不做静默丢弃)
    {
        auto args = utilxx_base::Json{
            {"file_patterns",    utilxx_base::Json::array({limitDir + "/**/*"})        },
            {"text_patterns",    utilxx_base::Json::array({"big_token", "small_token"})},
            {"max_file_size_mb", 0.001                                                 },
        };
        auto result       = agentxx_fs_test::fileGrepExecute(args, workDir);
        bool skippedBig   = result.find("big.txt") == std::string::npos;
        bool matchedSmall = result.find("small0.txt") != std::string::npos;
        bool noted        = result.find("[Note]") != std::string::npos
                     && result.find("max_file_size_mb") != std::string::npos;
        if (false == (skippedBig && matchedSmall && noted)) {
            allPassed = false;
            TEST_FAIL << "FilesystemGrepTool should skip oversized files with a note, got: "
                      << result << std::endl;
        } else {
            TEST_PASS << "FilesystemGrepTool skips oversized file and reports a note" << std::endl;
        }
    }

    // ⑧ list max_files 截断 + 首行提示
    {
        auto tool = agentxx::tools::FileSystemListTool{agentContext};
        auto args = utilxx_base::Json{
            {"path",      limitDir + "/**/*"},
            {"max_files", 10                },
        };
        auto result = co_await tool.execute_async(args);
        if (result.find("[Note]") == std::string::npos
            || result.find("matched entries are listed") == std::string::npos) {
            allPassed = false;
            TEST_FAIL << "FileSystemListTool should truncate expansion with a note, got: " << result
                      << std::endl;
        } else {
            TEST_PASS << "FileSystemListTool truncates expansion over `max_files` with a note"
                      << std::endl;
        }
    }

    // ⑨ glob 以 `**` 结尾 (递归展开分支, 计数发生在递归遍历内部): 同样到限即停
    {
        auto argsUnlimited = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/**"})},
            {"max_files",     0                                           },
        };
        auto full      = agentxx_fs_test::fileGlobExecute(argsUnlimited, workDir);
        auto fullCount = countPathLines(full); // 目录自身 + 31 个文件

        auto argsLimited = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/**"})},
            {"max_files",     10                                          },
        };
        auto limited    = agentxx_fs_test::fileGlobExecute(argsLimited, workDir);
        auto limitCount = countPathLines(limited);
        if (fullCount == 0 || limitCount != 10 || false == startsWithNote(limited)
            || limited.find("[Error]") != std::string::npos) {
            allPassed = false;
            TEST_FAIL << "FilesystemGlobTool should stop recursive `**` walk at `max_files` ("
                      << limitCount << " of " << fullCount << "), got: " << limited.substr(0, 200)
                      << std::endl;
        } else {
            TEST_PASS << "FilesystemGlobTool stops recursive `**` walk at `max_files`" << std::endl;
        }
    }

    // ⑩ 多 pattern 共享同一数量上限: 前一个 pattern 到限后不再展开后续 pattern
    {
        auto args = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/**/*", limitDir + "/*.txt"})},
            {"max_files",     10                                                                 },
        };
        auto result    = agentxx_fs_test::fileGlobExecute(args, workDir);
        auto pathCount = countPathLines(result);
        if (pathCount != 10 || false == startsWithNote(result)) {
            allPassed = false;
            TEST_FAIL << "FilesystemGlobTool should share `max_files` across patterns, got "
                      << pathCount << " lines: " << result.substr(0, 200) << std::endl;
        } else {
            TEST_PASS << "FilesystemGlobTool shares `max_files` across patterns" << std::endl;
        }
    }

    // ⑪ grep content 模式到限: 首行提示 + 已收集文件的匹配行照常输出
    {
        auto args = utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({limitDir + "/**/*"})},
            {"text_patterns", utilxx_base::Json::array({"small_token"})     },
            {"output_mode",   "content"                                     },
            {"max_files",     5                                             },
        };
        auto result = agentxx_fs_test::fileGrepExecute(args, workDir);
        bool ok = startsWithNote(result) && result.find("small_token line") != std::string::npos;
        if (false == ok) {
            allPassed = false;
            TEST_FAIL
                << "FilesystemGrepTool content mode should search collected files with a note, got: "
                << result.substr(0, 200) << std::endl;
        } else {
            TEST_PASS << "FilesystemGrepTool content mode searches collected files with a note"
                      << std::endl;
        }
    }

    if (allPassed) {
        g_fs_passed++;
    } else {
        g_fs_failed++;
    }

    std::error_code ec;
    fs::remove_all(utilxx_base::utf8ToPath(limitDir), ec);
    co_return;
}

/// 回归测试: exclude_patterns 在遍历层生效 (数量上限也在遍历中拦截)
/// 构造: src/ 2 个匹配文件; build/ 1200 个文件 (超过 max_files = 1000)
/// - ① glob / ② grep: `exclude_patterns = …/build/**` (覆盖整棵子树) 时遍历直接剪掉
///   build 子树, 不把其 1200 条计入数量上限 → 正常返回 src 的匹配;
///   若排除与计数都只在遍历结果上做, 这里会先因 1201 > 1000 报 "Too many" 而失败
/// - ③ 只匹配目录自身的模式 (`…/build`, 不含非首段 `**`) 不剪枝: 目录条目本身被排除,
///   但其下文件仍被遍历与匹配 (与"匹配到的路径被排除"语义一致)
asio::awaitable<void>
    test_walk_exclude_pruning(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    namespace fs               = std::filesystem;
    const std::string baseDir  = testDir + "/walk_exclude";
    const std::string buildDir = baseDir + "/build";
    const std::string srcDir   = baseDir + "/src";
    if (fs::exists(baseDir)) {
        fs::remove_all(baseDir);
    }
    fs::create_directories(srcDir);
    fs::create_directories(buildDir);
    for (int i = 0; i < 2; ++i) {
        std::ofstream f(srcDir + "/s" + std::to_string(i) + ".txt");
        f << "prune_token from src\n";
    }
    for (int i = 0; i < 1200; ++i) {
        std::ofstream f(buildDir + "/b" + std::to_string(i) + ".txt");
        f << "prune_token from build\n";
    }

    const auto workDir   = agentxx::tools::testResolvedWorkDir(agentContext);
    bool       allPassed = true;

    // ① glob: 覆盖子树的排除模式在遍历中剪枝, 不计入数量上限
    {
        auto args = utilxx_base::Json{
            {"file_patterns",    utilxx_base::Json::array({baseDir + "/**/*"})},
            {"exclude_patterns", utilxx_base::Json::array({buildDir + "/**"}) },
            {"max_files",        1000                                         },
        };
        auto result = agentxx_fs_test::fileGlobExecute(args, workDir);
        bool ok     = result.find("s0.txt") != std::string::npos
                  && result.find("s1.txt") != std::string::npos
                  && result.find("Too many") == std::string::npos
                  && result.find("/build/") == std::string::npos;
        if (ok) {
            TEST_PASS << "FilesystemGlobTool prunes excluded subtree during walk" << std::endl;
        } else {
            allPassed = false;
            TEST_FAIL << "FilesystemGlobTool should prune excluded subtree, got: "
                      << result.substr(0, 400) << std::endl;
        }
    }

    // ② grep: 同上 (排除的 1200 个文件既不读也不计入数量上限)
    {
        auto args = utilxx_base::Json{
            {"file_patterns",    utilxx_base::Json::array({baseDir + "/**/*"})},
            {"text_patterns",    utilxx_base::Json::array({"prune_token"})    },
            {"exclude_patterns", utilxx_base::Json::array({buildDir + "/**"}) },
            {"max_files",        1000                                         },
        };
        auto result = agentxx_fs_test::fileGrepExecute(args, workDir);
        bool ok     = result.find("s0.txt") != std::string::npos
                  && result.find("Too many") == std::string::npos
                  && result.find("/build/") == std::string::npos;
        if (ok) {
            TEST_PASS << "FilesystemGrepTool prunes excluded subtree during walk" << std::endl;
        } else {
            allPassed = false;
            TEST_FAIL << "FilesystemGrepTool should prune excluded subtree, got: "
                      << result.substr(0, 400) << std::endl;
        }
    }

    // ③ 只匹配目录自身的模式不剪枝: build 目录条目被排除, 其下文件仍被搜索
    {
        auto args = utilxx_base::Json{
            {"file_patterns",    utilxx_base::Json::array({baseDir + "/**/*"})},
            {"text_patterns",    utilxx_base::Json::array({"prune_token"})    },
            {"exclude_patterns", utilxx_base::Json::array({buildDir})         },
            {"max_files",        2000                                         },
        };
        auto result = agentxx_fs_test::fileGrepExecute(args, workDir);
        bool ok     = result.find("b0.txt") != std::string::npos // 子树仍被遍历
                  && result.find("build:") == std::string::npos; // 目录条目本身被排除
        if (ok) {
            TEST_PASS << "FilesystemGrepTool keeps traversing dir excluded by itself-only pattern"
                      << std::endl;
        } else {
            allPassed = false;
            TEST_FAIL
                << "FilesystemGrepTool should keep traversing dir for itself-only pattern, got: "
                << result.substr(0, 400) << std::endl;
        }
    }

    if (allPassed) {
        g_fs_passed++;
    } else {
        g_fs_failed++;
    }

    std::error_code ec;
    fs::remove_all(utilxx_base::utf8ToPath(baseDir), ec);
    co_return;
}

/// 按规范化路径排队执行
///
/// 覆盖:
/// - 同一文件的两次"读-改-写"并发执行: 只有一次命中 `old_str`, 另一次报
///   "No match old_str" —— 串行化语义 (不会两个都读旧内容再互相覆盖后都报成功)
/// - 文件最终内容一致 (等于其中一次替换结果, 不是混写)
/// - 锁表用完即删 (`pathLockTable().entryCount()` 回到 0)
/// - 等价路径写法 (`.` / `..` 规范化) 共用同一把锁; 不同路径互不阻塞
/// - 同步实现同样参与同一把锁 (同步写与协程写交替时不会同时进入)
asio::awaitable<void> test_path_queue_serializes_read_modify_write(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    namespace fs  = std::filesystem;
    auto dirPath  = testDir + "/路径排队测试目录";
    auto filePath = dirPath + "/queue.txt";
    fs::create_directories(utilxx_base::utf8ToPath(dirPath));

    // 路径键规范化: 同一文件的不同写法必须落到同一把锁
    const auto keyA = agentxx_fs_plugin::detail::pathLockKey(filePath);
    const auto keyB = agentxx_fs_plugin::detail::pathLockKey(dirPath + "/sub/../queue.txt");
    const auto keyC = agentxx_fs_plugin::detail::pathLockKey(dirPath + "//queue.txt");
    XX_TEST_EXPECT_EQ(keyA, keyB);
    XX_TEST_EXPECT_EQ(keyA, keyC);
    XX_TEST_EXPECT_TRUE(keyA != agentxx_fs_plugin::detail::pathLockKey(dirPath + "/other.txt"));

    // 锁互斥 (直接测锁本身): 持有时第二次获取不完成, 释放后立即完成
    {
        auto lease = co_await agentxx_fs_plugin::detail::lockPathAsync(filePath);
        XX_TEST_EXPECT_TRUE(lease->ownsLock());
        XX_TEST_EXPECT_GE(agentxx_fs_plugin::detail::pathLockTable().entryCount(), size_t{1});

        // 等待期间收到取消请求: 返回空凭证 (调用方据此返回 canceled)
        auto canceledLease = co_await agentxx_fs_plugin::detail::lockPathAsync(
            filePath,
            [] {
                return true;
            }
        );
        XX_TEST_EXPECT_TRUE(!canceledLease);

        bool secondAcquired = false;
        auto ex             = co_await asio::this_coro::executor;
        auto done           = std::make_shared<bool>(false);
        asio::co_spawn(
            ex,
            keepAliveRun([&, done]() -> asio::awaitable<void> {
                auto second    = co_await agentxx_fs_plugin::detail::lockPathAsync(filePath);
                secondAcquired = true;
                (void)second;
                co_return;
            }),
            [done](std::exception_ptr) {
                *done = true;
            }
        );
        // 让出控制权若干轮: 第二次获取必须仍被挡住
        for (int i = 0; i < 20; ++i) {
            asio::steady_timer timer{ex};
            timer.expires_after(std::chrono::milliseconds{5});
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        }
        XX_TEST_EXPECT_FALSE(secondAcquired);
        XX_TEST_EXPECT_FALSE(*done);
        lease.reset(); // 释放: 第二次获取应当很快完成
        for (int i = 0; i < 40 && !secondAcquired; ++i) {
            asio::steady_timer timer{ex};
            timer.expires_after(std::chrono::milliseconds{5});
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        }
        XX_TEST_EXPECT_TRUE(secondAcquired);
    }

    // 全流程: 两次并发 edit 抢同一文件 -> 一次成功、一次报未命中; 内容只被替换一次
    {
        auto writeTool = agentxx::tools::FilesystemWriteFileTool{agentContext};
        auto editTool  = agentxx::tools::FilesystemEditTextFileTool{agentContext};

        auto writeRes = co_await writeTool.execute_async(utilxx_base::Json{
            {"path",      filePath              },
            {"content",   "alpha\nbeta\ngamma\n"},
            {"overwrite", true                  },
        });
        XX_TEST_EXPECT_EQ(writeRes, std::string{"success"});

        auto ex        = co_await asio::this_coro::executor;
        auto editArgsA = utilxx_base::Json{
            {"path",    filePath},
            {"old_str", "beta"  },
            {"new_str", "BETA"  },
        };
        auto editArgsB = utilxx_base::Json{
            {"path",    filePath},
            {"old_str", "beta"  },
            {"new_str", "beta2" },
        };
        std::string resA;
        std::string resB;
        bool        doneA = false;
        bool        doneB = false;
        asio::co_spawn(
            ex,
            keepAliveRun([&]() -> asio::awaitable<void> {
                resA  = co_await editTool.execute_async(editArgsA);
                doneA = true;
                co_return;
            }),
            asio::detached
        );
        asio::co_spawn(
            ex,
            keepAliveRun([&]() -> asio::awaitable<void> {
                resB  = co_await editTool.execute_async(editArgsB);
                doneB = true;
                co_return;
            }),
            asio::detached
        );
        // 等待两个并发 edit 结束 (两者都在同一 io_context 上交错执行)
        for (int i = 0; i < 2000 && !(doneA && doneB); ++i) {
            asio::steady_timer timer{ex};
            timer.expires_after(std::chrono::milliseconds{2});
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        }
        XX_TEST_EXPECT_TRUE(doneA);
        XX_TEST_EXPECT_TRUE(doneB);

        int successCount = 0;
        int noMatchCount = 0;
        for (const auto& r : {resA, resB}) {
            if (r == "success") {
                successCount++;
            } else if (r.find("No match") != std::string::npos) {
                noMatchCount++;
            }
        }
        XX_TEST_EXPECT_EQ(successCount, 1);
        XX_TEST_EXPECT_EQ(noMatchCount, 1);

        std::ifstream     in{utilxx_base::utf8ToPath(filePath)};
        const std::string content{
            std::istreambuf_iterator<char>{in},
            std::istreambuf_iterator<char>{}
        };
        const bool appliedA = content == "alpha\nBETA\ngamma\n";
        const bool appliedB = content == "alpha\nbeta2\ngamma\n";
        XX_TEST_EXPECT_TRUE(appliedA || appliedB);
    }

    // 不同路径互不阻塞: 两个文件的写操作都成功
    {
        auto writeTool = agentxx::tools::FilesystemWriteFileTool{agentContext};
        auto resA      = co_await writeTool.execute_async(utilxx_base::Json{
                 {"path",      dirPath + "/a.txt"},
                 {"content",   "A"               },
                 {"overwrite", true              },
        });
        auto resB      = co_await writeTool.execute_async(utilxx_base::Json{
                 {"path",      dirPath + "/b.txt"},
                 {"content",   "B"               },
                 {"overwrite", true              },
        });
        XX_TEST_EXPECT_EQ(resA, std::string{"success"});
        XX_TEST_EXPECT_EQ(resB, std::string{"success"});
    }

    // 同步实现共用同一把锁 (引用计数归还后表项删除)
    {
        auto syncWriteRes = agentxx_fs_test::fileWriteExecute(
            utilxx_base::Json{
                {"path",      dirPath + "/sync.txt"},
                {"content",   "sync"               },
                {"overwrite", true                 },
        },
            agentxx::tools::testResolvedWorkDir(agentContext)
        );
        XX_TEST_EXPECT_EQ(syncWriteRes, std::string{"success"});
        const auto syncEditRes = agentxx_fs_test::fileEditExecute(
            utilxx_base::Json{
                {"path",    dirPath + "/sync.txt"},
                {"old_str", "sync"               },
                {"new_str", "sync-edited"        },
        },
            agentxx::tools::testResolvedWorkDir(agentContext)
        );
        XX_TEST_EXPECT_EQ(syncEditRes, std::string{"success"});
    }
    // 全部操作结束: 锁表应当已清空 (不随访问过的路径数增长)
    XX_TEST_EXPECT_EQ(agentxx_fs_plugin::detail::pathLockTable().entryCount(), size_t{0});
    co_return;
}

// =====================================================================
// move / copy / remove (写类工具)
// =====================================================================

/// 移动文件: 源消失、目标出现且内容一致
asio::awaitable<void> test_move_file_basic(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    const auto dir = testDir + "/mv_basic";
    const auto src = dir + "/a.txt";
    const auto dst = dir + "/b.txt";
    removeQuiet(dir);
    writeTextFileQuiet(src, "move content\n");

    auto       tool   = agentxx::tools::FilesystemMoveTool{agentContext};
    auto       result = co_await tool.execute_async(utilxx_base::Json{
              {"src", src},
              {"dst", dst},
    });
    const bool ok     = result.find("Moved") != std::string::npos && false == fsPathExists(src)
                    && readAllBytes(dst) == "move content\n";
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "filesystem_move moves a file without copying" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_move failed, result: " << result << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// 移动目录 (含子文件): 目标目录整体出现
asio::awaitable<void> test_move_directory(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    const auto srcDir = testDir + "/mv_dir_src";
    const auto dstDir = testDir + "/mv_dir_dst";
    removeQuiet(srcDir);
    removeQuiet(dstDir);
    writeTextFileQuiet(srcDir + "/nested/keep.txt", "nested content\n");

    auto       tool   = agentxx::tools::FilesystemMoveTool{agentContext};
    auto       result = co_await tool.execute_async(utilxx_base::Json{
              {"src", srcDir},
              {"dst", dstDir},
    });
    const bool ok     = result.find("Moved") != std::string::npos && false == fsPathExists(srcDir)
                    && readAllBytes(dstDir + "/nested/keep.txt") == "nested content\n";
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "filesystem_move moves a directory tree" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_move directory failed, result: " << result << std::endl;
    }
    removeQuiet(srcDir);
    removeQuiet(dstDir);
    co_return;
}

/// 目标已存在: 默认拒绝 (源与目标都不变), `overwrite` = true 时替换
asio::awaitable<void> test_move_overwrite(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    const auto dir = testDir + "/mv_overwrite";
    const auto src = dir + "/a.txt";
    const auto dst = dir + "/b.txt";
    removeQuiet(dir);
    writeTextFileQuiet(src, "new content\n");
    writeTextFileQuiet(dst, "old content\n");

    auto       tool      = agentxx::tools::FilesystemMoveTool{agentContext};
    auto       refused   = co_await tool.execute_async(utilxx_base::Json{
                {"src", src},
                {"dst", dst}
    });
    const bool refusedOk = refused.find("[Error:") != std::string::npos
                           && refused.find("overwrite") != std::string::npos && fsPathExists(src)
                           && readAllBytes(dst) == "old content\n";

    auto       forced   = co_await tool.execute_async(utilxx_base::Json{
                {"src",       src },
                {"dst",       dst },
                {"overwrite", true},
    });
    const bool forcedOk = forced.find("Moved") != std::string::npos && false == fsPathExists(src)
                          && readAllBytes(dst) == "new content\n";
    if (refusedOk && forcedOk) {
        g_fs_passed++;
        TEST_PASS << "filesystem_move refuses an existing target unless overwrite" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_move overwrite handling failed, refused: " << refused
                  << " forced: " << forced << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// 参数边界: 源不存在 / 源与目标同路径 / 目标位于源目录内部 一律报参数错误
asio::awaitable<void>
    test_move_invalid_args(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto dir = testDir + "/mv_invalid";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/a.txt", "x\n");

    auto tool = agentxx::tools::FilesystemMoveTool{agentContext};

    auto       missing = co_await tool.execute_async(utilxx_base::Json{
              {"src", dir + "/missing.txt"},
              {"dst", dir + "/b.txt"      },
    });
    auto       same    = co_await tool.execute_async(utilxx_base::Json{
                 {"src", dir + "/a.txt"},
                 {"dst", dir + "/a.txt"},
    });
    auto       nested  = co_await tool.execute_async(utilxx_base::Json{
               {"src", dir           },
               {"dst", dir + "/inner"},
    });
    const bool ok      = missing.find("[Error:") != std::string::npos
                    && missing.find("does not exist") != std::string::npos
                    && same.find("[Error:") != std::string::npos
                    && same.find("same path") != std::string::npos
                    && nested.find("[Error:") != std::string::npos
                    && nested.find("inside `src`") != std::string::npos;
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "filesystem_move rejects missing/same/nested paths" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_move invalid args handling failed, missing: " << missing
                  << " same: " << same << " nested: " << nested << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// 相对路径以会话工作目录为基准解析 (workDir ≠ 进程 cwd)
asio::awaitable<void> test_move_relative_with_workdir(std::weak_ptr<agentxx::agent::AgentContext>) {
    const auto dir = testDir + "/mv_relative";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/src.txt", "relative content\n");

    auto       ctx    = makeWorkDirContext(testDir);
    auto       tool   = agentxx::tools::FilesystemMoveTool{ctx};
    auto       result = co_await tool.execute_async(utilxx_base::Json{
              {"src", "mv_relative/src.txt"},
              {"dst", "mv_relative/dst.txt"},
    });
    const bool ok     = result.find("Moved") != std::string::npos
                    && readAllBytes(dir + "/dst.txt") == "relative content\n";
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "filesystem_move resolves relative paths against workDir" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_move relative path failed, result: " << result << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// 复制文件: 源保留、目标内容一致
asio::awaitable<void> test_copy_file_basic(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    const auto dir = testDir + "/cp_basic";
    const auto src = dir + "/a.txt";
    const auto dst = dir + "/sub/b.txt"; // 父目录缺失: 应当自动创建
    removeQuiet(dir);
    writeTextFileQuiet(src, "copy content\n");

    auto       tool   = agentxx::tools::FilesystemCopyTool{agentContext};
    auto       result = co_await tool.execute_async(utilxx_base::Json{
              {"src", src},
              {"dst", dst},
    });
    const bool ok     = result.find("Copied") != std::string::npos
                    && readAllBytes(src) == "copy content\n"
                    && readAllBytes(dst) == "copy content\n";
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "filesystem_copy copies a file and keeps the source" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_copy failed, result: " << result << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// 复制目录 (递归): 子目录与文件一并复制, 源保留
asio::awaitable<void>
    test_copy_directory_recursive(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto srcDir = testDir + "/cp_dir_src";
    const auto dstDir = testDir + "/cp_dir_dst";
    removeQuiet(srcDir);
    removeQuiet(dstDir);
    writeTextFileQuiet(srcDir + "/nested/deep.txt", "deep content\n");

    auto       tool   = agentxx::tools::FilesystemCopyTool{agentContext};
    auto       result = co_await tool.execute_async(utilxx_base::Json{
              {"src", srcDir},
              {"dst", dstDir},
    });
    const bool ok     = result.find("Copied") != std::string::npos
                    && readAllBytes(dstDir + "/nested/deep.txt") == "deep content\n"
                    && readAllBytes(srcDir + "/nested/deep.txt") == "deep content\n";
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "filesystem_copy copies a directory recursively" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_copy directory failed, result: " << result << std::endl;
    }
    removeQuiet(srcDir);
    removeQuiet(dstDir);
    co_return;
}

/// 复制到已存在的目标: 默认拒绝, `overwrite` = true 时替换
asio::awaitable<void> test_copy_overwrite(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    const auto dir = testDir + "/cp_overwrite";
    const auto src = dir + "/a.txt";
    const auto dst = dir + "/b.txt";
    removeQuiet(dir);
    writeTextFileQuiet(src, "new content\n");
    writeTextFileQuiet(dst, "old content\n");

    auto       tool    = agentxx::tools::FilesystemCopyTool{agentContext};
    auto       refused = co_await tool.execute_async(utilxx_base::Json{
              {"src", src},
              {"dst", dst}
    });
    const bool refusedOk
        = refused.find("[Error:") != std::string::npos && readAllBytes(dst) == "old content\n";
    auto       forced   = co_await tool.execute_async(utilxx_base::Json{
                {"src",       src },
                {"dst",       dst },
                {"overwrite", true},
    });
    const bool forcedOk = forced.find("Copied") != std::string::npos
                          && readAllBytes(dst) == "new content\n"
                          && readAllBytes(src) == "new content\n";
    if (refusedOk && forcedOk) {
        g_fs_passed++;
        TEST_PASS << "filesystem_copy refuses an existing target unless overwrite" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_copy overwrite handling failed, refused: " << refused
                  << " forced: " << forced << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// 删除文件: 目标消失, 同目录其他文件保留
asio::awaitable<void> test_remove_file(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto dir = testDir + "/rm_file";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/a.txt", "a\n");
    writeTextFileQuiet(dir + "/keep.txt", "keep\n");

    auto       tool   = agentxx::tools::FilesystemRemoveTool{agentContext};
    auto       result = co_await tool.execute_async(utilxx_base::Json{
              {"path", dir + "/a.txt"}
    });
    const bool ok     = result.find("Removed") != std::string::npos
                    && false == fsPathExists(dir + "/a.txt") && fsPathExists(dir + "/keep.txt");
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "filesystem_remove deletes a file" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_remove file failed, result: " << result << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// 删除目录: 默认拒绝 (需显式 `recursive` = true), 开启后连同内容一并删除
asio::awaitable<void> test_remove_directory(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    const auto dir = testDir + "/rm_dir";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/nested/a.txt", "a\n");

    auto       tool     = agentxx::tools::FilesystemRemoveTool{agentContext};
    auto       denied   = co_await tool.execute_async(utilxx_base::Json{
                {"path", dir}
    });
    const bool deniedOk = denied.find("[Error:") != std::string::npos
                          && denied.find("recursive") != std::string::npos && fsPathExists(dir);

    auto       removed = co_await tool.execute_async(utilxx_base::Json{
              {"path",      dir },
              {"recursive", true},
    });
    const bool removedOk
        = removed.find("Removed") != std::string::npos && false == fsPathExists(dir);
    if (deniedOk && removedOk) {
        g_fs_passed++;
        TEST_PASS << "filesystem_remove needs recursive for a directory" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_remove directory failed, denied: " << denied
                  << " removed: " << removed << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// 删除不存在的路径: 报错而不静默成功
asio::awaitable<void>
    test_remove_missing_path(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool   = agentxx::tools::FilesystemRemoveTool{agentContext};
    auto result = co_await tool.execute_async(utilxx_base::Json{
        {"path", testDir + "/rm_missing/never.txt"},
    });
    if (result.find("[Error:") != std::string::npos
        && result.find("does not exist") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "filesystem_remove reports a missing path" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_remove missing path handling failed, result: " << result
                  << std::endl;
    }
    co_return;
}

// =====================================================================
// read 输出上限 / grep count 模式 (单次调用的输出规模约束)
// =====================================================================

/// read 超过 2000 行 直接报错 (不截断), 用 offset/limit 分段读可行
asio::awaitable<void>
    test_read_output_limit_lines(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto filePath = testDir + "/read_limit_lines.txt";
    {
        std::ofstream f(filePath, std::ios::binary | std::ios::trunc);
        for (int i = 0; i < 2500; ++i) {
            f << "line " << i << "\n";
        }
    }
    auto tool = agentxx::tools::FilesystemReadTextFileTool{agentContext};

    auto       whole   = co_await tool.execute_async(utilxx_base::Json{
                {"path", filePath}
    });
    const bool wholeOk = whole.find("[Error:") != std::string::npos
                         && whole.find("too large for one call") != std::string::npos
                         && whole.find("`offset`/`limit`") != std::string::npos;

    // 显式 limit = 2000 行: 正好在上限内, 允许
    auto       capped   = co_await tool.execute_async(utilxx_base::Json{
                {"path",  filePath},
                {"limit", 2000    },
    });
    const bool cappedOk = capped.find("line 0") != std::string::npos
                          && capped.find("line 1999") != std::string::npos
                          && capped.find("line 2000") == std::string::npos;

    // 分段读尾部: offset 越过前 2000 行
    auto       tail   = co_await tool.execute_async(utilxx_base::Json{
                {"path",   filePath},
                {"offset", 2000    },
                {"limit",  100     },
    });
    const bool tailOk = tail.find("line 2000") != std::string::npos
                        && tail.find("line 2400") == std::string::npos;
    if (wholeOk && cappedOk && tailOk) {
        g_fs_passed++;
        TEST_PASS << "read_text_file enforces the per-call line limit" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "read_text_file line limit failed, whole: " << whole.substr(0, 120)
                  << " capped size: " << capped.size() << " tail size: " << tail.size()
                  << std::endl;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path{filePath}, ec);
    co_return;
}

/// read 单行即超过 256 KiB: 报错并指出该工具无法切分 (应改用命令/其他工具)
asio::awaitable<void>
    test_read_output_limit_single_long_line(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    const auto filePath = testDir + "/read_limit_longline.txt";
    {
        std::ofstream f(filePath, std::ios::binary | std::ios::trunc);
        f << std::string(300 * 1024, 'x') << "\n";
    }
    auto       tool   = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto       result = co_await tool.execute_async(utilxx_base::Json{
              {"path", filePath}
    });
    const bool ok     = result.find("[Error:") != std::string::npos
                    && result.find("can not be split") != std::string::npos
                    && result.find("agentxx_execute_command") != std::string::npos;
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "read_text_file reports an unsplittable oversized line" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "read_text_file long line handling failed, result: " << result.substr(0, 200)
                  << std::endl;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path{filePath}, ec);
    co_return;
}

/// 分页读遇到无换行符的超长单行: 读入时即报错 (不先把整行读进内存)
/// - 同步实现与协程实现都受限 (协程动态缓冲设上限, 满后 read_until 返回 not_found)
asio::awaitable<void>
    test_read_partial_long_line_rejected(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    const auto filePath = testDir + "/read_partial_longline.txt";
    {
        std::ofstream f(filePath, std::ios::binary | std::ios::trunc);
        f << std::string(300 * 1024, 'y'); // 无换行符
    }
    auto syncRes = agentxx_fs_plugin::fileReadExecute(
        utilxx_base::Json{
            {"path",  filePath},
            {"limit", 1       },
        },
        testDir
    );
    auto       tool    = agentxx::tools::FilesystemReadTextFileTool{agentContext};
    auto       asyncRes = co_await tool.execute_async(utilxx_base::Json{
               {"path",  filePath},
               {"limit", 1       },
    });
    const bool ok      = syncRes.status == agentxx::util::ToolStatus::Failed
                    && syncRes.text.find("too large") != std::string::npos
                    && asyncRes.find("too large") != std::string::npos;
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "read with limit rejects an oversized single line while reading" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "read partial long line failed, sync: " << syncRes.text.substr(0, 160)
                  << " async: " << asyncRes.substr(0, 160) << std::endl;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path{filePath}, ec);
    co_return;
}

/// timeout 参数解析: 正小数向上取整到 1 秒 (不截成 0 变成不限时), 0 = 不限时,
/// 缺失 / 非数字按默认 60 秒
asio::awaitable<void> test_deadline_timeout_arg_parse(std::weak_ptr<agentxx::agent::AgentContext>) {
    using agentxx_fs_plugin::Deadline;
    const auto half   = Deadline::fromArgs(utilxx_base::Json{{"timeout", 0.5}});
    const auto zero   = Deadline::fromArgs(utilxx_base::Json{{"timeout", 0}});
    const auto absent = Deadline::fromArgs(utilxx_base::Json::object());
    const auto text   = Deadline::fromArgs(utilxx_base::Json{{"timeout", "5"}});
    const bool ok     = half.enabled() && half.seconds == 1 && !zero.enabled()
                    && absent.seconds == 60 && text.seconds == 60;
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "timeout argument rounds fractional seconds up and defaults to 60"
                  << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "timeout parse failed, half=" << half.seconds << " zero=" << zero.seconds
                  << " absent=" << absent.seconds << " text=" << text.seconds << std::endl;
    }
    co_return;
}

/// 取消语义统一: glob / grep 取消时给出 canceled 终态 (正文说明取消), 与 list 一致
asio::awaitable<void>
    test_glob_grep_canceled_status(std::weak_ptr<agentxx::agent::AgentContext>) {
    const auto dir = testDir + "/scan_cancel";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/a.txt", "hit\n");
    auto canceled = [] {
        return true;
    };
    auto globRes = agentxx_fs_plugin::fileGlobExecute(
        utilxx_base::Json{{"file_patterns", utilxx_base::Json::array({dir + "/*.txt"})}},
        testDir,
        canceled
    );
    auto grepRes = agentxx_fs_plugin::fileGrepExecute(
        utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({dir + "/*.txt"})},
            {"text_patterns", utilxx_base::Json::array({"hit"})           },
        },
        testDir,
        canceled
    );
    const bool ok = globRes.status == agentxx::util::ToolStatus::Canceled
                    && globRes.text.find("Canceled while") != std::string::npos
                    && grepRes.status == agentxx::util::ToolStatus::Canceled
                    && grepRes.text.find("Canceled while") != std::string::npos;
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "glob and grep report canceled status" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "glob/grep canceled status wrong, glob: " << globRes.text.substr(0, 120)
                  << " grep: " << grepRes.text.substr(0, 120) << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// edit 的整文件体量上限: 超过 256 KiB 但不超过 10 MiB 的文件可以编辑,
/// 超过 10 MiB 时报错
asio::awaitable<void>
    test_edit_size_limit(std::weak_ptr<agentxx::agent::AgentContext>) {
    const auto bigPath  = testDir + "/edit_under_limit.txt";
    const auto hugePath = testDir + "/edit_over_limit.txt";
    {
        std::ofstream f(bigPath, std::ios::binary | std::ios::trunc);
        f << std::string(300 * 1024, 'a');
    }
    auto bigRes = agentxx_fs_plugin::fileEditExecute(
        utilxx_base::Json{
            {"path",    bigPath},
            {"old_str", "a"     },
            {"new_str", "b"     },
        },
        testDir
    );
    const auto bigContent = readAllBytes(bigPath);
    const bool bigOk      = bigRes.status == agentxx::util::ToolStatus::Ok
                       && bigRes.text.find("success") != std::string::npos
                       && bigContent.size() == 300 * 1024 && bigContent.front() == 'b';
    if (bigOk) {
        g_fs_passed++;
        TEST_PASS << "edit accepts a file over the read size limit" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit under-limit file failed, result: " << bigRes.text.substr(0, 160)
                  << std::endl;
    }

    // 10 MiB + 1 字节: 用 resize 造出超限文件, 不必真的写 10 MiB 内容
    {
        std::ofstream f(hugePath, std::ios::binary | std::ios::trunc);
        f.put('a');
    }
    std::error_code resizeEc;
    std::filesystem::resize_file(
        utilxx_base::utf8ToPath(hugePath),
        10 * 1024 * 1024 + 1,
        resizeEc
    );
    auto res = agentxx_fs_plugin::fileEditExecute(
        utilxx_base::Json{
            {"path",    hugePath},
            {"old_str", "a"     },
            {"new_str", "b"     },
        },
        testDir
    );
    const bool ok = !resizeEc && res.status == agentxx::util::ToolStatus::Failed
                    && res.text.find("too large to edit") != std::string::npos;
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "edit rejects a file over the 10 MiB limit" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit oversized file handling failed, result: " << res.text.substr(0, 160)
                  << std::endl;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path{bigPath}, ec);
    std::filesystem::remove(std::filesystem::path{hugePath}, ec);
    co_return;
}

#if !XX_IS_WIN_D
/// edit 用临时文件替换原文件时保留原权限位 (可执行位不丢失)
asio::awaitable<void>
    test_edit_preserves_file_permissions(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    const auto filePath = testDir + "/edit_perm.sh";
    removeQuiet(testDir + "/edit_perm.sh");
    writeTextFileQuiet(filePath, "#!/bin/sh\necho old\n");
    auto fsPath = utilxx_base::utf8ToPath(filePath);
    std::error_code ec;
    std::filesystem::permissions(
        fsPath,
        std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::add,
        ec
    );
    auto       tool   = agentxx::tools::FilesystemEditTextFileTool{agentContext};
    auto       result = co_await tool.execute_async(utilxx_base::Json{
              {"path",    filePath},
              {"old_str", "old"   },
              {"new_str", "new"   },
    });
    const auto perms = std::filesystem::status(fsPath, ec).permissions();
    const bool ok    = !ec && result.find("success") != std::string::npos
                    && (perms & std::filesystem::perms::owner_exec)
                           != std::filesystem::perms::none
                    && readAllBytes(filePath) == "#!/bin/sh\necho new\n";
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "edit keeps the executable permission bit after replacing" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "edit permission preservation failed, result: " << result << std::endl;
    }
    std::error_code rmEc;
    std::filesystem::remove(fsPath, rmEc);
    co_return;
}
#endif

/// grep content 模式输出达到字节上限: 保留已生成部分并注明截断 (不无限堆内存)
asio::awaitable<void>
    test_grep_truncates_large_output(std::weak_ptr<agentxx::agent::AgentContext>) {
    const auto dir = testDir + "/grep_trunc";
    removeQuiet(dir);
    std::filesystem::create_directories(utilxx_base::utf8ToPath(dir));
    {
        std::ofstream f(dir + "/big.txt", std::ios::binary | std::ios::trunc);
        const std::string line = "needle " + std::string(100, 'x') + "\n";
        for (int i = 0; i < 12000; ++i) {
            f << line;
        }
    }
    auto res = agentxx_fs_plugin::fileGrepExecute(
        utilxx_base::Json{
            {"file_patterns", utilxx_base::Json::array({dir + "/*.txt"})},
            {"text_patterns", utilxx_base::Json::array({"needle"})       },
            {"output_mode",   "content"                                  },
        },
        testDir
    );
    const bool ok = res.status == agentxx::util::ToolStatus::Ok
                    && res.text.find("[Note] output truncated") != std::string::npos
                    && res.text.size() < 1200000;
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "grep truncates output beyond its byte limit with a note" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "grep output truncation failed, size: " << res.text.size()
                  << " tail: " << res.text.substr(res.text.size() > 160 ? res.text.size() - 160 : 0)
                  << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// grep `output_mode` = `count`: 只给汇总 (命中文件数 + 命中数), 不含路径
asio::awaitable<void> test_grep_count_mode(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    const auto dir = testDir + "/grep_count";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/a.txt", "hit\nhit\nmiss\n");
    writeTextFileQuiet(dir + "/b.txt", "hit\n");

    auto       tool   = agentxx::tools::FilesystemGrepTool{agentContext};
    auto       result = co_await tool.execute_async(utilxx_base::Json{
              {"file_patterns", utilxx_base::Json::array({dir + "/**/*.txt"})},
              {"text_patterns", utilxx_base::Json::array({"hit"})            },
              {"output_mode",   "count"                                      },
    });
    const bool ok     = result.find("2 file(s) matched") != std::string::npos
                    && result.find("3 match(es) in total") != std::string::npos
                    && result.find("a.txt") == std::string::npos;
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "filesystem_grep count mode returns totals only" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_grep count mode failed, result: " << result << std::endl;
    }

    // 非法 output_mode: 参数错误 (列出可用取值)
    auto bad = co_await tool.execute_async(utilxx_base::Json{
        {"file_patterns", utilxx_base::Json::array({dir + "/**/*.txt"})},
        {"text_patterns", utilxx_base::Json::array({"hit"})            },
        {"output_mode",   "summary"                                    },
    });
    if (bad.find("[Error:") != std::string::npos
        && bad.find("`output_mode`") != std::string::npos) {
        g_fs_passed++;
        TEST_PASS << "filesystem_grep rejects an unknown output_mode" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_grep unknown output_mode handling failed, result: " << bad
                  << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// glob `type` 声明为字符串数组: `["dir"]` 只返回目录, `["file"]` 只返回普通文件
asio::awaitable<void> test_glob_type_array(std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    const auto dir = testDir + "/glob_type";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/f.txt", "x\n");
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path{dir + "/sub"}, ec);

    auto       tool  = agentxx::tools::FilesystemGlobTool{agentContext};
    auto       dirs  = co_await tool.execute_async(utilxx_base::Json{
               {"file_patterns", utilxx_base::Json::array({dir + "/*"})},
               {"type",          utilxx_base::Json::array({"dir"})     },
    });
    auto       files = co_await tool.execute_async(utilxx_base::Json{
              {"file_patterns", utilxx_base::Json::array({dir + "/*"})},
              {"type",          utilxx_base::Json::array({"file"})    },
    });
    const bool dirsOk
        = dirs.find("sub") != std::string::npos && dirs.find("f.txt") == std::string::npos;
    const bool filesOk
        = files.find("f.txt") != std::string::npos && files.find("sub") == std::string::npos;
    if (dirsOk && filesOk) {
        g_fs_passed++;
        TEST_PASS << "filesystem_glob accepts an array for `type`" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_glob type array failed, dirs: " << dirs << " files: " << files
                  << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// write 的 `overwrite` 省略时按 false 处理: 新文件可建, 已存在的文件报错
asio::awaitable<void>
    test_write_overwrite_omitted(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto dir = testDir + "/write_overwrite";
    removeQuiet(dir);
    auto tool = agentxx::tools::FilesystemWriteFileTool{agentContext};

    auto       created = co_await tool.execute_async(utilxx_base::Json{
              {"path",    dir + "/new.txt"},
              {"content", "first\n"       },
    });
    auto       existed = co_await tool.execute_async(utilxx_base::Json{
              {"path",    dir + "/new.txt"},
              {"content", "second\n"      },
    });
    const bool ok      = created.find("success") != std::string::npos
                    && existed.find("[Error:") != std::string::npos
                    && readAllBytes(dir + "/new.txt") == "first\n";
    if (ok) {
        g_fs_passed++;
        TEST_PASS << "filesystem_write treats an omitted overwrite as false" << std::endl;
    } else {
        g_fs_failed++;
        TEST_FAIL << "filesystem_write omitted overwrite failed, created: " << created
                  << " existed: " << existed << std::endl;
    }
    removeQuiet(dir);
    co_return;
}

/// ToolResult 两段 (正文 + 元数据) 的拆分与拼接, 以及帧编解码往返测试
asio::awaitable<void>
    test_tool_result_metadata_payload(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    (void)agentContext;
    // 1) 带有附件的结果: 正文与元数据分两段
    agentxx::agent::MediaAttachment att;
    att.type        = agentxx::agent::MediaType::Image;
    att.displayName = "photo.png";
    att.mimeType    = "image/png";
    att.pathOrUrl   = "/tmp/photo.png";
    att.sizeBytes   = 12345;

    auto original = agentxx::util::ToolResult::withAttachments(
        "Loaded image successfully.",
        {att}
    );
    XX_TEST_EXPECT_TRUE(original.hasAttachments());
    XX_TEST_EXPECT_EQ(original.attachments.size(), 1);

    const auto metadata = original.metadataPayloadJson();
    XX_TEST_EXPECT_TRUE(metadata.find("attachments") != std::string::npos);
    // 正文不进元数据: 否则非 UTF-8 的正文会被 JSON 转义/替换
    XX_TEST_EXPECT_TRUE(metadata.find("Loaded image") == std::string::npos);

    auto restored = agentxx::util::ToolResult::fromParts(
        original.text,
        agentxx::util::ToolStatus::Ok,
        metadata
    );
    XX_TEST_EXPECT_TRUE(restored.hasAttachments());
    XX_TEST_EXPECT_EQ(restored.attachments.size(), 1);
    XX_TEST_EXPECT_EQ(restored.text, "Loaded image successfully.");
    XX_TEST_EXPECT_EQ(restored.attachments[0].displayName, "photo.png");
    XX_TEST_EXPECT_EQ(restored.attachments[0].mimeType, "image/png");
    XX_TEST_EXPECT_EQ(restored.attachments[0].pathOrUrl, "/tmp/photo.png");
    XX_TEST_EXPECT_EQ(restored.attachments[0].sizeBytes, 12345);

    // 2) 普通纯文本工具: 元数据为空串 (零开销), 拼接后仍无附件
    auto plain = agentxx::util::ToolResult::ok("Plain text result");
    XX_TEST_EXPECT_FALSE(plain.hasAttachments());
    XX_TEST_EXPECT_TRUE(plain.metadataPayloadJson().empty());
    auto restoredPlain = agentxx::util::ToolResult::fromParts("Plain text result");
    XX_TEST_EXPECT_FALSE(restoredPlain.hasAttachments());
    XX_TEST_EXPECT_EQ(restoredPlain.text, "Plain text result");

    // 3) 元数据损坏不影响正文
    {
        auto broken = agentxx::util::ToolResult::fromParts("body", agentxx::util::ToolStatus::Ok, "{oops");
        XX_TEST_EXPECT_EQ(broken.text, "body");
        XX_TEST_EXPECT_FALSE(broken.hasAttachments());
    }

    // 4) 两段帧: 含非 UTF-8 字节的正文原样往返
    {
        std::string dirty = "latin1: ";
        dirty.push_back(static_cast<char>(0xC4));
        dirty.push_back(static_cast<char>(0xE3));
        dirty.push_back('\n');
        const auto frame = agentxx::plugin::encodeToolResultFrame(dirty, metadata);
        const auto parts = agentxx::plugin::decodeToolResultFrame(frame);
        XX_TEST_EXPECT_EQ(std::string{parts.result}, dirty);
        XX_TEST_EXPECT_EQ(std::string{parts.metadata}, metadata);

        // 非帧输入 (长度对不上) 整段当正文, 不丢结果
        const auto fallback = agentxx::plugin::decodeToolResultFrame("raw text");
        XX_TEST_EXPECT_EQ(std::string{fallback.result}, "raw text");
        XX_TEST_EXPECT_TRUE(fallback.metadata.empty());
    }

    g_fs_passed++;
    TEST_PASS << "ToolResult two-part (result + metadata) round trip works" << std::endl;
    co_return;
}

/// read_media: 基本功能测试 (图片, 音频, 视频)
asio::awaitable<void>
    test_read_media_tool_basic(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto dir = testDir + "/read_media_basic";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/sample.png", "fake png data\n");
    writeTextFileQuiet(dir + "/audio.mp3", "fake mp3 data\n");
    writeTextFileQuiet(dir + "/video.mp4", "fake mp4 data\n");

    const auto workDir = agentxx::tools::testResolvedWorkDir(agentContext);

    // 1) 读取图片
    {
        auto res = agentxx_fs_test::fileReadMediaExecute(
            utilxx_base::Json{{"path", dir + "/sample.png"}},
            workDir
        );
        XX_TEST_EXPECT_TRUE(res.isOk());
        XX_TEST_EXPECT_EQ(res.attachments.size(), 1);
        XX_TEST_EXPECT_EQ(res.attachments[0].type, agentxx::agent::MediaType::Image);
        XX_TEST_EXPECT_EQ(res.attachments[0].mimeType, "image/png");
        XX_TEST_EXPECT_EQ(res.attachments[0].displayName, "sample.png");
        XX_TEST_EXPECT_TRUE(res.text.find("Loaded image media file") != std::string::npos);
    }

    // 2) 读取音频
    {
        auto res = agentxx_fs_test::fileReadMediaExecute(
            utilxx_base::Json{{"path", dir + "/audio.mp3"}},
            workDir
        );
        XX_TEST_EXPECT_TRUE(res.isOk());
        XX_TEST_EXPECT_EQ(res.attachments.size(), 1);
        XX_TEST_EXPECT_EQ(res.attachments[0].type, agentxx::agent::MediaType::Audio);
        XX_TEST_EXPECT_EQ(res.attachments[0].mimeType, "audio/mpeg");
        XX_TEST_EXPECT_EQ(res.attachments[0].displayName, "audio.mp3");
    }

    // 3) 读取视频
    {
        auto res = agentxx_fs_test::fileReadMediaExecute(
            utilxx_base::Json{{"path", dir + "/video.mp4"}},
            workDir
        );
        XX_TEST_EXPECT_TRUE(res.isOk());
        XX_TEST_EXPECT_EQ(res.attachments.size(), 1);
        XX_TEST_EXPECT_EQ(res.attachments[0].type, agentxx::agent::MediaType::Video);
        XX_TEST_EXPECT_EQ(res.attachments[0].mimeType, "video/mp4");
        XX_TEST_EXPECT_EQ(res.attachments[0].displayName, "video.mp4");
    }

    g_fs_passed++;
    TEST_PASS << "filesystem_read_media correctly reads images, audio, and video files" << std::endl;
    removeQuiet(dir);
    co_return;
}

/// read_media: 异常与边界情况测试
asio::awaitable<void>
    test_read_media_tool_errors(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto dir = testDir + "/read_media_err";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/test.txt", "text content\n");
    writeTextFileQuiet(dir + "/binary.exe", "exe binary\n");

    const auto workDir = agentxx::tools::testResolvedWorkDir(agentContext);

    // 1) 空路径
    {
        auto res = agentxx_fs_test::fileReadMediaExecute(
            utilxx_base::Json{{"path", ""}},
            workDir
        );
        XX_TEST_EXPECT_FALSE(res.isOk());
        XX_TEST_EXPECT_TRUE(res.text.find("Arg `path` is empty") != std::string::npos);
    }

    // 2) 不存在的文件
    {
        auto res = agentxx_fs_test::fileReadMediaExecute(
            utilxx_base::Json{{"path", dir + "/no_such.png"}},
            workDir
        );
        XX_TEST_EXPECT_FALSE(res.isOk());
        XX_TEST_EXPECT_TRUE(res.text.find("File does not exist") != std::string::npos);
    }

    // 3) 路径是目录
    {
        auto res = agentxx_fs_test::fileReadMediaExecute(
            utilxx_base::Json{{"path", dir}},
            workDir
        );
        XX_TEST_EXPECT_FALSE(res.isOk());
        XX_TEST_EXPECT_TRUE(res.text.find("Path is a directory") != std::string::npos);
    }

    // 4) 不支持的扩展名 (如 .txt, .exe)
    {
        auto res = agentxx_fs_test::fileReadMediaExecute(
            utilxx_base::Json{{"path", dir + "/binary.exe"}},
            workDir
        );
        XX_TEST_EXPECT_FALSE(res.isOk());
        XX_TEST_EXPECT_TRUE(res.text.find("Unsupported media file extension") != std::string::npos);
    }

    g_fs_passed++;
    TEST_PASS << "filesystem_read_media correctly handles invalid path, non-existent file, and unsupported extensions" << std::endl;
    removeQuiet(dir);
    co_return;
}

/// read_media: 相对会话工作目录展开
asio::awaitable<void>
    test_read_media_relative_workdir(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    const auto dir = testDir + "/read_media_rel";
    removeQuiet(dir);
    writeTextFileQuiet(dir + "/rel_pic.jpg", "jpeg content\n");

    // 以 dir 作为工作目录传入相对路径
    auto res = agentxx_fs_test::fileReadMediaExecute(
        utilxx_base::Json{{"path", "rel_pic.jpg"}},
        dir
    );
    XX_TEST_EXPECT_TRUE(res.isOk());
    XX_TEST_EXPECT_EQ(res.attachments.size(), 1);
    XX_TEST_EXPECT_EQ(res.attachments[0].type, agentxx::agent::MediaType::Image);
    XX_TEST_EXPECT_EQ(res.attachments[0].mimeType, "image/jpeg");
    XX_TEST_EXPECT_EQ(res.attachments[0].displayName, "rel_pic.jpg");

    g_fs_passed++;
    TEST_PASS << "filesystem_read_media resolves relative path against workDir" << std::endl;
    removeQuiet(dir);
    co_return;
}

asio::awaitable<TestResult>
    run_filesystem_tools_tests(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    g_fs_passed = 0;
    g_fs_failed = 0;

    setupTestDir();
    auto run = [agentContext](auto testFn) -> asio::awaitable<void> {
        try {
            co_await testFn(agentContext);
        } catch (const std::exception& e) {
            g_fs_failed++;
            TEST_FAIL << "Exception in test: " << e.what() << std::endl;
        }
    };

    co_await run(test_list_file_get_definition);
    co_await run(test_list_file_empty_path);
    co_await run(test_list_file_basic);
    co_await run(test_list_file_recursive);
    co_await run(test_list_file_limit);
    co_await run(test_list_canceled_status);
    co_await run(test_list_file_info_fields);
    co_await run(test_list_file_relative_path);
    co_await run(test_resolved_workdir);
    co_await run(test_session_workdir_priority);
    co_await run(test_list_relative_path_with_workdir);
    co_await run(test_read_relative_with_workdir);
    co_await run(test_glob_relative_pattern_with_workdir);
    co_await run(test_list_file_tilde_path);
    co_await run(test_list_glob_star_pattern);
    co_await run(test_list_glob_question_mark);
    co_await run(test_list_glob_recursive_segment);
    co_await run(test_list_glob_dir_recursive);
    co_await run(test_list_glob_relative_with_workdir);
    co_await run(test_list_glob_no_match);
    co_await run(test_list_glob_case_sensitive);
    co_await run(test_list_glob_limit);
    co_await run(test_list_glob_literal_fallback);

    co_await run(test_read_text_file_get_definition);
    co_await run(test_read_text_file_empty_path);
    co_await run(test_read_text_file_not_exist);
    co_await run(test_read_text_file_full);
    co_await run(test_read_text_file_offset);
    co_await run(test_read_text_file_relative_path);
    co_await run(test_read_text_file_limit);
    co_await run(test_read_text_file_offset_and_limit);

    co_await run(test_write_file_get_definition);
    co_await run(test_write_file_empty_path);
    co_await run(test_write_file_create);
    co_await run(test_write_file_no_overwrite_existing);
    co_await run(test_write_file_overwrite);

    co_await run(test_edit_text_file_get_definition);
    co_await run(test_edit_text_file_empty_path);
    co_await run(test_edit_text_file_empty_old_str);
    co_await run(test_edit_text_file_single_replace);
    co_await run(test_edit_text_file_first_match_only);
    co_await run(test_edit_text_file_no_match);
    co_await run(test_read_text_file_crlf);
    co_await run(test_edit_text_file_crlf_file);
    co_await run(test_edit_text_file_lf_file_crlf_old);
    co_await run(test_edit_text_file_crlf_first_match);
    co_await run(test_edit_text_file_multi_segments);
    co_await run(test_edit_text_file_multi_segments_sequential);
    co_await run(test_edit_text_file_multi_segments_atomic);
    co_await run(test_edit_text_file_multi_segments_first_match);
    co_await run(test_edit_text_file_edits_invalid_args);
    co_await run(test_edit_text_file_unchanged_segment_warns);
    co_await run(test_edit_text_file_multi_segments_sync_async_parity);
    co_await run(test_edit_segments_arg_parsing);

    co_await run(test_glob_get_definition);
    co_await run(test_glob_empty_patterns);
    co_await run(test_glob_find_files);
    co_await run(test_glob_recursive);
    co_await run(test_glob_relative_pattern);
    co_await run(test_glob_non_recursive);
    co_await run(test_glob_type_filter);
    co_await run(test_glob_exclude_patterns);
    co_await run(test_glob_case_sensitive);
    co_await run(test_glob_max_depth);

    co_await run(test_grep_get_definition);
    co_await run(test_grep_empty_text_patterns);
    co_await run(test_grep_empty_file_patterns);
    co_await run(test_grep_text_search);
    co_await run(test_grep_regex_search);
    co_await run(test_grep_text_and_regex_union);
    co_await run(test_grep_text_and_regex_union_content);
    co_await run(test_grep_content_mode);
    co_await run(test_grep_content_grouped_multi_files);
    co_await run(test_grep_case_insensitive);
    co_await run(test_grep_case_sensitive_default);
    co_await run(test_grep_max_count_per_file);
    co_await run(test_grep_context_lines);
    co_await run(test_grep_regex_line_anchors);
    co_await run(test_grep_no_match_fail_fast);
    co_await run(test_grep_skip_directories);
    co_await run(test_grep_mem_stress);
    co_await run(test_scan_scale_limits);
    co_await run(test_walk_exclude_pruning);
    co_await run(test_glob_unicode_paths);
    co_await run(test_grep_unicode_path_and_content);
    co_await run(test_grep_multi_pattern_fault_tolerance);

    co_await run(test_list_file_chinese_path);
    co_await run(test_read_text_file_chinese_path);
    co_await run(test_write_file_chinese_path);
    co_await run(test_edit_text_file_chinese_path);
    co_await run(test_glob_chinese_paths);
    co_await run(test_grep_chinese_path_and_content);

    // 同步回退路径 (强制关闭文件异步 I/O 后 read/write/edit 走同步实现)
    co_await run(test_sync_fallback_without_async_file_io);

    // 按规范化路径排队执行
    co_await run(test_path_queue_serializes_read_modify_write);

    // move / copy / remove (写类工具)
    co_await run(test_move_file_basic);
    co_await run(test_move_directory);
    co_await run(test_move_overwrite);
    co_await run(test_move_invalid_args);
    co_await run(test_move_relative_with_workdir);
    co_await run(test_copy_file_basic);
    co_await run(test_copy_directory_recursive);
    co_await run(test_copy_overwrite);
    co_await run(test_remove_file);
    co_await run(test_remove_directory);
    co_await run(test_remove_missing_path);

    // read 输出上限 / grep count模式 / glob type 数组 / write overwrite 容错
    co_await run(test_read_output_limit_lines);
    co_await run(test_read_output_limit_single_long_line);
    co_await run(test_read_partial_long_line_rejected);
    co_await run(test_deadline_timeout_arg_parse);
    co_await run(test_glob_grep_canceled_status);
    co_await run(test_edit_size_limit);
#if !XX_IS_WIN_D
    co_await run(test_edit_preserves_file_permissions);
#endif
    co_await run(test_grep_truncates_large_output);
    co_await run(test_grep_count_mode);
    co_await run(test_glob_type_array);
    co_await run(test_write_overwrite_omitted);

    // 两段结果 (正文 + 元数据) 与 read_media 工具测试
    co_await run(test_tool_result_metadata_payload);
    co_await run(test_read_media_tool_basic);
    co_await run(test_read_media_tool_errors);
    co_await run(test_read_media_relative_workdir);

    // 插件真实调用基本功能检查 (dlopen + 主程序 op_driver 完整流程; 插件未构建时跳过)
    // - 无 agentContext 形参, 不经 run 适配器直调 (异常默认语义一致)
    try {
        co_await test_plugin_real_link();
    } catch (const std::exception& e) {
        g_fs_failed++;
        TEST_FAIL << "Exception in test_plugin_real_link: " << e.what() << std::endl;
    }

    cleanupTestDir();
    co_return TestResult{g_fs_passed, g_fs_failed};
}

} // namespace test
} // namespace agentxx
