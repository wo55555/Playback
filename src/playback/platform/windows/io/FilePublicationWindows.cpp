#include "playback/io/FilePublication.h"

#include <cerrno>
#include <cstdint>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>

namespace playback::io::detail {

bool renameNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept {
    if (MoveFileExW(src.c_str(), dst.c_str(), 0) != 0) {
        ec.clear();
        return true;
    }
    DWORD const err = GetLastError();
    if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) {
        ec = std::make_error_code(std::errc::file_exists);
    } else {
        ec = std::error_code(static_cast<int>(err), std::system_category());
    }
    return false;
}

std::FILE* openExclusiveBinaryFile(std::filesystem::path const& path, std::error_code& ec) noexcept {
    HANDLE const handle = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr
    );
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD const err = GetLastError();
        if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) {
            ec = std::make_error_code(std::errc::file_exists);
        } else {
            ec = std::error_code(static_cast<int>(err), std::system_category());
        }
        return nullptr;
    }

    int const fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDWR | _O_BINARY);
    if (fd == -1) {
        int const crtErr = errno;
        CloseHandle(handle);
        ec = crtErr != 0 ? std::error_code(crtErr, std::generic_category()) : std::make_error_code(std::errc::io_error);
        return nullptr;
    }

    std::FILE* const file = _fdopen(fd, "w+b");
    if (!file) {
        int const crtErr = errno;
        _close(fd);
        ec = crtErr != 0 ? std::error_code(crtErr, std::generic_category()) : std::make_error_code(std::errc::io_error);
        return nullptr;
    }

    ec.clear();
    return file;
}

} // namespace playback::io::detail
