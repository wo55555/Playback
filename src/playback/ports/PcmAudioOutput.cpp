#include "playback/ports/PcmAudioOutput.h"

#include <atomic>

namespace playback::ports {

namespace {

class NullPcmAudioOutput final : public IPcmAudioOutput {
public:
    [[nodiscard]] bool isOpen() const noexcept override { return false; }

    [[nodiscard]] bool open(PcmAudioSpec const&) override { return false; }

    void close() override {}

    void reset() override {}

    void reclaimCompleted() override {}

    [[nodiscard]] std::size_t inFlightCount() const noexcept override { return 0; }

    [[nodiscard]] std::size_t availableSlotCount() const noexcept override { return 0; }

    [[nodiscard]] bool submitBuffer(int16_t const*, std::size_t) override { return false; }
};

std::atomic<IPcmAudioOutput*> gPcmAudioOutput{nullptr};

} // namespace

void setPcmAudioOutput(IPcmAudioOutput* output) noexcept { gPcmAudioOutput.store(output, std::memory_order_release); }

bool hasPcmAudioOutput() noexcept { return gPcmAudioOutput.load(std::memory_order_acquire) != nullptr; }

IPcmAudioOutput* tryPcmAudioOutput() noexcept { return gPcmAudioOutput.load(std::memory_order_acquire); }

IPcmAudioOutput& pcmAudioOutput() noexcept {
    if (auto* output = gPcmAudioOutput.load(std::memory_order_acquire)) {
        return *output;
    }
    static NullPcmAudioOutput fallback;
    return fallback;
}

} // namespace playback::ports
