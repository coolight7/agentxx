#pragma once
#include "agentxx/agent/training.h"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx::client {

// ======================== 训练模式 ========================
// 测试用例加载复用 agentxx::agent::loadTestCasesFromDirectory(dir, true)
// 的递归实现, 不再在客户端重复维护一份目录遍历/JSON 解析代码。

/// 训练模式的超参与文件位置 (未指定时用这里的默认值)
struct TrainingModeOptions {
    /// 项目根目录 (空 = 从可执行文件位置向上找, 找不到再退回当前工作目录)
    std::string projectRoot;
    /// 额外用例文件 (空 = 默认读 `./training_testcases.json`, 存在才读)
    std::string testCasesFile;
    /// 保留的 top N 个 prompt 变体
    int topK = 100;
    /// 每轮从 top 中选多少个做变异
    int mutateCount = 5;
    /// 每个选中的变体生成几个子代
    int childrenPerParent = 2;
    /// 收敛阈值: 评分达到它视为通过
    double convergenceThreshold = 0.7;
    /// 是否打印详细日志
    bool verbose = true;
};

/// 获取项目根目录，即 agentxx 源码根目录
/// - `overrideRoot` 非空时把它当作项目根
/// - 否则从本进程可执行文件所在目录逐级向上找同时含 `agent/` 与 `resource/` 的目录,
///   找不到再从当前工作目录向上找; 都没有时返回当前工作目录 (取不到时为空串)
std::string findProjectRoot(std::string_view overrideRoot = {});

/// 替换用例输入与预期输出里的 `{agentxx_root}` 占位符 (每处都替换, 不只替第一个)
void replacePlaceholders(
    std::vector<agentxx::agent::TrainingTestCase>& cases,
    std::string_view                               projectRoot
);

void runTrainingMode(
    std::shared_ptr<agentxx::agent::AgentConfig> baseConfig,
    std::shared_ptr<agentxx::agent::AgentConfig> scorerConfig,
    std::shared_ptr<agentxx::agent::AgentConfig> optimizerConfig,
    const TrainingModeOptions&                   options = {}
);

} // namespace agentxx::client
