#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace playback::audio {

struct PcmAudioSpec {
    uint32_t sampleRate{48000};
    uint16_t channels{2};
    uint16_t bitsPerSample{16};
    uint32_t framesPerBuffer{960};
    uint32_t bufferCount{4};
};

class PcmAudioOutput {
public:
    PcmAudioOutput();
    ~PcmAudioOutput();
    PcmAudioOutput(PcmAudioOutput const&)               = delete;
    PcmAudioOutput&    operator=(PcmAudioOutput const&) = delete;
    [[nodiscard]] bool isOpen() const noexcept;

    [[nodiscard]] bool open(PcmAudioSpec const& spec);

    void close();

    void reset();

    void reclaimCompleted();

    [[nodiscard]] std::size_t inFlightCount() const noexcept;

    [[nodiscard]] std::size_t availableSlotCount() const noexcept;

    [[nodiscard]] bool submitBuffer(int16_t const* pcmInterleaved, std::size_t sampleCount);

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace playback::audio
