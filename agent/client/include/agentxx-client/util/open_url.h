#pragma once
#include <string_view>

namespace agentxx::client {

/// 判断链接是否可以交给系统默认程序打开
///
/// 只接受 `http://` / `https://` 开头且协议后有内容的链接, 且链接中的 ASCII
/// 字符必须落在 URI 允许字符集 (RFC 3986, 额外去掉单引号) 内: 双引号/反引号/
/// 反斜杠/单引号/空格/控制字符/花括号/竖线等容易被截断或注入的字符一律拒绝;
/// 非 ASCII 字节按 UTF-8 直接放行。
/// 其它协议 (file: / javascript: 等) 一律拒绝: 界面上只用于打开发布页这类网页链接。
///
/// - `url`: 待校验的 UTF-8 链接
/// - `return`: 可以打开返回 true
bool isOpenableUrl(std::string_view url);

/// 用系统默认程序打开链接 (通常落到浏览器)
///
/// - Windows: `ShellExecuteW("open")`; macOS: `open`; 其它 (Linux/Android 等): `xdg-open`
///   (Android 优先 `termux-open-url`, 不行再 `xdg-open`)
/// - 不阻塞调用线程: Windows 靠 `ShellExecuteW` 启动后立即返回, 其它平台只把
///   启动器进程启动起来就返回, 不等它 (也不等浏览器) 退出; 子进程输出丢到空设备,
///   不会污染 TUI 画面
/// - 只在链接校验通过时发起: 校验不通过 (协议不支持/含非法字符) 不执行任何命令
///
/// - `url`: 待打开的 UTF-8 链接
/// - `return`: 启动是否成功。false = 链接未通过校验或启动器没启动起来;
///   浏览器是否真的把页面打开不在此确认
bool openUrlInBrowser(std::string_view url);

} // namespace agentxx::client
