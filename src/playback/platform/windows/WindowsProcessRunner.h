#pragma once

#include "playback/ports/ProcessRunner.h"

namespace playback::platform::windows {

class WindowsProcessRunner final : public ports::IProcessRunner {
public:
    [[nodiscard]] std::optional<std::filesystem::path>
    locateFfmpeg(std::filesystem::path const& extraSearchDir = {}) const override;

    [[nodiscard]] std::optional<uint32_t> runSync(
        std::filesystem::path const&    executable,
        std::vector<std::string> const& args,
        std::filesystem::path const&    logPath,
        uint32_t                        timeoutMs
    ) const override;

    [[nodiscard]] std::unique_ptr<ports::IProcessStdinPipe> spawnWithStdin(
        std::filesystem::path const&    executable,
        std::vector<std::string> const& args,
        std::filesystem::path const&    logPath,
        std::string&                    error
    ) const override;

    [[nodiscard]] std::unique_ptr<ports::IProcessStdoutPipe> spawnWithStdout(
        std::filesystem::path const&    executable,
        std::vector<std::string> const& args,
        std::string&                    error
    ) const override;
};

} // namespace playback::platform::windows
