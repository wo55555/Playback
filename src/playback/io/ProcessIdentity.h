#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

namespace playback::io {

struct ProcessStamp {
    uint64_t              pid{0};
    uint64_t              createdAt{0};
    std::filesystem::path executablePath;
};

// A PID is stale only when absence or a different creation time is verified.
// Return true if the process identity cannot be checked.
[[nodiscard]] std::optional<ProcessStamp> currentProcess();

[[nodiscard]] bool isProcessRunning(uint64_t pid, uint64_t createdAt);
} // namespace playback::io
