#include "bench_report.h"

#include "utilxx_base/json.h"

#include "fmt/format.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <format>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace agentxx {
namespace bench {

namespace {

/// 读取 JSON 对象里的数值 (缺失或类型不符时用默认值)
double jsonNumber(const utilxx_base::Json& j, std::string_view key, double def = 0.0) {
    if (!j.is_object() || !j.contains(key)) {
        return def;
    }
    const auto& v = j[key];
    if (v.is_number_integer()) {
        return static_cast<double>(v.get<long long>());
    }
    if (v.is_number()) {
        return v.get<double>();
    }
    return def;
}

/// 读取 JSON 对象里的文本 (缺失或不是字符串时用默认值)
std::string jsonText(const utilxx_base::Json& j, std::string_view key, std::string def = {}) {
    if (!j.is_object() || !j.contains(key)) {
        return def;
    }
    const auto& v = j[key];
    return v.is_string() ? std::string{v.get<std::string_view>()} : def;
}

/// 读取 JSON 对象里的布尔标记 (缺失或类型不符时用默认值)
bool jsonFlag(const utilxx_base::Json& j, std::string_view key, bool def = false) {
    if (!j.is_object() || !j.contains(key)) {
        return def;
    }
    const auto& v = j[key];
    return v.is_bool() ? v.get<bool>() : def;
}

/// 四舍五入到指定小数位 (非有限值原样返回, 由 Json::dump 写成 null)
double roundTo(double value, int digits) {
    if (!std::isfinite(value)) {
        return value;
    }
    const double scale = std::pow(10.0, digits);
    return std::round(value * scale) / scale;
}

/// markdown 表格单元格转义: 竖线与换行换成空格
std::string escapeMd(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '|' || c == '\n' || c == '\r') {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

/// 字节数转为便于阅读的 KB / MB 文本
std::string formatBytes(size_t bytes) {
    if (bytes >= 1024ull * 1024ull) {
        return fmt::format("{:.2f} MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    }
    if (bytes >= 1024ull) {
        return fmt::format("{:.1f} KB", static_cast<double>(bytes) / 1024.0);
    }
    return fmt::format("{} B", bytes);
}

} // namespace

std::string resourceKey(std::string_view mode, std::string_view side, std::string_view point) {
    return fmt::format("{}|{}|{}", mode, side, point);
}

size_t parseResourceResultsFromJson(std::string_view text, std::vector<ResourceResult>& out) {
    try {
        auto j = utilxx_base::Json::parse(text);
        if (!j.is_object() || !j.contains("resource") || !j["resource"].is_array()) {
            return 0;
        }
        const auto& arr    = j["resource"];
        size_t      before = out.size();
        for (size_t i = 0; i < arr.size(); ++i) {
            const auto&    item = arr[i];
            ResourceResult r;
            r.mode  = jsonText(item, "mode");
            r.side  = jsonText(item, "side");
            r.point = jsonText(item, "point");
            if (r.mode.empty() || r.point.empty()) {
                continue;
            }
            r.note          = jsonText(item, "note");
            r.rssMB         = jsonNumber(item, "rssMB", 0.0);
            r.privateMB     = jsonNumber(item, "privateMB");
            r.cpuIdlePct    = jsonNumber(item, "cpuIdlePct", -1.0);
            r.cpuBusyPct    = jsonNumber(item, "cpuBusyPct", -1.0);
            r.viewCount     = static_cast<size_t>(jsonNumber(item, "viewCount"));
            r.viewBytes     = static_cast<size_t>(jsonNumber(item, "viewBytes"));
            r.llmCount      = static_cast<size_t>(jsonNumber(item, "llmCount"));
            r.llmBytes      = static_cast<size_t>(jsonNumber(item, "llmBytes"));
            r.tokens        = static_cast<size_t>(jsonNumber(item, "tokens"));
            r.contextTokens = static_cast<size_t>(jsonNumber(item, "contextTokens"));
            r.pluginsAgent  = static_cast<size_t>(jsonNumber(item, "pluginsAgent"));
            r.pluginsClient = static_cast<size_t>(jsonNumber(item, "pluginsClient"));
            r.frames        = static_cast<uint64_t>(jsonNumber(item, "frames"));
            r.frameAvgMs    = jsonNumber(item, "frameAvgMs", -1.0);
            r.renderBytes   = jsonNumber(item, "renderBytes");
            r.mem.rssMB     = r.rssMB;
            r.mem.privateMB = r.privateMB;
            if (item.contains("mem") && item["mem"].is_object()) {
                const auto& m        = item["mem"];
                r.mem.rssMB          = jsonNumber(m, "rssMB", r.rssMB);
                r.mem.pssMB          = jsonNumber(m, "pssMB");
                r.mem.privateMB      = jsonNumber(m, "privateMB", r.privateMB);
                r.mem.privateDirtyMB = jsonNumber(m, "privateDirtyMB");
                r.mem.anonMB         = jsonNumber(m, "anonMB");
                r.mem.fileMB         = jsonNumber(m, "fileMB");
                r.mem.shmemMB        = jsonNumber(m, "shmemMB");
                r.mem.swapMB         = jsonNumber(m, "swapMB");
                r.mem.peakRssMB      = jsonNumber(m, "peakRssMB");
                r.mem.peakVmMB       = jsonNumber(m, "peakVmMB");
                r.mem.vmsizeMB       = jsonNumber(m, "vmsizeMB");
                r.mem.threads        = static_cast<uint64_t>(jsonNumber(m, "threads"));
                r.mem.fds            = static_cast<uint64_t>(jsonNumber(m, "fds"));
                r.mem.heapInUseMB    = jsonNumber(m, "heapInUseMB");
                r.mem.heapFreeMB     = jsonNumber(m, "heapFreeMB");
                r.mem.heapArenaMB    = jsonNumber(m, "heapArenaMB");
                r.mem.heapMmapMB     = jsonNumber(m, "heapMmapMB");
                r.mem.heapValid      = jsonFlag(m, "heapValid");
                r.mem.valid          = true;
            }
            r.trimReclaimableMB = jsonNumber(item, "trimReclaimableMB", -1.0);
            r.heapFragmentPct   = jsonNumber(item, "heapFragmentPct", -1.0);
            if (item.contains("heapStat") && item["heapStat"].is_object()) {
                const auto& hs         = item["heapStat"];
                r.heapStat.valid       = jsonFlag(hs, "valid");
                r.heapStat.heapCount   = static_cast<size_t>(jsonNumber(hs, "heapCount"));
                r.heapStat.allocatedMB = jsonNumber(hs, "allocatedMB");
                r.heapStat.committedMB = jsonNumber(hs, "committedMB");
                r.heapStat.reservedMB  = jsonNumber(hs, "reservedMB");
                r.heapStat.stackCount  = static_cast<size_t>(jsonNumber(hs, "stackCount"));
                r.heapStat.stackMB     = jsonNumber(hs, "stackMB");
            }
            if (item.contains("cpu") && item["cpu"].is_object()) {
                const auto& c = item["cpu"];
                r.cpu.busyPct = jsonNumber(c, "busyPct", r.cpuBusyPct);
                r.cpu.userMs  = jsonNumber(c, "userMs");
                r.cpu.sysMs   = jsonNumber(c, "sysMs");
                r.cpu.wallMs  = jsonNumber(c, "wallMs");
            }
            if (item.contains("modules") && item["modules"].is_array()) {
                const auto& mods = item["modules"];
                for (size_t k = 0; k < mods.size(); ++k) {
                    const auto&  m = mods[k];
                    ModuleMemRow row;
                    row.name           = jsonText(m, "name");
                    row.path           = jsonText(m, "path");
                    row.kind           = memRegionKindFromName(jsonText(m, "kind"));
                    row.sizeMB         = jsonNumber(m, "sizeMB");
                    row.rssMB          = jsonNumber(m, "rssMB");
                    row.pssMB          = jsonNumber(m, "pssMB");
                    row.privateDirtyMB = jsonNumber(m, "privateDirtyMB");
                    row.sharedMB       = jsonNumber(m, "sharedMB");
                    row.anonMB         = jsonNumber(m, "anonMB");
                    row.regions        = static_cast<size_t>(jsonNumber(m, "regions"));
                    r.modules.push_back(std::move(row));
                }
            }
            if (item.contains("logical") && item["logical"].is_array()) {
                const auto& logs = item["logical"];
                for (size_t k = 0; k < logs.size(); ++k) {
                    const auto&   l = logs[k];
                    LogicalMemRow row;
                    row.name  = jsonText(l, "name");
                    row.bytes = static_cast<size_t>(jsonNumber(l, "bytes"));
                    row.count = static_cast<size_t>(jsonNumber(l, "count"));
                    row.note  = jsonText(l, "note");
                    r.logical.push_back(std::move(row));
                }
            }
            if (item.contains("phases") && item["phases"].is_array()) {
                const auto& phs = item["phases"];
                for (size_t k = 0; k < phs.size(); ++k) {
                    const auto&    p = phs[k];
                    MemPhaseSample s;
                    s.label              = jsonText(p, "label");
                    s.note               = jsonText(p, "note");
                    s.mem.rssMB          = jsonNumber(p, "rssMB");
                    s.mem.pssMB          = jsonNumber(p, "pssMB");
                    s.mem.privateDirtyMB = jsonNumber(p, "privateDirtyMB");
                    s.mem.heapInUseMB    = jsonNumber(p, "heapInUseMB");
                    s.mem.anonMB         = jsonNumber(p, "anonMB");
                    s.deltaRssMB         = jsonNumber(p, "deltaRssMB");
                    s.deltaPssMB         = jsonNumber(p, "deltaPssMB");
                    s.deltaHeapInUseMB   = jsonNumber(p, "deltaHeapInUseMB");
                    s.elapsedMs          = jsonNumber(p, "elapsedMs");
                    r.phases.push_back(std::move(s));
                }
            }
            out.push_back(std::move(r));
        }
        return out.size() - before;
    } catch (const std::exception& e) {
        std::cerr << "[BenchReporter] parse resource results failed: " << e.what() << std::endl;
        return 0;
    }
}

bool BenchReporter::loadBaselineFile(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        std::cerr << "[BenchReporter] baseline not found: " << path << std::endl;
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::vector<ResourceResult> parsed;
    if (parseResourceResultsFromJson(oss.str(), parsed) == 0) {
        std::cerr << "[BenchReporter] baseline has no `resource` entries: " << path << std::endl;
        return false;
    }
    baseline_.clear();
    for (auto& r : parsed) {
        baseline_[resourceKey(r)] = std::move(r);
    }
    baselinePath_ = path;
    std::cout << "[BenchReporter] baseline loaded: " << path << " (" << baseline_.size()
              << " 个采样点)" << std::endl;
    return !baseline_.empty();
}

size_t BenchReporter::mergeResourceResultsFromFile(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        std::cerr << "[BenchReporter] merge: file not found: " << path << std::endl;
        return 0;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::vector<ResourceResult> parsed;
    size_t                      n = parseResourceResultsFromJson(oss.str(), parsed);
    for (auto& r : parsed) {
        resourceResults_.push_back(std::move(r));
    }
    return n;
}

void BenchReporter::printComparisonSummary() const {
    if (resourceResults_.empty() || benchChildMode()) {
        return;
    }
    std::cout << "\n========================================================================"
                 "========\n";
    std::cout << "  资源对比总览 (RSS / PSS / 私有脏页 / 峰值 / 堆在用, 单位 MB)\n";
    std::cout << "========================================================================"
                 "========\n";
    std::cout << fmt::format(
        "  {:<20} {:<8} {:<9} {:>8} {:>8} {:>8} {:>8} {:>8} {:>7} {:>7}\n",
        "模式",
        "侧",
        "采样点",
        "RSS",
        "PSS",
        "私脏",
        "峰值RSS",
        "堆在用",
        "线程",
        "fd"
    );
    for (const auto& r : resourceResults_) {
        std::cout << fmt::format(
            "  {:<20} {:<8} {:<9} {:>8.2f} {:>8.2f} {:>8.2f} {:>8.2f} {:>8.2f} {:>7} {:>7}\n",
            r.mode.size() > 20 ? r.mode.substr(0, 20) : r.mode,
            r.side.size() > 8 ? r.side.substr(0, 8) : r.side,
            r.point.size() > 9 ? r.point.substr(0, 9) : r.point,
            r.rssMB,
            r.mem.pssMB,
            r.mem.privateDirtyMB,
            r.mem.peakRssMB,
            r.mem.heapValid ? r.mem.heapInUseMB
                            : (r.heapStat.valid ? r.heapStat.allocatedMB : 0.0),
            r.mem.threads,
            r.mem.fds
        );
    }

    // 渲染性能 (仅含 TUI 渲染的场景)
    bool hasRender = false;
    for (const auto& r : resourceResults_) {
        if (r.frames > 0 || r.frameAvgMs > 0.0 || r.renderBytes > 0.0) {
            hasRender = true;
            break;
        }
    }
    if (hasRender) {
        std::cout << "\n  ---- 渲染性能 (TUI 场景) ----\n";
        std::cout << fmt::format(
            "  {:<20} {:<8} {:<9} {:>10} {:>12} {:>12} {}\n",
            "模式",
            "侧",
            "采样点",
            "帧数",
            "平均帧(ms)",
            "渲染输出(MB)",
            "备注"
        );
        for (const auto& r : resourceResults_) {
            if (r.frames == 0 && r.frameAvgMs <= 0.0 && r.renderBytes <= 0.0) {
                continue;
            }
            std::cout << fmt::format(
                "  {:<20} {:<8} {:<9} {:>10} {:>12.3f} {:>12.2f} {}\n",
                r.mode.size() > 20 ? r.mode.substr(0, 20) : r.mode,
                r.side.size() > 8 ? r.side.substr(0, 8) : r.side,
                r.point.size() > 9 ? r.point.substr(0, 9) : r.point,
                r.frames,
                r.frameAvgMs,
                r.renderBytes / (1024.0 * 1024.0),
                r.note
            );
        }
    }

    // 逻辑内存 Top (每个 mode+side 只打印一次, 取前 8 项)
    std::set<std::string> printedModes;
    bool                  anyLogical = false;
    for (const auto& r : resourceResults_) {
        if (r.logical.empty()) {
            continue;
        }
        auto key = r.mode + "|" + r.side;
        if (printedModes.count(key) != 0) {
            continue;
        }
        printedModes.insert(key);
        anyLogical                      = true;
        std::vector<LogicalMemRow> rows = r.logical;
        std::sort(rows.begin(), rows.end(), [](const LogicalMemRow& a, const LogicalMemRow& b) {
            return a.bytes > b.bytes;
        });
        std::cout << fmt::format(
            "\n  ---- 逻辑内存 Top ({} / {}, 采样点 {}; 数据结构自身字节) ----\n",
            r.mode,
            r.side,
            r.point
        );
        size_t shown = 0;
        for (const auto& row : rows) {
            if (row.bytes == 0 && row.count == 0) {
                continue;
            }
            std::cout << fmt::format(
                "    {:<38} {:>10} 条={:<8} {}\n",
                row.name.size() > 38 ? row.name.substr(0, 38) : row.name,
                row.bytes,
                row.count,
                row.note
            );
            if (++shown >= 8) {
                break;
            }
        }
    }
    (void)anyLogical;

    if (baseline_.empty()) {
        std::cout << "\n  (未指定 --baseline, 无历史对比; 可用上次的 bench_*.json 作为基线)\n";
        return;
    }

    std::cout << "\n  ---- 与基线对比 (基线: " << baselinePath_ << ") ----\n";
    std::cout << fmt::format(
        "  {:<20} {:<8} {:<9} {:>10} {:>10} {:>10} {:>10} {:>10}\n",
        "模式",
        "侧",
        "采样点",
        "RSS(基线)",
        "RSS(本次)",
        "ΔRSS",
        "ΔPSS",
        "Δ堆在用"
    );
    for (const auto& r : resourceResults_) {
        auto it = baseline_.find(resourceKey(r));
        if (it == baseline_.end()) {
            continue;
        }
        const auto& b = it->second;
        std::cout << fmt::format(
            "  {:<20} {:<8} {:<9} {:>10.2f} {:>10.2f} {:>+10.2f} {:>+10.2f} {:>+10.2f}\n",
            r.mode.size() > 20 ? r.mode.substr(0, 20) : r.mode,
            r.side.size() > 8 ? r.side.substr(0, 8) : r.side,
            r.point.size() > 9 ? r.point.substr(0, 9) : r.point,
            b.rssMB,
            r.rssMB,
            r.rssMB - b.rssMB,
            r.mem.pssMB - b.mem.pssMB,
            r.mem.heapInUseMB - b.mem.heapInUseMB
        );
    }

    // 模块级差异 (只看变化明显的, 便于定位是哪个模块增长)
    std::cout << "\n  ---- 模块级差异 (|ΔRSS| > 0.5MB, 前 12 项) ----\n";
    std::vector<std::tuple<double, std::string, std::string, double, double>> modDiffs;
    for (const auto& r : resourceResults_) {
        auto it = baseline_.find(resourceKey(r));
        if (it == baseline_.end()) {
            continue;
        }
        std::map<std::string, double> baseMap;
        for (const auto& m : it->second.modules) {
            baseMap[m.name] += m.rssMB;
        }
        std::map<std::string, double> curMap;
        for (const auto& m : r.modules) {
            curMap[m.name] += m.rssMB;
        }
        std::set<std::string> names;
        for (const auto& kv : baseMap) {
            names.insert(kv.first);
        }
        for (const auto& kv : curMap) {
            names.insert(kv.first);
        }
        for (const auto& n : names) {
            double b = baseMap.count(n) ? baseMap[n] : 0.0;
            double c = curMap.count(n) ? curMap[n] : 0.0;
            if (std::abs(c - b) > 0.5) {
                modDiffs.emplace_back(
                    std::abs(c - b),
                    fmt::format("{}|{}|{}", r.mode, r.side, r.point),
                    n,
                    b,
                    c
                );
            }
        }
    }
    std::sort(modDiffs.begin(), modDiffs.end(), [](const auto& a, const auto& b) {
        return std::get<0>(a) > std::get<0>(b);
    });
    if (modDiffs.empty()) {
        std::cout << "    (无显著模块级差异)\n";
    }
    for (size_t i = 0; i < modDiffs.size() && i < 12; ++i) {
        const auto& [abs, key, name, b, c] = modDiffs[i];
        std::cout << fmt::format(
            "    {:<28} {:<30} 基线={:>8.2f} 本次={:>8.2f} Δ={:>+8.2f}\n",
            key,
            name.size() > 30 ? name.substr(0, 30) : name,
            b,
            c,
            c - b
        );
    }
}

void BenchReporter::flushToFile() const {
    if (outputDir_.empty()) {
        std::cerr << "[BenchReporter] output dir not set, skip writing file" << std::endl;
        return;
    }

    namespace fs = std::filesystem;
    fs::path dir(outputDir_);
    if (!fs::exists(dir)) {
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec) {
            std::cerr << "[BenchReporter] failed to create dir: " << dir
                      << ", error: " << ec.message() << std::endl;
            return;
        }
    }

    auto now = std::chrono::system_clock::now();
#if XX_IS_WIN_D || defined(_LIBCPP_VERSION)
    // Windows/MinGW 与 libc++ 的 zoned_time 缺失，回退为本地 tm
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm     tm{};
#if XX_IS_WIN_D
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
    std::string timestamp(buf);
#else
    std::chrono::zoned_time local_time{std::chrono::current_zone(), now};
    std::string             timestamp = std::format("{:%Y%m%d_%H%M%S}", local_time);
#endif

    // 子进程模式可由父进程指定固定报告名 (聚合运行只认这一个文件名)
    std::string fileBase = fmt::format("bench_{}", timestamp);
    if (auto childName
        = utilxx_base::ApplicationEnv::instance().get("AGENTXX_BENCH_CHILD_NAME");
        childName && !childName->empty()) {
        fileBase = *childName;
    }
    fs::path jsonPath = dir / (fileBase + ".json");
    fs::path mdPath   = dir / (fileBase + ".md");

    {
        std::ofstream ofs(jsonPath, std::ios::out | std::ios::trunc);
        if (!ofs.is_open()) {
            std::cerr << "[BenchReporter] failed to open file: " << jsonPath << std::endl;
            return;
        }
        ofs << buildJson(timestamp);
        ofs.close();
    }
    {
        std::ofstream ofs(mdPath, std::ios::out | std::ios::trunc);
        if (ofs.is_open()) {
            ofs << buildMarkdown(timestamp);
            ofs.close();
            if (!benchChildMode()) {
                std::cout << "\n[BenchReporter] 可读报告: " << mdPath << std::endl;
            }
        }
    }

    if (!benchChildMode()) {
        std::cout << "\n[BenchReporter] results written to: " << jsonPath << std::endl;
    }
}

std::string BenchReporter::buildJson(const std::string& timestamp) const {
    using utilxx_base::Json;

    Json root = Json::object();
    root["timestamp"] = timestamp;
    root["version"]   = host_.version;
    root["build"]     = host_.buildConfig;

    Json host = Json::object();
    host["system"]     = host_.system;
    host["exePath"]    = host_.exePath;
    host["cpuCores"]   = host_.cpuCores;
    host["memTotalMB"] = roundTo(host_.memTotalMB, 2);
    root["host"]       = std::move(host);

    Json results = Json::array();
    for (const auto& r : results_) {
        Json item = Json::object();
        item["name"]         = r.name;
        item["iterations"]   = r.iterations;
        item["total_ns"]     = roundTo(r.total_ns, 2);
        item["mean_ns"]      = roundTo(r.mean_ns, 2);
        item["median_ns"]    = roundTo(r.median_ns, 2);
        item["min_ns"]       = roundTo(r.min_ns, 2);
        item["max_ns"]       = roundTo(r.max_ns, 2);
        item["stddev_ns"]    = roundTo(r.stddev_ns, 2);
        item["total_human"]  = fmtNs(r.total_ns);
        item["mean_human"]   = fmtNs(r.mean_ns);
        item["median_human"] = fmtNs(r.median_ns);
        item["min_human"]    = fmtNs(r.min_ns);
        item["max_human"]    = fmtNs(r.max_ns);
        item["stddev_human"] = fmtNs(r.stddev_ns);
        results.push_back(std::move(item));
    }
    root["results"] = std::move(results);

    if (!resourceResults_.empty()) {
        Json resource = Json::array();
        for (const auto& r : resourceResults_) {
            Json item = Json::object();
            item["mode"]              = r.mode;
            item["side"]              = r.side;
            item["point"]             = r.point;
            item["rssMB"]             = roundTo(r.rssMB, 2);
            item["privateMB"]         = roundTo(r.privateMB, 2);
            item["cpuIdlePct"]        = roundTo(r.cpuIdlePct, 2);
            item["cpuBusyPct"]        = roundTo(r.cpuBusyPct, 2);
            item["viewCount"]         = r.viewCount;
            item["viewBytes"]         = r.viewBytes;
            item["llmCount"]          = r.llmCount;
            item["llmBytes"]          = r.llmBytes;
            item["tokens"]            = r.tokens;
            item["contextTokens"]     = r.contextTokens;
            item["pluginsAgent"]      = r.pluginsAgent;
            item["pluginsClient"]     = r.pluginsClient;
            item["trimReclaimableMB"] = roundTo(r.trimReclaimableMB, 2);
            item["heapFragmentPct"]   = roundTo(r.heapFragmentPct, 2);
            item["frames"]            = r.frames;
            item["frameAvgMs"]        = roundTo(r.frameAvgMs, 3);
            item["renderBytes"]       = roundTo(r.renderBytes, 0);

            Json mem = Json::object();
            mem["rssMB"]          = roundTo(r.mem.rssMB, 2);
            mem["pssMB"]          = roundTo(r.mem.pssMB, 2);
            mem["privateMB"]      = roundTo(r.mem.privateMB, 2);
            mem["privateDirtyMB"] = roundTo(r.mem.privateDirtyMB, 2);
            mem["anonMB"]         = roundTo(r.mem.anonMB, 2);
            mem["fileMB"]         = roundTo(r.mem.fileMB, 2);
            mem["shmemMB"]        = roundTo(r.mem.shmemMB, 2);
            mem["swapMB"]         = roundTo(r.mem.swapMB, 2);
            mem["peakRssMB"]      = roundTo(r.mem.peakRssMB, 2);
            mem["peakVmMB"]       = roundTo(r.mem.peakVmMB, 2);
            mem["vmsizeMB"]       = roundTo(r.mem.vmsizeMB, 2);
            mem["threads"]        = r.mem.threads;
            mem["fds"]            = r.mem.fds;
            mem["heapInUseMB"]    = roundTo(r.mem.heapInUseMB, 2);
            mem["heapFreeMB"]     = roundTo(r.mem.heapFreeMB, 2);
            mem["heapArenaMB"]    = roundTo(r.mem.heapArenaMB, 2);
            mem["heapMmapMB"]     = roundTo(r.mem.heapMmapMB, 2);
            mem["heapValid"]      = r.mem.heapValid;
            item["mem"]           = std::move(mem);

            Json heapStat = Json::object();
            heapStat["valid"]       = r.heapStat.valid;
            heapStat["heapCount"]   = r.heapStat.heapCount;
            heapStat["allocatedMB"] = roundTo(r.heapStat.allocatedMB, 3);
            heapStat["committedMB"] = roundTo(r.heapStat.committedMB, 3);
            heapStat["reservedMB"]  = roundTo(r.heapStat.reservedMB, 3);
            heapStat["stackCount"]  = r.heapStat.stackCount;
            heapStat["stackMB"]     = roundTo(r.heapStat.stackMB, 3);
            item["heapStat"]        = std::move(heapStat);

            Json cpu = Json::object();
            cpu["busyPct"] = roundTo(r.cpu.busyPct, 2);
            cpu["userMs"]  = roundTo(r.cpu.userMs, 1);
            cpu["sysMs"]   = roundTo(r.cpu.sysMs, 1);
            cpu["wallMs"]  = roundTo(r.cpu.wallMs, 1);
            item["cpu"]    = std::move(cpu);

            Json modules = Json::array();
            for (const auto& m : r.modules) {
                Json entry = Json::object();
                entry["name"]           = m.name;
                entry["path"]           = m.path;
                entry["kind"]           = memRegionKindName(m.kind);
                entry["sizeMB"]         = roundTo(m.sizeMB, 3);
                entry["rssMB"]          = roundTo(m.rssMB, 3);
                entry["pssMB"]          = roundTo(m.pssMB, 3);
                entry["privateDirtyMB"] = roundTo(m.privateDirtyMB, 3);
                entry["sharedMB"]       = roundTo(m.sharedMB, 3);
                entry["anonMB"]         = roundTo(m.anonMB, 3);
                entry["regions"]        = m.regions;
                modules.push_back(std::move(entry));
            }
            item["modules"] = std::move(modules);

            Json logical = Json::array();
            for (const auto& l : r.logical) {
                Json entry = Json::object();
                entry["name"]  = l.name;
                entry["bytes"] = l.bytes;
                entry["count"] = l.count;
                entry["note"]  = l.note;
                logical.push_back(std::move(entry));
            }
            item["logical"] = std::move(logical);

            Json phases = Json::array();
            for (const auto& p : r.phases) {
                Json entry = Json::object();
                entry["label"]            = p.label;
                entry["note"]             = p.note;
                entry["rssMB"]            = roundTo(p.mem.rssMB, 2);
                entry["pssMB"]            = roundTo(p.mem.pssMB, 2);
                entry["privateDirtyMB"]   = roundTo(p.mem.privateDirtyMB, 2);
                entry["heapInUseMB"]      = roundTo(p.mem.heapInUseMB, 2);
                entry["anonMB"]           = roundTo(p.mem.anonMB, 2);
                entry["deltaRssMB"]       = roundTo(p.deltaRssMB, 2);
                entry["deltaPssMB"]       = roundTo(p.deltaPssMB, 2);
                entry["deltaHeapInUseMB"] = roundTo(p.deltaHeapInUseMB, 2);
                entry["elapsedMs"]        = roundTo(p.elapsedMs, 1);
                phases.push_back(std::move(entry));
            }
            item["phases"] = std::move(phases);
            item["note"]   = r.note;
            resource.push_back(std::move(item));
        }
        root["resource"] = std::move(resource);
    }
    return root.dump(2) + "\n";
}

std::string BenchReporter::buildMarkdown(const std::string& timestamp) const {
    std::ostringstream md;
    md << "# agentxx 资源基准报告\n\n";
    md << fmt::format("- 时间: `{}`\n", timestamp);
    md << fmt::format("- 版本: `{}`  构建: `{}`\n", host_.version, host_.buildConfig);
    md << fmt::format(
        "- 系统: `{}`  CPU 核数: {}  物理内存: {:.1f} GB\n",
        host_.system,
        host_.cpuCores,
        host_.memTotalMB / 1024.0
    );
    md << fmt::format("- 被测程序: `{}`\n", host_.exePath);
    if (!baselinePath_.empty()) {
        md << fmt::format("- 基线对比: `{}`\n", baselinePath_);
    }
    md << "\n> 指标定义: RSS=常驻物理内存; PSS=按共享比例分摊后的常驻; 私脏=私有脏页\n"
          "> (最接近\"真实独占\"); 堆在用=glibc uordblks; 堆空闲=已 free 但保留在堆内(碎片);\n"
          "> 可回收=malloc_trim(0) 后 RSS 下降量 (归还系统); 匿名=匿名映射常驻。\n";

    // ---- 总览 ----
    md << "\n## 1. 总览 (各模式 × 采样点)\n\n";
    md << "| 模式 | 侧 | 采样点 | RSS | PSS | 私脏 | 匿名 | 峰值RSS | 堆在用 | 堆空闲 | "
          "线程 | fd | CPU空闲% | CPU繁忙% | tokens | 上下文tok | view/llm | 备注 |\n";
    md << "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n";
    for (const auto& r : resourceResults_) {
        md << fmt::format(
            "| {} | {} | {} | {:.2f} | {:.2f} | {:.2f} | {:.2f} | {:.2f} | {} | {} | "
            "{} | {} | {:.1f} | {:.1f} | {} | {} | {}/{} | {} |\n",
            r.mode,
            r.side,
            r.point,
            r.rssMB,
            r.mem.pssMB,
            r.mem.privateDirtyMB,
            r.mem.anonMB,
            r.mem.peakRssMB,
            r.mem.heapValid ? fmt::format("{:.2f}", r.mem.heapInUseMB) : std::string{"n/a"},
            r.mem.heapValid ? fmt::format("{:.2f}", r.mem.heapFreeMB) : std::string{"n/a"},
            r.mem.threads,
            r.mem.fds,
            r.cpuIdlePct,
            r.cpuBusyPct,
            r.tokens,
            r.contextTokens,
            r.viewCount,
            r.llmCount,
            escapeMd(r.note)
        );
    }

    // ---- 分阶段 ----
    md << "\n## 2. 分阶段内存归属 (定位\"哪一步吃掉多少内存\")\n\n";
    for (const auto& r : resourceResults_) {
        if (r.phases.empty()) {
            continue;
        }
        md << fmt::format("\n### {} / {} (分阶段)\n\n", r.mode, r.side);
        md << "| 阶段 | RSS | 增量Δ | PSS | 堆在用 | 匿名 | 耗时(ms) | 说明 |\n";
        md << "|---|---|---|---|---|---|---|---|\n";
        for (const auto& p : r.phases) {
            md << fmt::format(
                "| {} | {:.2f} | {:+.2f} | {:.2f} | {:.2f} | {:.2f} | {:.0f} | {} |\n",
                p.label,
                p.mem.rssMB,
                p.deltaRssMB,
                p.mem.pssMB,
                p.mem.heapInUseMB,
                p.mem.anonMB,
                p.elapsedMs,
                escapeMd(p.note)
            );
        }
    }

    // ---- 模块分解 ----
    md << "\n## 3. 模块级内存分解 (smaps)\n\n";
    for (const auto& r : resourceResults_) {
        if (r.modules.empty()) {
            continue;
        }
        md << fmt::format("\n### {} / {} / {} (模块分解)\n\n", r.mode, r.side, r.point);
        md << "| 类别 | 模块 | RSS | PSS | 私脏 | 映射大小 | 段数 |\n";
        md << "|---|---|---|---|---|---|---|\n";
        double shownRss = 0.0;
        for (const auto& m : r.modules) {
            shownRss += m.rssMB;
            md << fmt::format(
                "| {} | `{}` | {:.2f} | {:.2f} | {:.2f} | {:.2f} | {} |\n",
                memRegionKindName(m.kind),
                m.name.empty() ? m.path : m.name,
                m.rssMB,
                m.pssMB,
                m.privateDirtyMB,
                m.sizeMB,
                m.regions
            );
        }
        md << fmt::format("| 合计 | | {:.2f} | | | | |\n", shownRss);
    }

    // ---- 逻辑内存 ----
    md << "\n## 4. 逻辑内存 (各模块数据结构自身占用)\n\n";
    for (const auto& r : resourceResults_) {
        if (r.logical.empty()) {
            continue;
        }
        md << fmt::format("\n### {} / {} / {}\n\n", r.mode, r.side, r.point);
        md << "| 模块 | 字节 | 条目 | 说明 |\n|---|---|---|---|\n";
        for (const auto& l : r.logical) {
            if (l.bytes == 0 && l.count == 0) {
                continue;
            }
            md << fmt::format(
                "| `{}` | {} | {} | {} |\n",
                l.name,
                formatBytes(l.bytes),
                l.count,
                escapeMd(l.note)
            );
        }
    }

    // ---- 与基线对比 ----
    if (!baseline_.empty()) {
        md << "\n## 5. 与基线对比\n\n";
        md << fmt::format("基线: `{}`\n\n", baselinePath_);
        md << "| 模式 | 侧 | 采样点 | RSS基线 | RSS本次 | ΔRSS | ΔPSS | Δ堆在用 | Δ峰值 |\n";
        md << "|---|---|---|---|---|---|---|---|---|\n";
        for (const auto& r : resourceResults_) {
            auto it = baseline_.find(resourceKey(r));
            if (it == baseline_.end()) {
                continue;
            }
            const auto& b = it->second;
            md << fmt::format(
                "| {} | {} | {} | {:.2f} | {:.2f} | {:+.2f} | {:+.2f} | {:+.2f} | {:+.2f} |\n",
                r.mode,
                r.side,
                r.point,
                b.rssMB,
                r.rssMB,
                r.rssMB - b.rssMB,
                r.mem.pssMB - b.mem.pssMB,
                r.mem.heapInUseMB - b.mem.heapInUseMB,
                r.mem.peakRssMB - b.mem.peakRssMB
            );
        }

        md << "\n### 模块级差异 (|ΔRSS| > 0.3MB)\n\n";
        md << "| 采样点 | 模块 | 基线RSS | 本次RSS | ΔRSS |\n|---|---|---|---|---|\n";

        struct ModDiff {
            double      absDelta;
            std::string key;
            std::string name;
            double      base = 0.0;
            double      cur  = 0.0;
        };

        std::vector<ModDiff> diffs;
        for (const auto& r : resourceResults_) {
            auto it = baseline_.find(resourceKey(r));
            if (it == baseline_.end()) {
                continue;
            }
            std::map<std::string, double> baseMap;
            for (const auto& m : it->second.modules) {
                baseMap[m.name] += m.rssMB;
            }
            std::map<std::string, double> curMap;
            for (const auto& m : r.modules) {
                curMap[m.name] += m.rssMB;
            }
            std::set<std::string> names;
            for (const auto& kv : baseMap) {
                names.insert(kv.first);
            }
            for (const auto& kv : curMap) {
                names.insert(kv.first);
            }
            for (const auto& n : names) {
                double b = baseMap.count(n) ? baseMap[n] : 0.0;
                double c = curMap.count(n) ? curMap[n] : 0.0;
                if (std::abs(c - b) > 0.3) {
                    diffs.push_back(ModDiff{std::abs(c - b), resourceKey(r), n, b, c});
                }
            }
        }
        std::sort(diffs.begin(), diffs.end(), [](const ModDiff& a, const ModDiff& b) {
            return a.absDelta > b.absDelta;
        });
        for (const auto& d : diffs) {
            md << fmt::format(
                "| {} | `{}` | {:.2f} | {:.2f} | {:+.2f} |\n",
                d.key,
                d.name,
                d.base,
                d.cur,
                d.cur - d.base
            );
        }
    }
    return md.str();
}

} // namespace bench
} // namespace agentxx
