#pragma once

#include "playback/ports/PcmAudioOutput.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace playback::platform::windows {

class WindowsWaveOutAudioOutput final : public ports::IPcmAudioOutput {
public:
    struct WaveOutFormat {
        uint16_t channels{};
        uint32_t sampleRate{};
        uint16_t bitsPerSample{};
        uint16_t blockAlign{};
        uint32_t avgBytesPerSec{};
    };

    // Optional internal seam defaulting to real WinMM / ntdll APIs so tests can deterministically
    // inject waveOutReset failures, WAVERR_STILLPLAYING, or DLL shutdown without OS hooks.
    struct WaveOutOps {
        using Handle = void*;
        using Result = uint32_t;

        std::function<Result(Handle* outHandle, WaveOutFormat const& format)>   open;
        std::function<Result(Handle handle, void* header, uint32_t headerSize)> prepareHeader;
        std::function<Result(Handle handle, void* header, uint32_t headerSize)> unprepareHeader;
        std::function<Result(Handle handle, void* header, uint32_t headerSize)> write;
        std::function<Result(Handle handle)>                                    reset;
        std::function<Result(Handle handle)>                                    close;
        std::function<bool()>                                                   isProcessShuttingDown;
    };

    WindowsWaveOutAudioOutput();
    explicit WindowsWaveOutAudioOutput(WaveOutOps ops);
    ~WindowsWaveOutAudioOutput() override;

    WindowsWaveOutAudioOutput(WindowsWaveOutAudioOutput const&)            = delete;
    WindowsWaveOutAudioOutput& operator=(WindowsWaveOutAudioOutput const&) = delete;
    WindowsWaveOutAudioOutput(WindowsWaveOutAudioOutput&&)                 = delete;
    WindowsWaveOutAudioOutput& operator=(WindowsWaveOutAudioOutput&&)      = delete;

    // Marks the output for loader-lock-safe teardown during abrupt process exit. After this call,
    // ~WindowsWaveOutAudioOutput() will neither lock its mutex nor invoke WinMM APIs.
    void abandonForAbruptExit() noexcept;

    [[nodiscard]] bool isOpen() const noexcept override;

    [[nodiscard]] bool open(ports::PcmAudioSpec const& spec) override;

    void close() override;

    void reset() override;

    void reclaimCompleted() override;

    [[nodiscard]] std::size_t inFlightCount() const noexcept override;

    [[nodiscard]] std::size_t availableSlotCount() const noexcept override;

    [[nodiscard]] std::size_t quarantinedSlotCount() const noexcept;

    [[nodiscard]] std::size_t retiredDeviceCount() const noexcept;

    [[nodiscard]] bool submitBuffer(int16_t const* pcmInterleaved, std::size_t sampleCount) override;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
    std::atomic<bool>     mAbandoned{false};
};

} // namespace playback::platform::windows
