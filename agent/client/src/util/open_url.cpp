#include "agentxx-client/util/open_url.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <cstddef>
#include <string>
#include <string_view>

#if XX_IS_WIN_D
#include <windows.h>
// ShellExecuteW 声明在 shellapi.h: 项目其它头文件定义了 WIN32_LEAN_AND_MEAN,
// 该头不会被 windows.h 自动包含, 必须显式包含
#include <shellapi.h>
// ShellExecuteW 位于 shell32; MSVC/MinGW 的默认链接列表一般已含它, 这里再显式
// 声明一次, 避免精简链接配置下找不到符号
#if XX_IS_MSVC_D || XX_IS_MINGW_D
#pragma comment(lib, "shell32.lib")
#endif
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace agentxx::client {

namespace {

/// 忽略 ASCII 大小写比较前缀 (协议名大小写不敏感)
bool startsWithIgnoreCase(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        char a = text[i];
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<char>(a - 'A' + 'a');
        }
        if (a != prefix[i]) {
            return false;
        }
    }
    return true;
}

#if !XX_IS_WIN_D
/// 启动一个外部程序并返回是否启动成功 (不等它退出)
/// - `program` 按 PATH 查找, `arg` 原样作为第一个参数传给程序
/// - 中间再 fork 一次: 中间子进程由这里收回, 最终子进程交给系统回收,
///   调用方不会留下僵尸进程
/// - exec 成功时管道写端随 exec 关闭, 父进程读到 EOF; 失败时子进程把 errno 写进管道
bool launchDetached(const char* program, const char* arg) {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) {
        return false;
    }
    const pid_t child = ::fork();
    if (child < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        return false;
    }
    if (child == 0) {
        // 中间子进程: 关掉读端, fork 出最终执行程序的进程后立刻退出
        ::close(fds[0]);
        const pid_t grand = ::fork();
        if (grand != 0) {
            ::_exit(grand < 0 ? 1 : 0);
        }
        // 最终子进程: 写端设 close-on-exec, exec 成功后它自动关闭
        ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
        // 子进程输出重定向到空设备, 不污染调用方的终端画面
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                ::close(devnull);
            }
        }
        char* const argv[] = {const_cast<char*>(program), const_cast<char*>(arg), nullptr};
        ::execvp(program, argv);
        const int err = errno;
        (void)!::write(fds[1], &err, sizeof(err));
        ::_exit(127);
    }
    ::close(fds[1]);
    // 收回中间子进程 (它 fork 完最终子进程就退出)
    int status = 0;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            status = -1;
            break;
        }
    }
    int     err = 0;
    ssize_t got = 0;
    do {
        got = ::read(fds[0], &err, sizeof(err));
    } while (got < 0 && errno == EINTR);
    ::close(fds[0]);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 && got <= 0;
}
#endif

} // namespace

bool isOpenableUrl(std::string_view url) {
    // 协议: 只允许 http/https (网页链接; 其它协议不交给系统默认程序打开),
    // 且协议之后必须还有内容 (拒绝 "https://" 这类空地址)
    std::size_t prefixLen = 0;
    if (url.size() > 7 && startsWithIgnoreCase(url, "http://")) {
        prefixLen = 7;
    } else if (url.size() > 8 && startsWithIgnoreCase(url, "https://")) {
        prefixLen = 8;
    } else {
        return false;
    }
    if (url.size() <= prefixLen) {
        return false;
    }
    // 字符白名单 = URI 允许字符 (RFC 3986) 去掉单引号:
    // 白名单外的字符 (双引号/反引号/反斜杠/单引号/空格/控制字符/花括号/竖线等)
    // 一律拒绝: 这些字符在命令串与参数传递里容易被截断或注入。
    // 非 ASCII 字节 (UTF-8) 直接放行, Windows 侧经 ShellExecuteW 按宽字符处理
    for (const char ch : url) {
        const auto c = static_cast<unsigned char>(ch);
        if (c >= 0x80) {
            continue;
        }
        const bool alnum
            = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (alnum) {
            continue;
        }
        switch (ch) {
            case '-':
            case '.':
            case '_':
            case '~':
            case ':':
            case '/':
            case '?':
            case '#':
            case '[':
            case ']':
            case '@':
            case '!':
            case '$':
            case '&':
            case '(':
            case ')':
            case '*':
            case '+':
            case ',':
            case ';':
            case '=':
            case '%':
                continue;
            default:
                return false;
        }
    }
    return true;
}

bool openUrlInBrowser(std::string_view url) {
    if (!isOpenableUrl(url)) {
        XX_LOGW("[client] refuse to open url: {}", url);
        return false;
    }
    const std::string target{url};
#if XX_IS_WIN_D
    // 宽字符 API: 链接中的非 ASCII 字符按 UTF-8 → UTF-16 转换
    // (ShellExecuteW 不经 shell 解析, 无参数注入面); 它在启动后立即返回
    const std::wstring wide = utilxx_base::utf8ToPath(target).wstring();
    const auto         ret  = reinterpret_cast<intptr_t>(
        ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL)
    );
    // ShellExecuteW 返回值 <= 32 表示失败 (见 Win32 文档)
    if (ret <= 32) {
        XX_LOGW("[client] ShellExecute failed ({}) for url: {}", ret, target);
        return false;
    }
    return true;
#else
    // 只确认启动器程序启动了: 它让浏览器打开后就自己退出, 这里不陪它等
    // (桌面环境下 xdg-open 一类工具可能很久才退, 不能卡住界面线程)
#if XX_IS_MACOS_D
    const bool started = launchDetached("open", target.c_str());
#elif XX_IS_ANDROID_D
    // Android (Termux 等环境): 优先 termux-open-url (termux-api 提供),
    // 不可用时回退 xdg-open
    const bool started = launchDetached("termux-open-url", target.c_str())
                         || launchDetached("xdg-open", target.c_str());
#else
    // Linux 等: xdg-open 按桌面默认程序打开
    const bool started = launchDetached("xdg-open", target.c_str());
#endif
    if (!started) {
        XX_LOGW("[client] failed to launch browser for url: {}", target);
    }
    return started;
#endif
}

} // namespace agentxx::client
