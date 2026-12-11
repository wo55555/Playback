#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace playback::ports {

class IProcessStdinPipe {
public:
    virtual ~IProcessStdinPipe() = default;

    [[nodiscard]] virtual bool write(std::byte const* data, std::size_t size, std::string& error) = 0;

    virtual void closeInput() = 0;

    virtual void terminate() = 0;

    [[nodiscard]] virtual uint32_t waitForExit(uint32_t timeoutMs, bool& timedOut) = 0;

    [[nodiscard]] virtual uint64_t processId() const noexcept = 0;
};

class IProcessStdoutPipe {
public:
    virtual ~IProcessStdoutPipe() = default;

    [[nodiscard]] virtual bool
    read(std::byte* buffer, std::size_t maxBytes, std::size_t& bytesRead, bool& readFailed) = 0;

    virtual void terminate() = 0;

    [[nodiscard]] virtual std::optional<uint32_t> waitForExit(uint32_t timeoutMs) = 0;
};

// Narrow external process runner port keeping shared export/media code free of OS process APIs.
class IProcessRunner {
public:
    virtual ~IProcessRunner() = default;

    [[nodiscard]] virtual std::optional<std::filesystem::path>
    locateFfmpeg(std::filesystem::path const& extraSearchDir = {}) const = 0;

    [[nodiscard]] virtual std::optional<uint32_t> runSync(
        std::filesystem::path const&    executable,
        std::vector<std::string> const& args,
        std::filesystem::path const&    logPath,
        uint32_t                        timeoutMs
    ) const = 0;

    [[nodiscard]] virtual std::unique_ptr<IProcessStdinPipe> spawnWithStdin(
        std::filesystem::path const&    executable,
        std::vector<std::string> const& args,
        std::filesystem::path const&    logPath,
        std::string&                    error
    ) const = 0;

    [[nodiscard]] virtual std::unique_ptr<IProcessStdoutPipe> spawnWithStdout(
        std::filesystem::path const&    executable,
        std::vector<std::string> const& args,
        std::string&                    error
    ) const = 0;
};

void setProcessRunner(IProcessRunner* runner) noexcept;

[[nodiscard]] bool hasProcessRunner() noexcept;

[[nodiscard]] IProcessRunner* tryProcessRunner() noexcept;

// Returns the active process runner backend, or a fallback stub returning "External process runner unavailable".
[[nodiscard]] IProcessRunner& processRunner() noexcept;

} // namespace playback::ports
