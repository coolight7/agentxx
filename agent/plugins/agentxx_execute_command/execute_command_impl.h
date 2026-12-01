/// agentxx_execute_command 插件 —— 工具实现 (纯函数, 不含 C ABI 胶水)
/// - 从 libagentxx src/tools/execute_command 拆分: 同名工具同行为
///     agentxx_execute_bash_command / agentxx_execute_windows_command
/// - 头文件-only: 插件入口与测试共同包含, 保证插件行为与测试覆盖一致
/// - 与原实现的差异点:
///   - 会话工作目录/取消令牌经参数注入 (workDir / isCanceled 回调),
///     由插件入口从主程序接口表取值 (agentxx.agent.session.get_session_work_dir /
///     agentxx.agent.session.is_canceled), 便于测试直测纯逻辑
///   - 统一异步操作模型 (受控轮询): 协程版执行体 *ExecuteAsync 由插件入口经
///     `plugin_kit::tool` 注册 —— 协程跑在插件实例本地 reactor (桥的
///     local_executor) 上, 管道/子进程/计时器都绑定到该 executor, 由主程序 IO
///     线程经 driver 请求 `poll_one` 有界步进 (有进展立即续, 无进展退避,
///     无未完成操作时不驱动); 并发多条命令共享同一条驱动序列与同一个 reactor,
///     不再每条命令占死一个主程序阻塞线程至超时
///     (见 plugin_kit.h 与 docs/zh-cn/design/plugins.md §16)
///   - AGENTXX_ENABLE_BOOST_PROCESS 关闭时的 popen 回退为阻塞实现 (*Execute
///     同步函数), 由入口经 plugin_kit.h 的 tool (offload 工作线程) 注册

/// ## 输出结果压缩
/// - 禁用 ToolcallNode 的自动压缩，改由自己实现压缩, 分别独立对 stdout、stderr 压缩
/// - 格式:
/// [ExitCode]0
/// [StdOut][Content offloaded. xxx]
/// xxx
/// [StdErr][Content offloaded. xxx]
/// xxx
///
/// - 某一流没有输出时, 该段写成 `[StdOut: empty]` / `[StdErr: empty]` (不再留一个空行):
///   模型一眼看出这一路确实没东西, 不必怀疑内容被裁掉; 与事件投递的 `[Content: empty]`
///   是同一种写法
///
/// - 这是为了方便 LLM 判断是否存在 [StdErr] 内容，由 ToolcallNode 压缩时如果 [StdOut] 过长，
/// 可能导致 [StdErr] 全部被裁剪隐藏，LLM 需要额外读取全部才能判断是否存在 [StdErr] 内容
#pragma once

#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "asio/as_tuple.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/dispatch.hpp"
#include "asio/experimental/awaitable_operators.hpp"
#include "asio/io_context.hpp"
#include "asio/read.hpp"
#include "asio/readable_pipe.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "execute_command_env.h" // 系统代码页探测 (预设环境变量与工具提示词共用)
#include "utilxx_base/asio_error.h"
#include "utilxx_base/env.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include "utilxx_base/system.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(AGENTXX_ENABLE_BOOST_PROCESS) && AGENTXX_ENABLE_BOOST_PROCESS
#include "boost/process.hpp"
#endif

#if XX_IS_WIN_D && defined(BOOST_PROCESS_V2_PROCESS_HPP)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "boost/process/v2/windows/creation_flags.hpp"
#endif

#if !XX_IS_WIN_D
#include <unistd.h> // setpgid (macOS/iOS 无 setsid, 见 NewProcessGroup)
#endif

namespace agentxx_execmd_plugin {

/// 工具结果 (带状态) 与终态: 实现体返回它表达成功/失败, 不再靠文本前缀
/// - 本头可能被单独包含 (测试直调实现体), 因此这里自带引入, 不依赖插件共享头的
///   声明顺序
using agentxx::plugin::ToolResult;
using agentxx::plugin::ToolStatus;

/// 取消查询回调 (返回 true 表示会话已取消); 测试可传 nullptr 等价无取消支持
using IsCanceledFn = std::function<bool()>;

/// 写入 share_store 回调 (返回 ID，失败返回 -1); 插件侧注入，测试可传 nullptr
///
/// **协程形态**: 写 share_store 是一次表调用，插件执行线程上只能 `co_await`，
/// 所以回调本身也写成协程 (调用点都在生成结果的协程里)。
using StoreFn = std::function<asio::awaitable<long long>(std::string_view)>;

/// 事件驱动的命令取消注册表 (已提升至插件框架通用基础设施 agentxx::plugin::CancelRegistry)
using CancelRegistry = agentxx::plugin::CancelRegistry;

namespace detail {

// ---------------------------------------------------------------------
// 手动裁剪 stdout / stderr (插件侧自治, 不依赖 ToolcallNode 的 share_store 卸载)
// - 每路独立按 UTF-8 字符数限制, 超限时截断并以 toolcall 同款格式提示
//   [Content offloaded. Use the `agentxx_share_store` tool ... Total X lines,
//    show [1, Y], hide [Y+1, X]]\n<cropped>...
//   与 ToolcallNode::execTool 的 offload 格式统一, 便于模型用
//   agentxx_share_store 按行分页取回; 超限时经 [StoreFn] 把该路完整原文写入
//   share_store 并把 ID 写进提示 (storeFn 为空, 或主程序未提供 add_share_store 时
//   省略 ID, 仅提示可用 share_store)
// - 保持 UTF-8 安全, 使用 findIndexAndLastLineIndexByUtf8Length (行边界优先)
// - 限制值选取 30k 字符/每路 (≈ 30KB 文本, 远大于 ToolcallNode 的 2k 全局限制
//   但足以避免 60k+ 超长输出撑爆 LLM 上下文); 总结果 ≤ 60k+ 开销, 适中
// ---------------------------------------------------------------------
constexpr size_t kMaxStdOutUtf8Length = 30000;
constexpr size_t kMaxStdErrUtf8Length = 30000;

/// 统一格式的截断实现 (仿照 ToolcallNode::execTool)
inline std::string truncateWithStoreFormat(
    const std::string& s,
    size_t             maxLen,
    long long          storeId = -1 // -1 表示未 offload，不带 ID
) {
    if (s.empty()) {
        return s;
    }
    // 快速路径: 未超限直接返回 (先按字节粗判，避免大串的 utf8GetLength 开销)
    // 与 ToolcallNode 保持一致: 先判字节 size >= limit 再按 utf8 长度
    if (s.size() < maxLen) {
        const size_t totalLen = utilxx_base::utf8GetLength(s);
        if (totalLen <= maxLen) {
            return s;
        }
    } else {
        // 大串仍需精确 utf8 长度判断
        const size_t totalLen = utilxx_base::utf8GetLength(s);
        if (totalLen <= maxLen) {
            return s;
        }
    }
    auto [targetIndex, lineCount, lastLineIndex]
        = utilxx_base::findIndexAndLastLineIndexByUtf8Length(s, maxLen);
    if (targetIndex == 0) {
        // 极端情况 (如非法 UTF-8 导致 0) 回退按字节截断，避免返回空
        const size_t cut        = std::min(s.size(), maxLen);
        const size_t totalLines = utilxx_base::countLines(s);
        std::string  truncated(s.data(), cut);
        std::string  header;
        if (storeId >= 0) {
            header = fmt::format(
                "[Content offloaded. Use the `agentxx_share_store` tool to fetch the content by ID {}. Total {} lines.]",
                storeId,
                totalLines
            );
        } else {
            header = fmt::format(
                "[Content offloaded. Use the `agentxx_share_store` tool to fetch the full content. Total {} lines.]",
                totalLines
            );
        }
        return fmt::format("{}\n{}...", header, truncated);
    }
    const size_t totalLineCount = utilxx_base::countLines(s);
    if (lastLineIndex >= targetIndex / 3) {
        // 行边界截断可行: 显示 [1, lineCount], 隐藏 [lineCount+1, total]
        std::string header;
        if (storeId >= 0) {
            header = fmt::format(
                "[Content offloaded. Use the `agentxx_share_store` tool to fetch the content by ID {}. Total {} lines, show [1, {}], hide [{}, {}].]",
                storeId,
                totalLineCount,
                lineCount,
                lineCount + 1,
                totalLineCount
            );
        } else {
            header = fmt::format(
                "[Content offloaded. Use the `agentxx_share_store` tool to fetch the content. Total {} lines, show [1, {}], hide [{}, {}].]",
                totalLineCount,
                lineCount,
                lineCount + 1,
                totalLineCount
            );
        }
        return fmt::format("{}\n{}...", header, std::string_view{s}.substr(0, lastLineIndex));
    } else {
        // 无法按行截断 (如单行超长): 按字符截断
        std::string header;
        if (storeId >= 0) {
            header = fmt::format(
                "[Content offloaded. Use the `agentxx_share_store` tool to fetch the full content by ID {}. Total {} lines.]",
                storeId,
                totalLineCount
            );
        } else {
            header = fmt::format(
                "[Content offloaded. Use the `agentxx_share_store` tool to fetch the full content. Total {} lines.]",
                totalLineCount
            );
        }
        return fmt::format("{}\n{}...", header, std::string_view{s}.substr(0, targetIndex));
    }
}

inline std::string truncateStdOut(const std::string& s, long long storeId = -1) {
    return truncateWithStoreFormat(s, kMaxStdOutUtf8Length, storeId);
}

inline std::string truncateStdErr(const std::string& s, long long storeId = -1) {
    return truncateWithStoreFormat(s, kMaxStdErrUtf8Length, storeId);
}

// ---------------------------------------------------------------------
// 子进程执行环境 (输出编码统一 UTF-8 + 不进入交互/颜色模式)
//
// 命令输出的用途是给模型读, 不是给人看的终端会话。因此固定下发:
// - PYTHONIOENCODING=utf-8 : python 的 stdin/stdout/stderr 一律 UTF-8, 不再按
//                            locale / 系统代码页推断 (中文 Windows 默认为 gbk)
// - PYTHONUTF8=1           : python 进入 UTF-8 模式, open() 默认编码与文件系统
//                            编码同为 UTF-8 (脚本写出的文本与工具读到的编码一致);
//                            代价是脚本若不写 encoding 参数去读旧本地编码 (如 GBK)
//                            文件会解码失败, 需显式指定 encoding
// - JAVA_TOOL_OPTIONS      : JVM 不看 LC_ALL, System.out/err 的编码由系统代码页决定;
//                            追加 stdout/stderr 编码属性 (sun.* 供 JDK 18 及以前,
//                            stdout.*/stderr.* 供 JDK 19+), 以及 file.encoding (默认字符集,
//                            JDK 18 起已是 UTF-8, 17 及以前跟随系统代码页 —— 不设置时
//                            new FileReader/PrintWriter 之类按 GBK 读写, 与 python 侧
//                            的 PYTHONUTF8=1 语义对齐; 代价是读写旧 GBK 文件需显式 Charset)。
//                            该机制本身要求 JVM 启动时向 stderr 打一行
//                            "Picked up JAVA_TOOL_OPTIONS: ..."
// - NO_COLOR=1             : 尊重 NO_COLOR 约定的工具不再输出 ANSI 颜色码
// - TERM=dumb              : 不假定终端支持光标控制, 进度条/清屏序列自动关闭
// - PAGER=cat              : less/more 不进入交互分页等待 (否则管道不关闭, 工具挂到超时)
// - GIT_PAGER=cat          : git 的 log/diff 等子命令同样不分页
// - LC_ALL (POSIX)         : 使用当前环境已是 UTF-8 的取值, 否则用 C.UTF-8;
//                            保证子进程按 UTF-8 输出 (命令本身改不了主程序进程的 locale)
// - PWD                    : 命令实际运行目录 (会话工作目录; 默认即主程序运行目录),
//                            与子进程 cwd 一致 —— 脚本/构建工具读 $PWD 取当前目录,
//                            Windows 侧 PowerShell/cmd 不自动设置该变量, 由此补齐
// - Windows 代码页变量     : AGENTXX_EXEC_OEM_CODEPAGE / AGENTXX_EXEC_ANSI_CODEPAGE
//                            下发系统代码页数字, 供命令内自行切换控制台编码
//                            (`[Console]::OutputEncoding=[Text.Encoding]::GetEncoding(
//                            [int]$env:AGENTXX_EXEC_OEM_CODEPAGE)`; 字符串重载在 .NET
//                            Core (PowerShell 7) 上不接受代码页数字, 必须转 int);
//                            提示词写法见 execute_command_env.h 的 [consoleEncodingSection]
// - Windows                : 不改 locale (控制台代码页与命令自身编码策略共同决定输出,
//                            强行覆盖会破坏中文等本地命令的输出), 输出编码交给上面
//                            python / java 的专用变量
//
// 没有对应环境变量的运行时不必下发: node / go / rust 一律以 UTF-8 写管道;
// dotnet 的 Console 编码只能在代码里设置。ruby 的 -E 与 perl 的 -C 是全局选项
// (部分版本拒绝写进 RUBYOPT), 且会把二进制输出也当文本转码, 故不预设。
// MSVC 唯一可用的编码开关是 `CL` / `_CL_` (cl.exe 的环境变量, 前置/追加命令行选项,
// 值为 `/utf-8`); 它会改变用户工程的编译语义 —— 老的 GBK 源文件被当成 UTF-8 读,
// 中文字面量会静默变化, 因此不作为默认预设下发, 需要时由用户在工程里传 `/utf-8`。
// MSVC 诊断信息本身的编码跟随控制台代码页 (chcp), LC_ALL/LANG/VSLANG 都无效,
// 控制台是 UTF-8 时输出即为 UTF-8; 整段都是本地编码时由 autoConvertToUtf8 统一处理,
// 混合编码不做猜测 (见下方"命令输出编码: 工具侧不做猜测")。
//
// 两条执行路径都要覆盖: boost.process 路径经 [applyExecEnvPolicy] 改写子进程环境表,
// popen 回退路径无法指定环境, 用 [execEnvCommandPrefix] 在命令字符串前加赋值语句。
// 两边取同一份 [resolveEnvPresets] 结果, 避免取值不一致。
// ---------------------------------------------------------------------

/// 解析 `cwd` 参数: 相对路径按会话工作目录展开, 并要求已是存在的目录
/// - 未提供 `cwd` 时返回 [workDir] (会话工作目录, 可为空 = 继承进程当前目录)
/// - 提供但不存在/不是目录: 抛 `std::invalid_argument` (参数错误 → 失败结果),
///   不让子进程带着错目录启动后再报一句看不懂的失败
///
/// - `args`:
///     - [arguments] 工具参数 (取 `cwd`)
///     - [workDir] 会话工作目录
/// - `return` 命令实际运行的目录 (UTF-8; 空 = 继承进程当前目录)
inline std::string resolveCwdArg(const utilxx_base::Json& arguments, std::string_view workDir) {
    const auto cwd = arguments.value("cwd", std::string{});
    if (cwd.empty()) {
        return std::string{workDir};
    }
    namespace fs = std::filesystem;
    auto target  = fs::path{utilxx_base::utf8ToPath(cwd)};
    if (target.is_relative() && false == workDir.empty()) {
        target = fs::path{utilxx_base::utf8ToPath(std::string{workDir})} / target;
    }
    std::error_code ec;
    if (false == fs::is_directory(target, ec)) {
        throw std::invalid_argument{
            fmt::format("Arg `cwd` is not an existing directory: `{}`", cwd)
        };
    }
    return utilxx_base::pathToUtf8Generic(target);
}

/// 命令运行目录: workDir (会话工作目录, 或 `cwd` 参数指定的目录) 优先;
/// 为空时回退主程序进程当前目录
/// - 两条执行路径共用同一判定: boost.process 路径作为子进程初始目录
///   (process_start_dir) 与 `PWD` 预设取值; popen 回退路径用它拼 `cd` 前缀
///   (未给 `cwd` 时传空, 此时它只决定 `PWD` 取值 = 进程当前目录)
/// - 始终返回非空串 (默认 "." 等价于继承当前目录), 使 process_start_dir 可无条件传入
inline std::string subprocessWorkDir(std::string_view workDir) {
    if (false == workDir.empty()) {
        return std::string{workDir};
    }
    std::error_code ec;
    auto            cwd = std::filesystem::current_path(ec);
    if (!ec && !cwd.empty()) {
        return cwd.generic_string();
    }
    // 回退: chdir(".") / current_directory="." 等价于继承 agent 进程当前目录
    return ".";
}

/// 一条已算好取值的预设环境变量 (名 / 取值)
struct EnvPresetValue {
    /// 变量名
    std::string name;
    /// 下发的取值 (追加项的已有取值已并入, 见 [presetEnvValue])
    std::string value;
};

/// 子进程环境策略 (由当前进程环境解析, 两侧路径共用同一份取值)
struct ExecEnvPolicy {
    /// POSIX: 下发的 LC_ALL 值; Windows: 空串表示不改 locale
    std::string locale;

    /// 下发的 PWD 值 (命令实际运行目录, 见 [subprocessWorkDir])
    std::string pwd;

    /// 下发的预设环境变量 (取值已算好, 见 [resolveEnvPresets])
    std::vector<EnvPresetValue> presets;

    /// 一次性描述 (写日志用: 说明本次运行实际生效的策略)
    std::string describe;
};

/// 单条预设环境变量
struct EnvPreset {
    /// 变量名
    std::string_view name;
    /// 下发的取值 (追加项时排用户已有取值之前, 让用户的同名选项优先)
    std::string_view value;
    /// true: 保留用户已有取值并追加在其后; false: 直接覆盖
    bool keepExisting = false;
};

/// 固定下发的预设项 (顺序即 popen 路径的赋值顺序)
inline constexpr EnvPreset kEnvPresets[] = {
    {.name = "PYTHONIOENCODING", .value = "utf-8"},
    {.name = "PYTHONUTF8", .value = "1"},
    // 追加而非覆盖: 用户可能用同名变量设置内存/代理等选项, 不能丢
    // file.encoding: JDK 18 起默认 UTF-8, 17 及以前跟随系统代码页 (如 GBK);
    // 不设置时 new FileReader/PrintWriter 之类按系统代码页读写, 与 python 侧的
    // PYTHONUTF8=1 不一致, 故一并固定为 UTF-8 (读写旧 GBK 文件需显式 Charset)
    {.name         = "JAVA_TOOL_OPTIONS",
     .value        = "-Dsun.stdout.encoding=UTF-8 -Dsun.stderr.encoding=UTF-8 "
                     "-Dstdout.encoding=UTF-8 -Dstderr.encoding=UTF-8 "
                     "-Dfile.encoding=UTF-8", .keepExisting = true},
    {.name = "NO_COLOR", .value = "1"},
    {.name = "TERM", .value = "dumb"},
    {.name = "PAGER", .value = "cat"},
    {.name = "GIT_PAGER", .value = "cat"},
};

/// 读取当前进程的同名环境变量 (无值时返回空串)
/// - 用 utilxx_base::getSystemEnv: Windows 走 _dupenv_s (避免 MSVC C4996),
///   且只读系统环境, 不受本进程预设变量影响 (与子进程继承到的取值一致)
inline std::string currentEnvValue(std::string_view name) {
    return utilxx_base::getSystemEnv(name).value_or(std::string{});
}

/// 预设项的最终取值: 追加项把用户已有取值接在后面 (没有则只用本项目自己的取值)
/// - 两条路径都用算好的取值 (boost.process 写子进程环境表; popen 由
///   [execEnvCommandPrefix] 在命令前加赋值语句), 取值来源与子进程继承到的一致
inline std::string presetEnvValue(const EnvPreset& preset) {
    std::string value{preset.value};
    if (false == preset.keepExisting) {
        return value;
    }
    const auto existing = currentEnvValue(preset.name);
    if (false == existing.empty()) {
        value += ' ';
        value += existing;
    }
    return value;
}

/// 生成本次执行下发的预设清单: 固定表 (含追加规则) + 随机器变化的系统代码页
/// - 系统代码页变量供命令内自行切换控制台编码用 (见 [kEnvOemCodePage]);
///   输出侧的逐行还原直接读系统代码页, 不依赖这两个变量
inline std::vector<EnvPresetValue> resolveEnvPresets() {
    std::vector<EnvPresetValue> out;
    out.reserve(std::size(kEnvPresets) + 2);
    for (const auto& preset : kEnvPresets) {
        out.push_back({std::string{preset.name}, presetEnvValue(preset)});
    }
#if XX_IS_WIN_D
    const auto pages = systemCodePages();
    if (pages.oem > 0) {
        out.push_back({std::string{kEnvOemCodePage}, std::to_string(pages.oem)});
    }
    if (pages.ansi > 0) {
        out.push_back({std::string{kEnvAnsiCodePage}, std::to_string(pages.ansi)});
    }
#endif
    return out;
}

/// 包成 shell 单引号字面量 (POSIX 命令前缀用): 内嵌单引号写成 `'\''`
/// - 路径可能含空格/引号/`$` 等字符, 单引号内一律按字面处理
inline std::string shellSingleQuote(std::string_view text) {
    std::string out{"'"};
    for (char c : text) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out += c;
        }
    }
    out += '\'';
    return out;
}

/// locale 名称是否已是 UTF-8 变体 (C.UTF-8 / en_US.UTF-8 / *.utf8 ...)
inline bool isUtf8LocaleName(std::string_view name) {
    if (name.empty()) {
        return false;
    }
    auto upper = utilxx_base::toUpper(name);
    return upper.find("UTF-8") != std::string::npos || upper.find("UTF8") != std::string::npos;
}

/// 当前进程的 locale 取值 (LC_ALL 优先, 回退 LANG)
inline std::string currentLocaleEnvValue() {
    auto v = currentEnvValue("LC_ALL");
    if (v.empty()) {
        v = currentEnvValue("LANG");
    }
    return v;
}

/// 解析子进程环境策略 (每次执行前调用: 只读环境变量, 开销可忽略)
/// - `workDir`: 命令将要运行的目录 (会话工作目录, 或 `cwd` 参数指定的目录);
///   为空表示命令在主程序进程当前目录下运行 (popen 回退路径没给 `cwd` 时传空),
///   与 [subprocessWorkDir] 同义
inline ExecEnvPolicy resolveExecEnvPolicy(std::string_view workDir = {}) {
    ExecEnvPolicy p;
    p.pwd     = subprocessWorkDir(workDir);
    p.presets = resolveEnvPresets();
    std::string vars;
    for (const auto& preset : p.presets) {
        if (false == vars.empty()) {
            vars += ' ';
        }
        vars += preset.name;
        vars += '=';
        vars += preset.value;
    }
#if XX_IS_WIN_D
    vars += " (Windows: locale untouched)";
#else
    const auto current = currentLocaleEnvValue();
    // 已是 UTF-8 时保持用户取值 (语言/排序规则不变), 否则用通用 UTF-8 locale;
    // 系统不提供 C.UTF-8 时子进程退回 C locale, 仍保证不出现本地编码乱码
    p.locale  = isUtf8LocaleName(current) ? current : std::string{"C.UTF-8"};
    vars     += " LC_ALL=";
    vars     += p.locale;
#endif
    vars       += " PWD=";
    vars       += p.pwd;
    p.describe  = std::move(vars);
    return p;
}

/// popen 回退路径: 环境预设的命令前缀 (该路径无法单独指定子进程环境)
/// - POSIX (`/bin/sh -c`): `export A='1' B='...'; ` 对整条命令生效
/// - Windows (`cmd /c`)  : `set "A=1"&& ...` 对后续命令生效
/// - 追加项 (如 JAVA_TOOL_OPTIONS) 的已有取值已在 [resolveEnvPresets] 里并入取值,
///   两条路径都按普通赋值下发, 不再依赖 shell 自行展开
inline std::string execEnvCommandPrefix(const ExecEnvPolicy& policy) {
#if XX_IS_WIN_D
    std::string prefix;
    for (const auto& preset : policy.presets) {
        // 引号形式 `set "NAME=value"`: 取值可含空格, 且不会把分隔符前的空格并进取值
        prefix += "set \"" + preset.name + '=' + preset.value + "\"&& ";
    }
    // PWD: 命令运行目录 (取值来自会话工作目录, 可能与主程序目录不同)
    prefix += "set \"PWD=" + policy.pwd + "\"&& ";
    return prefix;
#else
    std::string prefix = "export ";
    for (const auto& preset : policy.presets) {
        // 取值可能含空格/引号 (含并入的用户取值), 按 shell 单引号字面量转义
        prefix += preset.name + "=" + shellSingleQuote(preset.value) + " ";
    }
    if (false == policy.locale.empty()) {
        prefix += "LC_ALL='" + policy.locale + "' ";
    }
    // PWD: 命令运行目录 (路径可能含引号等字符, 按 shell 单引号转义)
    prefix += "PWD=" + shellSingleQuote(policy.pwd) + " ";
    prefix += "; ";
    return prefix;
#endif
}

// ---------------------------------------------------------------------
// 命令输出编码: 工具侧不做猜测, 但保证交出去的是合法 UTF-8
//
// 一次命令的输出可能是混合编码: 主程序侧文本 (PowerShell 自身输出) 是 UTF-8, 而原生
// Windows 工具 (net / tasklist / ipconfig ...) 的中文按系统代码页写出原始字节 ——
// PowerShell 在输出重定向时原样转发这些字节, 两者混在同一段缓冲区里。这种混合无法
// 可靠判定: 按行/按段切分时样本太短, 字符集判定 (uchardet) 经常认错, 误转会把本来
// 正常的 UTF-8 部分也弄坏, 因此不按段猜; 但整段文本必须变成合法 UTF-8, 否则模型请求
// 里会出现非法编码 (modelcall 只得逐条 repair 并报警)。处理顺序见 [ensureUtf8Output]。
// - 想读到正确中文时, 仍建议在命令内切换控制台解码 (见 execute_command_env.h 的
//   [consoleEncodingSection]), 或把输出重定向到文件后用显式编码读回。
// ---------------------------------------------------------------------

/// 输出是否带 UTF BOM (UTF-8 / UTF-16LE / UTF-16BE)
/// - 带 BOM 的输出只能靠 BOM 判断编码, 不能按代码页或字符集判定去猜
inline bool hasUtfBom(std::string_view text) {
    if (text.size() >= 3 && 0 == text.compare(0, 3, "\xEF\xBB\xBF")) {
        return true;
    }
    if (text.size() >= 2
        && (0 == text.compare(0, 2, "\xFF\xFE") || 0 == text.compare(0, 2, "\xFE\xFF"))) {
        return true;
    }
    return false;
}

/// 代码页是否是多字节的 CJK 代码页 (936 简体 / 950 繁体 / 932 日文 / 949 韩文)
inline bool isCjkCodePage(unsigned int codePage) {
    return 936 == codePage || 950 == codePage || 932 == codePage || 949 == codePage;
}

/// 把一路输出 (stdout / stderr) 校正成合法 UTF-8
///
/// 顺序:
/// 1. 已经是合法 UTF-8: 不动 (包装脚本设了 UTF8 输出编码时是常态);
/// 2. 带 BOM 的输出: 按 BOM 转 (UTF-16 之类按代码页转只会变成乱码);
/// 3. CJK 代码页系统: 先按系统代码页转 —— 语法错误在包装脚本执行前就由 PowerShell
///    自己写出, 原生工具的中文也按控制台代码页写原始字节 (见 execute_command_env.h
///    的 [systemCodePages]);
/// 4. 其它情况: 让 autoConvertToUtf8 猜一次 (Big5 / Shift-JIS 等);
/// 5. 仍然不行: 把非法字节换成 U+FFFD, 保留能读懂的部分 (不整段丢弃,
///    否则模型看不到命令到底报了什么错)。
///
/// 第 3 步必须在第 4 步之前: 命令输出多是"大量 ASCII + 少量本地编码", uchardet
/// 在这种样本上经常认错 (实测把 GBK 的"中文测试"判成 KOI8-R, 转出一串西里尔字母),
/// 而按代码页转这种样本是对的。反过来, 单字节代码页 (1252 等) 要先让字符集判定猜:
/// 单字节转换几乎从不失败, 抢先转会把其它编码的文本改成乱码。
inline void ensureUtf8Output(std::string& text) {
    if (text.empty() || utilxx_base::utf8GetLengthCheckAvail(text) > 0) {
        return;
    }
    if (hasUtfBom(text) && utilxx_base::autoConvertToUtf8(text)) {
        return;
    }
    auto tryCodePage = [&text](unsigned int codePage) {
        if (codePage == 0 || codePage == 65001) {
            return false;
        }
        // GB18030 覆盖 936; 其它代码页用 iconv 的 CPxxxx 名
        const std::string enc = (936 == codePage) ? std::string{"GB18030"}
                                                  : fmt::format("CP{}", codePage);
        auto [ok, converted] = utilxx_base::convertCharset(text, enc, "UTF-8");
        if (false == ok || false == converted.has_value()
            || utilxx_base::utf8GetLengthCheckAvail(*converted) == 0) {
            return false;
        }
        text = std::move(*converted);
        return true;
    };
    const auto pages               = systemCodePages();
    const bool preferCodePageFirst = isCjkCodePage(pages.oem) || isCjkCodePage(pages.ansi);
    if (preferCodePageFirst && (tryCodePage(pages.oem) || tryCodePage(pages.ansi))) {
        return;
    }
    if (utilxx_base::autoConvertToUtf8(text)) {
        return;
    }
    if (false == preferCodePageFirst && (tryCodePage(pages.oem) || tryCodePage(pages.ansi))) {
        return;
    }
    (void)utilxx_base::utf8Repair(text);
}

#if defined(BOOST_PROCESS_V2_PROCESS_HPP)

#if XX_IS_MACOS_D || XX_IS_IOS_D
/// macOS/iOS 无 setsid(1) (Linux util-linux 专有): 在子进程 exec 前调用
/// `setpgid(0, 0)`, 使其成为新进程组 leader (pgid == pid)。这样超时/取消时
/// `kill(-pid)` 仍能整组清理 (含 bash 派生的子孙进程), 语义与 Linux 经 setsid
/// 启动一致。作为 boost.process v2 的 initializer 传入 (on_exec_setup 子进程内执行)。
struct NewProcessGroup {
    template<typename Launcher>
    std::error_code
        on_exec_setup(Launcher&, const std::filesystem::path&, const char* const*&) const {
        if (::setpgid(0, 0) != 0) {
            return {errno, std::system_category()};
        }
        return {};
    }
};
#endif

#if XX_IS_WIN_D
/// Windows: 子进程不共享 agent 进程的控制台 (CREATE_NO_WINDOW)
///
/// 默认情况下子进程继承父进程的控制台 (这里只重定向了 std 句柄, 控制台仍共享),
/// 于是命令里任何改控制台状态的程序都会改到 agent 自己:
/// - `chcp` / 自带 SetConsoleOutputCP 的原生工具会改掉**共享**输出代码页,
///   子进程退出后不恢复 -> TUI 输出的 UTF-8 被按旧代码页解码, 中文整屏乱码,
///   同时宽字符列宽不再与 FTXUI 的排版假设一致 (行宽溢出触发终端折行),
///   FTXUI 每帧靠"光标上移 dimy-1 行"回到帧首的相对定位随之错位,
///   画面逐帧错位、底部不断留下空白;
/// - 关掉 VT 处理/输入模式的程序还会让 TUI 的鼠标与按键事件失效 (界面卡住)。
/// CREATE_NO_WINDOW 让子进程使用独立的 (无窗口) 控制台, 命令输出仍经管道返回。
/// 注: popen 回退路径无法指定创建标志 (仅 AGENTXX_ENABLE_BOOST_PROCESS 关闭时编译),
/// TUI 侧另有每帧自检 see agentxx-client/util/console_state.h。
using WinNoConsole = boost::process::v2::windows::process_creation_flags<CREATE_NO_WINDOW>;
#endif

// 前置声明 (定义在下方 WinJobGuard/killProcGroup 之后; procCancelWatchLoop
// 与 timeoutGuard 需要调用它们)
inline void killProcGroup(boost::process::process& proc, void* winJob = nullptr);
inline void closePipesAfterKill(asio::readable_pipe& outpip, asio::readable_pipe& errpip);

/// 把预设项写入子进程环境表 (boost.process 路径; 覆盖/追加同名继承值)
/// - 取值与 popen 路径同源 (同一份 [resolveEnvPresets] 结果)
inline void applyExecEnvPolicy(
    std::unordered_map<boost::process::environment::key, boost::process::environment::value>& env,
    const ExecEnvPolicy&                                                                      policy
) {
    using EnvKey   = boost::process::environment::key;
    using EnvValue = boost::process::environment::value;
    for (const auto& preset : policy.presets) {
        env[EnvKey{preset.name}] = EnvValue{preset.value};
    }
    // PWD: 命令运行目录 (与子进程 cwd 一致; 取值见 [subprocessWorkDir])
    env[EnvKey{"PWD"}] = EnvValue{policy.pwd};
    if (false == policy.locale.empty()) {
        env[EnvKey{"LC_ALL"}] = EnvValue{policy.locale};
    }
}

/// 会话取消监听协程体 (与主工作经 awaitable_operators 并行运行):
/// - 事件驱动: 优先通过 CancelRegistry 事件回调触发 killProcGroup 与关闭管道，
///   唤醒 cancelTimer 挂起，彻底代替 20ms 轮询与跨线程同步 post 到 io 线程造成的严重抖动
/// - 【关键生命周期语义】动作完成后不立即结束, 而是挂起直至被并行组取消:
///   || 组合下"任一先完成即整体完成并取消其余", 若本协程在 kill 后立刻返回,
///   会在主工作生成结果前把它整体取消 (丢失输出); 挂起让主工作自然收尾,
///   由主工作完成驱动整体终结 —— 同时保证本地 reactor 不会被无限轮询的 watcher
///   吊住 (历史 bug: detached watcher + RAII guard 互相死等)
/// - Linux: 子进程经 setsid 启动 (pgid == pid), `kill(-pid)` 可整组清理
/// - Windows: 子进程挂入 Job Object, `TerminateJobObject` 整树清理
/// - 注意: watcher 只终止、不调用 async_wait —— boost.process v2 的
///   async_wait op 内部引用共享的 exit_status_ 成员, 与主协程并发 wait
///   会产生数据竞争; 子进程回收由主协程负责
inline asio::awaitable<void> procCancelWatchLoop(
    boost::process::process& proc,
    asio::readable_pipe&     outpip,
    asio::readable_pipe&     errpip,
    void*                    winJob         = nullptr,
    CancelRegistry*          cancelRegistry = nullptr,
    std::string_view         sessionKey     = {},
    const IsCanceledFn&     isCanceled    = nullptr
) {
    auto ex          = co_await asio::this_coro::executor;
    auto cancelTimer = std::make_shared<asio::steady_timer>(ex);
    auto Canceled   = std::make_shared<std::atomic<bool>>(false);

    // 1. 初始状态检查 (单次原子/内存判断，非轮询)
    if ((cancelRegistry && !sessionKey.empty() && cancelRegistry->isCanceled(sessionKey))
        || (isCanceled && isCanceled())) {
        Canceled->store(true, std::memory_order_release);
        detail::killProcGroup(proc, winJob);
        detail::closePipesAfterKill(outpip, errpip);
        cancelTimer->expires_after(std::chrono::hours(24));
        co_await cancelTimer->async_wait(asio::as_tuple(asio::use_awaitable));
        co_return;
    }

    // 2. 事件驱动取消注册 (零轮询)
    CancelRegistry::ScopedRegistration regGuard;
    if (cancelRegistry) {
        regGuard = cancelRegistry->bind(
            sessionKey,
            [&proc, winJob, ex, cancelTimer, Canceled]() {
                bool expected = false;
                if (!Canceled
                         ->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                    return;
                }
                // 立即整组 kill (Linux: setsid killpg, Windows: TerminateJobObject)
                detail::killProcGroup(proc, winJob);
                // 关闭管道读句柄要留在本协程里做 (见下方步骤 4), 这里只投递"取消计时器"
                // 唤醒它 —— 投递体只捕获 shared_ptr: 主工作可能在本协程收尾前就结束,
                // 捕获本协程帧里的 pipe 引用会在帧销毁后被访问 (悬垂引用)
                asio::post(ex, [cancelTimer]() {
                    cancelTimer->cancel();
                });
            }
        );
    }

    // 3. 挂起等待：等待取消事件唤醒或由并行组取消 (主工作完成)
    cancelTimer->expires_at(std::chrono::steady_clock::time_point::max());
    auto [ec] = co_await cancelTimer->async_wait(asio::as_tuple(asio::use_awaitable));
    (void)ec;

    // 如果未触发取消，说明主工作正常完成，并行组取消了本协程
    if (!Canceled->load(std::memory_order_acquire)) {
        // 退化回退：若未提供 cancelRegistry 但提供了 isCanceled 回调 (旧单测适配)
        if (!cancelRegistry && isCanceled && isCanceled()) {
            detail::killProcGroup(proc, winJob);
            detail::closePipesAfterKill(outpip, errpip);
            cancelTimer->expires_after(std::chrono::hours(24));
            co_await cancelTimer->async_wait(asio::as_tuple(asio::use_awaitable));
        }
        co_return;
    }

    // 4. 由注册表取消事件触发：子进程已在回调中 kill。
    // 先关闭本端管道读句柄 (在本协程帧内调用, 引用有效): 进程树若未杀净
    // (Windows 下 Job 不可用 / assign 失败回退单进程 terminate, 漏网孙进程仍持有
    // 写端) 尚未完成的 async_read 也能立即以错误结束, 主工作不会永久等待 EOF。
    // 之后挂起直至被并行组取消 (主工作自然读取 EOF 并生成退出结果)
    detail::closePipesAfterKill(outpip, errpip);
    cancelTimer->expires_after(std::chrono::hours(24));
    co_await cancelTimer->async_wait(asio::as_tuple(asio::use_awaitable));
}

#if XX_IS_WIN_D
/// Windows Job Object 句柄封装 (仅 Windows + bp::v2 编译路径存在):
/// - CreateJobObject 创建, 配置 JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE:
///   最后一个 job 句柄关闭时自动终止其中所有进程 —— 即便调用方忘记显式
///   TerminateJobObject (异常路径/析构), 子进程树也不会泄漏成孤儿
/// - AssignProcessToJobObject 把直接子进程挂入; 其后代 (pwsh 再派生 ping
///   等) 自动继承同一 job (除非它们自身创建了不允许 breakaway 的嵌套 job)
/// - TerminateJobObject 整树终止: 修复原先只 TerminateProcess 直接子进程,
///   漏杀持管道写端的孙进程导致管道永不 EOF、工具永久挂起的缺陷
struct WinJobGuard {
    void* job = nullptr; // HANDLE

    WinJobGuard() {
        HANDLE h = ::CreateJobObjectW(nullptr, nullptr);
        if (!h) {
            return;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!::SetInformationJobObject(h, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
            ::CloseHandle(h);
            return;
        }
        job = h;
    }

    ~WinJobGuard() {
        if (job) {
            // 补充整树终止 (正常路径 runProcPipeline 已 TerminateJobObject,
            // 此处幂等; 主要覆盖异常/提前返回路径防孤儿)
            ::TerminateJobObject(static_cast<HANDLE>(job), 260);
            ::CloseHandle(static_cast<HANDLE>(job));
        }
    }

    WinJobGuard(const WinJobGuard&)            = delete;
    WinJobGuard& operator=(const WinJobGuard&) = delete;

    bool valid() const {
        return job != nullptr;
    }

    void* handle() const {
        return job;
    }
};
#endif

/// 终止子进程及其整棵进程树
/// - Linux: setsid 启动, pgid == pid, `kill(-pid)` 整组 SIGKILL
/// - Windows: 若已挂入 Job Object (winJob 非空) 则 TerminateJobObject 整树
///   终止 (pwsh 派生的孙进程一并清理); 否则回退 TerminateProcess 仅杀直接子进程
inline void killProcGroup(boost::process::process& proc, void* winJob) {
#if XX_IS_WIN_D
    if (winJob) {
        ::TerminateJobObject(static_cast<HANDLE>(winJob), 260);
        return;
    }
    utilxx_base::AsioErrorCode ec;
    proc.terminate(ec);
#else
    // setsid 启动, pgid == pid; kill 负 pid 整组清理 (含 bash 派生的子孙进程)
    (void)winJob;
    ::kill(-static_cast<pid_t>(proc.id()), SIGKILL);
#endif
}

/// 终止子进程后主动关闭 stdout/stderr 管道本端读句柄:
/// - 目的: 即使进程树未杀净 (例如 Windows 下 Job assign 失败回退
///   TerminateProcess, 孙进程仍持有管道写端), 尚未完成的 async_read(transfer_all)
///   也会立即以错误结束, 使 runProcPipeline 主工作能返回, 不会永久挂起
/// - 仅在 kill 之后调用 (正常结束路径由子进程自然关闭写端, 无需关闭)
/// - Linux 整组 SIGKILL 后子进程写端必然关闭, 此调用幂等无害
inline void closePipesAfterKill(asio::readable_pipe& outpip, asio::readable_pipe& errpip) {
    utilxx_base::AsioErrorCode ec;
    outpip.close(ec);
    errpip.close(ec);
}

/// 追加一段标准流 (`[StdOut]` / `[StdErr]`)
/// - 有内容: `[标记]\n内容\n`; 内容被截断到 share store 时正文自带
///   `[Content offloaded. ...]`, 与段标记同行更紧凑 (`[标记][Content offloaded. ...]`)
/// - 没有内容: `[标记: empty]` (与事件投递的 `[Content: empty]` 同一种写法)
///
/// - `args`:
///     - [out]  结果文本 (就地追加)
///     - [mark] 段标记 (`StdOut` / `StdErr`, 不带方括号)
///     - [body] 该流的内容 (已转 UTF-8、已按需截断)
inline void appendOutputSection(std::string& out, std::string_view mark, std::string_view body) {
    if (body.empty()) {
        out += fmt::format("[{}: empty]\n", mark);
        return;
    }
    if (body.rfind("[Content", 0) == 0) {
        out += fmt::format("[{}]{}\n", mark, body);
        return;
    }
    out += fmt::format("[{}]\n{}\n", mark, body);
}

/// 构造超时错误结果文本 (多行纯文本输出, 非 JSON)
/// - 只写内容, 不写 `[Error]` 标记: 失败结果的首行由执行层统一加
///   (见 toolcall.cpp 的 formatToolResultText)
/// - 协程形态: 超限时要 `co_await` 写 share_store
inline asio::awaitable<std::string> makeTimeoutResult(
    int            timeout,
    std::string    strout,
    std::string    strerr,
    const StoreFn& storeFn = nullptr
) {
    detail::ensureUtf8Output(strout);
    if (!strout.empty()) {
        long long id = -1;
        // 仅超限时才 offload 到 share_store
        if (storeFn && utilxx_base::utf8GetLength(strout) > kMaxStdOutUtf8Length) {
            id = co_await storeFn(strout);
        }
        strout = truncateStdOut(strout, id);
    }
    detail::ensureUtf8Output(strerr);
    if (!strerr.empty()) {
        long long id = -1;
        if (storeFn && utilxx_base::utf8GetLength(strerr) > kMaxStdErrUtf8Length) {
            id = co_await storeFn(strerr);
        }
        strerr = truncateStdErr(strerr, id);
    }
    std::string result = fmt::format(
        "Command timed out after {} seconds. If this command is expected to take longer and is "
        "not waiting for interactive input, retry with a larger timeout value.\n",
        timeout
    );
    appendOutputSection(result, "StdOut", strout);
    appendOutputSection(result, "StdErr", strerr);
    co_return result;
}

/// 构造 Windows tool 的子进程启动参数: 可执行文件 + argv 列表
/// - PowerShell 可用 (默认): {exeName, -NoProfile, -NonInteractive, -Command, <包装后的脚本>}
///   脚本包装为 try/catch, 强制 UTF-8 输出并原样转发脚本退出码;
///   整段脚本作为单个 argv 元素直传, 不经 cmd/sh 解析, 根治引号/$ 转义问题
/// - PowerShell 不可用 (回退): {cmd.exe, /c, command} (cmd 语法, 由提示词引导 LLM)
struct WinProcLaunch {
    std::string              exeName;
    std::vector<std::string> args;
};

inline WinProcLaunch buildWinProcLaunch(std::string_view command) {
    const auto psInfo = utilxx_base::detectPowerShell();
    if (psInfo.available) {
        // -Command 后的多个 argv 元素会被 PowerShell 用空格拼接成一条命令串,
        // 因此必须作为单个元素传入 (脚本内可含换行, PowerShell 按语句解析)
        // - try/catch 把脚本错误 (异常) 转为 stdout 文本 + 退出码 1, 避免错误只进 stderr
        //   且丢失详情; `exit $LASTEXITCODE` 原样转发脚本/外部程序的退出码
        // - UTF8 输出编码仅对 Windows PowerShell 5.1 必要 (7+ 默认 UTF-8), 统一设置无害
        auto wrapped = fmt::format(
            "[Console]::OutputEncoding=[System.Text.Encoding]::UTF8; "
            "try {{ {} }} catch {{ Write-Output $_.Exception.Message; exit 1 }}; "
            "exit $LASTEXITCODE",
            command
        );
        return WinProcLaunch{
            psInfo.exeName,
            {"-NoProfile", "-NonInteractive", "-Command", std::move(wrapped)},
        };
    }
    XX_LOGD("ExecuteWindowsCommandTool: PowerShell not found, fallback to cmd.exe");
    return WinProcLaunch{
        "cmd.exe",
        {"/c", std::string{command}}
    };
}

/// 三路并行等待 stdout/stderr/退出并生成结果 (bash/windows 两执行体共用):
/// - mainWork / timeoutGuard / procCancelWatchLoop 三路并行, 只有主工作完成能
///   终结整体 (后两者动作后挂起, 见 procCancelWatchLoop 注释)
/// - 返回拼接后的结果文本; 组合协程异常原样传播 (调用方 C ABI 边界保护)
/// - winJob: Windows 下子进程挂入的 Job Object (HANDLE); 超时/取消时经
///   TerminateJobObject 整树终止。Linux 恒为 nullptr (进程组已覆盖)
/// - `return` 执行结果: 超时为失败 (内容是多行纯文本块), 其余为成功
inline asio::awaitable<ToolResult> runProcPipeline(
    boost::process::process& proc,
    asio::readable_pipe&     outpip,
    asio::readable_pipe&     errpip,
    int                      timeout,
    bool                     full_output,
    const IsCanceledFn&     isCanceled    = nullptr,
    const StoreFn&           storeFn        = nullptr,
    void*                    winJob         = nullptr,
    CancelRegistry*          cancelRegistry = nullptr,
    std::string_view         sessionKey     = {}
) {
    std::string                strout, strerr;
    utilxx_base::AsioErrorCode errCodeStdOut, errCodeStdErr;
    // awaitable 为 move-only: 创建后 move 进 && 组合 (不可拷贝)
    auto readStdOutFuture = asio::async_read(
        outpip,
        asio::dynamic_buffer(strout),
        asio::transfer_all(),
        asio::redirect_error(asio::use_awaitable, errCodeStdOut)
    );
    auto readStdErrFuture = asio::async_read(
        errpip,
        asio::dynamic_buffer(strerr),
        asio::transfer_all(),
        asio::redirect_error(asio::use_awaitable, errCodeStdErr)
    );

    std::atomic<bool> timedOut{false};
    std::string       resultStr;
    // 主工作: stdout/stderr/退出 三方并发等待后生成结果
    // (并发等待避免子进程写满 stderr 管道与读 stdout 互等死锁)
    // 【组合约束】三路并行分支必须同为 awaitable<void> (|| 组合要求分支类型
    // 一致), 结果经捕获引用写入 resultStr —— 与原实现同款结构
    auto mainWork = [&]() -> asio::awaitable<void> {
        using namespace asio::experimental::awaitable_operators;
        co_await (
            std::move(readStdOutFuture) && std::move(readStdErrFuture)
            && proc.async_wait(asio::use_awaitable)
        );
        const auto  exitCode = proc.exit_code();
        std::string result;
        if (timedOut.load(std::memory_order_acquire)) {
            result = co_await detail::makeTimeoutResult(timeout, strout, strerr, storeFn);
        } else {
            result = fmt::format("[ExitCode]\n{}\n", exitCode);
            if (full_output || 0 != exitCode) {
                // 手动裁剪: 每路 stdout/stderr 独立按 UTF-8 长度限制, 格式与
                // ToolcallNode::execTool 的 [Content offloaded...] 保持一致，通过 storeFn
                // 将完整内容 offload 到 share_store（超限时）并带 ID
                detail::ensureUtf8Output(strout);
                if (!strout.empty()) {
                    long long id = -1;
                    if (storeFn
                        && utilxx_base::utf8GetLength(strout) > detail::kMaxStdOutUtf8Length) {
                        id = co_await storeFn(strout);
                    }
                    strout = detail::truncateStdOut(strout, id);
                }
                // 这一段没有输出时写 [StdOut: empty], 有内容才接正文
                detail::appendOutputSection(result, "StdOut", strout);
                detail::ensureUtf8Output(strerr);
                if (!strerr.empty()) {
                    long long id = -1;
                    if (storeFn
                        && utilxx_base::utf8GetLength(strerr) > detail::kMaxStdErrUtf8Length) {
                        id = co_await storeFn(strerr);
                    }
                    strerr = detail::truncateStdErr(strerr, id);
                }
                detail::appendOutputSection(result, "StdErr", strerr);
            }
        }
        resultStr = std::move(result);
    };
    // 超时守护: 到点整组终止 (Linux 连子孙进程一起清理) 并置标记;
    // 之后挂起直至被并行组取消 —— 由主工作基于 timedOut 生成超时结果。
    // 【禁止】对已被并行组取消的 async_wait 再补二次等待: bp::v2 的
    // 退出状态仅投递一次 (SIGCHLD 已被首个 wait 处理), 二次 wait 会
    // 永久挂起并把整个工具调用吊死 (历史卡死 bug 根因)
    auto timeoutGuard = [&]() -> asio::awaitable<void> {
        if (timeout > 0) {
            asio::steady_timer t(co_await asio::this_coro::executor);
            t.expires_after(std::chrono::seconds{timeout});
            auto [ec] = co_await t.async_wait(asio::as_tuple(asio::use_awaitable));
            if (!ec) {
                timedOut.store(true, std::memory_order_release);
                detail::killProcGroup(proc, winJob);
                // 终止后主动关闭本端管道读句柄: 若进程树未杀净 (Windows 下
                // Job 不可用/assign 失败回退 TerminateProcess 时, 漏网孙进程
                // 仍持有写端), 尚未完成的 async_read 立即以错误完成, 主工作不会
                // 永久等待 EOF —— 保证工具调用到点必返回
                detail::closePipesAfterKill(outpip, errpip);
            }
        }
        asio::steady_timer idle(co_await asio::this_coro::executor);
        idle.expires_after(std::chrono::hours(24));
        co_await idle.async_wait(asio::as_tuple(asio::use_awaitable));
    };

    // 三路并行: 主工作 / 超时守护 / 会话取消监听。
    // 后两者动作完成后挂起而非返回 —— || 组合下"任一先完成即整体完成并取消
    // 其余", 若守护/监听抢先返回会把主工作在结果生成前整体取消; 只有主工作
    // 完成能终结整体
    {
        using namespace asio::experimental::awaitable_operators;
        co_await (
            mainWork() || timeoutGuard()
            || detail::procCancelWatchLoop(
                proc,
                outpip,
                errpip,
                winJob,
                cancelRegistry,
                sessionKey,
                isCanceled
            )
        );
    }
    // 终态: 超时为失败; 运行中被取消为 canceled (输出内容照样回给模型);
    // 其余 (含非零退出码) 是成功正文 —— 命令本身的成败由模型读块内内容判断
    if (timedOut.load(std::memory_order_acquire)) {
        co_return ToolResult::fail(std::move(resultStr));
    }
    if ((cancelRegistry && !sessionKey.empty() && cancelRegistry->isCanceled(sessionKey))
        || (isCanceled && isCanceled())) {
        co_return ToolResult::canceled(std::move(resultStr));
    }
    co_return ToolResult::ok(std::move(resultStr));
}

#endif // BOOST_PROCESS_V2_PROCESS_HPP

} // namespace detail

#if defined(BOOST_PROCESS_V2_PROCESS_HPP)
// =====================================================================
// 执行体 —— 协程版 (受控轮询路径; BOOST_PROCESS 可用时唯一注册路径)
// - 在插件实例本地 reactor 上 spawn (经 plugin_kit::tool), 挂起点让出给
//   主程序 IO 线程;
//   返回带状态的结果 (超时/取消分别是失败/取消); 参数错误仍抛异常
//   (由 C ABI 边界/适配器捕获转 error_out)
// =====================================================================

/// agentxx_execute_bash_command 执行体 (原 ExecuteBashCommandTool::execute_async)
inline asio::awaitable<ToolResult> bashExecuteAsync(
    const utilxx_base::Json& arguments,
    const std::string&       workDir,
    const IsCanceledFn&     isCanceled    = nullptr,
    const StoreFn&           storeFn        = nullptr,
    CancelRegistry*          cancelRegistry = nullptr,
    std::string_view         sessionKey     = {}
) {
    auto command = arguments.value("command", std::string{});
    if (command.empty()) {
        throw std::invalid_argument{"Arg `command` is empty"};
    }
    // [full_output] 为false时，仅执行失败才返回 stdout和stderr
    auto full_output = arguments.value("full_output", true);
    auto timeout     = arguments.value("timeout", 60);

    std::string effectiveSessionKey{sessionKey};
    if (effectiveSessionKey.empty() && arguments.contains("sessionId")
        && arguments["sessionId"].is_string()) {
        effectiveSessionKey = arguments["sessionId"].get<std::string>();
    }

    if ((cancelRegistry && !effectiveSessionKey.empty()
         && cancelRegistry->isCanceled(effectiveSessionKey))
        || (isCanceled && isCanceled())) {
        // 已取消: 不启动子进程, 直接给取消终态 (内容只写原因, 占位文本由执行层处理)
        co_return ToolResult::canceled("Command canceled before execution.");
    }

    // 受控轮询: 管道/进程绑定到当前协程的 executor (插件实例本地 reactor),
    // 由主程序 IO 线程经 driver 请求 poll_one 有界步进 (不再自建 io_context + run())
    auto                ex = co_await asio::this_coro::executor;
    asio::readable_pipe outpip{ex}, errpip{ex};
    // 创建管道，用于接收子进程的输出
    std::unordered_map<boost::process::environment::key, boost::process::environment::value>
        procEnv;
    for (const auto& kv : boost::process::environment::current()) {
        if (kv.key().string() != "SECRET") {
            procEnv[kv.key()] = kv.value();
        }
    }
    // 执行环境预设 (输出编码 / PWD / NO_COLOR / TERM / PAGER / locale;
    // PWD 取值 = 命令运行目录, 与下面的 process_start_dir 同一判定)
    // 运行目录可由 `cwd` 参数覆盖会话工作目录 (已校验存在)
    const auto runDir = detail::resolveCwdArg(arguments, workDir);
    detail::applyExecEnvPolicy(procEnv, detail::resolveExecEnvPolicy(runDir));

#if XX_IS_WIN_D
    auto procExe  = boost::process::environment::find_executable("bash");
    auto procArgs = std::vector<std::string>{"-c", command};
#elif XX_IS_MACOS_D || XX_IS_IOS_D
    // macOS/iOS 无 setsid(1): 直接以 bash 启动, 经 NewProcessGroup initializer
    // 在子进程内 setpgid(0,0) 建立独立进程组 (超时/取消 kill(-pid) 整组清理)
    auto procExe  = boost::process::environment::find_executable("bash");
    auto procArgs = std::vector<std::string>{"-c", command};
#else
    // setsid 使子进程成为新会话/进程组 leader (pgid == pid),
    // 超时时可经 killpg 整组清理 bash 派生的子孙进程, 避免孤儿进程持有管道
    auto procExe  = boost::process::environment::find_executable("setsid");
    auto procArgs = std::vector<std::string>{"bash", "-c", command};
#endif
    auto proc = boost::process::process{
        ex,
        procExe,
        procArgs,
        boost::process::process_environment(procEnv),
        // 子进程初始工作目录: `cwd` 参数或会话工作目录 (未配置时显式取进程 cwd, 行为等价继承)
        boost::process::process_start_dir{detail::subprocessWorkDir(runDir)},
        // stdin 重定向到 null 设备 (Windows: NUL / POSIX: /dev/null),
        // 避免子进程 (如交互式命令) 抢读 agent 进程的终端输入
        boost::process::process_stdio{.in = nullptr, .out = outpip, .err = errpip},
#if XX_IS_WIN_D
        // 不继承 agent 的控制台 (否则命令里的 chcp 会改掉 TUI 的输出代码页/列宽
        // 假设, 见 [WinNoConsole] 说明)
        detail::WinNoConsole{},
#endif
#if XX_IS_MACOS_D || XX_IS_IOS_D
        detail::NewProcessGroup{},
#endif
    };

    // 会话取消监听: 与主工作并行运行 (见 detail::runProcPipeline 说明)
    co_return co_await detail::runProcPipeline(
        proc,
        outpip,
        errpip,
        timeout,
        full_output,
        isCanceled,
        storeFn,
        /*winJob=*/nullptr,
        cancelRegistry,
        effectiveSessionKey
    );
}

/// agentxx_execute_windows_command 执行体 (原 ExecuteWindowsCommandTool::execute_async)
inline asio::awaitable<ToolResult> windowsExecuteAsync(
    const utilxx_base::Json& arguments,
    const std::string&       workDir,
    const IsCanceledFn&     isCanceled    = nullptr,
    const StoreFn&           storeFn        = nullptr,
    CancelRegistry*          cancelRegistry = nullptr,
    std::string_view         sessionKey     = {}
) {
    auto command = arguments.value("command", std::string{});
    if (command.empty()) {
        throw std::invalid_argument{"Arg `command` is empty"};
    }
    // [full_output] 为false时，仅执行失败才返回 stdout和stderr
    auto full_output = arguments.value("full_output", true);
    auto timeout     = arguments.value("timeout", 60);

    std::string effectiveSessionKey{sessionKey};
    if (effectiveSessionKey.empty() && arguments.contains("sessionId")
        && arguments["sessionId"].is_string()) {
        effectiveSessionKey = arguments["sessionId"].get<std::string>();
    }

    auto                ex = co_await asio::this_coro::executor;
    asio::readable_pipe outpip{ex}, errpip{ex};
    std::unordered_map<boost::process::environment::key, boost::process::environment::value>
        procEnv;
    for (const auto& kv : boost::process::environment::current()) {
        if (kv.key().string() != "SECRET") {
            procEnv[kv.key()] = kv.value();
        }
    }
    // 执行环境预设 (与 bashExecuteAsync 同一份策略; PWD = 命令运行目录)
    // 运行目录可由 `cwd` 参数覆盖会话工作目录 (已校验存在)
    const auto runDir = detail::resolveCwdArg(arguments, workDir);
    detail::applyExecEnvPolicy(procEnv, detail::resolveExecEnvPolicy(runDir));

    auto launch  = detail::buildWinProcLaunch(command);
    auto procExe = boost::process::environment::find_executable(launch.exeName);
    if (procExe.empty() && launch.exeName != "cmd.exe") {
        // 探测到 PowerShell 但 PATH 中找不到 (极端环境): 回退 cmd.exe
        XX_LOGW(
            "ExecuteWindowsCommandTool: {} not found in PATH, fallback to cmd.exe",
            launch.exeName
        );
        launch = detail::WinProcLaunch{
            "cmd.exe",
            {"/c", command}
        };
        procExe = boost::process::environment::find_executable(launch.exeName);
    }

#if XX_IS_WIN_D
    // Windows Job Object: 把子进程整棵树 (pwsh/cmd 及其派生的孙进程, 如
    // ping -t) 纳入同一 job。超时/取消时 TerminateJobObject 一次整树终止,
    // 修复只杀直接子进程导致孙进程持管道写端、工具永久挂起的缺陷。
    // KILL_ON_JOB_CLOSE 保证异常路径下 job 析构时进程树也被清理, 不泄漏孤儿。
    detail::WinJobGuard winJobGuard;
    void*               winJob = winJobGuard.valid() ? winJobGuard.handle() : nullptr;

    auto proc = boost::process::process{
        ex,
        procExe,
        launch.args,
        boost::process::process_environment(procEnv),
        // 子进程初始工作目录: `cwd` 参数或会话工作目录 (未配置时显式取进程 cwd, 行为等价继承)
        boost::process::process_start_dir{detail::subprocessWorkDir(runDir)},
        // stdin 重定向到 null 设备, 避免子进程抢读 agent 进程的终端输入
        boost::process::process_stdio{.in = nullptr, .out = outpip, .err = errpip},
        // 不继承 agent 的控制台: 命令里的 chcp 等会改掉共享的输出代码页,
        // 使 TUI 的中文变乱码且画面定位错位 (见 [WinNoConsole] 说明)
        detail::WinNoConsole{}
    };

    // CreateProcess 返回后立即挂入 job。这里不做 CREATE_SUSPENDED + 挂起期
    // assign (bp v2 launcher 在返回前关闭主线程句柄, 无法恢复线程; 且其
    // on_success initializer 存在返回类型缺陷), 而是接受极小竞态窗口:
    // 即使孙进程抢跑逃逸出 job, 方案 B (kill 后关闭管道) 仍保证工具到点
    // 返回, 不会永久挂起。assign 失败 (如子进程已在他 job 且不允许
    // breakaway) 仅告警并回退单进程 terminate。
    if (winJob) {
        HANDLE hProc = proc.handle().native_handle();
        if (!hProc || hProc == INVALID_HANDLE_VALUE
            || !::AssignProcessToJobObject(static_cast<HANDLE>(winJob), hProc)) {
            XX_LOGW("ExecuteWindowsCommandTool: AssignProcessToJobObject failed, "
                    "fallback to single-process terminate");
            winJob = nullptr;
        }
    }
#else
    auto proc = boost::process::process{
        ex,
        procExe,
        launch.args,
        boost::process::process_environment(procEnv),
        boost::process::process_start_dir{detail::subprocessWorkDir(runDir)},
        boost::process::process_stdio{.in = nullptr, .out = outpip, .err = errpip}
    };
    void* winJob = nullptr;
#endif

    // 会话取消监听: 与主工作并行运行 (语义同 bashExecuteAsync)
    co_return co_await detail::runProcPipeline(
        proc,
        outpip,
        errpip,
        timeout,
        full_output,
        isCanceled,
        storeFn,
        winJob,
        cancelRegistry,
        effectiveSessionKey
    );
}

#else
// =====================================================================
// 执行体 —— popen 回退版 (仅 AGENTXX_ENABLE_BOOST_PROCESS 关闭时编译/注册)
// - 阻塞实现: 只允许经 plugin_kit.h 的 tool (offload 工作线程) 注册,
// 禁止在主程序 IO 线程 / 受控轮询协程内直接调用
// - 拿不到 [StoreFn]: 写 share_store 是表调用, 阻塞体里做不了 (表调用只有协程
//   形态), 因此本路径超限时只截断、提示里不带条目 id
// - 无法指定子进程工作目录: 未给 `cwd` 时继承 agent 进程 cwd; 给了 `cwd` 时用
//   `cd` 命令前缀切目录 (见下方 bashExecute), 无会话取消支持
// =====================================================================

inline ToolResult bashExecute(
    const utilxx_base::Json& arguments,
    const std::string&       workDir,
    const IsCanceledFn&     isCanceled    = nullptr,
    CancelRegistry*          cancelRegistry = nullptr,
    std::string_view         sessionKey     = {}
) {
    std::string effectiveSessionKey{sessionKey};
    if (effectiveSessionKey.empty() && arguments.contains("sessionId")
        && arguments["sessionId"].is_string()) {
        effectiveSessionKey = arguments["sessionId"].get<std::string>();
    }
    if ((cancelRegistry && !effectiveSessionKey.empty()
         && cancelRegistry->isCanceled(effectiveSessionKey))
        || (isCanceled && isCanceled())) {
        return ToolResult::canceled("Command canceled before execution.");
    }
    auto command = arguments.value("command", std::string{});
    if (command.empty()) {
        throw std::invalid_argument{"Arg `command` is empty"};
    }
    // popen 无法单独指定子进程环境: 把预设项作为命令前缀 (POSIX `export ...;`
    // / Windows `set ...&&`), 与 boost.process 路径同一份策略 (见 resolveExecEnvPolicy)。
    // 该路径也改不了子进程目录: 未给 `cwd` 时命令在主程序当前目录下运行 (PWD 取
    // 进程当前目录); 给了 `cwd` 时用 `cd` 前缀切目录, 并让 PWD 跟着它走
    const auto cwd    = arguments.value("cwd", std::string{});
    const auto runDir = detail::resolveCwdArg(arguments, workDir);
    std::string cdPrefix;
    if (false == cwd.empty()) {
#if XX_IS_WIN_D
        cdPrefix = fmt::format("cd /d \"{}\"&& ", runDir);
#else
        cdPrefix = "cd " + detail::shellSingleQuote(runDir) + " && ";
#endif
    }
    const auto hardenedCommand
        = detail::execEnvCommandPrefix(detail::resolveExecEnvPolicy(cwd.empty() ? std::string{} : runDir))
          + cdPrefix + command;
#if XX_IS_WIN_D
    auto pipe
        = std::unique_ptr<FILE, decltype(&_pclose)>{_popen(hardenedCommand.c_str(), "r"), _pclose};
#else
    auto pipe
        = std::unique_ptr<FILE, decltype(&pclose)>{popen(hardenedCommand.c_str(), "r"), pclose};
#endif
    if (!pipe) {
        auto ec = std::error_code{errno, std::system_category()};
        return ToolResult::fail(fmt::format("Exec command failed. Error: {}", ec.message()));
    }

    std::array<char, 1024> buffer{};
    std::ostringstream     result;
    while (fgets(buffer.data(), buffer.size(), pipe.get()) != nullptr) {
        result << buffer.data();
    }
    std::string out = result.str();
    detail::ensureUtf8Output(out);
    // 手动裁剪: popen 回退同样按 stdout 限制截断 (不依赖 ToolcallNode)
    if (!out.empty()) {
        out = detail::truncateStdOut(out, /*storeId=*/-1);
    }
    return ToolResult::ok(std::move(out));
}

inline ToolResult windowsExecute(
    const utilxx_base::Json& arguments,
    const std::string&       workDir,
    const IsCanceledFn&     isCanceled    = nullptr,
    CancelRegistry*          cancelRegistry = nullptr,
    std::string_view         sessionKey     = {}
) {
    // 无 bp::v2 时 Windows 命令同样走 popen 回退 (cmd.exe 语义由提示词引导)
    return bashExecute(arguments, workDir, isCanceled, cancelRegistry, sessionKey);
}

#endif // BOOST_PROCESS_V2_PROCESS_HPP

} // namespace agentxx_execmd_plugin
