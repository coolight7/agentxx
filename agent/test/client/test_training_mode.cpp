#include "agentxx-test/client/test_training_mode.h"

#include "agentxx-client/train/train.h"
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见)
int g_training_mode_passed = 0;
int g_training_mode_failed = 0;
} // namespace

#define XX_TEST_PASSED g_training_mode_passed
#define XX_TEST_FAILED g_training_mode_failed

namespace agentxx {
namespace test {

using agentxx::agent::TrainingTestCase;
using agentxx::client::findProjectRoot;
using agentxx::client::replacePlaceholders;

namespace {

TrainingTestCase makeCase(std::string name, std::string input, std::string expected) {
    TrainingTestCase tc;
    tc.name           = std::move(name);
    tc.input          = std::move(input);
    tc.expectedOutput = std::move(expected);
    return tc;
}

} // namespace

void test_replace_placeholders_all() {
    // 两个字段里的每一处占位符都要替换
    std::vector<TrainingTestCase> cases;
    cases.push_back(makeCase(
        "a",
        "{agentxx_root}/a and {agentxx_root}/b",
        "x {agentxx_root} {agentxx_root}"
    ));
    cases.push_back(makeCase("b", "no placeholder", "{agentxx_root}"));
    replacePlaceholders(cases, "/repo");
    XX_TEST_EXPECT_EQ(cases[0].input, std::string{"/repo/a and /repo/b"});
    XX_TEST_EXPECT_EQ(cases[0].expectedOutput, std::string{"x /repo /repo"});
    XX_TEST_EXPECT_EQ(cases[1].input, std::string{"no placeholder"});
    XX_TEST_EXPECT_EQ(cases[1].expectedOutput, std::string{"/repo"});
}

void test_replace_placeholders_root_contains_placeholder() {
    // 替换进去的根目录文本本身含占位符时不能反复替换 (会死循环)
    std::vector<TrainingTestCase> cases;
    cases.push_back(makeCase("a", "{agentxx_root}", "{agentxx_root}"));
    replacePlaceholders(cases, "pre{agentxx_root}post");
    XX_TEST_EXPECT_EQ(cases[0].input, std::string{"pre{agentxx_root}post"});
    XX_TEST_EXPECT_EQ(cases[0].expectedOutput, std::string{"pre{agentxx_root}post"});
}

void test_find_project_root_override() {
    // 显式给了项目根就原样采用, 只做路径规范化
    XX_TEST_EXPECT_EQ(findProjectRoot("a/./b/../c"), std::string{"a/c"});
}

void test_find_project_root_discovered() {
    // 没给覆盖值时也应得到一个存在的目录 (从可执行文件位置或当前目录向上找, 兜底为当前目录)
    const auto root = findProjectRoot();
    XX_TEST_EXPECT_FALSE(root.empty());
    if (!root.empty()) {
        XX_TEST_EXPECT_TRUE(std::filesystem::is_directory(std::filesystem::path(root)));
    }
}

TestResult testTrainingMode() {
    g_training_mode_passed = 0;
    g_training_mode_failed = 0;

    test_replace_placeholders_all();
    test_replace_placeholders_root_contains_placeholder();
    test_find_project_root_override();
    test_find_project_root_discovered();

    return TestResult{g_training_mode_passed, g_training_mode_failed};
}

} // namespace test
} // namespace agentxx
