/// agentxx_filesystem —— 文件系统工具插件 (list / read / write / edit / glob / grep)
///
/// 分工 (见 plugin_kit.h 的 tool 说明):
/// - `read` / `write` / `edit`: 实现体是 asio 协程 (`asio::stream_file` 异步读写),
///   等待的是插件本地 reactor 上的文件 IO 就绪事件, 因此文件异步 I/O 可用时注册为
///   **asio 协程体** (`tool`) —— 大文件读写不再占用工作线程池;
///   文件异步 I/O 不可用 (编译期未启用, 或运行环境的 io_uring 被 seccomp 拦截)
///   时回退同步实现, 改注册同步体 (`tool`, offload 工作线程);
///   可用性判断统一走 `utilxx_base::isAsyncFileIoSupported()`;
/// - `list` / `glob` / `grep`: 目录遍历 + 全文件扫描 + 正则/编码转换, 这是 CPU/阻塞
///   工作而非异步 IO, 因此把阻塞段 ``co_await offloadAsync`` 交给工作池;
///   权限复核 (路径逐项查询) 是表调用, 只能写在协程里, 所以体是 asio 协程
///   (两段式: 先记候选路径 → 查权限 → 带着结果跑真正的工作, 见
///   [runWithPathPermissions])。
#include "agentxx_fs_plugin.h"
#include "asio/awaitable.hpp"
#include "filesystem_impl.h"
#include "fmt/format.h"
#include "utilxx_base/system.h"
#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

using namespace agentxx_fs_plugin;
using namespace agentxx::plugin;

namespace {

constexpr std::string_view kNameList      = "agentxx_filesystem_list";
constexpr std::string_view kNameRead      = "agentxx_filesystem_read";
constexpr std::string_view kNameReadMedia = "agentxx_filesystem_read_media";
constexpr std::string_view kNameWrite     = "agentxx_filesystem_write";
constexpr std::string_view kNameEdit   = "agentxx_filesystem_edit";
constexpr std::string_view kNameGlob   = "agentxx_filesystem_glob";
constexpr std::string_view kNameGrep   = "agentxx_filesystem_grep";
constexpr std::string_view kNameMove   = "agentxx_filesystem_move";
constexpr std::string_view kNameCopy   = "agentxx_filesystem_copy";
constexpr std::string_view kNameRemove = "agentxx_filesystem_remove";

constexpr std::string_view kDepictList
    = R"_(List files and directories at a given path, output is multi-line text similar to `ls -l`, one entry per line: `type size last-modified-time path`.
Directory paths end with `/`, symlinks show their target. Types: `d` directory, `-` file, `l` symlink.
Can also be used to check whether a specific file or directory exists.
`path` may contain shell wildcards as in bash: `*` any characters, `?` one character, `[...]` a character class, `**` any directory depth (e.g. `src/*.cpp`, `src/**/*.h`). Matched entries themselves are then listed (like `ls -d`); with `recursive` = `true`, matched directories are expanded as well.
Wildcard matching is case-sensitive and does not match hidden entries (name starting with `.`).)_";
constexpr std::string_view kDepictRead
    = R"_(Read a text file (e.g. .txt, .md, .json, .log, source code) and return its contents.
Supports `offset`/`limit` (both counted in lines) for reading portions of large files: `offset` lines are skipped from the beginning, then at most `limit` lines are returned. Both are optional; omitting them reads the whole file.
One call returns at most 2000 lines / 256 KiB: a larger result is refused with an error (never silently truncated) -- read such files in parts with `offset`/`limit`, and use `agentxx_filesystem_grep` to locate the wanted lines first.)_";
constexpr std::string_view kDepictReadMedia
    = R"_(Read a local media file (image, audio, or video) by path and attach it to the conversation for multi-modal model analysis.
Supported formats include images (.png, .jpg, .jpeg, .webp, .gif, .bmp), audio (.wav, .mp3, .ogg, .m4a, .aac, .flac), and video (.mp4, .mov, .webm, .mkv).
File size limits: images up to 10MB, audio up to 25MB, video up to 50MB.)_";
constexpr std::string_view kDepictWrite
    = "Create a new file or overwrite an existing file with the given content.";
constexpr std::string_view kDepictEdit
    = R"_(Perform exact string replacement in a text file (e.g. *.txt, *.md, *.cpp, *.h).
Use this for surgical edits without rewriting the entire file.
One call can change several places of the same file: pass them as `edits` (applied in order), or a single replacement as `old_str`/`new_str`.
Note: the whole file is written back as UTF-8 with LF line endings, so a CRLF file or a file in another encoding (for example GBK) is converted when the edit is saved.)_";
constexpr std::string_view kDepictGlob = "Find files and directories matching glob patterns.";
constexpr std::string_view kDepictGrep
    = R"_(Search file contents using literal text and/or regular expression patterns (when both are given, the result is the union). Supports glob-based file filtering.
Use this to locate code, find references, or search logs across a project.)_";
constexpr std::string_view kDepictMove
    = R"_(Move or rename a file or directory. On the same filesystem the entry is moved without copying; across filesystems it is copied and the source is removed.
Missing parent directories of `dst` are created; an existing `dst` is refused unless `overwrite` is `true`.)_";
constexpr std::string_view kDepictCopy
    = R"_(Copy a file or directory to another path. Directories are copied recursively; symlinks are copied as links.
Missing parent directories of `dst` are created; an existing `dst` is refused unless `overwrite` is `true`.)_";
constexpr std::string_view kDepictRemove = R"_(Delete a file or directory.
A directory (together with everything inside) is deleted only when `recursive` is `true`; a symlink is removed without following it.)_";

constexpr std::string_view kPathDesc
    = R"_(Path to a file or directory. Relative paths are resolved against the current working directory; `~` expands to the home directory.)_";
constexpr std::string_view kPathDescMedia
    = R"_(Path to the media file (image, audio, or video). Relative paths are resolved against the current working directory; `~` expands to the home directory.)_";
constexpr std::string_view kPathDescList
    = R"_(Path to a file or directory. Relative paths are resolved against the current working directory; `~` expands to the home directory.
Shell wildcards are supported (`*`, `?`, `[...]`, and `**` for any directory depth), e.g. `src/*.cpp`; matching entries are listed instead of expanding their contents.)_";
constexpr std::string_view kTimeoutDesc
    = R"_(Default `60` seconds. Execution timeout in seconds. Set `0` for no limit.)_";

constexpr std::string_view kMoveSrcDesc
    = R"_(Path to the file or directory to move. Relative paths are resolved against the current working directory; `~` expands to the home directory.)_";
constexpr std::string_view kMoveDstDesc
    = R"_(New path of the file or directory. Relative paths are resolved against the current working directory; `~` expands to the home directory. Missing parent directories are created.)_";
constexpr std::string_view kCopySrcDesc
    = R"_(Path to the file or directory to copy. Relative paths are resolved against the current working directory; `~` expands to the home directory.)_";
constexpr std::string_view kCopyDstDesc
    = R"_(Path to copy to. Relative paths are resolved against the current working directory; `~` expands to the home directory. Missing parent directories are created.)_";
constexpr std::string_view kRemovePathDesc
    = R"_(Path to the file or directory to delete. Relative paths are resolved against the current working directory; `~` expands to the home directory.)_";
constexpr std::string_view kReplaceOverwriteDesc
    = R"_(Default `false`. With `false` the call fails when the target path already exists; with `true` the existing target (a file, or a directory with everything inside) is deleted first.)_";
constexpr std::string_view kRemoveRecursiveDesc
    = R"_(Default `false`. Needed to delete a directory: with `false` the call fails on a directory path.)_";

/// write 的 `overwrite` 描述: 声明上必须显式给出 (实现里省略按 `false` 处理, 不报错)
constexpr std::string_view kWriteOverwriteDesc
    = R"_(Must be given explicitly: state whether an existing file may be replaced.
`true`: Create the file if it doesn't exist; overwrite if it does.
`false`: Create a new file only; returns an error if the file already exists.)_";

/// glob/grep 共用的通配符表 (两者的示例路径不同, 因此各自一份常量)
constexpr std::string_view kGlobFilePatternsDesc
    = R"_(Path with glob patterns to match. Relative paths are resolved against the current working directory; `~` expands to the home directory.

| Wildcard | Matches | Example |
|----------|---------|---------|
| `*` | Any characters | `*.txt` matches all .txt files |
| `**` | Any directory recursively | `src/**/*.h` matches all .h files under src/ |
| `?` | Exactly one character | `file?.log` matches file1.log, fileA.log |
| `[ABC]` | One char from set | `[ABC]*.cpp` matches files starting with A, B, or C |
| `[A-Z]` | One char from range | `[A-Z]*` matches files starting with uppercase |
| `[!ABC]` | One char NOT in set | `[!ABC]*` matches files not starting with A, B, or C |

Examples: `/upload/**/*.txt`, `/src/*[0-9].cpp`, `/usr/include/nc*.h`, `/output/file[0-9].*`.)_";
constexpr std::string_view kGlobTypeDesc
    = R"_(Filter results by file type. Valid values: `file`, `dir`, `symlink`, `other`, `any`.
Default: `any` (no filter). Example: `["file", "symlink"]` returns files and symlinks.)_";
constexpr std::string_view kGlobExcludeDesc
    = R"_(Glob patterns to exclude from results. Matched paths are removed.
Example: `["**/node_modules/**", "**/.git/**", "**/build/**"]`.)_";
constexpr std::string_view kGlobMaxDepthDesc
    = R"_(Maximum directory depth relative to the pattern's base directory.
Default `-1` (no limit). Example: `max_depth=1` matches only direct children.
Similar to `find -maxdepth`.)_";
constexpr std::string_view kGlobSortDesc
    = R"_(Default `false`. If `true`, sort results alphabetically.
Results are always deduplicated regardless of this setting.)_";
constexpr std::string_view kGlobMaxFilesDesc
    = R"_(Default `1000`. Maximum number of matched paths; when more paths match, the walk stops there and the paths found so far are returned with a leading `[Note]` (`0` = no limit).)_";
constexpr std::string_view kGrepFilePatternsDesc
    = R"_(Path with glob patterns to select which files to search. Relative paths are resolved against the current working directory; `~` expands to the home directory.

| Wildcard | Matches | Example |
|----------|---------|---------|
| `*` | Any characters | `*.cpp` matches all .cpp files |
| `**` | Any directory recursively | `src/**/*.h` matches all .h files under src/ |
| `?` | Exactly one character | `file?.log` matches file1.log, fileA.log |
| `[ABC]` | One char from set | `[ABC]*.cpp` matches files starting with A, B, or C |
| `[A-Z]` | One char from range | `[A-Z]*` matches files starting with uppercase |
| `[!ABC]` | One char NOT in set | `[!ABC]*` matches files not starting with A, B, or C |

Examples: `/src/**/*.cpp`, `/project/*.h`, `/logs/**/*.log`.)_";
constexpr std::string_view kGrepTextPatternsDesc
    = R"_(One or more literal text patterns (NOT regular expressions). A match is found if ANY pattern occurs.
Optional if `regex_patterns` is given; `text_patterns` and `regex_patterns` can be specified together, and the result is the union of both matches.)_";
constexpr std::string_view kGrepRegexPatternsDesc
    = R"_(One or more regular expression patterns (like `grep -E`). A match is found if ANY pattern matches.
Optional if `text_patterns` is given; `text_patterns` and `regex_patterns` can be specified together, and the result is the union of both matches.
`^` and `$` match the start and end of each line, like `grep -E`.
Use this for pattern-based matching (e.g. `line[0-9]+`, `throw|co_return`); use `text_patterns` for literal search.)_";
constexpr std::string_view kGrepOutputModeDesc = R"_(Default: `files_with_matches`.
`files_with_matches`: Return file paths with match counts (format: `file:count`).
`content`: Return matching lines grouped by file to reduce path repetition. Each file
starts with a header line `{filepath}:`, followed by that file's lines (`{line}:{content}`). Example:
/path/to/file1:
12:int foo() {
40:int bar() {
/path/to/file2:
7:return 0;
`count`: Return only the totals (matched files and matches); use it to gauge how many hits exist before reading paths or lines.)_";
constexpr std::string_view kGrepCaseSensitiveDesc
    = R"_(Default `true`. If `false`, matching is case-insensitive (like `grep -i`).)_";
constexpr std::string_view kGrepExcludeDesc
    = R"_(Glob patterns to exclude while walking. A matched entry is skipped; a matched directory has its whole subtree pruned, so excluding a big generated directory (e.g. `**/build/**`, `**/third_party/**`) also saves the walk.)_";
constexpr std::string_view kGrepMaxCountPerFileDesc
    = R"_(Default `0` (no limit). Maximum matches to report per file.
Similar to `grep -m N`. Example: `max_count_per_file=3` stops after 3 matches per file.)_";
constexpr std::string_view kGrepMaxFilesDesc
    = R"_(Default `1000`. Maximum number of files to scan (after `file_patterns` expansion). When more files match, the walk stops there and only the files found so far are scanned, with a leading `[Note]` telling you how many were scanned: narrow `file_patterns`, add `exclude_patterns`, or raise this value to scan more. Set `0` for no limit.)_";
constexpr std::string_view kGrepMaxFileSizeDesc
    = R"_(Default `32`. Files larger than this many MB are skipped (a trailing `[Note]` reports how many were skipped). Set `0` for no limit.)_";
constexpr std::string_view kGrepContextLinesDesc
    = R"_(Default `0`. Number of context lines before and after each match.
Only applies to `content` output mode. Similar to `grep -C N`.
Context lines use `-` separator; match lines use `:` separator.)_";
constexpr std::string_view kEditEditsDesc
    = R"_(A list of replacements applied in order, each item is `{"old_str": "...", "new_str": "..."}`.
Every `old_str` must be non-empty and match the file content exactly (including whitespace and indentation); each item replaces the first match, and item N is matched against the content produced by items 1..N-1, so a later item may target text written by an earlier one.
All items must match: when any item does not match, nothing is written and the error names that item.
An item whose `old_str` equals `new_str` changes nothing: it is skipped with a warning in the result (not an error) while the other items are still applied.
Pass this instead of `old_str`/`new_str` to change several places in one file; do not pass both forms in one call.)_";
constexpr std::string_view kEditOldStrDesc
    = R"_(Single-replacement shorthand of `edits`: the exact string to find and replace (the first match is replaced). Must be non-empty and match precisely (including whitespace and indentation).
Note! The replacement is done only when `edits` is not given.)_";
constexpr std::string_view kEditNewStrDesc
    = R"_(Single-replacement shorthand of `edits`: the replacement string (an equal `old_str` only produces a warning: nothing is changed).)_";

constexpr int32_t kAutoSummary = AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY;

/// 连续相同调用重复检查 (与内置工具 [XXToolBase::repeatCallCheck] 同语义):
/// 同一 llm <-> tool 交替链内 (无用户消息打断) 连续同名同参调用达到阈值
/// ([AgentConfig::toolcallRepeatCheckThreshold], 默认 5 次) 时, 主程序询问用户
/// 确认后才继续执行; read/list/glob/grep/write 启用, edit 不启用
constexpr int32_t kRepeatCheck = AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK;

/// 搜索/列表类只读工具的注册 flags: 自动摘要 + 声明并行安全 + 重复调用检查
/// - 输出可能远超 [agentxx::agent::AgentConfig::toolcallSummaryLimitOutputLength],
///   由主程序压缩 (原文经 share_store 卸载, 需要时可按行取回)
/// - list/glob/grep 只读且不改插件内部共享状态 (会话取消注册表只按
///   sessionId 读写), 允许与其他并行安全工具在同一批 tool_call 里并发执行;
///   写/编辑工具保持独占 (不声明), 与其他调用形成顺序屏障
constexpr int32_t kReadOnlyFlags
    = kAutoSummary | AGENTXX_PLUGIN_TOOL_FLAG_PARALLEL_SAFE | kRepeatCheck;

/// `read` 的注册 flags: 并行安全 + 重复调用检查, 不做自动摘要
/// - `read` 自带 `offset`/`limit` 分页参数, 读多少行由调用方决定;
///   主程序再按 [agentxx::agent::AgentConfig::toolcallSummaryLimitOutputLength]
///   自动摘要会把一次读取切成"头部 + share_store 页码", 与工具自身的分页重复 ——
///   调用方看到的行号会变成摘要后的结果行号, 与文件行号对不上
constexpr int32_t kReadFlags = AGENTXX_PLUGIN_TOOL_FLAG_PARALLEL_SAFE | kRepeatCheck;

/// `write` 的注册 flags: 只做重复调用检查
/// - 写文件保持独占 (不声明并行安全), 与其他调用形成顺序屏障
constexpr int32_t kWriteFlags = kRepeatCheck;

} // namespace

struct FsPluginCtx : public PluginBase {};

/// 候选路径记录器: 权限复核的第 1 段 (阻塞枚举) 用它把枚举出的路径记下来
///
/// 阻塞体里做不了表调用 (权限查询只有协程形态), 所以模式类工具分两段做:
/// 1. 先用"记下路径 + 全部判为拒绝"的过滤器跑一遍体: 体在权限过滤这一步就结束
///    (输出为空, 不会真的去读文件/输出条目), 只留下候选路径表;
/// 2. 协程里查这些路径的权限, 再用查到的结果当过滤器跑第二遍 (真正的工作)。
///
/// [capacity] 是安全上限: 枚举量异常大时记满就抛 [CollectEnoughPaths] 中止第 1 段,
/// 调用方退回"不做逐项复核"(与查询不可用同一种降级), 避免为了复核把整棵树读进内存。
struct CollectEnoughPaths {};

class PathRecorder {
public:

    /// 过滤器 (记录 + 全部拒绝)
    PathFilterFn filter() {
        return [this](const std::vector<std::string>& batch) {
            if (paths.size() + batch.size() > capacity) {
                throw CollectEnoughPaths{};
            }
            paths.insert(paths.end(), batch.begin(), batch.end());
            // 全部判为拒绝: 体在权限过滤这一步结束, 不做真正的文件读取
            return std::vector<uint8_t>(batch.size(), 0);
        };
    }

    std::vector<std::string> paths;
    size_t                   capacity = 8192;
};

/// 用已查到的判定结果构造过滤器 (第 2 段用)
/// - 表里没有的路径按拒绝处理 (fail-closed)
inline PathFilterFn makeDecidedPathFilter(
    std::vector<std::string> paths,
    std::vector<uint8_t>     allowed
) {
    auto decisions = std::make_shared<std::unordered_map<std::string, uint8_t>>();
    decisions->reserve(paths.size());
    for (size_t i = 0; i < paths.size() && i < allowed.size(); ++i) {
        decisions->insert_or_assign(std::move(paths[i]), allowed[i]);
    }
    return [decisions](const std::vector<std::string>& batch) {
        std::vector<uint8_t> out;
        out.reserve(batch.size());
        for (const auto& path : batch) {
            auto it = decisions->find(path);
            out.push_back(it == decisions->end() ? uint8_t{0} : it->second);
        }
        return out;
    };
}

/// 路径权限检查 (**协程形态**): 允许时返回空串, 否则返回拒绝原因
///
/// - `paths` 是本次调用要访问的路径 (已按会话工作目录解析成绝对路径, 与工具实际
///   访问的路径一致): 已明确允许/拒绝的直接给结论, 未获批准的合并成一次权限询问
///   (ask_paths), 应答覆盖这批路径;
/// - 主程序未加载权限中间件时查询不可用 (返回空数组), 跳过检查保持原行为;
/// - `what` 是拒绝文案里的目标名称 (如 `path` / `source or destination path`)。
static asio::awaitable<std::string> pathPermissionProblem(
    FsPluginCtx&                     ctx,
    ScopeRef                         ref,
    PermissionScope                  scope,
    std::string_view                 toolName,
    std::string_view                 argumentsJson,
    std::string                      sessionId,
    const std::vector<std::string>&  paths,
    std::string_view                 what
) {
    if (paths.empty()) {
        co_return std::string{};
    }
    // 空路径不参与查询: 可选参数没给时不进权限询问
    std::vector<std::string> query;
    query.reserve(paths.size());
    for (const auto& path : paths) {
        if (!path.empty()) {
            query.push_back(path);
        }
    }
    if (query.empty()) {
        co_return std::string{};
    }
    auto decisions = co_await agentxx::plugin::askPathPermissionsAsync(
        ctx,
        ref,
        scope,
        std::move(sessionId),
        std::string{toolName},
        std::string{argumentsJson},
        query
    );
    if (decisions.size() != query.size()) {
        // 权限查询不可用 (主程序未加载权限中间件或调用失败): 跳过检查, 保持原行为
        co_return std::string{};
    }
    for (size_t i = 0; i < query.size(); ++i) {
        if (decisions[i] == PathDecision::Allow) {
            continue;
        }
        co_return fmt::format(
            "permission denied: the {} is not permitted by the current permission rules: {}. "
            "Choose a path the rules allow, or ask the user to allow it first.",
            what,
            query[i]
        );
    }
    co_return std::string{};
}

/// 模式类工具的路径权限复核 (**两段式**; 阻塞体与表调用的分工见 [PathRecorder])
///
/// - `run` 是阻塞工具体: `(const PathFilterFn&) -> ToolResult`, 由本函数跑两遍;
/// - 枚举出的条目先逐条判定 (check_paths): 已明确允许/拒绝的直接出结论;
///   未获批准 (ASK) 的合并成**一次**权限询问 (ask_paths), 应答覆盖这批条目;
///   询问失败或无人应答时这些条目按未获批准过滤 (fail-closed);
/// - 查询不可用 (长度不符) 或候选太多时退回"不做逐项复核", 与原来"查询不可用就
///   跳过过滤"的降级行为一致。
template<typename Ctx, typename RunFn>
static asio::awaitable<ToolResult> runWithPathPermissions(
    Ctx&             ctx,
    ScopeRef         ref,
    std::string      sessionId,
    std::string_view toolName,
    std::string_view argumentsJson,
    RunFn            run
) {
    PathRecorder recorder;
    bool         tooManyPaths = false;
    ToolResult   firstResult  = ToolResult::ok(std::string{});
    try {
        firstResult = co_await agentxx::plugin::offloadAsync(ctx, [&] {
            return run(recorder.filter());
        });
    } catch (const CollectEnoughPaths&) {
        tooManyPaths = true;
    }
    if (tooManyPaths) {
        // 候选太多: 放弃逐项复核, 不过滤再跑一遍拿到未过滤结果
        XX_LOGW("filesystem: too many candidate paths, per-path permission filtering skipped");
        co_return co_await agentxx::plugin::offloadAsync(ctx, [&] {
            return run(PathFilterFn{});
        });
    }
    if (recorder.paths.empty()) {
        // 第一遍没有候选路径 (参数错误已抛出; 无匹配/空目录等): 第一遍结果就是
        // 最终结果, 不再跑第二遍
        co_return firstResult;
    }
    // 候选路径上限 (PathRecorder::capacity = 8192) 小于单批查询上限 (16384),
    // 所以一次查完全部候选
    auto decisions = co_await agentxx::plugin::checkPathDecisionsAsync(
        ctx,
        ref,
        agentxx::plugin::PermissionScope::Read,
        sessionId,
        recorder.paths
    );
    if (decisions.size() != recorder.paths.size()) {
        // 主程序未加载权限中间件或调用失败: 跳过过滤, 保持原行为
        XX_LOGW("filesystem: path permission query unavailable, path filtering skipped");
        co_return co_await agentxx::plugin::offloadAsync(ctx, [&] {
            return run(PathFilterFn{});
        });
    }
    // 未获批准的条目合并成一次询问 (本次工具调用的全部条目一次问完);
    // 重复路径只进一次询问
    {
        std::vector<std::string>                askPaths;
        std::vector<size_t>                     askIndexes;
        std::unordered_map<std::string, size_t> askSeen;
        for (size_t i = 0; i < decisions.size(); ++i) {
            if (decisions[i] != agentxx::plugin::PathDecision::Ask) {
                continue;
            }
            const auto& path = recorder.paths[i];
            if (askSeen.emplace(path, askPaths.size()).second) {
                askPaths.push_back(path);
            }
            askIndexes.push_back(i);
        }
        if (!askPaths.empty()) {
            auto asked = co_await agentxx::plugin::askPathPermissionsAsync(
                ctx,
                ref,
                agentxx::plugin::PermissionScope::Read,
                sessionId,
                std::string{toolName},
                std::string{argumentsJson},
                askPaths
            );
            if (asked.size() == askPaths.size()) {
                // 应答覆盖整批: 允许的记 Allow, 拒绝的记 Deny
                std::unordered_map<std::string, size_t> askedIndexOf;
                askedIndexOf.reserve(askPaths.size());
                for (size_t i = 0; i < askPaths.size(); ++i) {
                    askedIndexOf.emplace(askPaths[i], i);
                }
                for (const auto index : askIndexes) {
                    const auto it = askedIndexOf.find(recorder.paths[index]);
                    decisions[index] = it == askedIndexOf.end()
                                           ? agentxx::plugin::PathDecision::Deny
                                           : asked[it->second];
                }
            }
            // 询问不可用或失败: Ask 保持原样, 下面按未获批准过滤 (fail-closed)
        }
    }
    std::vector<uint8_t> allowed(decisions.size(), 0);
    for (size_t i = 0; i < decisions.size(); ++i) {
        allowed[i] = decisions[i] == agentxx::plugin::PathDecision::Allow ? 1 : 0;
    }
    auto filter = makeDecidedPathFilter(std::move(recorder.paths), std::move(allowed));
    co_return co_await agentxx::plugin::offloadAsync(ctx, [&] {
        return run(filter);
    });
}

/// 注册事务 (挂载的实际内容); 失败由主程序按拒绝处理并回滚。
/// - `ref` 为本次挂载的 agent 引用, 工具注册记在该 agent 名下
/// - 每个读写路径的工具在访问前自己查权限 (见 [pathPermissionProblem] / [runWithPathPermissions]),
///   具体判定 (白/黑名单、permission.mode、记住的选择、工作区隔离) 由主程序权限中间件执行
static asio::awaitable<void> fsSetupAsync(FsPluginCtx& ctx, ScopeRef ref) {
    // 1. List
    auto listSchema
        = (co_await schemaOfAsync(ctx, kNameList))
              .string("path", kPathDescList, /*required=*/true)
              .boolean(
                  "recursive",
                  "Default `false`. If `true`, list subdirectories recursively; when `path` "
                  "contains wildcards, matched directories are expanded as well.",
                  false,
                  false
              )
              .integer(
                  "limit",
                  "Default `100`. Maximum number of entries to return (total lines in output). Set `limit <= 0` for unlimited.",
                  false,
                  100
              )
              .integer(
                  "max_files",
                  "Default `1000`. Maximum number of matched entries expanded before listing; a "
                  "larger expansion is cut to the first entries with a `[Note]` (raise it or narrow "
                  "`path`). Set `0` for no limit.",
                  false,
                  1000
              )
              .number("timeout", kTimeoutDesc, false, 60.0)
              .build();

    co_await toolAsync(
         ctx,
         ref,
        kNameList,
        kDepictList,
        listSchema,
        [ref](FsPluginCtx&               c,
           std::string_view           args_json,
           std::string_view           tid,
           std::string_view           workDir,
           const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
            ArgReader args(args_json);
            auto      path = args.require<std::string>("path");
            if (!args.ok()) {
                co_return ToolResult::fail(args.errorMessage());
            }
            std::string workDirStr(workDir);
            std::string tidStr(tid);
            auto        token = cancel;
            // 参数路径先查一次: 被拒绝时连枚举都不做 (候选太多时的降级会跳过逐项过滤);
            // 列出的条目再由 runWithPathPermissions 逐项复核
            auto problem = co_await pathPermissionProblem(
                c,
                ref,
                PermissionScope::Read,
                kNameList,
                args_json,
                tidStr,
                {agentxx_fs_plugin::detail::wsAbs(workDirStr, path)},
                "path"
            );
            if (!problem.empty()) {
                co_return ToolResult::fail(std::move(problem));
            }
            co_return co_await runWithPathPermissions(
                c,
                ref,
                tidStr,
                kNameList,
                args_json,
                [&args, &c, ref, token, tidStr, workDirStr](const PathFilterFn& filter) {
                    return fileListExecute(
                        args.raw(),
                        workDirStr,
                        [&c, ref, token, tidStr] {
                            return pluginxx_cancel_is_requested(token) != 0
                                   || c.sessionCanceled(ref.ptr(), tidStr);
                        },
                        filter
                    );
                }
            );
        },
        0,
        kReadOnlyFlags
    );

    // 2. Read
    auto readSchema
        = (co_await schemaOfAsync(ctx, kNameRead))
              .string("path", kPathDesc, /*required=*/true)
              .integer(
                  "offset",
                  R"_(Number of lines to skip from the beginning. Default `0` (no offset). Returns an error if offset exceeds the file's line count.)_",
                  false,
                  0
              )
              .integer(
                  "limit",
                  R"_(Maximum number of lines to read. Range: [1, ∞]. Default `null` (read all). Values exceeding the file's line count are allowed without error.
The whole result of one call must stay within 2000 lines / 256 KiB; a larger result is refused with an error, so read large files in parts.)_"
              )
              .build();

    if (utilxx_base::isAsyncFileIoSupported()) {
        co_await toolAsync(
             ctx,
             ref,
            kNameRead,
            kDepictRead,
            readSchema,
            [ref](FsPluginCtx&               c,
               std::string_view           args_json,
               std::string_view           tid,
               std::string_view           workDir,
               const PluginxxCancelToken*) -> asio::awaitable<ToolResult> {
                ArgReader args(args_json);
                auto      path = args.require<std::string>("path");
                if (!args.ok()) {
                    co_return ToolResult::fail(args.errorMessage());
                }
                // 局部量: 其生命周期覆盖整个 co_await (异步读完整文件/逐行读)
                std::string workDirStr(workDir);
                std::string tidStr(tid);
                auto        problem = co_await pathPermissionProblem(
                    c,
                    ref,
                    PermissionScope::Read,
                    kNameRead,
                    args_json,
                    tidStr,
                    {agentxx_fs_plugin::detail::wsAbs(workDirStr, path)},
                    "path"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                co_return co_await fileReadExecuteAsync(args.raw(), workDirStr);
            },
            0,
            kReadFlags
        );
    } else {
        co_await toolAsync(
             ctx,
             ref,
            kNameRead,
            kDepictRead,
            readSchema,
            [ref](FsPluginCtx&               c,
               std::string_view           args_json,
               std::string_view           tid,
               std::string_view           workDir,
               const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
                ArgReader args(args_json);
                auto      path = args.require<std::string>("path");
                if (!args.ok()) {
                    co_return ToolResult::fail(args.errorMessage());
                }
                std::string workDirStr(workDir);
                std::string tidStr(tid);
                auto        problem = co_await pathPermissionProblem(
                    c,
                    ref,
                    PermissionScope::Read,
                    kNameRead,
                    args_json,
                    tidStr,
                    {agentxx_fs_plugin::detail::wsAbs(workDirStr, path)},
                    "path"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                co_return co_await agentxx::plugin::offloadAsync(c, [&] {
                    return fileReadExecute(args.raw(), workDirStr, [&c, ref, cancel, tidStr] {
                        return pluginxx_cancel_is_requested(cancel) != 0
                               || c.sessionCanceled(ref.ptr(), tidStr);
                    });
                });
            },
            0,
            kReadFlags
        );
    }

    // 2.1 读取媒体
    auto readMediaSchema
        = (co_await schemaOfAsync(ctx, kNameReadMedia))
              .string("path", kPathDescMedia, /*required=*/true)
              .build();

    co_await toolAsync(
        ctx,
        ref,
        kNameReadMedia,
        kDepictReadMedia,
        readMediaSchema,
        [ref](FsPluginCtx&               c,
           std::string_view           args_json,
           std::string_view           tid,
           std::string_view           workDir,
           const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
            ArgReader args(args_json);
            auto      path = args.require<std::string>("path");
            if (!args.ok()) {
                co_return ToolResult::fail(args.errorMessage());
            }
            std::string workDirStr(workDir);
            std::string tidStr(tid);
            auto        token = cancel;
            auto        problem = co_await pathPermissionProblem(
                c,
                ref,
                PermissionScope::Read,
                kNameReadMedia,
                args_json,
                tidStr,
                {agentxx_fs_plugin::detail::wsAbs(workDirStr, path)},
                "path"
            );
            if (!problem.empty()) {
                co_return ToolResult::fail(std::move(problem));
            }
            // 读文件 + 编码是阻塞工作, 交给工作池; 返回值带附件 (多模态)
            co_return co_await agentxx::plugin::offloadAsync(c, [&] {
                return fileReadMediaExecute(args.raw(), workDirStr, [&c, ref, token, tidStr] {
                    return pluginxx_cancel_is_requested(token) != 0
                           || c.sessionCanceled(ref.ptr(), tidStr);
                });
            });
        },
        0,
        kReadOnlyFlags
    );

    // 3. Write
    auto writeSchema
        = (co_await schemaOfAsync(ctx, kNameWrite))
              .string(
                  "path",
                  "Path to the target file. Relative paths are resolved against the current working directory; `~` expands to the home directory.",
                  /*required=*/true
              )
              .string("content", "Content to write into the file.", /*required=*/true)
              .boolean("overwrite", kWriteOverwriteDesc, true)
              .build();

    if (utilxx_base::isAsyncFileIoSupported()) {
        co_await toolAsync(
             ctx,
             ref,
            kNameWrite,
            kDepictWrite,
            writeSchema,
            [ref](FsPluginCtx& c,
               std::string_view args_json,
               std::string_view tid,
               std::string_view workDir,
               const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
                ArgReader args(args_json);
                auto      path    = args.require<std::string>("path");
                auto      content = args.require<std::string>("content");
                if (!args.ok()) {
                    co_return ToolResult::fail(args.errorMessage());
                }
                std::string tidStr(tid);
                std::string workDirStr(workDir);
                auto        problem = co_await pathPermissionProblem(
                    c,
                    ref,
                    PermissionScope::Write,
                    kNameWrite,
                    args_json,
                    tidStr,
                    {agentxx_fs_plugin::detail::wsAbs(workDirStr, path)},
                    "path"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                IsCanceledFn isCanceled = [&c, ref, tidStr, cancel]() {
                    return pluginxx_cancel_is_requested(cancel) != 0
                           || c.sessionCanceled(ref.ptr(), tidStr);
                };
                co_return co_await fileWriteExecuteAsync(args.raw(), workDirStr, isCanceled);
            },
            0,
            kWriteFlags
        );
    } else {
        co_await toolAsync(
             ctx,
             ref,
            kNameWrite,
            kDepictWrite,
            writeSchema,
            [ref](FsPluginCtx&               c,
               std::string_view           args_json,
               std::string_view           tid,
               std::string_view           workDir,
               const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
                ArgReader args(args_json);
                auto      path    = args.require<std::string>("path");
                auto      content = args.require<std::string>("content");
                if (!args.ok()) {
                    co_return ToolResult::fail(args.errorMessage());
                }
                std::string workDirStr(workDir);
                std::string tidStr(tid);
                auto        problem = co_await pathPermissionProblem(
                    c,
                    ref,
                    PermissionScope::Write,
                    kNameWrite,
                    args_json,
                    tidStr,
                    {agentxx_fs_plugin::detail::wsAbs(workDirStr, path)},
                    "path"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                co_return co_await agentxx::plugin::offloadAsync(c, [&] {
                    return fileWriteExecute(args.raw(), workDirStr, [&c, ref, cancel, tidStr] {
                        return pluginxx_cancel_is_requested(cancel) != 0
                               || c.sessionCanceled(ref.ptr(), tidStr);
                    });
                });
            },
            0,
            kWriteFlags
        );
    }

    // 4. Edit
    // 两种写法: 多段 `edits: [{old_str,new_str}, ...]` (推荐, 一次改多处) 与
    // 单段 `old_str`/`new_str` (兼容旧写法); 两处同时给出时工具报错。
    // 每段只替换第一处匹配 (要改多处就写多段)
    auto editSchema
        = (co_await schemaOfAsync(ctx, kNameEdit))
              .string(
                  "path",
                  "Path to the text file. Relative paths are resolved against the current working directory; `~` expands to the home directory.",
                  /*required=*/true
              )
              .objectArray(
                  "edits",
                  kEditEditsDesc,
                  utilxx_base::Json{
                      {"type",       "object"                                        },
                      {"properties",
                       utilxx_base::Json{
                           {"old_str", utilxx_base::Json{{"type", "string"}}},
                           {"new_str", utilxx_base::Json{{"type", "string"}}},
                       }                                                             },
                      {"required",   utilxx_base::Json::array({"old_str", "new_str"})},
    }
              )
              .string("old_str", kEditOldStrDesc, false)
              .string("new_str", kEditNewStrDesc, false)
              .build();

    if (utilxx_base::isAsyncFileIoSupported()) {
        co_await toolAsync(
             ctx,
             ref,
            kNameEdit,
            kDepictEdit,
            editSchema,
            [ref](FsPluginCtx& c,
               std::string_view args_json,
               std::string_view tid,
               std::string_view workDir,
               const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
                ArgReader args(args_json);
                auto      path = args.require<std::string>("path");
                if (!args.ok()) {
                    co_return ToolResult::fail(args.errorMessage());
                }
                std::string tidStr(tid);
                std::string workDirStr(workDir);
                auto        problem = co_await pathPermissionProblem(
                    c,
                    ref,
                    PermissionScope::Write,
                    kNameEdit,
                    args_json,
                    tidStr,
                    {agentxx_fs_plugin::detail::wsAbs(workDirStr, path)},
                    "path"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                IsCanceledFn isCanceled = [&c, ref, tidStr, cancel]() {
                    return pluginxx_cancel_is_requested(cancel) != 0
                           || c.sessionCanceled(ref.ptr(), tidStr);
                };
                co_return co_await fileEditExecuteAsync(args.raw(), workDirStr, isCanceled);
            }
        );
    } else {
        co_await toolAsync(
             ctx,
             ref,
            kNameEdit,
            kDepictEdit,
            editSchema,
            [ref](FsPluginCtx&               c,
               std::string_view           args_json,
               std::string_view           tid,
               std::string_view           workDir,
               const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
                ArgReader args(args_json);
                auto      path = args.require<std::string>("path");
                if (!args.ok()) {
                    co_return ToolResult::fail(args.errorMessage());
                }
                std::string workDirStr(workDir);
                std::string tidStr(tid);
                auto        problem = co_await pathPermissionProblem(
                    c,
                    ref,
                    PermissionScope::Write,
                    kNameEdit,
                    args_json,
                    tidStr,
                    {agentxx_fs_plugin::detail::wsAbs(workDirStr, path)},
                    "path"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                co_return co_await agentxx::plugin::offloadAsync(c, [&] {
                    return fileEditExecute(args.raw(), workDirStr, [&c, ref, cancel, tidStr] {
                        return pluginxx_cancel_is_requested(cancel) != 0
                               || c.sessionCanceled(ref.ptr(), tidStr);
                    });
                });
            }
        );
    }

    // 5. Glob
    // 权限: 先按 `file_patterns` 查一次读权限 (模式表达的扫描起点); 模式实际展开出
    // 的路径再由 runWithPathPermissions 逐项复核 (拒绝/未获批准的路径不进入结果),
    // 防止 `**` 之类模式绕过针对子目录的拒绝规则
    auto globSchema = (co_await schemaOfAsync(ctx, kNameGlob))
                          .stringArray(
                              "file_patterns",
                              kGlobFilePatternsDesc,
                              /*required=*/true
                          )
                          .stringArray("exclude_patterns", kGlobExcludeDesc)
                          .integer("max_depth", kGlobMaxDepthDesc, false, -1)
                          .boolean("sort", kGlobSortDesc, false, false)
                          .stringArray("type", kGlobTypeDesc)
                          .integer("max_files", kGlobMaxFilesDesc, false, 1000)
                          .number("timeout", kTimeoutDesc, false, 60.0)
                          .build();

    co_await toolAsync(
         ctx,
         ref,
        kNameGlob,
        kDepictGlob,
        globSchema,
        [ref](FsPluginCtx&               c,
           std::string_view           args_json,
           std::string_view           tid,
           std::string_view           workDir,
           const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
            ArgReader args(args_json);
            auto      patterns = args.require<std::vector<std::string>>("file_patterns");
            if (!args.ok()) {
                co_return ToolResult::fail(args.errorMessage());
            }
            std::string workDirStr(workDir);
            std::string tidStr(tid);
            auto        token = cancel;
            auto        problem = co_await pathPermissionProblem(
                c,
                ref,
                PermissionScope::Read,
                kNameGlob,
                args_json,
                tidStr,
                patterns,
                "file_patterns"
            );
            if (!problem.empty()) {
                co_return ToolResult::fail(std::move(problem));
            }
            co_return co_await runWithPathPermissions(
                c,
                ref,
                tidStr,
                kNameGlob,
                args_json,
                [&args, &c, ref, token, tidStr, workDirStr](const PathFilterFn& filter) {
                    return fileGlobExecute(
                        args.raw(),
                        workDirStr,
                        [&c, ref, token, tidStr] {
                            return pluginxx_cancel_is_requested(token) != 0
                                   || c.sessionCanceled(ref.ptr(), tidStr);
                        },
                        filter
                    );
                }
            );
        },
        0,
        kReadOnlyFlags
    );

    // 6. Grep
    auto grepSchema = (co_await schemaOfAsync(ctx, kNameGrep))
                          .stringArray(
                              "file_patterns",
                              kGrepFilePatternsDesc,
                              /*required=*/true
                          )
                          .stringArray("text_patterns", kGrepTextPatternsDesc)
                          .stringArray("regex_patterns", kGrepRegexPatternsDesc)
                          .stringArray("exclude_patterns", kGrepExcludeDesc)
                          .enumString(
                              "output_mode",
                              kGrepOutputModeDesc,
                              {"files_with_matches", "content", "count"},
                              false,
                              "files_with_matches"
                          )
                          .integer("max_count_per_file", kGrepMaxCountPerFileDesc, false, 0)
                          .integer("max_files", kGrepMaxFilesDesc, false, 1000)
                          .number("max_file_size_mb", kGrepMaxFileSizeDesc, false, 32.0)
                          .integer("context_lines", kGrepContextLinesDesc, false, 0)
                          .boolean("case_sensitive", kGrepCaseSensitiveDesc, false, true)
                          .number("timeout", kTimeoutDesc, false, 60.0)
                          .build();

    co_await toolAsync(
         ctx,
         ref,
        kNameGrep,
        kDepictGrep,
        grepSchema,
        [ref](FsPluginCtx&               c,
           std::string_view           args_json,
           std::string_view           tid,
           std::string_view           workDir,
           const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
            ArgReader args(args_json);
            auto      patterns = args.require<std::vector<std::string>>("file_patterns");
            if (!args.ok()) {
                co_return ToolResult::fail(args.errorMessage());
            }
            std::string workDirStr(workDir);
            std::string tidStr(tid);
            auto        token = cancel;
            auto        problem = co_await pathPermissionProblem(
                c,
                ref,
                PermissionScope::Read,
                kNameGrep,
                args_json,
                tidStr,
                patterns,
                "file_patterns"
            );
            if (!problem.empty()) {
                co_return ToolResult::fail(std::move(problem));
            }
            co_return co_await runWithPathPermissions(
                c,
                ref,
                tidStr,
                kNameGrep,
                args_json,
                [&args, &c, ref, token, tidStr, workDirStr](const PathFilterFn& filter) {
                    return fileGrepExecute(
                        args.raw(),
                        workDirStr,
                        [&c, ref, token, tidStr] {
                            return pluginxx_cancel_is_requested(token) != 0
                                   || c.sessionCanceled(ref.ptr(), tidStr);
                        },
                        filter
                    );
                }
            );
        },
        0,
        kReadOnlyFlags
    );

    // 7. Move
    auto moveSchema = (co_await schemaOfAsync(ctx, kNameMove))
                          .string("src", kMoveSrcDesc, /*required=*/true)
                          .string("dst", kMoveDstDesc, /*required=*/true)
                          .boolean("overwrite", kReplaceOverwriteDesc, false, false)
                          .build();

    co_await toolAsync(
         ctx,
         ref,
        kNameMove,
        kDepictMove,
        moveSchema,
        [ref](FsPluginCtx&               c,
           std::string_view           args_json,
           std::string_view           tid,
           std::string_view           workDir,
           const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
            ArgReader args(args_json);
            auto      src = args.require<std::string>("src");
            auto      dst = args.require<std::string>("dst");
            if (!args.ok()) {
                co_return ToolResult::fail(args.errorMessage());
            }
            std::string workDirStr(workDir);
            std::string tidStr(tid);
            // 源与目标一起查写权限: 未获批准的合并成一次询问
            auto problem = co_await pathPermissionProblem(
                c,
                ref,
                PermissionScope::Write,
                kNameMove,
                args_json,
                tidStr,
                {agentxx_fs_plugin::detail::wsAbs(workDirStr, src),
                 agentxx_fs_plugin::detail::wsAbs(workDirStr, dst)},
                "source or destination path"
            );
            if (!problem.empty()) {
                co_return ToolResult::fail(std::move(problem));
            }
            auto token = cancel;
            co_return co_await agentxx::plugin::offloadAsync(c, [&] {
                return fileMoveExecute(args.raw(), workDirStr, [&c, ref, token, tidStr] {
                    return pluginxx_cancel_is_requested(token) != 0
                           || c.sessionCanceled(ref.ptr(), tidStr);
                });
            });
        },
        0,
        kWriteFlags
    );

    // 8. Copy
    auto copySchema = (co_await schemaOfAsync(ctx, kNameCopy))
                          .string("src", kCopySrcDesc, /*required=*/true)
                          .string("dst", kCopyDstDesc, /*required=*/true)
                          .boolean("overwrite", kReplaceOverwriteDesc, false, false)
                          .build();

    co_await toolAsync(
         ctx,
         ref,
        kNameCopy,
        kDepictCopy,
        copySchema,
        [ref](FsPluginCtx&               c,
           std::string_view           args_json,
           std::string_view           tid,
           std::string_view           workDir,
           const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
            ArgReader args(args_json);
            auto      src = args.require<std::string>("src");
            auto      dst = args.require<std::string>("dst");
            if (!args.ok()) {
                co_return ToolResult::fail(args.errorMessage());
            }
            std::string workDirStr(workDir);
            std::string tidStr(tid);
            // 同 move: 源与目标一起查写权限
            auto problem = co_await pathPermissionProblem(
                c,
                ref,
                PermissionScope::Write,
                kNameCopy,
                args_json,
                tidStr,
                {agentxx_fs_plugin::detail::wsAbs(workDirStr, src),
                 agentxx_fs_plugin::detail::wsAbs(workDirStr, dst)},
                "source or destination path"
            );
            if (!problem.empty()) {
                co_return ToolResult::fail(std::move(problem));
            }
            auto token = cancel;
            co_return co_await agentxx::plugin::offloadAsync(c, [&] {
                return fileCopyExecute(args.raw(), workDirStr, [&c, ref, token, tidStr] {
                    return pluginxx_cancel_is_requested(token) != 0
                           || c.sessionCanceled(ref.ptr(), tidStr);
                });
            });
        },
        0,
        kWriteFlags
    );

    // 9. Remove
    auto removeSchema = (co_await schemaOfAsync(ctx, kNameRemove))
                            .string("path", kRemovePathDesc, /*required=*/true)
                            .boolean("recursive", kRemoveRecursiveDesc, false, false)
                            .build();

    co_await toolAsync(
         ctx,
         ref,
        kNameRemove,
        kDepictRemove,
        removeSchema,
        [ref](FsPluginCtx&               c,
           std::string_view           args_json,
           std::string_view           tid,
           std::string_view           workDir,
           const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
            ArgReader args(args_json);
            auto      path = args.require<std::string>("path");
            if (!args.ok()) {
                co_return ToolResult::fail(args.errorMessage());
            }
            std::string workDirStr(workDir);
            std::string tidStr(tid);
            auto        problem = co_await pathPermissionProblem(
                c,
                ref,
                PermissionScope::Write,
                kNameRemove,
                args_json,
                tidStr,
                {agentxx_fs_plugin::detail::wsAbs(workDirStr, path)},
                "path"
            );
            if (!problem.empty()) {
                co_return ToolResult::fail(std::move(problem));
            }
            co_return co_await agentxx::plugin::offloadAsync(c, [&] {
                return fileRemoveExecute(args.raw(), workDirStr, [&c, ref, cancel, tidStr] {
                    return pluginxx_cancel_is_requested(cancel) != 0
                           || c.sessionCanceled(ref.ptr(), tidStr);
                });
            });
        },
        0,
        kWriteFlags
    );

    co_return;
}

/// 进程级启动: 本插件没有自管线程/定时器/订阅, 工具注册全在挂载阶段做
static void    fsStart(FsPluginCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

static void fsStop(FsPluginCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 无自管线程/定时器; 注册记录由主程序在卸载时统一撤销。
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

/// 挂载: 把 9 个文件系统工具注册到本 agent 名下 (工具访问路径前自己查权限)
/// - 返回值是本次挂载的用户数据 (无 per-agent 状态, 返回 nullptr)
static void* fsMount(
    FsPluginCtx&                       ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    error
) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_filesystem mount: notify required");
        }
        return nullptr;
    }
    auto later = finishLater(notify);
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        later.failed("agentxx_filesystem mount: host has no pluginxx.tasks (spawn unavailable)");
        return later.provider();
    }
    const AgentRef agentRef(*spec);
    // 注册事务交给协程: 每个工具都是"提交 + co_await", 全部生效后再放行挂载
    ctx.spawn([later, agentRef](FsPluginCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await fsSetupAsync(c, agentRef);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    return later.provider();
}

/// 卸载: 无 per-agent 状态需要释放 (工具由主程序按记录撤销)
static void fsUnmount(
    FsPluginCtx&,
    void*                         userData,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    (void)userData;
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

AGENTXX_AGENT_PLUGIN_EXPORT(
    FsPluginCtx,
    "agentxx_filesystem",
    "1.0.0",
    "File system tools: list, read, write, edit, glob, grep",
    fsStart,
    fsStop,
    fsMount,
    fsUnmount
);

struct FsClientCtx : public ClientPluginBase {
    /// 工具行句柄: 生成函数的状态由它们持有, 活到实例卸载 (主程序按它调生成函数)
    std::vector<std::shared_ptr<ToolRow>> toolRows;
};

/// 折叠内容 = 参数里的路径 (参数还没到时为空, 界面走默认渲染)
static std::string fsPathSummary(const ToolRowInput& in) {
    ArgReader args(in.argsJson);
    return args.value("path", "");
}

/// client 侧注册事务 (start 的实际内容)。
///
/// 每个工具注册一份 `agentxx.client.tool` 声明项 + 一份内容:
/// - 显示名注册时定下, 首帧即可显示 (不再等生成函数)
/// - 折叠头是一行纯文本, **不带**分隔符 " · " (头行格式由界面统一拼接)
/// - 展开体只在用户展开该工具行时算 (如 Edit 的逐段差异)
static asio::awaitable<void> fsClientSetupAsync(FsClientCtx& ctx) {
    // 1. List
    ctx.toolRows.push_back(
        co_await clientRegisterToolRowAsync(ctx, kNameList, "List", {.summary = fsPathSummary})
    );

    // 2. Write
    ctx.toolRows.push_back(
        co_await clientRegisterToolRowAsync(ctx, kNameWrite, "Write", {.summary = fsPathSummary})
    );

    // 3. Read: 折叠内容 "[0, 100] /a.cpp" (行区间 + 路径)
    ctx.toolRows.push_back(co_await clientRegisterToolRowAsync(
        ctx,
        kNameRead,
        "Read",
        {.summary
         = [](const ToolRowInput& in) -> std::string {
               ArgReader   args(in.argsJson);
               std::string path = args.value("path", "");
               int64_t     off  = args.value("offset", -1);
               int64_t     lim  = args.value("limit", -1);
               std::string text;
               std::string rangeStr;
               if (off <= 0 && lim <= 0) {
               } else if (off <= 0) {
                   rangeStr = fmt::format("0, {}", lim);
               } else if (lim <= 0) {
                   rangeStr = fmt::format("{}, ~", off);
               } else {
                   rangeStr = fmt::format("{}, {}", off, off + lim);
               }
               if (!rangeStr.empty()) {
                   text = "[" + rangeStr + "]";
               }
               if (!path.empty()) {
                   if (!text.empty()) {
                       text += ' ';
                   }
                   text += path;
               }
               return text;
           }}
    ));

    // 4. Glob: 折叠内容 = 参数里的文件模式 (最多列 2 个)
    ctx.toolRows.push_back(co_await clientRegisterToolRowAsync(
        ctx,
        kNameGlob,
        "Glob",
        {.summary
         = [](const ToolRowInput& in) -> std::string {
               ArgReader   args(in.argsJson);
               auto        files = agentxx_fs_plugin::stringListArg(args.raw(), "file_patterns");
               std::string joined;
               const size_t n = std::min<size_t>(files.size(), 2);
               for (size_t i = 0; i < n; ++i) {
                   if (i > 0) {
                       joined += ", ";
                   }
                   joined += files[i];
               }
               if (files.size() > 2) {
                   joined += ", ...";
               }
               return joined;
           }}
    ));

    // 5. Grep: 折叠内容 "[\"pat\"] file_patterns"
    ctx.toolRows.push_back(co_await clientRegisterToolRowAsync(
        ctx,
        kNameGrep,
        "Grep",
        {.summary
         = [](const ToolRowInput& in) -> std::string {
               ArgReader args(in.argsJson);
               auto      textPats  = agentxx_fs_plugin::stringListArg(args.raw(), "text_patterns");
               auto      regexPats = agentxx_fs_plugin::stringListArg(args.raw(), "regex_patterns");
               auto      files     = agentxx_fs_plugin::stringListArg(args.raw(), "file_patterns");
               std::vector<std::string> shown;
               for (const auto& p : textPats) {
                   if (shown.size() >= 2) {
                       break;
                   }
                   shown.push_back(p);
               }
               for (const auto& p : regexPats) {
                   if (shown.size() >= 2) {
                       break;
                   }
                   shown.push_back(p);
               }
               const size_t totalPatterns = textPats.size() + regexPats.size();
               std::string  quoted;
               for (size_t i = 0; i < shown.size(); ++i) {
                   if (i > 0) {
                       quoted += ", ";
                   }
                   quoted += '"' + shown[i] + '"';
               }
               if (totalPatterns > 2) {
                   quoted += ", ...";
               }
               std::string filesStr;
               for (size_t i = 0; i < std::min<size_t>(files.size(), 2); ++i) {
                   if (i > 0) {
                       filesStr += ", ";
                   }
                   filesStr += files[i];
               }
               if (files.size() > 2) {
                   filesStr += ", ...";
               }
               return fmt::format("[{}] {}", quoted, filesStr);
           }}
    ));

    // 6. Edit
    // 展开体按替换段展开: 界面描述层的 `Diff` 组件只描述一段 `oldStr`/`newStr`,
    // 因此多段替换表达为**多个 Diff 组件项** —— 文件路径只在首段显示, 段与段之间
    // 用分隔线隔开 (渲染层无需改动: 每个 Diff 项各渲染一份逐行差异)
    //
    // 折叠内容: git 风格的 "+行 -行" 提示在前, 路径在后 (如 "[+3 -1] /home/user/a.cpp")
    // - 行数统计见 [diffStatTextOfSegments]: 各段各替换一处, 逐行 diff 求和
    //   (与展开体渲染的差异同源, 因此显示的行数就是展开后能看到的)
    ctx.toolRows.push_back(co_await clientRegisterToolRowAsync(
        ctx,
        kNameEdit,
        "Edit",
        {.summary
         = [](const ToolRowInput& in) -> std::string {
               ArgReader   args(in.argsJson);
               std::string path     = args.value("path", "");
               auto        segments = agentxx_fs_plugin::editSegmentsArg(args.raw());

               std::string text = agentxx_fs_plugin::diffStatTextOfSegments(segments);
               if (!path.empty()) {
                   if (!text.empty()) {
                       text += ' ';
                   }
                   text += path;
               }
               return text;
           },
         .body
         = [](const ToolRowInput& in, utilxx_base::Json& items) {
               ArgReader   args(in.argsJson);
               std::string path     = args.value("path", "");
               auto        segments = agentxx_fs_plugin::editSegmentsArg(args.raw());

               bool firstSegment = true;
               for (const auto& seg : segments) {
                   if (seg.oldStr.empty() && seg.newStr.empty()) {
                       continue;
                   }
                   if (!firstSegment) {
                       utilxx_base::Json divider;
                       divider["kind"] = "Divider";
                       items.push_back(std::move(divider));
                   }
                   utilxx_base::Json diffItem;
                   diffItem["kind"]   = "agentxx.Diff";
                   diffItem["path"]   = firstSegment ? std::string{path} : std::string{};
                   diffItem["oldStr"] = seg.oldStr;
                   diffItem["newStr"] = seg.newStr;
                   items.push_back(std::move(diffItem));
                   firstSegment = false;
               }
           }}
    ));

    // 7. Move
    ctx.toolRows.push_back(co_await clientRegisterToolRowAsync(
        ctx,
        kNameMove,
        "Move",
        {.summary
         = [](const ToolRowInput& in) -> std::string {
               ArgReader   args(in.argsJson);
               std::string src = args.value("src", "");
               std::string dst = args.value("dst", "");
               if (src.empty() && dst.empty()) {
                   return {};
               }
               return fmt::format("{} -> {}", src, dst);
           }}
    ));

    // 8. Copy
    ctx.toolRows.push_back(co_await clientRegisterToolRowAsync(
        ctx,
        kNameCopy,
        "Copy",
        {.summary
         = [](const ToolRowInput& in) -> std::string {
               ArgReader   args(in.argsJson);
               std::string src = args.value("src", "");
               std::string dst = args.value("dst", "");
               if (src.empty() && dst.empty()) {
                   return {};
               }
               return fmt::format("{} -> {}", src, dst);
           }}
    ));

    // 9. Remove
    ctx.toolRows.push_back(
        co_await clientRegisterToolRowAsync(ctx, kNameRemove, "Remove", {.summary = fsPathSummary})
    );

    co_return;
}

static void fsClientStart(FsClientCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString* error) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_filesystem client start: notify required");
        }
        return;
    }
    auto later = finishLater(notify);
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        later.failed(
            "agentxx_filesystem client start: host has no pluginxx.tasks (spawn unavailable)"
        );
        return;
    }
    // 注册事务交给协程: 声明项与内容都要等表调用
    ctx.spawn([later](FsClientCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await fsClientSetupAsync(c);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
}

static void fsClientStop(FsClientCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // UI 注册记录由主程序在 stop 后统一撤销。
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

AGENTXX_CLIENT_PLUGIN_EXPORT(
    FsClientCtx,
    "agentxx_filesystem",
    "1.0.0",
    "Filesystem specialized renderer",
    fsClientStart,
    fsClientStop
);
