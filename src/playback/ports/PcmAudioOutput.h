#pragma once

#include <cstddef>
#include <cstdint>

namespace playback::ports {

struct PcmAudioSpec {
    uint32_t sampleRate{48000};
    uint16_t channels{2};
    uint16_t bitsPerSample{16};
    uint32_t framesPerBuffer{960};
    uint32_t bufferCount{4};
};

// Narrow PCM audio output port keeping shared audio playback code free of OS audio APIs.
class IPcmAudioOutput {
public:
    virtual ~IPcmAudioOutput() = default;

    [[nodiscard]] virtual bool isOpen() const noexcept = 0;

    [[nodiscard]] virtual bool open(PcmAudioSpec const& spec) = 0;

    virtual void close() = 0;

    virtual void reset() = 0;

    virtual void reclaimCompleted() = 0;

    [[nodiscard]] virtual std::size_t inFlightCount() const noexcept = 0;

    [[nodiscard]] virtual std::size_t availableSlotCount() const noexcept = 0;

    [[nodiscard]] virtual bool submitBuffer(int16_t const* pcmInterleaved, std::size_t sampleCount) = 0;
};

void setPcmAudioOutput(IPcmAudioOutput* output) noexcept;

[[nodiscard]] bool hasPcmAudioOutput() noexcept;

[[nodiscard]] IPcmAudioOutput* tryPcmAudioOutput() noexcept;

// Returns the active PCM audio output backend, or a fallback no-op stub.
[[nodiscard]] IPcmAudioOutput& pcmAudioOutput() noexcept;

} // namespace playback::ports
