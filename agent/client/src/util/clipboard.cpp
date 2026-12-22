#include "agentxx-client/util/clipboard.h"
#include "utilxx_base/string_util.h"
#include <iostream>

#if XX_IS_WIN_D
#include <windows.h>

namespace agentxx::client {

bool copyTextToSystemClipboard(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    // 别的进程可能正开着剪贴板: OpenClipboard 会暂时失败, 等一小会儿再试几次
    bool opened = false;
    for (int attempt = 0; attempt < 5 && !opened; ++attempt) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(10);
    }
    if (!opened) {
        return false;
    }
    EmptyClipboard();
    bool      ok = false;
    const int wlen
        = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (wlen > 0) {
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, static_cast<SIZE_T>(wlen + 1) * sizeof(wchar_t));
        if (hMem) {
            wchar_t* dst = static_cast<wchar_t*>(GlobalLock(hMem));
            if (dst) {
                MultiByteToWideChar(
                    CP_UTF8,
                    0,
                    text.data(),
                    static_cast<int>(text.size()),
                    dst,
                    wlen
                );
                dst[wlen] = L'\0';
                GlobalUnlock(hMem);
                // 成功时剪贴板拥有 hMem 所有权; 失败则释放, 避免泄漏
                ok = SetClipboardData(CF_UNICODETEXT, hMem) != nullptr;
                if (!ok) {
                    GlobalFree(hMem);
                }
            } else {
                GlobalFree(hMem);
            }
        }
    }
    CloseClipboard();
    return ok;
}

} // namespace agentxx::client

#else

#include <unistd.h>

namespace agentxx::client {

bool copyTextToSystemClipboard(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    // OSC 52 只有终端会解释; stdout 不是终端时写出去只是一串看不见的转义字符,
    // 不算复制成功
    if (::isatty(STDOUT_FILENO) != 1) {
        return false;
    }
    // ESC ] 52 ; c ; <base64> BEL — 无可见输出, 与 FTXUI 屏幕刷新流交错安全
    std::cout << "\x1b]52;c;" << utilxx_base::base64Encode(text) << "\x07" << std::flush;
    return true;
}

} // namespace agentxx::client

#endif
