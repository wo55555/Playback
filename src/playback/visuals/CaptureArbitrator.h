#pragma once

#include <atomic>

namespace playback::visuals {

class CaptureArbitrator {
public:
    void setExportActive(bool active) noexcept { mExportActive.store(active, std::memory_order_release); }

    [[nodiscard]] bool isExportActive() const noexcept { return mExportActive.load(std::memory_order_acquire); }

    [[nodiscard]] bool canStartThumbnail() const noexcept { return !isExportActive(); }

    [[nodiscard]] bool canServiceThumbnail() const noexcept { return !isExportActive(); }

    [[nodiscard]] bool canSaveThumbnail() const noexcept { return !isExportActive(); }

private:
    std::atomic<bool> mExportActive{false};
};

} // namespace playback::visuals
