/// 系统链接处理器注册 (`agentxx://`)
///
/// 各平台做法不同, 所以这里只是一层薄封装:
/// - Windows: 写 `HKCU\Software\Classes\agentxx` (只占当前用户, 不需要管理员),
///   写完广播 `WM_SETTINGCHANGE` 让资源管理器重新读关联;
/// - Linux: 写 `~/.local/share/applications/agentxx-handler.desktop`, 再让
///   `xdg-mime` 把它设成 `x-scheme-handler/agentxx` 的默认程序;
/// - macOS / Android: 不注册。终端程序没有 `.app` 包, 系统不会把链接投给它;
///   Android 由外层应用在清单里声明 intent-filter。
///
/// 注册与调试构建会互相覆盖 ("运行哪个就注册哪个"), 与仓库里其它 GUI 程序一致,
/// 因此这里不做多安装并联。
#pragma once

#include <string>
#include <string_view>

namespace agentxx {
namespace control {

/// 链接处理器的注册状态
struct SchemeStatus {
    /// 本平台能不能注册
    bool supported = false;
    /// 已经注册且指向本可执行文件
    bool installed = false;
    /// 当前注册的命令行 (未注册时为空)
    std::string registeredCommand;
    /// 本进程认为应该注册的命令行
    std::string expectedCommand;
    /// 给人看的说明 (不支持的原因、注册项位置等)
    std::string detail;
};

/// 本进程可执行文件的全路径 (正斜杠; 取不到时为空串)
std::string currentExecutablePath();

/// 查询注册状态 (`exePath` 为空时取当前可执行文件)
SchemeStatus schemeStatus(std::string_view exePath = {});

/// Linux desktop 文件内容 (路径加引号并转义; 纯字符串生成, 便于测试)
std::string schemeDesktopFileContent(std::string_view exePath);

/// 从 desktop 文件内容里取 `Exec=` 行的值 (没有时为空)
std::string schemeDesktopExecValue(std::string_view content);

/// 注册链接处理器 (幂等)
/// - 已经指向同一个可执行文件时直接返回 true, 不重写注册项
bool installScheme(std::string& error, std::string_view exePath = {});

/// 取消注册 (本来就未注册时返回 true); Linux 同时清掉 mimeapps.list 里的默认关联
bool uninstallScheme(std::string& error);

/// 启动时调用: 只检测并记日志, 未注册时提示用 `agentxx cli scheme install` 注册
/// - 启动不自动写系统关联; 失败或未注册都不影响控制面其余入口
void ensureSchemeRegistered();

} // namespace control
} // namespace agentxx
