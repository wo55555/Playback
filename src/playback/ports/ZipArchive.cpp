#include "playback/ports/ZipArchive.h"

#include <atomic>

namespace playback::ports {

namespace {

constexpr std::string_view kUnavailableError = "ZIP archive backend unavailable";

class NullZipArchive final : public IZipArchive {
public:
    [[nodiscard]] bool hasEntry(std::filesystem::path const&, std::string_view) const override { return false; }

    [[nodiscard]] std::optional<std::string>
    readEntry(std::filesystem::path const&, std::string_view, std::size_t, std::string* error) const override {
        if (error) {
            *error = kUnavailableError;
        }
        return std::nullopt;
    }

    [[nodiscard]] bool
    replaceEntry(std::filesystem::path const&, std::string_view, std::string_view, std::string& error) const override {
        error = kUnavailableError;
        return false;
    }

    [[nodiscard]] bool
    writeArchive(std::filesystem::path const&, std::vector<ZipWriteEntry> const&, std::string& error) const override {
        error = kUnavailableError;
        return false;
    }
};

std::atomic<IZipArchive*> gZipArchive{nullptr};

} // namespace

void setZipArchive(IZipArchive* archive) noexcept { gZipArchive.store(archive, std::memory_order_release); }

bool hasZipArchive() noexcept { return gZipArchive.load(std::memory_order_acquire) != nullptr; }

IZipArchive* tryZipArchive() noexcept { return gZipArchive.load(std::memory_order_acquire); }

IZipArchive& zipArchive() noexcept {
    if (auto* archive = gZipArchive.load(std::memory_order_acquire)) {
        return *archive;
    }
    static NullZipArchive fallback;
    return fallback;
}

} // namespace playback::ports
