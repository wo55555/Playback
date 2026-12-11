#include "playback/ports/ProcessRunner.h"

#include <atomic>
#include <string_view>

namespace playback::ports {

namespace {

constexpr std::string_view kUnavailableError = "External process runner unavailable";

class NullProcessRunner final : public IProcessRunner {
public:
    [[nodiscard]] std::optional<std::filesystem::path> locateFfmpeg(std::filesystem::path const&) const override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<uint32_t> runSync(
        std::filesystem::path const&,
        std::vector<std::string> const&,
        std::filesystem::path const&,
        uint32_t
    ) const override {
        return std::nullopt;
    }

    [[nodiscard]] std::unique_ptr<IProcessStdinPipe> spawnWithStdin(
        std::filesystem::path const&,
        std::vector<std::string> const&,
        std::filesystem::path const&,
        std::string& error
    ) const override {
        error = kUnavailableError;
        return nullptr;
    }

    [[nodiscard]] std::unique_ptr<IProcessStdoutPipe>
    spawnWithStdout(std::filesystem::path const&, std::vector<std::string> const&, std::string& error) const override {
        error = kUnavailableError;
        return nullptr;
    }
};

std::atomic<IProcessRunner*> gProcessRunner{nullptr};

} // namespace

void setProcessRunner(IProcessRunner* runner) noexcept { gProcessRunner.store(runner, std::memory_order_release); }

bool hasProcessRunner() noexcept { return gProcessRunner.load(std::memory_order_acquire) != nullptr; }

IProcessRunner* tryProcessRunner() noexcept { return gProcessRunner.load(std::memory_order_acquire); }

IProcessRunner& processRunner() noexcept {
    if (auto* runner = gProcessRunner.load(std::memory_order_acquire)) {
        return *runner;
    }
    static NullProcessRunner fallback;
    return fallback;
}

} // namespace playback::ports
