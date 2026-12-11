#include "playback/ports/ProcessIdentity.h"

#include <atomic>

namespace playback::ports {

namespace {

class NullProcessIdentity final : public IProcessIdentity {
public:
    [[nodiscard]] std::optional<ProcessStamp> currentProcess() const override { return std::nullopt; }

    [[nodiscard]] bool isProcessRunning(uint64_t, uint64_t) const override { return false; }
};

std::atomic<IProcessIdentity*> gProcessIdentity{nullptr};

} // namespace

void setProcessIdentity(IProcessIdentity* identity) noexcept {
    gProcessIdentity.store(identity, std::memory_order_release);
}

bool hasProcessIdentity() noexcept { return gProcessIdentity.load(std::memory_order_acquire) != nullptr; }

IProcessIdentity* tryProcessIdentity() noexcept { return gProcessIdentity.load(std::memory_order_acquire); }

IProcessIdentity& processIdentity() noexcept {
    if (auto* identity = gProcessIdentity.load(std::memory_order_acquire)) {
        return *identity;
    }
    static NullProcessIdentity fallback;
    return fallback;
}

} // namespace playback::ports
