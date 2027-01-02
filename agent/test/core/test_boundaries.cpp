#include "agentxx-test/core/test_boundaries.h"

#include "agentxx/plugin/client/client_plugin_manager.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/api/agentxx_ui_blocks.g.h"
#include "pluginxx/ui/gen/blocks.g.h"
#include "utilxx_base/string_util.h"
#include "utilxx_base/json.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_bd_passed = 0;
int g_bd_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_bd_passed
#define XX_TEST_FAILED g_bd_failed

namespace agentxx {
namespace test {

namespace fs = std::filesystem;

namespace {

/// 引用 (`#include`) 记录: 头名 + 行号, 用于失败时给出可定位信息
struct IncludeRef {
    std::string path;
    int         line = 0;
};

/// 发现的违规: 一段可直接打印的说明文本
using Violations = std::vector<std::string>;

/// 目录遍历时跳过的目录名
/// - build: 只跳过构建产物目录 (仓库根与 `agent/` 下的 build);
///   `docs/zh-cn/build` 一类放的是构建文档, 照常检查
/// - .git / .vscode: 版本库与编辑器配置
/// - third_party: 第三方依赖源码 (不属于本项目的边界约定对象)
bool isSkippedDir(const fs::path& p) {
    const auto name = p.filename().string();
    if (name == ".git" || name == ".vscode" || name == "third_party") {
        return true;
    }
    if (!name.empty() && name.front() == '.') {
        return true;
    }
    if (name != "build") {
        return false;
    }
    // build: 只有构建产物目录才跳过, 文档目录下的 build 不跳过
    const auto parent = p.parent_path().filename().string();
    return parent.empty() || parent == "agent";
}

/// 是否是需要检查的源文件后缀
bool isSourceFile(const fs::path& p) {
    const auto ext = p.extension().string();
    return ext == ".h" || ext == ".hpp" || ext == ".hxx" || ext == ".cpp" || ext == ".cc"
           || ext == ".cxx";
}

/// 递归收集目录下的源文件 (跳过 [isSkippedDir] 目录)
void collectSources(const fs::path& dir, std::vector<fs::path>& out) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return;
    }
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) {
            return;
        }
        if (entry.is_directory(ec)) {
            if (!isSkippedDir(entry.path())) {
                collectSources(entry.path(), out);
            }
        } else if (entry.is_regular_file(ec) && isSourceFile(entry.path())) {
            out.push_back(entry.path());
        }
    }
}

/// 读取文件中的 `#include` 指令 (支持 `#  include` 与两种括号)
std::vector<IncludeRef> readIncludes(const fs::path& file) {
    std::vector<IncludeRef> out;
    std::ifstream           ifs(file, std::ios::binary);
    if (!ifs) {
        return out;
    }
    static const std::regex kInclude{R"(^[ \t]*#[ \t]*include[ \t]+[<"]([^">]+)[">])"};
    std::string             line;
    int                     lineNo = 0;
    while (std::getline(ifs, line)) {
        ++lineNo;
        std::smatch m;
        if (std::regex_search(line, m, kInclude)) {
            out.push_back(IncludeRef{m[1].str(), lineNo});
        }
    }
    return out;
}

/// 读取整份文本 (失败返回空串)
std::string readTextFile(const fs::path& file) {
    std::ifstream ifs(file, std::ios::binary);
    if (!ifs) {
        return {};
    }
    return std::string{std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
}

std::string toGeneric(const fs::path& p) {
    return p.generic_string();
}

/// 截断违规列表, 只打印前若干条, 末尾附总数
/// - 边界破坏往往成片出现 (一次误加头文件会牵出多处引用), 全部打印会淹没测试输出
void reportViolations(std::string_view rule, const Violations& v, size_t maxPrint = 20) {
    XX_TEST_EXPECT_EQ(v.size(), size_t{0});
    if (v.empty()) {
        return;
    }
    TEST_FAIL << "[" << rule << "] " << v.size() << " violation(s):" << std::endl;
    for (size_t i = 0; i < std::min(v.size(), maxPrint); ++i) {
        std::cout << "    " << v[i] << std::endl;
    }
    if (v.size() > maxPrint) {
        std::cout << "    ... (" << (v.size() - maxPrint) << " more)" << std::endl;
    }
}

/// agent 源码根目录 (即 `agent/`, 内含 lib/client/plugins/test)
/// - 解析规则见 test_framework.h 的 [agentxx::test::sourceRootDir] (构建期宏优先,
///   `__FILE__` 只是回退 —— ccache 归一化会让它变成相对路径);
///   找不到时返回空路径 (测试跳过并给出提示, 不误报失败)
fs::path agentSourceRoot() {
    return agentxx::test::sourceRootDir();
}

// ---------------------------------------------------------------------------
// 规则实现
// ---------------------------------------------------------------------------

/// 规则 1: client 依赖边界 —— 不得引用 lib 私有实现, 且 `agentxx/*` 引用必须落在公开 include 根
void checkClientIncludes(const fs::path& root, Violations& v, size_t& scanned) {
    std::vector<fs::path> files;
    collectSources(root / "client" / "include", files);
    collectSources(root / "client" / "src", files);

    const auto libIncRoot    = root / "lib" / "include";
    const auto clientIncRoot = root / "client" / "include";

    for (const auto& f : files) {
        ++scanned;
        for (const auto& inc : readIncludes(f)) {
            const auto where
                = toGeneric(f.lexically_relative(root)) + ":" + std::to_string(inc.line);
            if (inc.path.find("lib/src") != std::string::npos
                || inc.path.find("lib\\src") != std::string::npos) {
                v.push_back(where + ": client 引用 lib 私有实现头 `" + inc.path + "`");
                continue;
            }
            if (inc.path.rfind("agentxx/", 0) == 0) {
                std::error_code ec;
                if (!fs::exists(libIncRoot / inc.path, ec)
                    && !fs::exists(clientIncRoot / inc.path, ec)) {
                    v.push_back(
                        where + ": 引用的公开头不存在 `" + inc.path
                        + "` (应在 agent/lib/include 或 agent/client/include 下)"
                    );
                }
            }
        }
    }
}

/// 规则 2: 插件依赖边界 —— 只引用 SDK 公开头与工具库公开头
///
/// 允许的主程序公开头 (插件 SDK 边界):
/// - `agentxx/plugin/api/*`: 插件 C ABI 头与主程序侧 kit (`plugin_kit.h` 两端共用, `agent_plugin_kit.h` / `client_plugin_kit.h` 按端)
/// - `agentxx/util/exception.h`: 异常分类与统一捕获 (插件错误上报依赖)
/// 其余 `agentxx/*` (agent / middlewares / nodes / tools / event / ui / protocol /
/// plugin 下的主程序内部头) 都属于主程序内部实现, 插件不得引用。
void checkPluginIncludes(const fs::path& root, Violations& v, size_t& scanned) {
    std::vector<fs::path> files;
    collectSources(root / "plugins", files);

    auto isAllowedHostHeader = [](std::string_view inc) {
        if (inc.rfind("agentxx/plugin/api/", 0) == 0) {
            return true;
        }
        return inc == "agentxx/util/exception.h";
    };

    for (const auto& f : files) {
        ++scanned;
        for (const auto& inc : readIncludes(f)) {
            const auto where
                = toGeneric(f.lexically_relative(root)) + ":" + std::to_string(inc.line);
            if (inc.path.find("lib/src") != std::string::npos
                || inc.path.find("lib\\src") != std::string::npos) {
                v.push_back(where + ": 插件引用 lib 私有实现头 `" + inc.path + "`");
                continue;
            }
            if (inc.path.rfind("agentxx/", 0) == 0 && !isAllowedHostHeader(inc.path)) {
                v.push_back(
                    where + ": 插件引用了 SDK 之外的主程序头 `" + inc.path
                    + "` (只允许 agentxx/plugin/api/* 与 agentxx/util/exception.h)"
                );
            }
        }
    }
}

/// 规则 3: lib 反向依赖 —— 不得依赖 client (含 `agentxx-client/*` 与 client 目录内路径)
void checkLibIncludes(const fs::path& root, Violations& v, size_t& scanned) {
    std::vector<fs::path> files;
    collectSources(root / "lib", files);

    for (const auto& f : files) {
        ++scanned;
        for (const auto& inc : readIncludes(f)) {
            const auto where
                = toGeneric(f.lexically_relative(root)) + ":" + std::to_string(inc.line);
            if (inc.path.rfind("agentxx-client/", 0) == 0
                || inc.path.find("client/include") != std::string::npos
                || inc.path.find("client\\include") != std::string::npos
                || inc.path.find("client/src/") != std::string::npos) {
                v.push_back(where + ": lib 依赖了 client 侧头文件 `" + inc.path + "`");
            }
        }
    }
}

/// lib 子模块之间允许的引用方向 (规则 18 的清单)
///
/// - [module]: 子模块名 (`agent/lib/include/agentxx/<名>/` 与 `agent/lib/src/<名>/`)
/// - [allows]: 允许引用的其它子模块, 空格分隔 (空 = 不引用任何其它子模块)
struct LibModuleRule {
    std::string_view module;
    std::string_view allows;
};

/// 清单按当前依赖写定, 用来挡住重构后反弹出来的反向引用
/// - 去掉某条边要同时改代码与这张表; 只改表不算
/// - `feature` / `tools` / `middlewares` / `nodes` / `plugin` 仍有指向 agent 的边
///   (要读 AgentContext / 配置开关), 其余方向都已收敛到"只依赖下面一层或并列"
/// - `middlewares` 也引用 `base`: 授权策略 (`base::AccessPolicy`) 同时出现在
///   事件结构与权限中间件里, `base` 是最底层的公共取值类型
/// - 新增子模块时要在这里登记, 否则规则直接报违规 (不静默放行)
constexpr LibModuleRule kLibModuleRules[] = {
    {"base",        ""                                                                     },
    {"verify",      ""                                                                     },
    {"ui_desc",     ""                                                                     },
    {"deps",        ""                                                                     },
    {"util",        "base"                                                                 },
    {"store",       ""                                                                     },
    {"event",       "base store util verify"                                              },
    {"feature",     "base event util"                                                      },
    {"tools",       "agent event middlewares plugin store util"                            },
    {"nodes",       "agent base event middlewares protocol tools ui_desc util verify"          },
    {"protocol",    "agent tools util"                                                     },
    {"middlewares", "agent base event feature nodes tools ui_desc util verify"               },
    {"plugin",      "agent event feature middlewares store tools util verify"              },
    {"control",     "agent base event plugin tools util"                                   },
    {"ffi",         "agent control plugin util"                                            },
    {"agent",       "base control event feature middlewares nodes plugin protocol store "
                    "tools ui_desc util verify"                                            },
};

/// 规则 18: lib 子模块之间的引用方向 —— 只允许 [kLibModuleRules] 表里的方向
///
/// - 模块按文件所在目录取: `include/agentxx/<模块>/...` 与 `src/<模块>/...`
///   (根下的单文件头如 `agentxx/version.h` 不属于任何模块, 不计)
/// - 只统计 `agentxx/<模块>/...` 形式的 include; 第三方头 (asio / neograph /
///   utilxx_base ...) 与本模块自己的头不算
/// - 两处都会报错: 表里没登记的模块, 以及表里没允许的方向
void checkLibModuleDirections(const fs::path& root, Violations& v, size_t& scanned) {
    auto ruleOf = [](std::string_view module) -> const LibModuleRule* {
        for (const auto& rule : kLibModuleRules) {
            if (rule.module == module) {
                return &rule;
            }
        }
        return nullptr;
    };
    auto allowsOf = [](const LibModuleRule& rule, std::string_view target) {
        std::string_view rest = rule.allows;
        while (!rest.empty()) {
            const auto space = rest.find(' ');
            const auto item  = rest.substr(0, space);
            if (item == target) {
                return true;
            }
            rest = (space == std::string_view::npos) ? std::string_view{}
                                                     : rest.substr(space + 1);
        }
        return false;
    };
    /// 取 include 路径里的子模块名; 不属于任何子模块时返回空
    auto moduleOfInclude = [](std::string_view inc) -> std::string_view {
        constexpr std::string_view kPrefix{"agentxx/"};
        if (inc.rfind(kPrefix, 0) != 0) {
            return {};
        }
        const auto rest  = inc.substr(kPrefix.size());
        const auto slash = rest.find('/');
        if (slash == std::string_view::npos) {
            return {};
        }
        return rest.substr(0, slash);
    };

    std::vector<fs::path> files;
    collectSources(root / "lib", files);

    for (const auto& f : files) {
        const auto rel = f.lexically_relative(root / "lib").generic_string();
        std::string module;
        if (rel.rfind("include/agentxx/", 0) == 0) {
            const auto rest  = rel.substr(std::string_view{"include/agentxx/"}.size());
            const auto slash = rest.find('/');
            if (slash != std::string::npos) {
                module = rest.substr(0, slash);
            }
        } else if (rel.rfind("src/", 0) == 0) {
            const auto rest  = rel.substr(std::string_view{"src/"}.size());
            const auto slash = rest.find('/');
            if (slash != std::string::npos) {
                module = rest.substr(0, slash);
            }
        }
        if (module.empty()) {
            continue; // 根下的单文件头 / 源文件, 不属于任何子模块
        }
        ++scanned;
        const auto* rule = ruleOf(module);
        if (rule == nullptr) {
            v.push_back(
                "lib/" + rel + ": 子模块 `" + module
                + "` 没有登记在 kLibModuleRules (新增子模块要在清单里写明它能依赖谁)"
            );
            continue;
        }
        for (const auto& inc : readIncludes(f)) {
            const auto target = moduleOfInclude(inc.path);
            if (target.empty() || target == module) {
                continue;
            }
            if (!allowsOf(*rule, target)) {
                v.push_back(
                    toGeneric(f.lexically_relative(root)) + ":" + std::to_string(inc.line)
                    + ": lib 子模块 `" + module + "` 引用了 `" + std::string{target}
                    + "` (允许的方向见 kLibModuleRules, 不要把反向依赖加回来)"
                );
            }
        }
    }
}

/// 规则 4: 插件导出白名单 —— 插件动态库导出仍是入口白名单 (构建配置侧)
/// - ELF: -fvisibility=hidden + version script (global 白名单 + `local: *`)
/// - Mach-O: -exported_symbols_list
/// - MSVC: 不自动导出 (CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS 必须保持关闭)
void checkPluginExportConfig(const fs::path& root, Violations& v) {
    const auto cmakeFile  = root / "plugins" / "CMakeLists.txt";
    const auto cmakeText  = readTextFile(cmakeFile);
    const auto cmakeWhere = toGeneric(cmakeFile.lexically_relative(root));
    if (cmakeText.empty()) {
        v.push_back(cmakeWhere + ": 无法读取插件构建配置");
        return;
    }
    for (const std::string_view token : {"local: *", "--version-script", "exported_symbols_list"}) {
        if (cmakeText.find(token) == std::string::npos) {
            v.push_back(
                cmakeWhere + ": 缺少导出白名单配置 `" + std::string{token}
                + "` (插件只应导出 agentxx_plugin_{agent,client}_* 入口)"
            );
        }
    }
    static const std::regex kExportAll{R"(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS[ \t\r\n]+ON)"};
    if (std::regex_search(cmakeText, kExportAll)) {
        v.push_back(cmakeWhere + ": CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS 被打开 (会导出插件全部符号)");
    }
}

/// 规则 5: 插件源码导出属性 —— 不得手写平台导出属性 (必须经 SDK 的 PLUGINXX_EXPORT / AGENTXX_PLUGIN_*_EXPORT)
void checkPluginRawExport(const fs::path& root, Violations& v, size_t& scanned) {
    std::vector<fs::path> files;
    collectSources(root / "plugins", files);
    static const std::regex kRawExport{
        R"(__declspec[ \t]*\([ \t]*dllexport[ \t]*\)|__attribute__[ \t]*\(\([ \t]*visibility[ \t]*\([ \t]*"default")"
    };
    for (const auto& f : files) {
        ++scanned;
        const auto text = readTextFile(f);
        if (text.empty()) {
            continue;
        }
        const auto       where = toGeneric(f.lexically_relative(root));
        std::string_view rest{text};
        int              lineNo = 0;
        size_t           pos    = 0;
        while (pos <= rest.size()) {
            const auto nl   = rest.find('\n', pos);
            const auto end  = (nl == std::string_view::npos) ? rest.size() : nl;
            const auto line = rest.substr(pos, end - pos);
            ++lineNo;
            if (std::regex_search(line.begin(), line.end(), kRawExport)) {
                v.push_back(
                    where + ":" + std::to_string(lineNo)
                    + ": 手写导出属性 (应使用 PLUGINXX_EXPORT 或 AGENTXX_PLUGIN_*_EXPORT 宏)"
                );
            }
            if (nl == std::string_view::npos) {
                break;
            }
            pos = nl + 1;
        }
    }
}

/// 规则 6: 渲染层依赖边界 —— 组件渲染层只依赖"描述 + 渲染上下文"
/// - 渲染层 ([UiRenderCtx] / [renderItems] / 命中) 不得直接依赖连接、会话、
///   端点或插件管理器实现: 数据来源与连接状态由调用方准备后传入
/// - 只检查**直接** `#include` (间接引用由各自模块的规则约束: 插件管理器类型
///   经共享的 UI 注册表快照头引入, 属于允许的只读快照依赖)
/// - 文件缺失即失败: 改名/搬移后必须同步更新本规则, 不允许静默跳过
void checkRenderLayerIncludes(const fs::path& root, Violations& v) {
    const std::vector<fs::path> files{
        root / "client" / "include" / "agentxx-client" / "io" / "tui" / "ui_components.h",
        root / "client" / "src" / "io" / "tui" / "ui_components.cpp",
        root / "client" / "include" / "agentxx-client" / "io" / "tui" / "framework" / "ui_hit.h",
    };
    static const std::string_view kForbidden[] = {
        "agentxx-client/io/tui/agent_tui.h", // TUI 端点 (连接/会话状态/事件循环)
        "agentxx-client/io/tui/components/", // 具体界面部件 (持有会话镜像与端点)
        "agentxx/plugin/client/client_plugin_manager.h", // 插件管理器实现 (加载/生命周期)
        "agentxx/agent/io/",                      // 端点 / transport / wire
        "agentxx/agent/session",                  // 会话与持久化
        "agentxx/agent/agent_host.h",             // 主程序与子代理派生
        "utilxx/http_client.h",                   // 网络
        "utilxx/ws_client.h",                     // 网络
    };
    for (const auto& f : files) {
        std::error_code ec;
        if (!fs::is_regular_file(f, ec)) {
            v.push_back(
                "渲染层文件缺失: " + toGeneric(f.lexically_relative(root))
                + " (改名后需同步更新 boundaries 的渲染层规则)"
            );
            continue;
        }
        for (const auto& inc : readIncludes(f)) {
            const auto where
                = toGeneric(f.lexically_relative(root)) + ":" + std::to_string(inc.line);
            for (const auto& bad : kForbidden) {
                if (inc.path.rfind(bad, 0) == 0) {
                    v.push_back(
                        where + ": 渲染层依赖了 `" + inc.path + "` (只允许描述与渲染上下文)"
                    );
                }
            }
        }
    }
}

/// 规则 11: UI 组件名 —— 客户端声明的组件名与描述层组件表一致
///
/// 背景: 客户端只声明自己真的能画的组件 (能力段), 声明错名字的后果是三层
/// 静默失效 —— `adapt()` 认为客户端不支持该组件而提前降级, 渲染器里那条分支
/// 永远走不到, 插件按能力表以为可以拿到富组件。因此这里把"声明"与"描述层
/// 组件表"绑成一条检查规则:
///   - 客户端能力数组 (`kTuiBlockNames`) 里每个名字都必须能在组件表里找到
///     (同大小写; 拼错 / 自造名字立即失败); 客户端专属块 `agentxx.*` 按生成的
///     客户端块表认;
///   - 组件表里 `BlockLevel::Core` 的组件必须全部声明 (核心组件不支持等于
///     大面积降级, 属于实现缺口而不是取舍);
///   - 数组内不得有重复名字 (重复会让能力段 JSON 出现重复项)。
///
/// 只解析源码文本, 不依赖客户端是否参与本次构建 (避免关掉 client 后规则静默失效);
/// 文件或数组缺失即失败, 改名后必须同步更新本规则。
void checkTuiBlockNames(const fs::path& root, Violations& v) {
    const auto file  = root / "client" / "src" / "io" / "tui" / "ui_components.cpp";
    const auto text  = readTextFile(file);
    const auto where = toGeneric(file.lexically_relative(root));
    if (text.empty()) {
        v.push_back(where + ": 无法读取客户端组件能力表");
        return;
    }
    const auto keyPos = text.find("kTuiBlockNames");
    if (keyPos == std::string::npos) {
        v.push_back(where + ": 未找到 `kTuiBlockNames` (客户端能力表的唯一来源)");
        return;
    }
    const auto braceBegin = text.find('{', keyPos);
    const auto braceEnd
        = (braceBegin == std::string::npos) ? std::string::npos : text.find("};", braceBegin);
    if (braceBegin == std::string::npos || braceEnd == std::string::npos) {
        v.push_back(where + ": `kTuiBlockNames` 初始化列表无法解析 (改写后需同步本规则)");
        return;
    }
    static const std::regex  kQuoted{R"re("([A-Za-z0-9_.]+)")re"};
    std::vector<std::string> declared;
    const auto               body = text.substr(braceBegin, braceEnd - braceBegin);
    for (auto it = std::sregex_iterator(body.begin(), body.end(), kQuoted);
         it != std::sregex_iterator();
         ++it) {
        declared.push_back((*it)[1].str());
    }
    if (declared.empty()) {
        v.push_back(where + ": `kTuiBlockNames` 为空 (客户端必须至少支持 Text)");
        return;
    }

    const auto inTable = [](std::string_view name) {
        for (size_t i = 0; i < pluginxx::ui::gen::kBlockCount; ++i) {
            if (pluginxx::ui::gen::kBlockTable[i].kind == name) {
                return true;
            }
        }
        // 客户端专属块 `agentxx.Diff` 这类不在基础表里，在生成的客户端块表里
        for (size_t i = 0; i < agentxx::ui::blocks::kClientBlockCount; ++i) {
            if (agentxx::ui::blocks::kClientBlocks[i].kind == name) {
                return true;
            }
        }
        return false;
    };
    const auto isDeclared = [&declared](std::string_view name) {
        return std::find(declared.begin(), declared.end(), name) != declared.end();
    };

    // ① 声明即存在: 拼错 / 自造名字
    for (const auto& name : declared) {
        if (!inTable(name)) {
            v.push_back(
                where + ": 声明的组件 `" + name + "` 不在描述层组件表里 (名字拼写或已改名?)"
            );
        }
    }
    // ② 不得重复
    {
        auto sorted = declared;
        std::sort(sorted.begin(), sorted.end());
        for (auto it = std::adjacent_find(sorted.begin(), sorted.end()); it != sorted.end();
             it      = std::adjacent_find(it + 1, sorted.end())) {
            v.push_back(where + ": 组件 `" + *it + "` 在能力表里重复出现");
        }
    }
    // ③ 核心组件必须全部声明
    for (size_t i = 0; i < pluginxx::ui::gen::kBlockCount; ++i) {
        const auto& meta = pluginxx::ui::gen::kBlockTable[i];
        if (meta.level == pluginxx::ui::BlockLevel::Core && !isDeclared(meta.kind)) {
            v.push_back(
                std::string{where} + ": 核心组件 `" + std::string{meta.kind}
                + "` 未在客户端能力表里声明 (核心组件不支持 = 大面积降级)"
            );
        }
    }
}

/// 规则 8: 接口表名集合
///
/// 数量常量 (`kInterfaceTableCount`) 只能发现"少了一张表", 发现不了"名字写错"或
/// "换了名字": 插件按 IID 查询, 名字错一个字就是查询失败。因此这里从主程序的表 IID
/// 头文件里读出各组接口表的**名字**并校验:
///   - 通用表 (`agentxx.*`, 主程序定义在 `agentxx_table_ids.h`): 数量 + 唯一 + 前缀;
///   - 共享表 (`agentxx.*`, 主程序定义在 `agentxx_shared_table_ids.h`): 数量 + 唯一 + 前缀;
///   - agent 业务表 (`agentxx.agent.*`): 数量 + 唯一 + 前缀;
///   - client 侧表 (`agentxx.client.*`): 数量 + 唯一 + 前缀;
/// 同时要求 17 张 agent/client 业务表名都写进 `docs/zh-cn/design/plugins.md`
/// (文档漏写新表等于插件作者查不到 IID)。共享的声明式界面表 (`agentxx.client.ui_content`)
/// 的 IID 也在 `agentxx_shared_table_ids.h`。
///
/// 数量约定: 9 张通用表 + 11 张 agent 业务表 = 20 (与 `PluginManager::kInterfaceTableCount`
/// 一致); 6 张 client 自有表 (ui / session / wire / self / timer / keybind)。
/// 声明式界面 (`agentxx.client.ui_content`) 用共享库的 `PluginxxUiInterface`，在数量常量里单算一张。
void checkInterfaceTableNames(const fs::path& root, Violations& v) {
    const auto genericHeader
        = root / "lib" / "include" / "agentxx" / "plugin" / "api" / "agentxx_table_ids.h";
    const auto sharedHeader
        = root / "lib" / "include" / "agentxx" / "plugin" / "api" / "agentxx_shared_table_ids.h";
    const auto agentHeader
        = root / "lib" / "include" / "agentxx" / "plugin" / "api" / "plugin_api.h";
    const auto clientHeader
        = root / "lib" / "include" / "agentxx" / "plugin" / "api" / "client_plugin_api.h";

    struct Group {
        const fs::path* file;
        const char* macro; ///< 宏名前缀 (含 `_VERSION` 的变体不会匹配到引号, 天然排除)
        size_t      expect;
        const char* prefix; ///< IID 值前缀 (点分: `agentxx.` / `agentxx.agent.` / `agentxx.client.`)
        bool        documented; ///< 是否要求写进 plugins.md
    };

    // 接口表 IID 一律点分, 由主程序定义: 通用表 `agentxx.<表名>`, 业务表带上端前缀
    const Group groups[] = {
        {&genericHeader, "AGENTXX_INTERFACE_",             9,  "agentxx.",        false},
        {&sharedHeader,  "AGENTXX_INTERFACE_",             3,  "agentxx.",        false},
        {&agentHeader,   "AGENTXX_PLUGIN_INTERFACE_AGENT_", 11, "agentxx.agent.",  true},
        {&clientHeader,  "AGENTXX_INTERFACE_CLIENT_",       6,  "agentxx.client.", true},
    };

    std::vector<std::string> documentedNames;
    for (const auto& group : groups) {
        const auto text  = readTextFile(*group.file);
        const auto where = toGeneric(group.file->lexically_relative(root));
        if (text.empty()) {
            v.push_back(where + ": 无法读取接口表声明头 (接口表名检查依赖它)");
            continue;
        }
        // IID 只写字面量字符串: `#define X_INTERFACE_A "agentxx.a"`
        const std::regex literalPattern{
            std::string{R"re(^[ \t]*#[ \t]*define[ \t]+)re"} + group.macro
            + R"re([A-Z0-9_]+[ \t]+"([^"]+)")re"
        };
        std::vector<std::string> names;
        std::string_view         rest{text};
        size_t                   pos = 0;
        while (pos <= rest.size()) {
            const auto  nl  = rest.find('\n', pos);
            const auto  end = (nl == std::string_view::npos) ? rest.size() : nl;
            std::smatch m;
            const auto  line = std::string{rest.substr(pos, end - pos)};
            if (std::regex_search(line, m, literalPattern)) {
                names.push_back(m[1].str());
            }
            if (nl == std::string_view::npos) {
                break;
            }
            pos = nl + 1;
        }
        if (names.size() != group.expect) {
            v.push_back(
                where + ": 接口表数量为 " + std::to_string(names.size()) + ", 期望 "
                + std::to_string(group.expect) + " (增删接口表时同步 kInterfaceTableCount 与本规则)"
            );
        }
        auto sorted = names;
        std::sort(sorted.begin(), sorted.end());
        for (auto it = std::adjacent_find(sorted.begin(), sorted.end()); it != sorted.end();
             it      = std::adjacent_find(it + 1, sorted.end())) {
            v.push_back(where + ": 接口表名重复 `" + *it + "`");
        }
        for (const auto& name : names) {
            if (name.rfind(group.prefix, 0) != 0) {
                v.push_back(where + ": 接口表名 `" + name + "` 前缀不是 `" + group.prefix + "`");
            }
            if (group.documented) {
                documentedNames.push_back(name);
            }
        }
    }

    const auto pluginsMd = root.parent_path() / "docs" / "zh-cn" / "design" / "plugins.md";
    const auto docText   = readTextFile(pluginsMd);
    if (docText.empty()) {
        v.push_back("缺少文档 `docs/zh-cn/design/plugins.md` (接口表名校验依赖它)");
        return;
    }
    for (const auto& name : documentedNames) {
        if (docText.find(name) == std::string::npos) {
            v.push_back("plugins.md 未列出接口表 `" + name + "` (插件作者查不到该 IID)");
        }
    }
}

/// 规则 9: 接口表四件套齐全
///
/// 每张接口表必须同时具备四项, 缺一不可 (新增表同样):
/// - **IID** (`X_INTERFACE_<名>`): `query_interface` 的键, 由主程序定义, 一律点分
///   (通用表在 `agentxx_table_ids.h`, 业务表与表结构体写在同一个头里);
/// - **`struct_size`** 字段: 主程序加载时填 `sizeof(表)`;
/// - **`version`** 字段 + `X_VERSION`: 语义档位;
/// - **`X_MIN_VERSION`**: 本头能配合工作的最低表版本;
/// - **`X_BASELINE_SIZE`**: 所有提供本表的主程序都应具备的字节数。
///
/// 通用表的布局 (结构体 / 版本号 / 基线) 在插件框架的 `pluginxx/api/tables.h`,
/// IID 在主程序的 `agentxx_table_ids.h`; 业务表的布局与 IID 在同一个头里。
///
/// 还检查:
/// - 三个常量都写在这张表声明之前 (声明顺序即"邻近"), 且 `sizeof(表名)` 指回同一张表;
/// - `MIN_VERSION <= VERSION`;
/// - 每张表在 `plugin_interface_meta.h` / `pluginxx/api/interface_meta.h` 里恰有一条
///   `InterfaceMeta` 特化 (漏加特化不会编译失败, 只会让该表退化为"必须完整", 因此必须查)。
///
/// 数量: 通用 9 + agent 业务 11 + client 业务 6 = 26 张。
void checkInterfaceTableQuadruple(const fs::path& root, Violations& v) {
    struct Group {
        const fs::path* layoutFile;  ///< 表结构体、版本号与基线所在头
        const char*     layoutMacro; ///< 布局宏前缀 (不含尾随 `_<名>`)
        const fs::path* iidFile;     ///< IID 宏所在头 (通用表与布局不在同一个文件)
        const char*     iidMacro;    ///< IID 宏前缀 (不含尾随 `_<名>`)
        const char*     label;
        size_t          expect;
    };

    const fs::path genericLayout
        = root / "third_party" / "cxx_pluginxx" / "include" / "pluginxx" / "api" / "tables.h";
    const fs::path genericIds
        = root / "lib" / "include" / "agentxx" / "plugin" / "api" / "agentxx_table_ids.h";
    const fs::path genericMeta
        = root / "third_party" / "cxx_pluginxx" / "include" / "pluginxx" / "api" / "interface_meta.h";
    const fs::path agentHeader
        = root / "lib" / "include" / "agentxx" / "plugin" / "api" / "plugin_api.h";
    const fs::path clientHeader
        = root / "lib" / "include" / "agentxx" / "plugin" / "api" / "client_plugin_api.h";
    const fs::path agentMeta
        = root / "lib" / "include" / "agentxx" / "plugin" / "api" / "plugin_interface_meta.h";

    const Group groups[] = {
        {&genericLayout, "PLUGINXX_INTERFACE_",             &genericIds,  "AGENTXX_INTERFACE_",              "通用",        9 },
        {&agentHeader,   "AGENTXX_PLUGIN_INTERFACE_AGENT_", &agentHeader, "AGENTXX_PLUGIN_INTERFACE_AGENT_", "agent 业务",  11},
        {&clientHeader,  "AGENTXX_INTERFACE_CLIENT_",       &clientHeader,"AGENTXX_INTERFACE_CLIENT_",       "client 业务", 6 },
    };

    size_t                tableTotal = 0;
    std::vector<fs::path> metaFiles{genericMeta, agentMeta};
    /// 本清单里的全部表结构体名 (传给特化检查, 只数这些表)
    std::vector<std::string> allTables;
    for (const auto& group : groups) {
        const auto text  = readTextFile(*group.layoutFile);
        const auto where = toGeneric(group.layoutFile->lexically_relative(root));
        if (text.empty()) {
            v.push_back(where + ": 无法读取接口表声明头 (四件套检查依赖它)");
            continue;
        }
        const auto iidFileSame = group.iidFile == group.layoutFile;
        const auto iidText     = iidFileSame ? text : readTextFile(*group.iidFile);
        const auto iidWhere    = toGeneric(group.iidFile->lexically_relative(root));
        if (iidText.empty() && !iidFileSame) {
            v.push_back(iidWhere + ": 无法读取接口表 IID 头 (四件套检查依赖它)");
            continue;
        }
        // 表结构体名 (typedef struct XxxInterface { ... } XxxInterface;)
        const std::regex tableRe{R"re(typedef[ \t]+struct[ \t]+(\w+Interface)[ \t]*\{)re"};
        // 一行一条 `#define`: 版本 / 基线(sizeof) 两种形态用同一条正则拆开,
        // 避免 `X_MIN_VERSION` 被 `X_VERSION` 的写法重复匹配
        const std::regex defineRe{
            std::string{R"re(^[ \t]*#[ \t]*define[ \t]+)re"} + group.layoutMacro
            + R"re((\w+)[ \t]+(.+)[ \t]*$)re"
        };
        // IID 只写字面量字符串: `#define X_INTERFACE_A "agentxx.a"`
        const std::regex iidRe{
            std::string{R"re(^[ \t]*#[ \t]*define[ \t]+)re"} + group.iidMacro
            + R"re([A-Z0-9_]+[ \t]+"([^"]+)")re"
        };

        std::vector<std::string> tables;
        {
            std::string_view rest{text};
            size_t           pos = 0;
            while (true) {
                std::smatch m;
                const auto  sub = std::string{rest.substr(pos)};
                if (!std::regex_search(sub, m, tableRe)) {
                    break;
                }
                tables.push_back(m[1].str());
                pos += static_cast<size_t>(m.position(1) + m[1].length());
            }
        }
        std::vector<std::string> iids;
        {
            std::string_view rest{iidText};
            size_t           pos = 0;
            while (pos <= rest.size()) {
                const auto  nl  = rest.find('\n', pos);
                const auto  end = (nl == std::string_view::npos) ? rest.size() : nl;
                std::smatch m;
                const auto  line = std::string{rest.substr(pos, end - pos)};
                if (std::regex_search(line, m, iidRe)) {
                    iids.push_back(m[1].str());
                }
                if (nl == std::string_view::npos) {
                    break;
                }
                pos = nl + 1;
            }
        }
        std::vector<std::string> versions;
        std::vector<std::string> minVersions;
        std::vector<std::string> baselines;
        {
            std::string_view rest{text};
            size_t           pos = 0;
            while (pos <= rest.size()) {
                const auto nl  = rest.find('\n', pos);
                const auto end = (nl == std::string_view::npos) ? rest.size() : nl;
                // 一条 `#define` 允许用反斜杠折成多行: 先拼回一行再解析
                std::string line{rest.substr(pos, end - pos)};
                size_t      nextPos = (nl == std::string_view::npos) ? rest.size() : nl + 1;
                const auto  trimEnd = [](std::string& s) {
                    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
                        s.pop_back();
                    }
                };
                trimEnd(line);
                while (!line.empty() && line.back() == '\\' && nextPos < rest.size()) {
                    line.pop_back();
                    trimEnd(line);
                    const auto nl2  = rest.find('\n', nextPos);
                    const auto end2 = (nl2 == std::string_view::npos) ? rest.size() : nl2;
                    std::string part{rest.substr(nextPos, end2 - nextPos)};
                    trimEnd(part);
                    line += " ";
                    line += part;
                    nextPos = (nl2 == std::string_view::npos) ? rest.size() : nl2 + 1;
                }
                std::smatch m;
                if (std::regex_search(line, m, defineRe) && m.size() > 2) {
                    const std::string name = m[1].str();
                    const std::string body = m[2].str();
                    if (body.empty()) {
                        // 空体宏不参与四件套检查
                    } else if (name.ends_with("_BASELINE_SIZE")) {
                        // 两种合法写法, 都是编译器算的:
                        // - `sizeof(表名)`: 本代表就是完整布局
                        // - `offsetof(表名, 第一个追加成员)`: 表尾追加过成员, 基线停在
                        //   追加前的位置 (老主程序/老插件按基线判整表可用)
                        static const std::regex kSizeof{R"re(sizeof[ \t]*\([ \t]*(\w+)[ \t]*\))re"};
                        static const std::regex kOffsetof{
                            R"re(offsetof[ \t]*\([ \t]*(\w+)[ \t]*,[ \t]*(\w+)[ \t]*\))re"
                        };
                        std::smatch sm;
                        if (std::regex_search(body, sm, kSizeof) && sm.size() > 1) {
                            baselines.push_back(sm[1].str());
                        } else if (std::regex_search(body, sm, kOffsetof) && sm.size() > 2) {
                            baselines.push_back(sm[1].str());
                        } else {
                            v.push_back(
                                where + ": `" + name
                                + "` 既不是 `sizeof(表名)` 也不是 "
                                  "`offsetof(表名, 第一个追加成员)` 形态 (基线必须由编译器算)"
                            );
                        }
                    } else if (name.ends_with("_MIN_VERSION")) {
                        minVersions.push_back(body);
                    } else if (name.ends_with("_VERSION")) {
                        versions.push_back(body);
                    }
                }
                if (nextPos >= rest.size()) {
                    break;
                }
                pos = nextPos;
            }
        }

        if (tables.size() != group.expect) {
            v.push_back(
                where + ": " + group.label + "接口表结构体数量为 " + std::to_string(tables.size())
                + ", 期望 " + std::to_string(group.expect)
            );
        }
        if (iids.size() != tables.size()) {
            v.push_back(
                iidWhere + ": " + group.label + "接口表 IID 宏数量为 " + std::to_string(iids.size())
                + ", 表数量为 " + std::to_string(tables.size()) + " (每张表都要有 IID 宏)"
            );
        }
        if (versions.size() != tables.size()) {
            v.push_back(
                where + ": " + group.label + "接口表 X_VERSION 宏数量为 "
                + std::to_string(versions.size()) + ", 表数量为 " + std::to_string(tables.size())
            );
        }
        if (minVersions.size() != tables.size()) {
            v.push_back(
                where + ": " + group.label + "接口表 X_MIN_VERSION 宏数量为 "
                + std::to_string(minVersions.size()) + ", 表数量为 " + std::to_string(tables.size())
                + " (每张表都要有最低兼容版本)"
            );
        }
        if (baselines.size() != tables.size()) {
            v.push_back(
                where + ": " + group.label + "接口表 X_BASELINE_SIZE 宏数量为 "
                + std::to_string(baselines.size()) + ", 表数量为 " + std::to_string(tables.size())
            );
        }
        allTables.insert(allTables.end(), tables.begin(), tables.end());
        // 基线的 sizeof 必须指回本组的某张表 (写错表名 = 判定用错尺寸)
        for (const auto& target : baselines) {
            if (std::find(tables.begin(), tables.end(), target) == tables.end()) {
                v.push_back(
                    where + ": BASELINE_SIZE 指向 `sizeof(" + target
                    + ")`, 它不是本组的接口表结构体"
                );
            }
        }
        // MIN_VERSION <= VERSION (按行序配对: 两组宏数量相同才逐项比对)
        if (versions.size() == minVersions.size()) {
            for (size_t i = 0; i < versions.size(); ++i) {
                if (std::stoi(minVersions[i]) > std::stoi(versions[i])) {
                    v.push_back(
                        where + ": 第 " + std::to_string(i + 1) + " 张表的 MIN_VERSION("
                        + minVersions[i] + ") 大于 VERSION(" + versions[i] + ")"
                    );
                }
            }
        }
        tableTotal += tables.size();
    }

    // 每张表恰一条 InterfaceMeta 特化 (漏加特化不会编译失败, 只会让该表退化为"必须完整")
    // - 只数本清单里的表: cxx_pluginxx 的 interface_meta.h 里还带着 kind / net / ui 与
    //   核心 vtable 的特化, 那几张表不在本清单 (通用表只算 tables.h 里的 9 张),
    //   它们的布局由该库自己的测试负责
    std::map<std::string, size_t> metaCounts;
    for (const auto& file : metaFiles) {
        const auto text = readTextFile(file);
        if (text.empty()) {
            v.push_back(toGeneric(file.lexically_relative(root)) + ": 无法读取 InterfaceMeta 特化头");
            continue;
        }
        static const std::regex kSpecialize{
            R"re(struct[ \t]+InterfaceMeta[ \t]*<[ \t]*(\w+)[ \t]*>)re"
        };
        for (auto it = std::sregex_iterator(text.begin(), text.end(), kSpecialize);
             it != std::sregex_iterator();
             ++it) {
            ++metaCounts[(*it)[1].str()];
        }
    }
    for (const auto& name : allTables) {
        const auto it    = metaCounts.find(name);
        const auto count = it == metaCounts.end() ? size_t{0} : it->second;
        if (count != 1) {
            v.push_back(
                "接口表 `" + name + "` 的 InterfaceMeta 特化有 " + std::to_string(count)
                + " 条 (必须恰 1 条, 否则这张表退化为必须完整)"
            );
        }
    }
    if (tableTotal != 26) {
        v.push_back(
            "接口表合计为 " + std::to_string(tableTotal)
            + ", 期望 26 (通用 9 + agent 11 + client 6)"
        );
    }
}

/// 规则 10: 接口表成员顺序清单
///
/// 重排成员、改成员签名、删除成员都**可能不改变结构体大小** —— 版本号与
/// `struct_size` 都拦不住, 旧调用方会静默调到隔壁函数。唯一可行的防线是把"成员顺序"
/// 冻结成清单: 这里从三个表头按声明顺序抽出每张表的顶层函数指针成员, 与下方期望清单
/// 逐项比对。
///
/// 追加成员时同步更新本清单 (在期望顺序末尾加一项), 同时 `X_VERSION` +1、
/// `X_BASELINE_SIZE` 保持不变、调用点改用 `interfaceHas`。
void checkInterfaceTableLayout(const fs::path& root, Violations& v) {
    struct TableLayout {
        const char* table;   ///< 表结构体名
        const char* members; ///< 顶层函数指针成员, 按声明顺序以 `|` 分隔
    };

    // 清单由表头按声明顺序生成 (生成脚本见 resource/history/plugin-version/work.md)
    static const TableLayout kExpected[] = {
        {"AgentxxClientKeybindInterface",     "register_keybind|unregister_keybind|list_keybinds"                                                                                                                                                                                                                                                                                 },
        {"AgentxxClientSelfInterface",
         "get_own_info|get_plugin_args|get_plugin_config_path|get_language|set_language"                                                                                                                                                                                                                                                                                      },
        {"AgentxxClientSessionInterface",     "get_client_state|send_user_input|request_cancel"                                                                                                                                                                                                                                                                                   },
        {"AgentxxClientTimerInterface",       "set_timer|cancel_timer|is_visible"                                                                                                                                                                                                                                                                                                 },
        {"AgentxxClientUiInterface",
         "register_command|unregister_command|show_toast|update_tool_decor|bind_action_handler|unbind_action_handler|open_overlay|close_overlay"
        },
        {"AgentxxClientWireInterface",        "send_plugin_data"                                                                                                                                                                                                                                                                                                                  },
        {"AgentxxPluginAgentTypeInterface",  "register_agent_type|unregister_agent_type"                                                                                                                                                                                                                                                                                          },
        {"AgentxxPluginControlInterface",     "register_command|unregister_command|call_command"                                                                                                                                                                                                                                                                    },
        {"AgentxxPluginGraphInterface",
         "register_node_type|unregister_node_type|get_graph_json|get_graph_name|set_graph_json"                                                                                                                                                                                                                                                                               },
        {"AgentxxPluginModelInterface",       "get_config"                                                                                                                                                                                                                                                                                                                        },
        {"AgentxxPluginMountInterface",       "list|get"                                                                                                                                                                                                                                                                                                                          },
        {"AgentxxPluginRuntimeInterface",
         "mount_root|unmount_root|open_channel|close_channel|send_input|cancel|select_model|respond_interrupt|get_channel_state|get_context_messages|list_runtime|register_trigger|unregister_trigger|emit_event|register_timer|unregister_timer|submit_async_work|cancel_async_work|get_async_work|list_async_work"
        },
        {"AgentxxPluginPermissionInterface",
         "check_paths|ask_paths"                                                                                                                                                                                                                                                                                                                                           },
        {"AgentxxPluginPromptInterface",      "get_prompt|set_prompt|get_tool_prompt"                                                                                                                                                                                                                                                                                              },
        {"AgentxxPluginResourcesInterface",
         "register_skill_dir|unregister_skill_dir|register_memory_file|unregister_memory_file|register_mcp_server|unregister_mcp_server|get_own_resources"
        },
        {"AgentxxPluginSessionInterface",     "get_share_store|add_share_store|get_session_work_dir|is_canceled|get_view_messages|count_view_messages|set_view_messages|append_view_messages|update_view_messages|get_llm_messages|count_llm_messages|set_llm_messages|append_llm_messages|update_llm_messages|get_session_temp_dir|list_sessions|focus_session|unfocus_session|submit_input|cancel_session|query_session|run_agent_session" },
        {"AgentxxPluginToolsInterface",       "register_tool|unregister_tool|call_tool"                                                                                                                                                                                                                                                                           },
        {"PluginxxCancelInterface",           "op_cancel"                                                                                                                                                                                                                                                                                              },
        {"PluginxxCapabilitiesInterface",
         "register_capability|unregister_capability|invoke_capability|capability_info|list_capabilities|unregister_capability_ex"
        },
        {"PluginxxConfigInterface",
         "get_config|get_plugin_args|get_plugin_config_path|get_language|set_language"
        },
        {"PluginxxBroadcastsInterface",
         "declare_broadcast|publish_broadcast|subscribe_broadcast|read_broadcast|unsubscribe_broadcast|end_broadcast|subscribe_broadcast_ex"},
        {"PluginxxJsonInterface",             "json_get_string|json_escape"                                                                                                                                                                                                                                                                                                       },
        {"PluginxxLogInterface",              "log"                                                                                                                                                                                                                                                                                                                               },
        {"PluginxxPluginsInterface",          "list_plugins|get_plugin|get_own_info"                                                                                                                                                                                                                                                                                              },
        {"PluginxxSchedulerInterface",        "is_io_thread|sleep|offload|request_driver|cancel_driver"                                                                                                                                                                                                                                                                                   },
        {"PluginxxTasksInterface",            "register_task|cancel_task"                                                                                                                                                                                                                                                                                                         },
    };

    const fs::path headers[] = {
        root / "third_party" / "cxx_pluginxx" / "include" / "pluginxx" / "api" / "tables.h",
        root / "lib" / "include" / "agentxx" / "plugin" / "api" / "plugin_api.h",
        root / "lib" / "include" / "agentxx" / "plugin" / "api" / "client_plugin_api.h",
    };

    /// 从表结构体定义体里按声明顺序抽顶层函数指针成员
    /// (括号深度必须为 0: 表内嵌套的函数指针参数 —— 如 client ui 表
    /// `register_command` 的 `execute` 参数 —— 不是成员)
    const auto membersOf = [](std::string_view body) {
        std::vector<std::string>   out;
        int                        depth = 0;
        constexpr std::string_view kMark = "(PLUGINXX_CALL*";
        for (size_t i = 0; i < body.size(); ++i) {
            if (body[i] == '(') {
                ++depth;
                if (depth == 1 && body.compare(i, kMark.size(), kMark) == 0) {
                    size_t j = i + kMark.size();
                    while (j < body.size() && std::isspace(static_cast<unsigned char>(body[j]))) {
                        ++j;
                    }
                    size_t k = j;
                    while (k < body.size()
                           && (std::isalnum(static_cast<unsigned char>(body[k])) || body[k] == '_')
                    ) {
                        ++k;
                    }
                    if (k > j) {
                        out.emplace_back(body.substr(j, k - j));
                    }
                }
            } else if (body[i] == ')') {
                --depth;
            }
        }
        return out;
    };

    std::map<std::string, std::string> actual;
    for (const auto& header : headers) {
        const auto text = readTextFile(header);
        if (text.empty()) {
            v.push_back(toGeneric(header.lexically_relative(root)) + ": 无法读取 (成员清单依赖它)");
            continue;
        }
        static const std::regex kTable{
            R"re(typedef[ \t]+struct[ \t]+(\w+Interface)[ \t]*\{([\s\S]*?)\}[ \t]*\1[ \t]*;)re"
        };
        for (auto it = std::sregex_iterator(text.begin(), text.end(), kTable);
             it != std::sregex_iterator();
             ++it) {
            const auto  joined = membersOf((*it)[2].str());
            std::string text2;
            for (const auto& m : joined) {
                if (!text2.empty()) {
                    text2.push_back('|');
                }
                text2 += m;
            }
            actual[(*it)[1].str()] = std::move(text2);
        }
    }

    size_t expectedCount = 0;
    for (const auto& item : kExpected) {
        ++expectedCount;
        const auto it = actual.find(item.table);
        if (it == actual.end()) {
            v.push_back(
                std::string{"接口表 `"} + item.table + "` 未在表头里找到 (改名后需同步本清单)"
            );
            continue;
        }
        if (it->second != item.members) {
            v.push_back(
                std::string{"接口表 `"} + item.table
                + "` 成员顺序变了:\n      期望: " + item.members + "\n      实际: " + it->second
                + "\n      (追加成员只允许加在末尾, 并同步本清单; 重排/改签名/删成员请换 IID)"
            );
        }
    }
    if (actual.size() != expectedCount) {
        v.push_back(
            "表头里找到 " + std::to_string(actual.size()) + " 张接口表, 清单列了 "
            + std::to_string(expectedCount) + " 张 (新增表时同步本清单)"
        );
    }
}

/// 规则 15: 称呼与用词
///
/// 同一件事在全项目只有一个称呼 (§11.1): 主程序 / 插件框架 / 动态库插件 / JS 插件 /
/// JS 运行时插件 / 嵌入方程序。含糊称呼与直译词一旦回潮, 读代码的人就要靠上下文猜
/// "这句在说谁", 因此这里做静态检查:
/// 停用词词表、例外、扫描目录与豁免清单在 `agent/schema/boundaries.json`。
///
/// - 含糊称呼: `宿主` / `应用侧` / `基座`;
/// - 直译词 (中文读者要先回译成英文才懂的词): `装载` / `载入` / `承载` / `载体` /
///   `编排` / `接缝` / `链路` / `视角` / `口径` / `落地` / `门禁` / `颗粒度` /
///   `票据` / `台账` / `钩子` / `交付`:
///   等结果的登记项写'等待登记', 记录表写'任务表', 留出来的调用点写'回调'或直接写
///   函数名, 把内容送给某一方写'交给/投递/发送';
///   注: `平台账号` / `平台账户` 里的"台账"是产品词, 不算违规 (配置里 `台账` 一条的 `exceptInLine`);
///   注: `埋点` **不**是禁用词 —— 核心留出的这类位置统一叫**功能埋点**
///   (`agentxx.agent.*`: 取值点只声明一条能力, 通知点只声明一个频道);
/// - 产品用语与生硬比喻: `在途` / `收口` / `铁律` / `水位` / `触达` /
///   `沉淀` / `冒烟` / `透传` / `底座` / `兜住` / `回填` / `中枢` / `串起来`:
///   按句意写'进行中' / '统一处理' / '硬性规则' / '峰值·占用水平' /
///   '传递到' / '保留' / '快速验证' / '原样传递' / '基础·入口' / '捕获·拦截·保证' /
///   '写回·补齐' / '事件中心' / '连接起来·推进'; 完整的对照表见
///   [写作规范](../docs/zh-cn/design/writing-style.md);
/// - 工程口语与直译动词: `落盘` / `落库` / `骨架` / `拉起` / `收束` / `装配` /
///   `拼装` / `闸门` / `重活` / `开箱即用` / `槽位` / `摘除` / `回执` / `契约`:
///   按句意写'写入磁盘' / '写入数据库' / '结构·框架' / '启动' / '结束·收尾' /
///   '创建·初始化' / '拼接·生成' / '检查' / '耗时操作' / '直接可用' /
///   '插槽·位置' / '移除' / '应答' / '约定';
/// - 报告用语与口语: `存在性` / `可观测性` / `矩阵` / `平台化` / `拆解` / `大概率` /
///   `东西` / `免得` / `顺手` / `弄坏` / `弄错` / `弄反` / `踩坑`:
///   按句意写'是否存在' / '监控与诊断' / '清单·组合' / '按平台改写' / '拆分' /
///   '通常' / 具体名词 (内容·对象·注册项) / '以免' / '同时' / '破坏' / '写错' /
///   '写反' / '遇到问题';
/// - `归一` (含 `归一化`): 只在数值或图像的标准化意义上保留 (`0..1` 归一化、
///   均值方差归一化、归一化距离); 路径与取值一律写'规范化' / '统一为';
/// - `收敛`: 只在数值迭代意义上保留 (`收敛判定` / `收敛检测` / `收敛阈值` /
///   收敛条件 / 收敛速度 / 收敛性); 表示'集中到一处''数量减少'时按句意改写;
/// - `语义对齐` / `已对齐`: 写'语义一致' / '已与…一致';
/// - `内核`: 只允许操作系统内核含义 (后面紧跟技术名词: `内核级` / `内核态` /
///   `内核时间` / `内核对象` / `内核接口` / `内核线程` / `内核模块` / `内核栈` /
///   `内核日志` / `内核版本` 等; 指插件框架时写'插件框架');
/// - `领域`: 只允许出现在标识符所在行 (`DomainHooks` /
///   `plugin_manager_domain_hooks` 一类);
/// - `拓扑`: 只允许 `拓扑排序` (算法名)。
///
/// 注: `对齐` 本身不整体停用 —— 它同时是排版与内存布局的常用词 (字节对齐、左对齐、
/// 对齐到视口顶行); 只停用表示'两边保持一致'的两个说法 (见上一条)。
///
/// 配置 (`agent/schema/boundaries.json` 的 `terminology` 段) 各项含义:
/// - `words`: 行内出现 `term` 即违规, 出现 `exceptInLine` 任一项时放行;
/// - `suffixRules`: `term` 后面紧跟 `allowedSuffixes` 之一时放行; `osPrefix` 非空时
///   前面紧跟该词的写法也放行 (如"操作系统内核");
/// - `lineRules`: 行内出现 `allowedInLine` 之一时放行;
/// - `termListFiles`: 词表示例文件 (运行时系统提示词里那句"不要借用这些词"), 只对其
///   同时出现两个以上停用词的行放行, 该文件其它注释照常检查;
/// - `exemptFiles`: 整篇豁免 (`writing-style.md` 要举例说明停用词);
/// - `scanDirs` / `extraFiles` / `extensions` / `minScannedPercent`: 扫描范围与相对下限;
/// - `resource/history/**` 是历史记录, 整体不检查;
/// - 第三方上游库不检查 (只查自研的 cxx_* 与 agentxx 自己的代码/文档)。
/// 用词检查的一条词规则: 行内出现 `term` 即违规, 行内出现 `exceptInLine` 任一项时放行
struct TermWordRule {
    std::string              term;
    std::string              why;
    std::vector<std::string> exceptInLine;
};

/// 用词检查的一条"后缀允许"规则: `term` 后面紧跟 `allowedSuffixes` 之一时算正常用法
/// - `osPrefix` 非空时, 前面紧跟该词的写法直接算正常用法 (如"操作系统内核")
struct TermSuffixRule {
    std::string              term;
    std::string              osPrefix;
    std::string              why;
    std::vector<std::string> allowedSuffixes;
};

/// 用词检查的一条"行内允许"规则: 行内出现 `allowedInLine` 之一时算正常用法
struct TermLineRule {
    std::string              term;
    std::string              why;
    std::vector<std::string> allowedInLine;
};

/// 用词检查配置 (`agent/schema/boundaries.json` 的 `terminology` 段)
struct TerminologyConfig {
    int64_t                     minScannedPercent = 90;
    std::vector<std::string>    scanDirs;
    std::vector<std::string>    extraFiles;
    std::vector<std::string>    extensions;
    std::vector<std::string>    exemptFiles;
    std::vector<std::string>    termListFiles;
    std::vector<TermWordRule>   words;
    std::vector<TermSuffixRule> suffixRules;
    std::vector<TermLineRule>   lineRules;
};

/// boundaries 检查配置 (`agent/schema/boundaries.json`)
struct BoundariesConfig {
    int64_t           minScannedClient    = 0;
    int64_t           minScannedPlugin    = 0;
    int64_t           minScannedLib       = 0;
    int64_t           minScannedPlatform  = 0;
    int64_t           minScannedLibModule = 0;
    TerminologyConfig terminology;
};

/// 读 JSON 对象的字符串数组字段
/// - 缺键时 `required` 为真记违规; 字段不是数组或成员不是字符串也记违规
std::vector<std::string> readStringArray(
    const utilxx_base::Json& j,
    std::string_view         key,
    const std::string&       where,
    Violations&              v,
    bool                     required = true
) {
    std::vector<std::string> out;
    if (!j.contains(key)) {
        if (required) {
            v.push_back(where + ": 缺少字段 `" + std::string{key} + "`");
        }
        return out;
    }
    const auto& value = j[key];
    if (!value.is_array()) {
        v.push_back(where + ": 字段 `" + std::string{key} + "` 必须是字符串数组");
        return out;
    }
    for (const auto& item : value) {
        if (!item.is_string()) {
            v.push_back(where + ": 字段 `" + std::string{key} + "` 的成员必须是字符串");
            continue;
        }
        out.push_back(item.get<std::string>());
    }
    return out;
}

/// 读一条规则的 `term` 与 `why`; 两者都要非空
bool readRuleText(
    const utilxx_base::Json& item,
    const std::string&       where,
    Violations&              v,
    std::string&             term,
    std::string&             why
) {
    term = item.value<std::string>("term", std::string{});
    why  = item.value<std::string>("why", std::string{});
    if (term.empty() || why.empty()) {
        v.push_back(where + ": 每条规则都要有非空的 `term` 与 `why`");
        return false;
    }
    return true;
}

/// 读 `agent/schema/boundaries.json`; 读不到或内容不完整时把原因记入违规列表
bool loadBoundariesConfig(const fs::path& root, BoundariesConfig& cfg, Violations& v) {
    const auto path  = root / "schema" / "boundaries.json";
    const auto where = toGeneric(path.lexically_relative(root.parent_path()));
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        v.push_back("无法读取 " + where);
        return false;
    }
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    utilxx_base::Json doc;
    try {
        doc = utilxx_base::Json::parse(text);
    } catch (const std::exception& ex) {
        v.push_back(where + ": 解析失败: " + ex.what());
        return false;
    }
    if (!doc.is_object()) {
        v.push_back(where + ": 顶层必须是对象");
        return false;
    }

    if (!doc.contains("scanMinFiles") || !doc["scanMinFiles"].is_object()) {
        v.push_back(where + ": 缺少对象字段 `scanMinFiles`");
    } else {
        const auto& mins        = doc["scanMinFiles"];
        cfg.minScannedClient    = mins.value<int64_t>("client", 0);
        cfg.minScannedPlugin    = mins.value<int64_t>("plugin", 0);
        cfg.minScannedLib       = mins.value<int64_t>("lib", 0);
        cfg.minScannedPlatform  = mins.value<int64_t>("platform", 0);
        cfg.minScannedLibModule = mins.value<int64_t>("libModule", 0);
    }

    if (!doc.contains("terminology") || !doc["terminology"].is_object()) {
        v.push_back(where + ": 缺少对象字段 `terminology`");
        return false;
    }
    const auto& term      = doc["terminology"];
    const auto  termWhere = where + ".terminology";

    cfg.terminology.minScannedPercent
        = term.value<int64_t>("minScannedPercent", cfg.terminology.minScannedPercent);
    cfg.terminology.scanDirs      = readStringArray(term, "scanDirs", termWhere, v);
    cfg.terminology.extraFiles    = readStringArray(term, "extraFiles", termWhere, v);
    cfg.terminology.extensions    = readStringArray(term, "extensions", termWhere, v);
    cfg.terminology.exemptFiles   = readStringArray(term, "exemptFiles", termWhere, v);
    cfg.terminology.termListFiles = readStringArray(term, "termListFiles", termWhere, v);

    if (!term.contains("words") || !term["words"].is_array()) {
        v.push_back(termWhere + ": 缺少数组字段 `words`");
    } else {
        size_t index = 0;
        for (const auto& item : term["words"]) {
            ++index;
            const auto itemWhere = termWhere + ".words[" + std::to_string(index) + "]";
            if (!item.is_object()) {
                v.push_back(itemWhere + ": 必须是对象");
                continue;
            }
            TermWordRule rule;
            if (!readRuleText(item, itemWhere, v, rule.term, rule.why)) {
                continue;
            }
            rule.exceptInLine = readStringArray(item, "exceptInLine", itemWhere, v, false);
            cfg.terminology.words.push_back(std::move(rule));
        }
    }

    if (!term.contains("suffixRules") || !term["suffixRules"].is_array()) {
        v.push_back(termWhere + ": 缺少数组字段 `suffixRules`");
    } else {
        size_t index = 0;
        for (const auto& item : term["suffixRules"]) {
            ++index;
            const auto itemWhere = termWhere + ".suffixRules[" + std::to_string(index) + "]";
            if (!item.is_object()) {
                v.push_back(itemWhere + ": 必须是对象");
                continue;
            }
            TermSuffixRule rule;
            if (!readRuleText(item, itemWhere, v, rule.term, rule.why)) {
                continue;
            }
            rule.osPrefix        = item.value<std::string>("osPrefix", std::string{});
            rule.allowedSuffixes = readStringArray(item, "allowedSuffixes", itemWhere, v);
            cfg.terminology.suffixRules.push_back(std::move(rule));
        }
    }

    if (!term.contains("lineRules") || !term["lineRules"].is_array()) {
        v.push_back(termWhere + ": 缺少数组字段 `lineRules`");
    } else {
        size_t index = 0;
        for (const auto& item : term["lineRules"]) {
            ++index;
            const auto itemWhere = termWhere + ".lineRules[" + std::to_string(index) + "]";
            if (!item.is_object()) {
                v.push_back(itemWhere + ": 必须是对象");
                continue;
            }
            TermLineRule rule;
            if (!readRuleText(item, itemWhere, v, rule.term, rule.why)) {
                continue;
            }
            rule.allowedInLine = readStringArray(item, "allowedInLine", itemWhere, v);
            cfg.terminology.lineRules.push_back(std::move(rule));
        }
    }
    return v.empty();
}

void checkTerminology(const fs::path& root, const TerminologyConfig& cfg, Violations& v) {
    const auto            repoRoot = root.parent_path();
    std::vector<fs::path> files;
    for (const auto& dir : cfg.scanDirs) {
        const auto      dirPath = repoRoot / fs::path{dir};
        std::error_code ec;
        if (!fs::is_directory(dirPath, ec)) {
            continue;
        }
        for (fs::recursive_directory_iterator
                 it(dirPath, fs::directory_options::skip_permission_denied, ec),
             end;
             it != end;
             it.increment(ec)) {
            if (ec) {
                break;
            }
            const auto& p = it->path();
            if (it->is_directory(ec)) {
                if (isSkippedDir(p)) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (!it->is_regular_file(ec)) {
                continue;
            }
            const auto ext = p.extension().string();
            if (std::find(cfg.extensions.begin(), cfg.extensions.end(), ext)
                != cfg.extensions.end()) {
                files.push_back(p);
            }
        }
    }
    for (const auto& extra : cfg.extraFiles) {
        std::error_code ec;
        const auto      filePath = repoRoot / fs::path{extra};
        if (fs::is_regular_file(filePath, ec)) {
            files.push_back(filePath);
        }
    }

    size_t eligible = 0;
    size_t scanned  = 0;
    for (const auto& file : files) {
        // 历史记录与构建产物不检查
        const auto genericPath = toGeneric(file.lexically_relative(repoRoot));
        if (genericPath.find("resource/history/") != std::string::npos) {
            continue;
        }
        // 本规则自身 (配置读取与逐条说明) 不参与检查
        if (genericPath == "agent/test/core/test_boundaries.cpp") {
            continue;
        }
        // 写作规范整篇豁免 (它要列出术语与替代说法)
        bool exemptFile = false;
        for (const auto& name : cfg.exemptFiles) {
            if (genericPath == name) {
                exemptFile = true;
                break;
            }
        }
        if (exemptFile) {
            continue;
        }
        ++eligible;
        const auto text = readTextFile(file);
        if (text.empty()) {
            continue;
        }
        ++scanned;

        bool termListFile = false;
        for (const auto& name : cfg.termListFiles) {
            if (genericPath == name) {
                termListFile = true;
                break;
            }
        }

        int              lineNo = 0;
        std::string_view rest{text};
        size_t           pos = 0;
        while (pos <= rest.size()) {
            const auto nl   = rest.find('\n', pos);
            const auto end  = (nl == std::string_view::npos) ? rest.size() : nl;
            const auto line = std::string{rest.substr(pos, end - pos)};
            ++lineNo;

            // 豁免: 词表文件里的示例行 (该行同时出现两个以上停用词)
            size_t bannedInLine = 0;
            for (const auto& rule : cfg.words) {
                if (line.find(rule.term) != std::string::npos) {
                    ++bannedInLine;
                }
            }
            const bool exemptLine = termListFile && bannedInLine >= 2;
            if (!exemptLine) {
                for (const auto& rule : cfg.words) {
                    // 行内出现约定好的固定搭配/技术术语时, 本行不算违规
                    bool excepted = false;
                    for (const auto& allowed : rule.exceptInLine) {
                        if (line.find(allowed) != std::string::npos) {
                            excepted = true;
                            break;
                        }
                    }
                    if (excepted) {
                        continue;
                    }
                    if (line.find(rule.term) != std::string::npos) {
                        v.push_back(
                            genericPath + ":" + std::to_string(lineNo) + ": 称呼/用词 `" + rule.term
                            + "` 已停用 (" + rule.why + ")\n      " + line
                        );
                    }
                }
                // 后缀允许规则: 只在后面紧跟允许词时保留
                for (const auto& rule : cfg.suffixRules) {
                    bool   bad = false;
                    size_t at  = 0;
                    while ((at = line.find(rule.term, at)) != std::string::npos) {
                        const bool osPrefixed
                            = !rule.osPrefix.empty() && at >= rule.osPrefix.size()
                              && line.compare(
                                     at - rule.osPrefix.size(),
                                     rule.osPrefix.size(),
                                     rule.osPrefix
                                 )
                                     == 0;
                        bool ok = osPrefixed;
                        if (!ok) {
                            const auto tail = std::string_view{line}.substr(at + rule.term.size());
                            for (const auto& suffix : rule.allowedSuffixes) {
                                if (tail.starts_with(suffix)) {
                                    ok = true;
                                    break;
                                }
                            }
                        }
                        if (!ok) {
                            bad = true;
                            break;
                        }
                        at += rule.term.size();
                    }
                    if (bad) {
                        v.push_back(
                            genericPath + ":" + std::to_string(lineNo) + ": `" + rule.term + "` "
                            + rule.why + "\n      " + line
                        );
                    }
                }
                // 行内允许规则: 行内出现允许子串之一时保留
                for (const auto& rule : cfg.lineRules) {
                    if (line.find(rule.term) == std::string::npos) {
                        continue;
                    }
                    bool allowed = false;
                    for (const auto& allowText : rule.allowedInLine) {
                        if (line.find(allowText) != std::string::npos) {
                            allowed = true;
                            break;
                        }
                    }
                    if (!allowed) {
                        v.push_back(
                            genericPath + ":" + std::to_string(lineNo) + ": `" + rule.term + "` "
                            + rule.why + "\n      " + line
                        );
                    }
                }
            }

            if (nl == std::string_view::npos) {
                break;
            }
            pos = nl + 1;
        }
    }
    // 扫描量下限: 相对本次收集到的候选文件数, 防止目录改名/收集逻辑失效造成假通过
    const auto minScanned
        = (static_cast<size_t>(std::max<int64_t>(0, cfg.minScannedPercent)) * eligible + 99) / 100;
    if (scanned < minScanned) {
        v.push_back(
            "称呼检查只扫到 " + std::to_string(scanned) + " / " + std::to_string(eligible)
            + " 个候选文件 (少于 " + std::to_string(cfg.minScannedPercent) + "%, 检查已失效?)"
        );
    }
}

/// 规则 12: 文档路径存在
///
/// `AGENTS.md` 是给人和 AI 看的入口, 里面引用的 `docs/zh-cn/**.md` 一旦改名或
/// 搬走就会变成死链 (读者点不开, 模型按旧路径找文档)。这里把根 `AGENTS.md` 与
/// 各目录 `AGENTS.md` 里出现的 `docs/zh-cn/**.md` 路径逐个按仓库根解析并检查
/// 存在性 —— 路径一律写仓库根相对路径 (与本项目其它文档引用一致)。
void checkDocumentedPaths(const fs::path& root, Violations& v) {
    const auto            repoRoot = root.parent_path();
    std::vector<fs::path> agentsFiles{repoRoot / "AGENTS.md"};
    for (const char* sub : {"lib", "client", "plugins", "test"}) {
        agentsFiles.push_back(root / sub / "AGENTS.md");
    }

    static const std::regex kDocPath{R"(docs/zh-cn/[A-Za-z0-9_./-]+\.md)"};
    size_t                  totalRefs = 0;
    for (const auto& file : agentsFiles) {
        const auto text  = readTextFile(file);
        const auto where = toGeneric(file.lexically_relative(repoRoot));
        if (text.empty()) {
            v.push_back(where + ": 无法读取 (文档路径检查依赖它)");
            continue;
        }
        std::error_code ec;
        for (auto it = std::sregex_iterator(text.begin(), text.end(), kDocPath);
             it != std::sregex_iterator();
             ++it) {
            const auto ref = (*it).str();
            ++totalRefs;
            if (!fs::is_regular_file(repoRoot / ref, ec)) {
                v.push_back(where + ": 引用的文档不存在 `" + ref + "` (改名后需同步引用)");
            }
        }
    }
    if (totalRefs == 0) {
        v.push_back("AGENTS.md 系列文件里没有解析到任何 `docs/zh-cn/**.md` 引用 (规则已失效?)");
    }
}

/// 规则 13: 客户端模型层边界 —— 只依赖数据与标准库
///
/// 背景: 历史分页窗口与消息队列镜像被抽成独立模型 (client/.../tui/model/),
/// 目的之一是**脱离终端可单测**。若模型里混进 FTXUI / 端点 / 传输 / 插件管理器
/// 头, 单测就得启动终端与连接, 抽取的意义随之消失。这里按目录检查:
///   - `client/include/.../tui/model/*.h` 与 `client/src/io/tui/model/*.cpp`
///     不得包含 ftxui/*、agentxx-client/io/tui/agent_tui.h、components/、
///     agentxx/agent/io/(端点与 wire 之外的实现)、插件管理器实现等;
///   - 允许的类型来源: 标准库 + `agentxx/agent/io/wire_messages.h` 一类的
///     **协议数据结构** (模型要镜像 wire 上的队列/消息) + 描述层。
///
/// 目录为空同样判失败 (抽取被挪走/改名后规则不能静默失效)。
void checkModelLayerIncludes(const fs::path& root, Violations& v) {
    const auto includeDir = root / "client" / "include" / "agentxx-client" / "io" / "tui" / "model";
    const auto srcDir     = root / "client" / "src" / "io" / "tui" / "model";

    std::vector<fs::path> files;
    collectSources(includeDir, files);
    collectSources(srcDir, files);
    if (files.empty()) {
        v.push_back(
            "客户端模型层为空: " + toGeneric(includeDir.lexically_relative(root)) + " / "
            + toGeneric(srcDir.lexically_relative(root)) + " (抽取被挪走后需同步更新本规则)"
        );
        return;
    }

    static const std::string_view kForbidden[] = {
        "ftxui/",                            // 终端渲染框架
        "agentxx-client/io/tui/agent_tui.h", // TUI 端点 (连接/会话状态/事件循环)
        "agentxx-client/io/tui/components/", // 具体界面部件
        "agentxx-client/io/tui/framework/tui_state.h", // 渲染状态快照 (含组件状态)
        "agentxx-client/io/tui/ui_components.h",       // 渲染层
        "agentxx-client/io/tui/surface.h",
        "agentxx-client/plugin_ui_items.h",
        "agentxx/plugin/client/client_plugin_manager.h", // 插件管理器实现
        "agentxx/agent/agent_host.h",             // 主程序与子代理派生
        "utilxx/http_client.h",                   // 网络
        "utilxx/ws_client.h",
    };
    for (const auto& f : files) {
        for (const auto& inc : readIncludes(f)) {
            const auto where
                = toGeneric(f.lexically_relative(root)) + ":" + std::to_string(inc.line);
            for (const auto& bad : kForbidden) {
                if (inc.path.rfind(bad, 0) == 0) {
                    v.push_back(
                        where + ": 模型层依赖了 `" + inc.path
                        + "` (模型只应依赖标准库与协议数据结构, 否则无法脱离终端单测)"
                    );
                }
            }
        }
    }
}

/// 规则 14: JSONL 模式的 stdout 纪律
///
/// 背景: `agentxx jsonl` 的 stdout 就是对外协议 (每行一条 Wire 消息), 外部脚本按行
/// 解析。运行器里若混进直接打印 (调试输出/进度提示), stdout 会被污染, 脚本解析随之失败。
/// 因此本规则要求:
///   - `client/src/io/jsonl/jsonl_mode.cpp` 存在 (搬移/改名后必须同步本规则);
///   - 该文件里不出现直接写 stdout / stderr 的调用 (协议行由传输层写, 诊断走 XX_LOG*)
void checkJsonlModeStdoutDiscipline(const fs::path& root, Violations& v) {
    const auto      file = root / "client" / "src" / "io" / "jsonl" / "jsonl_mode.cpp";
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
        v.push_back(
            toGeneric(file.lexically_relative(root))
            + ": JSONL 运行模式实现缺失 (搬移后需同步更新本规则)"
        );
        return;
    }
    const auto text = readTextFile(file);
    if (text.empty()) {
        v.push_back(toGeneric(file.lexically_relative(root)) + ": 无法读取内容");
        return;
    }
    static const std::string_view kForbidden[] = {
        "std::cout",
        "std::cerr",
        "printf(",
        "fputs(",
        "putchar(",
    };
    const auto where = toGeneric(file.lexically_relative(root));
    for (const auto& bad : kForbidden) {
        if (text.find(bad) != std::string::npos) {
            v.push_back(
                where + ": 出现 `" + std::string{bad}
                + "` (stdout 只允许由 JsonlAgentIOTransport 写协议行, 诊断走 XX_LOG*)"
            );
        }
    }
}

} // namespace

/// 规则 7: 接口表数量 —— 与文档一致
/// - 数量常量在 `PluginManager::kInterfaceTableCount` / `ClientPluginManager::kInterfaceTableCount`
/// - 文档: `docs/zh-cn/design/plugins.md`、`docs/zh-cn/design/index.md` 与仓库根
///   `AGENTS.md` 都写明两侧数量; 增删接口表却忘记同步文档时本规则失败
///   (数字对不上就是漏更新)
void checkInterfaceTableCount(const fs::path& root, Violations& v) {
    const auto repoRoot  = root.parent_path();
    const auto pluginsMd = repoRoot / "docs" / "zh-cn" / "design" / "plugins.md";
    const auto indexMd   = repoRoot / "docs" / "zh-cn" / "design" / "index.md";
    const auto agentsMd  = repoRoot / "AGENTS.md";

    const size_t agentCount  = agentxx::plugin::PluginManager::kInterfaceTableCount;
    const size_t clientCount = agentxx::plugin::ClientPluginManager::kInterfaceTableCount;

    // 数量本身: 9 张通用表 + 11 张 agent 业务表 / 10 张通用表 + 7 张 client 业务表
    if (agentCount != 20) {
        v.push_back(
            "PluginManager::kInterfaceTableCount 应为 20 (9 通用 + 11 业务), 实际 "
            + std::to_string(agentCount)
        );
    }
    if (clientCount != 17) {
        v.push_back(
            "ClientPluginManager::kInterfaceTableCount 应为 17 (10 通用 + 7 业务), 实际 "
            + std::to_string(clientCount)
        );
    }

    const auto contains = [](const std::string& text, std::string_view needle) {
        return text.find(needle) != std::string::npos;
    };
    const auto readAll = [](const fs::path& p) -> std::optional<std::string> {
        std::ifstream in(utilxx_base::utf8ToPath(p.string()), std::ios::binary);
        if (!in) {
            return std::nullopt;
        }
        std::ostringstream buf;
        buf << in.rdbuf();
        return buf.str();
    };

    const auto pluginsText = readAll(pluginsMd);
    if (!pluginsText.has_value()) {
        v.push_back("缺少文档 `docs/zh-cn/design/plugins.md` (接口表数量校验依赖它)");
    } else {
        // 文档里两侧数量各有一处明确数值: "20 张 agent" 与 "9 张 client"
        const std::string agentNeedle  = std::to_string(agentCount) + " 张 agent";
        const std::string clientNeedle = std::to_string(clientCount) + " 张 client";
        if (!contains(*pluginsText, agentNeedle)) {
            v.push_back("plugins.md 未写明 `" + agentNeedle + "` (接口表数量已变化?)");
        }
        if (!contains(*pluginsText, clientNeedle)) {
            v.push_back("plugins.md 未写明 `" + clientNeedle + "` (接口表数量已变化?)");
        }
    }

    // index.md 的架构章节目录树与接口表小节同样写明两侧数量 (以前漏掉, 导致
    // 它落后一代还无人发现)
    const auto indexText = readAll(indexMd);
    if (!indexText.has_value()) {
        v.push_back("缺少文档 `docs/zh-cn/design/index.md` (接口表数量校验依赖它)");
    } else {
        const std::string agentNeedle  = std::to_string(agentCount) + " 张 agent";
        const std::string clientNeedle = std::to_string(clientCount) + " 张 client";
        if (!contains(*indexText, agentNeedle)) {
            v.push_back("index.md 未写明 `" + agentNeedle + "` (接口表数量已变化?)");
        }
        if (!contains(*indexText, clientNeedle)) {
            v.push_back("index.md 未写明 `" + clientNeedle + "` (接口表数量已变化?)");
        }
    }

    const auto agentsText = readAll(agentsMd);
    if (!agentsText.has_value()) {
        v.push_back("缺少根 `AGENTS.md` (接口表数量校验依赖它)");
    } else {
        if (!contains(*agentsText, std::to_string(agentCount) + " 张")) {
            v.push_back(
                "根 AGENTS.md 未写明 agent 侧接口表数量 `" + std::to_string(agentCount) + " 张`"
            );
        }
        if (!contains(*agentsText, std::to_string(clientCount) + " 张")) {
            v.push_back(
                "根 AGENTS.md 未写明 client 侧接口表数量 `" + std::to_string(clientCount) + " 张`"
            );
        }
    }
}

/// 规则 16: 插件表调用形态
///
/// 主程序接口表成员全是异步约定, 插件侧只有两种消费形态:
/// - **asio 异步操作**: `xxxAsync(...)` 返回 asio 异步操作, 在 `asio::awaitable` 里
///   `co_await` (工具体 / 挂载事务 / 插件自有 io 线程都用它);
/// - **回调形态**: `tableOpCallback(ctx, start, done)` (必须在同步函数里发起时用)。
///
/// 不需要结果时用两个"提交即返回"的入口: `*NoWait` (直接调 C 入口) 与
/// `clientTableCall` (client 表)。
///
/// 同步、阻塞与自制协程计数形态已全部删除, 再出现就是回退:
/// - 阻塞包装 (`tableOpBlocking*` / `invoke_capability_blocking` / `call_tool_blocking`);
/// - 同步等待原语 `tableOpSyncWait` 与它服务的同步桥 (`SyncBridgeCallback`);
/// - client 表的阻塞入口 (`clientTableOp` / `clientTableText` / `clientTableHandle`);
/// - 运行时便捷层的 `*Sync` 形态 (`mountRootSync` 等);
/// - kit 自制协程 (`pluginxx::Task` / `TableOpTicket` / `whenAll` / `tableOp` /
///   `sleep` / `offload` / `yield` / `invoke_cap` / `capability` 的 ticket 形态与
///   它们的 awaiter 类型): 插件协程一律是 `asio::awaitable`, 只用 `*Async` 入口。
///
/// 原因: create / mount / 工具回调都跑在插件执行线程上, 在那里等表调用会与结果派发
/// 互等; 要结果就写成协程, 不要结果用提交即返回形态。
void checkPluginTableCallShape(const fs::path& root, Violations& v) {
    static constexpr std::string_view kForbidden[] = {
        "tableOpBlocking(",
        "tableOpBlockingRaw(",
        "invoke_capability_blocking",
        "call_tool_blocking",
    };
    /// 已删除的 kit 自制协程与它的凭据/awaiter 类型 (插件协程统一为 asio::awaitable)
    static constexpr std::string_view kKitCoroutineHelpers[] = {
        "pluginxx::Task<",
        "pluginxx::TableOpTicket",
        "pluginxx::whenAll(",
        "pluginxx::tableOp(",
        "pluginxx::sleep(",
        "pluginxx::offload(",
        "pluginxx::yield(",
        "pluginxx::invoke_cap(",
        "pluginxx::capability(",
        "pluginxx::detail::BridgeRoot",
        "pluginxx::detail::PromiseBase",
        "pluginxx::detail::resumePluginCoroutine",
        "pluginxx::detail::spawnTaskImpl",
        "pluginxx::detail::SleepTicket",
        "pluginxx::detail::OffloadTicket",
        "pluginxx::detail::TableOpState",
        "pluginxx::detail::InvokeCapAwaiter",
    };
    /// 已删除的同步等待原语 (含它的同步桥标记)
    static constexpr std::string_view kSyncWaitHelpers[] = {
        "tableOpSyncWait(",
        "SyncBridgeCallback",
    };
    /// 已删除的阻塞式 client 表入口
    static constexpr std::string_view kBlockingClientHelpers[] = {
        "clientTableOp(",
        "clientTableText(",
        "clientTableHandle(",
    };
    /// 已删除的运行时便捷层同步形态 (`plugin_kit.h` 里原名 + `Sync` 后缀的那批)
    static constexpr std::string_view kRuntimeSyncHelpers[] = {
        "mountRootSync(",
        "unmountRootSync(",
        "openChannelSync(",
        "closeChannelSync(",
        "sendInputSync(",
        "sendTextSync(",
        "cancelChannelSync(",
        "selectChannelModelSync(",
        "respondInterruptSync(",
        "channelStateJsonSync(",
        "channelContextMessagesSync(",
        "listRuntimeJsonSync(",
        "addTriggerSync(",
        "removeTriggerSync(",
        "emitEventSync(",
        "addRuntimeTimerSync(",
        "removeRuntimeTimerSync(",
        "submitAsyncWorkSync(",
        "cancelAsyncWorkSync(",
        "getAsyncWorkJsonSync(",
        "listAsyncWorkJsonSync(",
    };

    std::vector<fs::path> files;
    collectSources(root / "plugins", files);
    collectSources(root / "lib", files);

    for (const auto& f : files) {
        const auto text = readTextFile(f);
        if (text.empty()) {
            continue;
        }
        const auto rel = toGeneric(f.lexically_relative(root));
        /// 一组名字逐个查, 命中即记一条违规
        const auto checkNames = [&](const auto& names, std::string_view advice) {
            for (const auto& name : names) {
                if (text.find(name) != std::string::npos) {
                    v.push_back(
                        rel + ": 使用了已删除的形态 `" + std::string{name} + "` (" + std::string{advice}
                        + ")"
                    );
                }
            }
        };
        checkNames(kForbidden, "改用 `co_await xxxAsync(...)` 或 tableOpCallback");
        checkNames(kKitCoroutineHelpers, "插件协程统一用 `asio::awaitable` + `*Async` 入口");
        checkNames(kSyncWaitHelpers, "要结果就写成协程");
        checkNames(kBlockingClientHelpers, "要结果用 `clientTableOpAsync`, 不要结果用 `clientTableCall`");
        checkNames(kRuntimeSyncHelpers, "写成 `co_await` 同名入口");
    }
}

/// 规则 17: 平台宏
///
/// 平台/编译器/架构判定只有一份 (`cxx_utilxx_base/cmake/xx_platform_macros.cmake`),
/// 代码里统一用 `XX_IS_*_D`。直接写编译器内置宏会让判定散成多份: 交叉编译、
/// 模拟环境、换工具链时各处行为不一致, 也没有一处可以统一改。这里只查 `#if`
/// 系条件编译指令 (注释里提到这些名字不算违规)。
///
/// - **例外 (必须"只给头文件就能用", 不能要求使用方加 `-D`)**: 导出的 C ABI 头
///   `lib/include/agentxx/ffi_api.h`、`lib/include/agentxx/plugin/api/**`、
///   `third_party/cxx_pluginxx/include/pluginxx/api/**`, 以及刻意只用纯 C ABI 头
///   写的测试插件 `test/plugin/dso_plugins/**`;
/// - 库自身的特性宏 (`__GLIBC__` / `__GLIBC_PREREQ` / `_LIBCPP_VERSION` 等) 不是
///   平台判定, 不在拦截范围;
/// - 本文件自身不参与扫描 (规则要把被拦的名字写成字面量)。
void checkPlatformMacros(const fs::path& root, Violations& v, size_t& scanned) {
    /// 拦截名单: 平台 / 工具链 / 架构的编译器内置宏
    static const std::string kTokens[] = {
        "_WIN32",   "_WIN64",       "_MSC_VER",    "__linux__",      "__APPLE__",
        "__ANDROID__", "__GNUC__",   "__clang__",   "__MINGW32__",    "_M_X64",
        "_M_ARM64", "_M_ARM",      "_M_IX86",     "__x86_64__",     "__aarch64__",
        "__i386__", "__arm__",     "__riscv",     "__loongarch64",
    };
    /// 例外路径 (相对 agent 根目录, 前缀匹配)
    static const std::string_view kAllowed[] = {
        "lib/include/agentxx/ffi_api.h",
        "lib/include/agentxx/plugin/api/",
        "third_party/cxx_pluginxx/include/pluginxx/api/",
        "test/plugin/dso_plugins/",
        "test/core/test_boundaries.cpp",
    };

    std::vector<fs::path> files;
    collectSources(root / "lib", files);
    collectSources(root / "client", files);
    collectSources(root / "test", files);
    collectSources(root / "benchmark", files);
    collectSources(root / "plugins", files);
    collectSources(root / "third_party" / "cxx_utilxx_base", files);
    collectSources(root / "third_party" / "cxx_utilxx", files);
    collectSources(root / "third_party" / "cxx_pluginxx", files);
    collectSources(root / "third_party" / "cxx_pluginxx_ui", files);

    /// 标识符边界判定: 前后不能是 [A-Za-z0-9_] (避免 `_WIN32_WINNT` 一类误报)
    const auto hasToken = [](const std::string& line, const std::string& token) {
        const auto isIdent = [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                   || c == '_';
        };
        size_t pos = 0;
        while ((pos = line.find(token, pos)) != std::string::npos) {
            const auto end     = pos + token.size();
            const bool leftOk  = pos == 0 || !isIdent(line[pos - 1]);
            const bool rightOk = end >= line.size() || !isIdent(line[end]);
            if (leftOk && rightOk) {
                return true;
            }
            pos = end;
        }
        return false;
    };

    for (const auto& f : files) {
        const auto rel = toGeneric(f.lexically_relative(root));
        bool       allowed = false;
        for (const auto& prefix : kAllowed) {
            if (rel.starts_with(prefix)) {
                allowed = true;
                break;
            }
        }
        if (allowed) {
            continue;
        }
        std::ifstream ifs(f, std::ios::binary);
        if (!ifs) {
            continue;
        }
        ++scanned;
        std::string line;
        int         lineNo = 0;
        while (std::getline(ifs, line)) {
            ++lineNo;
            const auto first = line.find_first_not_of(" \t");
            if (first == std::string::npos || line[first] != '#') {
                continue;
            }
            const std::string directive = line.substr(first);
            if (!(directive.starts_with("#if") || directive.starts_with("#elif"))) {
                continue;
            }
            for (const auto& token : kTokens) {
                if (hasToken(directive, token)) {
                    v.push_back(
                        rel + ":" + std::to_string(lineNo) + ": 直接用编译器内置宏 `" + token
                        + "` (平台/工具链/架构判定统一用 `XX_IS_*_D`)"
                    );
                    break;
                }
            }
        }
    }
}

/// 规则 19: FFI 导出与绑定一致
/// - ffi_api.h 的导出符号、ffi_symbols.map、ffigen.yaml 的 functions 清单与
///   Dart 绑定里查找的符号名字必须是同一组 33 个
/// - 基准程序的 FFI 动态库封装 (`FfiLib` in bench_resource_ctx_local.cpp) 解析的符号也要与白名单同一组
/// - ffi_api.h 的 AGENTXX_FFI_API_VERSION 与 Dart 绑定里的常量相同
/// - ffigen.yaml 不写死本机路径 (绝对路径的列表项一律拒绝)
void checkFfiBindings(const fs::path& root, Violations& v) {
    const auto headerPath = root / "lib" / "include" / "agentxx" / "ffi_api.h";
    const auto mapPath    = root / "lib" / "ffi_symbols.map";
    const auto yamlPath   = root / "ffi" / "dart" / "ffigen.yaml";
    const auto dartPath   = root / "ffi" / "dart" / "lib" / "agentxx_ffi_bindings.dart";
    const auto benchPath  = root / "benchmark" / "bench_resource_ctx_local.cpp";

    const auto header = readTextFile(headerPath);
    const auto mapText = readTextFile(mapPath);
    const auto yaml    = readTextFile(yamlPath);
    const auto dart    = readTextFile(dartPath);
    const auto bench   = readTextFile(benchPath);
    for (const auto& [path, text] : {
             std::pair{headerPath, &header},
             std::pair{mapPath, &mapText},
             std::pair{yamlPath, &yaml},
             std::pair{dartPath, &dart},
             std::pair{benchPath, &bench},
         }) {
        if (text->empty()) {
            v.push_back("缺少 FFI 文件或读不到: " + toGeneric(path));
        }
    }
    if (header.empty() || mapText.empty() || yaml.empty() || dart.empty() || bench.empty()) {
        return;
    }

    // 头文件声明的导出符号: `AGENTXX_FFI_EXPORT ... agentxx_ffi_xxx(` (声明会跨行)
    std::set<std::string, std::less<>> headerSymbols;
    {
        static const std::regex kExport{
            R"(AGENTXX_FFI_EXPORT[\s\S]{0,200}?(agentxx_ffi_[A-Za-z0-9_]+)\s*\()"
        };
        for (auto it = std::sregex_iterator(header.begin(), header.end(), kExport);
             it != std::sregex_iterator{};
             ++it) {
            headerSymbols.insert((*it)[1].str());
        }
        if (headerSymbols.empty()) {
            v.push_back("ffi_api.h 里没解析到 AGENTXX_FFI_EXPORT 导出符号");
        }
    }

    // 同样一组名字在导出表、ffigen 清单与 Dart 绑定里的集合
    struct SymbolSource {
        const char*              what;
        std::set<std::string, std::less<>> symbols;
    };
    SymbolSource sources[3] = {{"ffi_symbols.map", {}}, {"ffigen.yaml", {}}, {"Dart 绑定", {}}};
    {
        static const std::regex kMap{R"((agentxx_ffi_[A-Za-z0-9_]+)\s*;)"};
        for (auto it = std::sregex_iterator(mapText.begin(), mapText.end(), kMap);
             it != std::sregex_iterator{};
             ++it) {
            sources[0].symbols.insert((*it)[1].str());
        }
    }
    {
        static const std::regex kYamlLine{R"(^\s*-\s*'(agentxx_ffi_[A-Za-z0-9_]+)'\s*$)"};
        std::istringstream   iss(yaml);
        std::string          line;
        while (std::getline(iss, line)) {
            std::smatch m;
            if (std::regex_match(line, m, kYamlLine)) {
                sources[1].symbols.insert(m[1].str());
            }
        }
    }
    {
        static const std::regex kDart{R"('(agentxx_ffi_[A-Za-z0-9_]+)')"};
        for (auto it = std::sregex_iterator(dart.begin(), dart.end(), kDart);
             it != std::sregex_iterator{};
             ++it) {
            sources[2].symbols.insert((*it)[1].str());
        }
    }
    for (const auto& source : sources) {
        for (const auto& name : headerSymbols) {
            if (!source.symbols.contains(name)) {
                v.push_back(std::string{source.what} + " 缺少导出符号: " + name);
            }
        }
        for (const auto& name : source.symbols) {
            if (!headerSymbols.contains(name)) {
                v.push_back(
                    std::string{source.what} + " 多出 ffi_api.h 没有的导出符号: " + name
                );
            }
        }
    }

    // 基准程序 FfiLib 解析的符号: 必须与白名单同一组 (不多不少)
    {
        static const std::regex kBench{
            R"re(BENCH_FFI_RESOLVE\(\s*\w+\s*,\s*"(agentxx_ffi_[A-Za-z0-9_]+)"\s*\))re"
        };
        std::set<std::string, std::less<>> benchSymbols;
        for (auto it = std::sregex_iterator(bench.begin(), bench.end(), kBench);
             it != std::sregex_iterator{};
             ++it) {
            benchSymbols.insert((*it)[1].str());
        }
        for (const auto& name : headerSymbols) {
            if (!benchSymbols.contains(name)) {
                v.push_back("benchmark/bench_resource_ctx_local.cpp 缺少解析导出符号: " + name);
            }
        }
        for (const auto& name : benchSymbols) {
            if (!headerSymbols.contains(name)) {
                v.push_back(
                    "benchmark/bench_resource_ctx_local.cpp 多出 ffi_api.h 没有的导出符号: "
                    + name
                );
            }
        }
    }

    // API 版本: 头文件与 Dart 常量必须是同一个数
    auto parseVersion = [&](const std::string& text, const std::regex& re, const char* what) {
        std::smatch m;
        if (!std::regex_search(text, m, re)) {
            v.push_back(std::string{what} + " 里找不到 AGENTXX_FFI_API_VERSION");
            return std::optional<int>{};
        }
        return std::optional<int>{std::stoi(m[1].str())};
    };
    const auto headerVersion = parseVersion(
        header,
        std::regex{R"(#define\s+AGENTXX_FFI_API_VERSION\s+(\d+))"},
        "ffi_api.h"
    );
    const auto dartVersion = parseVersion(
        dart,
        std::regex{R"(const\s+int\s+AGENTXX_FFI_API_VERSION\s*=\s*(\d+)\s*;)"},
        "agentxx_ffi_bindings.dart"
    );
    if (headerVersion && dartVersion && *headerVersion != *dartVersion) {
        v.push_back(
            "AGENTXX_FFI_API_VERSION 不一致: ffi_api.h = " + std::to_string(*headerVersion)
            + ", 绑定 = " + std::to_string(*dartVersion) + " (重新生成 Dart 绑定)"
        );
    }

    // ffigen 配置不写死本机路径: 列表项写成绝对路径 (盘符或 / 开头) 一律拒绝
    {
        static const std::regex kAbsolute{R"(^\s*-\s*['"]?([A-Za-z]:[/\\]|/))"};
        std::istringstream   iss(yaml);
        std::string          line;
        int                  lineNo = 0;
        while (std::getline(iss, line)) {
            ++lineNo;
            const auto first = line.find_first_not_of(" \t");
            if (first == std::string::npos || line[first] == '#') {
                continue;
            }
            if (std::regex_search(line, kAbsolute)) {
                v.push_back(
                    "ffigen.yaml:" + std::to_string(lineNo)
                    + ": 写死了本机绝对路径 (用 gen_ffi_dart_bindings.ps1 传入本机 LLVM 目录)"
                );
            }
        }
    }
}

/// 规则 20: 受检模块凭据不伪造
///
/// 凭据由位置下标与代次组成，只能由受检模块签发。测试回放用的凭据工厂 `TokenReplay`
/// 只允许出现在 `agent/test` 下；lib / client / plugins / ffi 里出现它的调用就是绕过了模块 API。
void checkVerifyTokenAccess(const fs::path& root, Violations& v, size_t& scanned) {
    std::vector<fs::path> files;
    collectSources(root / "lib", files);
    collectSources(root / "client", files);
    collectSources(root / "plugins", files);
    collectSources(root / "ffi", files);
    for (const auto& f : files) {
        ++scanned;
        std::ifstream ifs(f, std::ios::binary);
        if (!ifs) {
            continue;
        }
        std::string line;
        int         lineNo = 0;
        while (std::getline(ifs, line)) {
            ++lineNo;
            if (line.find("TokenReplay::") == std::string::npos) {
                continue;
            }
            v.push_back(
                toGeneric(f.lexically_relative(root)) + ":" + std::to_string(lineNo)
                + ": 产品代码不得使用 TokenReplay（凭据只能由受检模块签发）"
            );
        }
    }
}

// ---------------------------------------------------------------------------
// 规则清单
// ---------------------------------------------------------------------------

/// 规则执行上下文: 源码根、边界配置与各规则累计扫描的文件数
struct RuleContext {
    const fs::path&         root;
    const BoundariesConfig& cfg;
    size_t                  scannedClient    = 0;
    size_t                  scannedPlugin    = 0;
    size_t                  scannedLib       = 0;
    size_t                  scannedPlatform  = 0;
    size_t                  scannedLibModule = 0;
};

/// 一条规则的检查函数: 返回本规则的违规列表
using RuleCheck = Violations (*)(RuleContext&);

/// 一条边界规则: 名称 + 检查函数 (编号 = 本表下标 + 1)
struct BoundaryRule {
    const char* name;
    RuleCheck   check;
};

/// 规则表: 编号、调用顺序与失败报告都来自本表
/// - 新增规则在本表末尾追加一项 (名称 + 检查函数), 不需要再改 `testBoundaries`
/// - 每个检查函数自己往自己的违规列表里写, 规则之间不共用列表
/// - 以前每个检查函数在注释里手写"规则 N", 曾出现两个"规则 13", 编号与执行顺序也对不上
const BoundaryRule kRuleTable[] = {
    {"client 依赖边界",
     [](RuleContext& ctx) {
         Violations v;
         checkClientIncludes(ctx.root, v, ctx.scannedClient);
         return v;
     }},
    {"插件依赖边界",
     [](RuleContext& ctx) {
         Violations v;
         checkPluginIncludes(ctx.root, v, ctx.scannedPlugin);
         return v;
     }},
    {"lib 反向依赖",
     [](RuleContext& ctx) {
         Violations v;
         checkLibIncludes(ctx.root, v, ctx.scannedLib);
         return v;
     }},
    {"插件导出白名单",
     [](RuleContext& ctx) {
         Violations v;
         checkPluginExportConfig(ctx.root, v);
         return v;
     }},
    {"插件源码导出属性",
     [](RuleContext& ctx) {
         Violations v;
         checkPluginRawExport(ctx.root, v, ctx.scannedPlugin);
         return v;
     }},
    {"渲染层依赖边界",
     [](RuleContext& ctx) {
         Violations v;
         checkRenderLayerIncludes(ctx.root, v);
         return v;
     }},
    {"接口表数量",
     [](RuleContext& ctx) {
         Violations v;
         checkInterfaceTableCount(ctx.root, v);
         return v;
     }},
    {"接口表名集合",
     [](RuleContext& ctx) {
         Violations v;
         checkInterfaceTableNames(ctx.root, v);
         return v;
     }},
    {"接口表四件套",
     [](RuleContext& ctx) {
         Violations v;
         checkInterfaceTableQuadruple(ctx.root, v);
         return v;
     }},
    {"接口表成员顺序",
     [](RuleContext& ctx) {
         Violations v;
         checkInterfaceTableLayout(ctx.root, v);
         return v;
     }},
    {"UI 组件名",
     [](RuleContext& ctx) {
         Violations v;
         checkTuiBlockNames(ctx.root, v);
         return v;
     }},
    {"文档路径",
     [](RuleContext& ctx) {
         Violations v;
         checkDocumentedPaths(ctx.root, v);
         return v;
     }},
    {"客户端模型层边界",
     [](RuleContext& ctx) {
         Violations v;
         checkModelLayerIncludes(ctx.root, v);
         return v;
     }},
    {"JSONL 模式 stdout 纪律",
     [](RuleContext& ctx) {
         Violations v;
         checkJsonlModeStdoutDiscipline(ctx.root, v);
         return v;
     }},
    {"称呼与用词",
     [](RuleContext& ctx) {
         Violations v;
         checkTerminology(ctx.root, ctx.cfg.terminology, v);
         return v;
     }},
    {"插件表调用形态",
     [](RuleContext& ctx) {
         Violations v;
         checkPluginTableCallShape(ctx.root, v);
         return v;
     }},
    {"平台宏",
     [](RuleContext& ctx) {
         Violations v;
         checkPlatformMacros(ctx.root, v, ctx.scannedPlatform);
         return v;
     }},
    {"lib 子模块依赖方向",
     [](RuleContext& ctx) {
         Violations v;
         checkLibModuleDirections(ctx.root, v, ctx.scannedLibModule);
         return v;
     }},
    {"FFI 导出与绑定一致",
     [](RuleContext& ctx) {
         Violations v;
         checkFfiBindings(ctx.root, v);
         return v;
     }},
    {"受检模块凭据不伪造",
     [](RuleContext& ctx) {
         Violations v;
         checkVerifyTokenAccess(ctx.root, v, ctx.scannedPlatform);
         return v;
     }},
};

/// 规则的报告标签 (形如 `规则 9: 接口表四件套`)
/// - [index] 从 1 开始; 越界时返回序号本身, 保证报告永远可打印
std::string ruleLabel(size_t index) {
    if (index == 0 || index > std::size(kRuleTable)) {
        return "规则 " + std::to_string(index);
    }
    return "规则 " + std::to_string(index) + ": " + kRuleTable[index - 1].name;
}

// ---------------------------------------------------------------------------
// 测试入口
// ---------------------------------------------------------------------------
TestResult testBoundaries() {
    g_bd_passed = 0;
    g_bd_failed = 0;

    const auto root = agentSourceRoot();
    if (root.empty()) {
        XX_TEST_FAILED++;
        TEST_FAIL << "boundaries: agent 源码根目录未找到 (检查构建是否传入 "
                     "AGENTXX_TEST_SOURCE_ROOT), 边界规则没有执行"
                  << std::endl;
        return TestResult{g_bd_passed, g_bd_failed};
    }
    TEST_INFO << "boundaries: agent 源码根 = " << toGeneric(root) << std::endl;

    Violations       configViolations;
    BoundariesConfig cfg;
    loadBoundariesConfig(root, cfg, configViolations);
    if (!configViolations.empty()) {
        reportViolations("boundaries 配置", configViolations);
        return TestResult{g_bd_passed, g_bd_failed};
    }

    // 规则表驱动: 依次跑表里的检查函数, 每项各有一份违规列表
    RuleContext             ctx{root, cfg};
    std::vector<Violations> results;
    results.reserve(std::size(kRuleTable));
    for (const auto& rule : kRuleTable) {
        results.push_back(rule.check(ctx));
    }

    // 扫描量下限 (来自 agent/schema/boundaries.json 的 scanMinFiles): 防止目录改名/
    // 收集逻辑失效导致"零文件全通过"的假通过
    XX_TEST_EXPECT_GE(ctx.scannedClient, static_cast<size_t>(cfg.minScannedClient));
    XX_TEST_EXPECT_GE(ctx.scannedPlugin, static_cast<size_t>(cfg.minScannedPlugin));
    XX_TEST_EXPECT_GE(ctx.scannedLib, static_cast<size_t>(cfg.minScannedLib));
    XX_TEST_EXPECT_GE(ctx.scannedPlatform, static_cast<size_t>(cfg.minScannedPlatform));
    XX_TEST_EXPECT_GE(ctx.scannedLibModule, static_cast<size_t>(cfg.minScannedLibModule));
    // 规则数量: 增删规则时一并更新这里的期望值
    XX_TEST_EXPECT_EQ(std::size(kRuleTable), size_t{20});

    // 报告标签带规则编号 (编号来自 kRuleTable 顺序, 不再手写)
    for (size_t i = 0; i < results.size(); ++i) {
        reportViolations(ruleLabel(i + 1), results[i]);
    }

    TEST_INFO << "boundaries: scanned client=" << ctx.scannedClient
              << " plugin=" << ctx.scannedPlugin << " lib=" << ctx.scannedLib
              << " files" << std::endl;
    return TestResult{g_bd_passed, g_bd_failed};
}

} // namespace test
} // namespace agentxx
