#include "playback/io/FilePublication.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace playback::io::detail {

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1U << 0)
#endif

bool renameNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept {
#ifdef SYS_renameat2
    if (::syscall(SYS_renameat2, AT_FDCWD, src.c_str(), AT_FDCWD, dst.c_str(), RENAME_NOREPLACE) == 0) {
        ec.clear();
        return true;
    }
    int const err = errno;
    if (err == EEXIST) {
        ec = std::make_error_code(std::errc::file_exists);
    } else if (err == ENOSYS || err == EINVAL || err == EOPNOTSUPP) {
        ec = std::make_error_code(std::errc::function_not_supported);
    } else {
        ec = std::error_code(err, std::generic_category());
    }
    return false;
#else
    (void)src;
    (void)dst;
    ec = std::make_error_code(std::errc::function_not_supported);
    return false;
#endif
}

std::FILE* openExclusiveBinaryFile(std::filesystem::path const& path, std::error_code& ec) noexcept {
    int const fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        ec = std::error_code(errno, std::generic_category());
        return nullptr;
    }
    std::FILE* const file = ::fdopen(fd, "w+b");
    if (!file) {
        int const err = errno;
        ::close(fd);
        ec = err != 0 ? std::error_code(err, std::generic_category()) : std::make_error_code(std::errc::io_error);
        return nullptr;
    }
    ec.clear();
    return file;
}

} // namespace playback::io::detail
