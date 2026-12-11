#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

namespace playback::ports {

struct ProcessStamp {
    uint64_t              pid{0};
    uint64_t              createdAt{0};
    std::filesystem::path executablePath;
};

// Narrow process identity port keeping shared locking/lifecycle code free of OS process APIs.
class IProcessIdentity {
public:
    virtual ~IProcessIdentity() = default;

    [[nodiscard]] virtual std::optional<ProcessStamp> currentProcess() const = 0;

    [[nodiscard]] virtual bool isProcessRunning(uint64_t pid, uint64_t createdAt) const = 0;
};

void setProcessIdentity(IProcessIdentity* identity) noexcept;

[[nodiscard]] bool hasProcessIdentity() noexcept;

[[nodiscard]] IProcessIdentity* tryProcessIdentity() noexcept;

// Returns the active process identity backend, or a fallback stub reporting no active process.
[[nodiscard]] IProcessIdentity& processIdentity() noexcept;

} // namespace playback::ports
