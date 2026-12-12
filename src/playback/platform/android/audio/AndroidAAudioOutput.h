#pragma once

#include "playback/ports/PcmAudioOutput.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace playback::platform::android {

class AndroidAAudioOutput final : public ports::IPcmAudioOutput {
public:
    AndroidAAudioOutput();
    ~AndroidAAudioOutput() override;

    AndroidAAudioOutput(AndroidAAudioOutput const&)            = delete;
    AndroidAAudioOutput& operator=(AndroidAAudioOutput const&) = delete;
    AndroidAAudioOutput(AndroidAAudioOutput&&)                 = delete;
    AndroidAAudioOutput& operator=(AndroidAAudioOutput&&)      = delete;

    [[nodiscard]] bool isOpen() const noexcept override;

    [[nodiscard]] bool open(ports::PcmAudioSpec const& spec) override;

    void close() override;

    void reset() override;

    void reclaimCompleted() override;

    [[nodiscard]] std::size_t inFlightCount() const noexcept override;

    [[nodiscard]] std::size_t availableSlotCount() const noexcept override;

    [[nodiscard]] bool submitBuffer(int16_t const* pcmInterleaved, std::size_t sampleCount) override;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace playback::platform::android
