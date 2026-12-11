#pragma once

#include "playback/ports/PcmAudioOutput.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace playback::platform::windows {

class WindowsWaveOutAudioOutput final : public ports::IPcmAudioOutput {
public:
    WindowsWaveOutAudioOutput();
    ~WindowsWaveOutAudioOutput() override;

    WindowsWaveOutAudioOutput(WindowsWaveOutAudioOutput const&)            = delete;
    WindowsWaveOutAudioOutput& operator=(WindowsWaveOutAudioOutput const&) = delete;
    WindowsWaveOutAudioOutput(WindowsWaveOutAudioOutput&&)                 = delete;
    WindowsWaveOutAudioOutput& operator=(WindowsWaveOutAudioOutput&&)      = delete;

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

} // namespace playback::platform::windows
