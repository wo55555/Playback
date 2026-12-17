#include "playback/ports/PlatformHost.h"

#include <atomic>
#include <cerrno>
#include <fstream>

namespace playback::ports {

namespace {

class DefaultFallbackPlatformHost final : public IPlatformHost {
public:
    [[nodiscard]] std::filesystem::path modDir() const override { return std::filesystem::current_path(); }

    [[nodiscard]] std::filesystem::path dataDir() const override { return std::filesystem::current_path() / "data"; }

    [[nodiscard]] std::filesystem::path configDir() const override {
        return std::filesystem::current_path() / "config";
    }

    [[nodiscard]] configuration::Config& config() override { return mConfig; }

    void log(LogLevel, std::string_view) const override {}

    [[nodiscard]] PlatformTraits traits() const noexcept override { return {}; }

    [[nodiscard]] std::string currentGameVersion() const override { return {}; }

    [[nodiscard]] int currentProtocolVersion() const override { return 0; }

    [[nodiscard]] std::filesystem::path exportRootDir() const override { return {}; }

    bool patchVtableSlot(void**, void*, void**) override { return false; }

    void requestFilePick(FilePickRequest, FilePickCallback callback) override {
        if (callback) callback(std::nullopt);
    }

    bool revealPath(std::filesystem::path const&) override { return false; }

    [[nodiscard]] UiFontPaths uiFontPaths() const override { return {}; }

    bool requestDeferredWindowClose(void*) override { return false; }

private:
    configuration::Config mConfig;
};

std::atomic<IPlatformHost*>      gPlatformHost{nullptr};
std::atomic<RenameNoReplaceFn>   gRenameNoReplaceHook{nullptr};
std::atomic<OpenExclusiveFileFn> gOpenExclusiveFileHook{nullptr};

bool copyToFile(std::filesystem::path const& src, std::FILE* output) noexcept {
    try {
        std::ifstream input(src, std::ios::binary);
        char          buffer[64 * 1024];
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

} // namespace

void setPlatformHost(IPlatformHost* host) noexcept { gPlatformHost.store(host, std::memory_order_release); }

IPlatformHost* tryPlatformHost() noexcept { return gPlatformHost.load(std::memory_order_acquire); }

IPlatformHost& platformHost() {
    if (auto* host = gPlatformHost.load(std::memory_order_acquire)) {
        return *host;
    }
    static DefaultFallbackPlatformHost fallback;
    return fallback;
}

void setRenameNoReplaceHook(RenameNoReplaceFn fn) noexcept {
    gRenameNoReplaceHook.store(fn, std::memory_order_release);
}

void setOpenExclusiveFileHook(OpenExclusiveFileFn fn) noexcept {
    gOpenExclusiveFileHook.store(fn, std::memory_order_release);
}

bool renameNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept {
    if (auto fn = gRenameNoReplaceHook.load(std::memory_order_acquire)) {
        ec.clear();
        return fn(src, dst, ec);
    }
    ec = std::make_error_code(std::errc::function_not_supported);
    return false;
}

std::FILE* openExclusiveBinaryFile(std::filesystem::path const& path, std::error_code& ec) noexcept {
    ec.clear();
    if (auto fn = gOpenExclusiveFileHook.load(std::memory_order_acquire)) return fn(path, ec);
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

bool publishFileNoReplace(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec
) noexcept {
    std::filesystem::create_hard_link(src, dst, ec);
    if (ec) {
        if (ec == std::errc::file_exists) return false;
        if (renameNoReplace(src, dst, ec)) return true;
        if (ec == std::errc::file_exists) return false;

        auto* output = openExclusiveBinaryFile(dst, ec);
        if (!output) return false;
        bool const copied  = copyToFile(src, output);
        bool const flushed = std::fflush(output) == 0 && !std::ferror(output);
        bool const closed  = std::fclose(output) == 0;
        if (!copied || !flushed || !closed) {
            // The path may already belong to someone else. Never unlink it on failure.
            ec = std::make_error_code(std::errc::io_error);
            return false;
        }
    }
    std::error_code ignored;
    std::filesystem::remove(src, ignored);
    return true;
}

bool publishDirectoryNoReplace(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec
) noexcept {
    if (renameNoReplace(src, dst, ec)) return true;
    if (ec == std::errc::file_exists) return false;
    try {
        if (!std::filesystem::create_directory(dst, ec) || ec) {
            if (!ec) ec = std::make_error_code(std::errc::file_exists);
            return false;
        }
        std::filesystem::directory_iterator it(src, ec);
        if (ec) return false;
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

} // namespace playback::ports
