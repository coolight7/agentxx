/// 控制面共用的小存储工具: 安全写文件 (先写临时文件再改名) 与读文件
///
/// 读文件区分"不存在"与"读取失败"; 写文件失败返回原因, 不在目标文件上留下半份内容。
#pragma once

#include "utilxx_base/log.h"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>

namespace agentxx {
namespace control {
namespace detail {

/// 读文本文件的结果
enum class TextFileRead {
    Ok,
    NotFound,
    Error,
};

/// 读整个文本文件
inline TextFileRead readTextFile(std::string_view path, std::string& out, std::string& error) {
    out.clear();
    error.clear();
    std::error_code ec;
    const std::filesystem::path filePath{std::string{path}};
    const bool                   exists = std::filesystem::exists(filePath, ec);
    if (ec) {
        error = ec.message();
        return TextFileRead::Error;
    }
    if (!exists) {
        return TextFileRead::NotFound;
    }
    std::ifstream in{std::string{path}, std::ios::binary};
    if (!in) {
        error = "无法打开文件";
        return TextFileRead::Error;
    }
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (in.bad()) {
        error = "读取文件失败";
        return TextFileRead::Error;
    }
    return TextFileRead::Ok;
}

/// 安全写文本文件: 先写 `<path>.tmp`, 完成后改名替换目标文件
/// - 缺少父目录时自动创建 (POSIX 上把文件权限定为仅所有者可读写)
/// - 失败时清掉临时文件并填 `error`, 目标文件保持原样
inline bool
    writeTextFileAtomically(std::string_view path, std::string_view text, std::string& error) {
    error.clear();
    const std::filesystem::path target{std::string{path}};
    std::error_code             ec;
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) {
            error = ec.message();
            return false;
        }
    }
    const std::string tmpPath = std::string{path} + ".tmp";
    {
        std::ofstream out{tmpPath, std::ios::binary | std::ios::trunc};
        if (!out) {
            error = "无法打开临时文件: " + tmpPath;
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out.good()) {
            error = "写入临时文件失败: " + tmpPath;
            out.close();
            std::error_code cleanup;
            std::filesystem::remove(tmpPath, cleanup);
            return false;
        }
    }
#if !XX_IS_WIN_D
    std::error_code permEc;
    std::filesystem::permissions(
        tmpPath,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace,
        permEc
    );
#endif
    std::filesystem::rename(tmpPath, target, ec);
    if (ec) {
        error = ec.message();
        std::error_code cleanup;
        std::filesystem::remove(tmpPath, cleanup);
        return false;
    }
    return true;
}

} // namespace detail
} // namespace control
} // namespace agentxx
