///
/// 背景: 测试模块清单只在 `agent/test/include/agentxx-test/test_module_list.h` 写一份:
/// `agent/test/test.cpp` 按它展开出同步 / 异步的注册调用, 本模块按同一份清单生成清单
/// 文档 (`docs/zh-cn/design/test-modules.md`) 并逐字节比对, 不再从源码文本猜模块。
///
/// - 生成物: `docs/zh-cn/design/test-modules.md`
/// - 更新: `AGENTXX_UPDATE_TEST_MODULES=1` 重建 (更新后人工 review diff)
#include "agentxx-test/core/test_test_modules.h"

#include "agentxx-test/fixtures/schema_artifact.h"
#include "agentxx-test/test_module_list.h"
#include <algorithm>
#include <cstddef>
#include <fmt/format.h>
#include <map>
#include <span>
#include <string>
#include <string_view>

namespace {
// 本模块测试计数器 (仅本编译单元可见)
int g_tm_passed = 0;
int g_tm_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_tm_passed
#define XX_TEST_FAILED g_tm_failed

namespace agentxx {
namespace test {

namespace {

/// 调度方式 (来自清单里的调度类; 清单文档只区分同步 / 异步)
enum class ModuleKind { Sync, Async, Ctx };

/// 构建条件 (来自清单里的构建类)
enum class ModuleBuild { Common, Client };

/// 清单文档表格的一行
struct ModuleEntry {
    std::string_view name;
    /// `同步` / `异步`
    std::string_view mode;
    /// `通用` / `仅 client`
    std::string_view build;
};

constexpr ModuleEntry moduleEntryOf(
    std::string_view name,
    ModuleKind       kind,
    ModuleBuild      build
) {
    return ModuleEntry{
        name,
        kind == ModuleKind::Sync ? std::string_view{"同步"} : std::string_view{"异步"},
        build == ModuleBuild::Client ? std::string_view{"仅 client"} : std::string_view{"通用"},
    };
}

/// 把清单条目变成文档表格行
#define AGENTXX_TEST_DOC_ENTRY(name, kind, build, fn) \
    moduleEntryOf(name, ModuleKind::kind, ModuleBuild::build),
constexpr ModuleEntry kModuleEntries[] = {
    AGENTXX_TEST_MODULE_LIST(AGENTXX_TEST_DOC_ENTRY)
};
#undef AGENTXX_TEST_DOC_ENTRY

/// 生成清单文档文本 (逐字节比较对象)
std::string buildModulesDoc(std::span<const ModuleEntry> modules) {
    std::string out;
    out += "# 测试模块清单 (生成物)\n\n";
    out += "> 由 `agent/test/include/agentxx-test/test_module_list.h` 的模块清单生成, 请勿手工编辑。\n";
    out += "> 重新生成: `AGENTXX_UPDATE_TEST_MODULES=1 path/to/agentxx_test test_modules`\n\n";
    out += "运行方式:\n\n";
    out += "```bash\n";
    out += "path/to/agentxx_test                    # 跑全部模块\n";
    out += "path/to/agentxx_test --fail-fast        # 遇到失败立即终止\n";
    out += "path/to/agentxx_test string_util regex  # 只跑指定模块\n";
    out += "```\n\n";
    out += fmt::format(
        "模块总数: {} (同步 {} / 异步 {})\n\n",
        modules.size(),
        static_cast<size_t>(std::count_if(
            modules.begin(),
            modules.end(),
            [](const ModuleEntry& m) { return m.mode == "同步"; }
        )),
        static_cast<size_t>(std::count_if(
            modules.begin(),
            modules.end(),
            [](const ModuleEntry& m) { return m.mode == "异步"; }
        ))
    );
    out += "| 模块 | 调度 | 构建 |\n";
    out += "|---|---|---|\n";
    for (const auto& m : modules) {
        out += fmt::format("| `{}` | {} | {} |\n", m.name, m.mode, m.build);
    }
    return out;
}

} // namespace

TestResult testTestModules() {
    g_tm_passed = 0;
    g_tm_failed = 0;

    const std::span<const ModuleEntry> modules{kModuleEntries};
    // 扫描量下限: 清单宏失效时不能"零模块全通过"
    XX_TEST_EXPECT_GE(modules.size(), size_t{120});
    // 模块名不重复 (重名会让 `agentxx_test 名字` 跑两个模块)
    {
        std::map<std::string_view, int> seen;
        std::string_view                duplicated;
        for (const auto& m : modules) {
            if (++seen[m.name] == 2) {
                duplicated = m.name;
            }
        }
        XX_TEST_EXPECT_TRUE(duplicated.empty());
        if (!duplicated.empty()) {
            TEST_FAIL << "test_modules: 模块名重复 `" << duplicated << "`" << std::endl;
        }
    }

    const auto doc     = buildModulesDoc(modules);
    const auto docPath = sourceRootDir().parent_path() / "docs" / "zh-cn" / "design"
                       / "test-modules.md";
    const bool update  = artifactUpdateMode("AGENTXX_UPDATE_TEST_MODULES");
    const auto check   = checkGeneratedArtifact(
        docPath.string(),
        doc,
        update,
        "test-modules.md",
        "AGENTXX_UPDATE_TEST_MODULES"
    );
    XX_TEST_EXPECT_TRUE(check.ok);
    if (!check.ok) {
        TEST_FAIL << check.message << std::endl;
    }
    return TestResult{g_tm_passed, g_tm_failed};
}

} // namespace test
} // namespace agentxx
