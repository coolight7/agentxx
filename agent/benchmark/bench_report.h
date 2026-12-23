#pragma once

#include "bench_util.h"

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace bench {

/// 资源结果的身份键 (跨运行对比用): mode|side|point
std::string resourceKey(std::string_view mode, std::string_view side, std::string_view point);

inline std::string resourceKey(const ResourceResult& r) {
    return resourceKey(r.mode, r.side, r.point);
}

/// 从报告 JSON 文本解析资源结果
/// - 用于: 基线对比 (--baseline) 与聚合运行时合并各场景子进程的结果
/// - `return` 解析出的采样点数量 (0 表示无 resource 段或格式不匹配)
size_t
    parseResourceResultsFromJson(std::string_view jsonText, std::vector<ResourceResult>& out);

/// 收集基准结果并写出 JSON / Markdown 报告, 支持基线对比与合并子进程报告
class BenchReporter {
public:
    BenchReporter() = default;

    /// 清掉已收集的结果，保留输出目录、主机信息与基线设置
    void reset() {
        results_.clear();
        resourceResults_.clear();
    }

    void setOutputDir(const std::string& dir) {
        outputDir_ = dir;
    }

    const std::string& getOutputDir() const {
        return outputDir_;
    }

    void setHostInfo(HostInfo info) {
        host_ = std::move(info);
    }

    const HostInfo& hostInfo() const {
        return host_;
    }

    void addResult(const BenchResult& r) {
        results_.push_back(r);
    }

    void addResource(const ResourceResult& r) {
        resourceResults_.push_back(r);
    }

    const std::vector<ResourceResult>& getResourceResults() const {
        return resourceResults_;
    }

    /// 把阶段采样表挂到该 mode+side 的第一个结果上 (报告中按 mode+side 展示一次)
    void attachPhases(
        const std::string&                 mode,
        const std::string&                 side,
        const std::vector<MemPhaseSample>& phases
    ) {
        if (phases.empty()) {
            return;
        }
        for (auto& r : resourceResults_) {
            if (r.mode == mode && r.side == side) {
                r.phases = phases;
                return;
            }
        }
    }

    // -----------------------------------------------------------------------
    // 基线对比 (--baseline <bench_*.json>)
    // -----------------------------------------------------------------------

    /// 读取基线报告 (优化前的 bench_*.json), 供本次运行对比
    bool loadBaselineFile(const std::string& path);

    /// 合并另一个报告文件中的资源结果 (聚合运行时合并各场景子进程的结果)
    /// - `return` 合并进来的采样点数量
    size_t mergeResourceResultsFromFile(const std::string& path);

    bool hasBaseline() const {
        return !baseline_.empty();
    }

    const std::string& baselinePath() const {
        return baselinePath_;
    }

    /// 打印控制台对比总览、渲染/逻辑内存摘要与基线差异 (子进程模式不打印)
    void printComparisonSummary() const;

    /// 把本次结果写为 JSON 与 Markdown 报告 (文件名取时间戳或 AGENTXX_BENCH_CHILD_NAME)
    void flushToFile() const;

private:
    /// 生成机器对比用的 JSON 报告 (所有数值字段经由 utilxx_base::Json 写出)
    std::string buildJson(const std::string& timestamp) const;

    /// 生成人工阅读用的 Markdown 报告
    std::string buildMarkdown(const std::string& timestamp) const;

    std::string                           outputDir_;
    HostInfo                              host_;
    std::vector<BenchResult>              results_;
    std::vector<ResourceResult>           resourceResults_;
    std::map<std::string, ResourceResult> baseline_;
    std::string                           baselinePath_;
};

} // namespace bench
} // namespace agentxx
