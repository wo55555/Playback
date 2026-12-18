#include "playback/io/FilePublication.h"

#include <atomic>
#include <cstdint>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#elif defined(__ANDROID__) || defined(__unix__)
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <cerrno>
#include <chrono>
#include <format>
#include <fstream>

namespace playback::io {

namespace {

bool allowsFileFallback(std::error_code const& ec) noexcept {
    return ec == std::errc::cross_device_link || ec == std::errc::function_not_supported
        || ec == std::errc::operation_not_supported || ec == std::errc::not_supported;
}

bool allowsHardLinkFallback(std::error_code const& ec) noexcept {
    // A filesystem policy can deny hard links while allowing exclusive file creation.
    return allowsFileFallback(ec) || ec == std::errc::permission_denied;
}

bool copyToFile(std::ifstream& input, std::FILE* output) noexcept {
    try {
        char buffer[64 * 1024];
        while (input) {
            input.read(buffer, sizeof(buffer));
            auto const count = static_cast<std::size_t>(input.gcount());
            if (count && std::fwrite(buffer, 1, count, output) != count) return false;
        }
        return input.eof() && !input.bad();
    } catch (...) {
        return false;
    }
}

bool copyFileExclusive(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec,
    bool                         rollbackOnFailure
) noexcept {
    try {
        errno = 0;
        std::ifstream input(src, std::ios::binary);
        if (!input) {
            ec = errno ? std::error_code(errno, std::generic_category()) : std::make_error_code(std::errc::io_error);
            return false;
        }
        auto* output = openExclusiveBinaryFile(dst, ec);
        if (!output) return false;
        bool const copied  = copyToFile(input, output);
        bool const flushed = std::fflush(output) == 0 && !std::ferror(output);
        bool const closed  = std::fclose(output) == 0;
        if (copied && flushed && closed) return true;
        if (rollbackOnFailure) {
            std::error_code ignored;
            std::filesystem::remove(dst, ignored);
        }
        ec = std::make_error_code(std::errc::io_error);
    } catch (std::system_error const& error) {
        ec = error.code();
    } catch (...) {
        ec = std::make_error_code(std::errc::io_error);
    }
    return false;
}

} // namespace

#if defined(_WIN32)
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

#elif defined(__ANDROID__) || defined(__unix__)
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

#else
bool renameNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept {
    (void)src;
    (void)dst;
    ec = std::make_error_code(std::errc::function_not_supported);
    return false;
}

std::FILE* openExclusiveBinaryFile(std::filesystem::path const& path, std::error_code& ec) noexcept {
    ec.clear();
    try {
        auto* file = std::fopen(path.string().c_str(), "w+bx");
        if (!file) ec = std::error_code(errno, std::generic_category());
        return file;
    } catch (std::system_error const& error) {
        ec = error.code();
    } catch (...) {
        ec = std::make_error_code(std::errc::io_error);
    }
    return nullptr;
}

#endif
bool publishFileNoReplace(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec
) noexcept {
    if (renameNoReplace(src, dst, ec)) return true;
    if (!allowsFileFallback(ec)) return false;

    std::filesystem::create_hard_link(src, dst, ec);
    if (ec && (!allowsHardLinkFallback(ec) || !copyFileExclusive(src, dst, ec, false))) return false;

    std::error_code ignored;
    std::filesystem::remove(src, ignored);
    return true;
}

bool moveFileNoReplace(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec
) noexcept {
    if (renameNoReplace(src, dst, ec)) return true;
    if (!allowsFileFallback(ec)) return false;

    std::error_code ignored;
    auto const      removeSourceOrRollback = [&](std::filesystem::path const& source) {
        if (std::filesystem::remove(source, ec)) return true;
        if (!ec) ec = std::make_error_code(std::errc::no_such_file_or_directory);
        std::filesystem::remove(dst, ignored);
        return false;
    };

    bool const crossDevice = ec == std::errc::cross_device_link;
    if (!crossDevice) {
        std::filesystem::create_hard_link(src, dst, ec);
        if (!ec) return removeSourceOrRollback(src);
        if (!allowsHardLinkFallback(ec)) return false;
    }

    // Claim the original entry before copying: another writer can reuse src during the copy.
    std::filesystem::path stageDir;
    std::filesystem::path stageFile;
    try {
        static std::atomic<std::uint64_t> counter{0};
        auto const                        stamp     = std::chrono::steady_clock::now().time_since_epoch().count();
        auto const                        nextStage = [&] {
            auto const id = counter.fetch_add(1, std::memory_order_relaxed);
            return src.parent_path() / std::format(".pbmove.{}.{}", stamp, id);
        };
        if (crossDevice) {
            stageFile = nextStage();
            if (!renameNoReplace(src, stageFile, ec)) return false;
        } else {
            // Plain rename is safe only inside an exclusively created directory.
            for (int attempt = 1;; ++attempt) {
                stageDir  = nextStage();
                stageFile = stageDir / "f";
                if (std::filesystem::create_directory(stageDir, ec)) break;
                if (ec && ec != std::errc::file_exists) return false;
                if (attempt == 16) {
                    ec = std::make_error_code(std::errc::file_exists);
                    return false;
                }
            }
            std::filesystem::rename(src, stageFile, ec);
            if (ec) {
                std::filesystem::remove(stageDir, ignored);
                return false;
            }
        }
    } catch (std::system_error const& error) {
        ec = error.code();
        return false;
    } catch (...) {
        ec = std::make_error_code(std::errc::io_error);
        return false;
    }
    bool const moved = copyFileExclusive(stageFile, dst, ec, true) && removeSourceOrRollback(stageFile);
    if (!moved) {
        (void)publishFileNoReplace(stageFile, src, ignored);
    }
    if (!crossDevice) std::filesystem::remove(stageDir, ignored);
    return moved;
}

bool publishDirectoryNoReplace(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec
) noexcept {
    if (renameNoReplace(src, dst, ec)) return true;
    if (!allowsFileFallback(ec)) return false;
    try {
        if (!std::filesystem::is_directory(std::filesystem::symlink_status(src, ec))) {
            if (!ec) ec = std::make_error_code(std::errc::not_a_directory);
            return false;
        }
        std::filesystem::directory_iterator it(src, ec);
        if (ec) return false;
        if (!std::filesystem::create_directory(dst, ec) || ec) {
            if (!ec) ec = std::make_error_code(std::errc::file_exists);
            return false;
        }
        while (it != std::filesystem::directory_iterator{}) {
            if (!std::filesystem::is_regular_file(it->symlink_status(ec))) {
                if (!ec) ec = std::make_error_code(std::errc::invalid_argument);
                return false;
            }
            auto const entry = it->path();
            it.increment(ec);
            if (ec || !publishFileNoReplace(entry, dst / entry.filename(), ec)) return false;
        }
        return std::filesystem::remove(src, ec);
    } catch (std::system_error const& error) {
        ec = error.code();
    } catch (...) {
        ec = std::make_error_code(std::errc::io_error);
    }
    return false;
}

} // namespace playback::io
