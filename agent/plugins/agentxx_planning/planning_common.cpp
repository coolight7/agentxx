/// agentxx_planning —— 规划持久化与频道发布 (双端公共)
#include "planning_common.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#if XX_IS_WIN_D
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace agentxx_planning_plugin;

namespace {

/// ==================== 规划持久化 (`<插件数据目录>/plans/`) ====================
/// - 文件名: thread_id 经字符清洗 (非 [A-Za-z0-9._-] → '_') 截断后追加
///   FNV1a-32 哈希后缀, 确定且无碰撞歧义 (同 thread_id 恒定同名)
/// - 写入原子化: 先写 .tmp 再 rename (Windows 下 rename 不覆盖已有目标,
///   先 remove 旧文件; 极端崩溃窗口最多丢失一次更新, 可接受)

/// FNV1a-32 哈希 (thread_id 全原文; 与清洗后的 base 无关, 防截断碰撞)
constexpr uint32_t fnv1a32(const char* s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) {
        h ^= static_cast<uint8_t>(s[i]);
        h *= 16777619u;
    }
    return h;
}

/// thread_id → 安全文件名 (base_XXXXXXXX.json)
std::string planningFileName(const std::string& tid) {
    std::string base;
    base.reserve(tid.size());
    for (char c : tid) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                        || c == '-' || c == '_' || c == '.';
        base += ok ? c : '_';
    }
    if (base.size() > 48) {
        base.resize(48);
    }
    char suffix[16]{};
    std::snprintf(suffix, sizeof(suffix), "%08x", fnv1a32(tid.data(), tid.size()));
    base += "_";
    base += suffix;
    base += ".json";
    return base;
}

/// 规划保存目录 (`<插件数据目录>/plans`; 数据目录不可用时为空)
std::filesystem::path plansDir(const PluginCtx& ctx) {
    if (ctx.dataDir.empty()) {
        return {};
    }
    return std::filesystem::path{ctx.dataDir} / "plans";
}

} // namespace

namespace agentxx_planning_plugin {

/// 保存规划 JSON (返回 false = 目录不可用/写失败; 调用方记日志降级)
bool savePlanningFile(const PluginCtx& ctx, const std::string& tid, const std::string& planJson) {
    const auto dir = plansDir(ctx);
    if (dir.empty() || tid.empty() || planJson.empty()) {
        return false;
    }
    try {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        auto path  = dir / planningFileName(tid);
        auto tmp   = path;
        tmp       += ".tmp";
        {
            std::ofstream o{tmp, std::ios::binary | std::ios::trunc};
            if (!o) {
                return false;
            }
            o.write(planJson.data(), static_cast<std::streamsize>(planJson.size()));
            o.close();
            if (!o) {
                std::error_code rmEc;
                std::filesystem::remove(tmp, rmEc);
                return false;
            }
        }
        // B5: 原子替换（POSIX rename 原子覆盖；Windows 用 MoveFileExW 原子替换）
#if XX_IS_WIN_D
        {
            std::wstring wTmp  = tmp.wstring();
            std::wstring wPath = path.wstring();
            if (::MoveFileExW(
                    wTmp.c_str(),
                    wPath.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
                )) {
                return true;
            }
            // 回退：先删后改名（极端权限场景）
            std::error_code rmEc;
            std::filesystem::remove(path, rmEc);
            ec.clear();
            std::filesystem::rename(tmp, path, ec);
            if (ec) {
                std::error_code cleanEc;
                std::filesystem::remove(tmp, cleanEc);
                return false;
            }
            return true;
        }
#else
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            std::error_code cleanEc;
            std::filesystem::remove(tmp, cleanEc);
            return false;
        }
        return true;
#endif
    } catch (...) {
        return false;
    }
}

/// 读取已保存规划 JSON (不存在/读失败返回空串)
std::string loadPlanningFile(const PluginCtx& ctx, const std::string& tid) {
    const auto dir = plansDir(ctx);
    if (dir.empty() || tid.empty()) {
        return {};
    }
    try {
        std::ifstream i{dir / planningFileName(tid), std::ios::binary};
        if (!i) {
            return {};
        }
        std::string s{std::istreambuf_iterator<char>{i}, std::istreambuf_iterator<char>{}};
        return s;
    } catch (...) {
        return {};
    }
}

/// ==================== 插件事件发布 ====================
/// 规划内容变化 → 发布频道 `plugin.agentxx_planning.planning` (载荷为完整规划 JSON)。
/// server 侧把对端数据转发为 WirePluginData{topic, data}, client 侧插件订阅
/// 同名频道处理并渲染 Info 栏段落 (见下方 client 入口)。
void publishPlanningEvent(PluginCtx& ctx, const std::string& planJson) {
    if (!ctx.iface.broadcasts || planJson.empty()) {
        return;
    }
    auto topicSv = agentxx::plugin::PluginStringView::fromCstr("plugin.agentxx_planning.planning");
    auto planSv  = agentxx::plugin::PluginStringView::from(planJson.data(), planJson.size());
    agentxx::plugin::publishPluginBroadcastNoWait(ctx.host, ctx.iface.broadcasts, topicSv, planSv);
}

} // namespace agentxx_planning_plugin
