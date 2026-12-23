#include "agentxx-test/fixtures/foreign_writer_lock.h"

#include "agentxx/agent/writer_lease.h"
#include "utilxx_base/string_util.h"
#include <cstdint>
#include <filesystem>
#include <string>

#if XX_IS_WIN_D
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace agentxx {
namespace test {

namespace fs = std::filesystem;

ForeignWriterLock::ForeignWriterLock(const std::string& dir) {
    // 目录需先存在 (锁文件创建失败即视为未持锁)
    const auto      lockFile = agentxx::agent::SessionWriterLease::lockFilePath(dir);
    std::error_code ec;
    fs::create_directories(utilxx_base::utf8ToPath(dir), ec);
#if XX_IS_WIN_D
    auto handle = ::CreateFileW(
        utilxx_base::utf8ToPath(lockFile).c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0, // 不共享: 其他打开者 (含 SessionWriterLease) 会失败
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (handle != INVALID_HANDLE_VALUE) {
        handle_ = handle;
        held_   = true;
    }
#else
    const int fd = ::open(lockFile.c_str(), O_CREAT | O_RDWR, 0644);
    if (fd >= 0) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            handle_ = reinterpret_cast<void*>(static_cast<intptr_t>(fd));
            held_   = true;
        } else {
            ::close(fd);
        }
    }
#endif
}

ForeignWriterLock::~ForeignWriterLock() {
    if (!held_) {
        return;
    }
#if XX_IS_WIN_D
    if (handle_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(handle_));
    }
#else
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(handle_));
    if (fd >= 0) {
        ::flock(fd, LOCK_UN);
        ::close(fd);
    }
#endif
    handle_ = nullptr;
    held_   = false;
}

} // namespace test
} // namespace agentxx
