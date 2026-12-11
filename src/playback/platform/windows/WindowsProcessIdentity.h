#pragma once

#include "playback/ports/ProcessIdentity.h"

namespace playback::platform::windows {

class WindowsProcessIdentity final : public ports::IProcessIdentity {
public:
    [[nodiscard]] std::optional<ports::ProcessStamp> currentProcess() const override;

    [[nodiscard]] bool isProcessRunning(uint64_t pid, uint64_t createdAt) const override;
};

} // namespace playback::platform::windows
