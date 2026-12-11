#include "playback/platform/windows/WindowsWaveOutAudioOutput.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <mmsystem.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

namespace playback::platform::windows {

struct WindowsWaveOutAudioOutput::Impl {
    struct WaveBufferSlot {
        WAVEHDR              header{};
        std::vector<int16_t> pcm;
        bool                 prepared{false};
        bool                 inFlight{false};
    };

    void closeLocked() {
        if (waveOut == nullptr) return;
        waveOutReset(waveOut);
        for (auto& slot : slots) {
            if (slot.prepared) {
                waveOutUnprepareHeader(waveOut, &slot.header, sizeof(WAVEHDR));
                slot.prepared = false;
            }
            slot.inFlight = false;
            slot.header   = {};
            slot.pcm.clear();
        }
        waveOutClose(waveOut);
        waveOut = nullptr;
        slots.clear();
        samplesPerBuffer = 0;
    }

    mutable std::mutex          mutex;
    HWAVEOUT                    waveOut{nullptr};
    std::vector<WaveBufferSlot> slots;
    std::size_t                 samplesPerBuffer{0};
};

WindowsWaveOutAudioOutput::WindowsWaveOutAudioOutput() : mImpl(std::make_unique<Impl>()) {}

WindowsWaveOutAudioOutput::~WindowsWaveOutAudioOutput() {
    if (mImpl) {
        close();
    }
}

bool WindowsWaveOutAudioOutput::isOpen() const noexcept {
    std::lock_guard lock(mImpl->mutex);
    return mImpl->waveOut != nullptr;
}

bool WindowsWaveOutAudioOutput::open(ports::PcmAudioSpec const& spec) {
    if (spec.sampleRate == 0 || spec.channels == 0 || spec.bitsPerSample != 16 || spec.framesPerBuffer == 0
        || spec.bufferCount == 0) {
        return false;
    }

    uint64_t const samplesPerBuffer64 =
        static_cast<uint64_t>(spec.framesPerBuffer) * static_cast<uint64_t>(spec.channels);
    uint64_t const bytesPerBuffer64 = samplesPerBuffer64 * sizeof(int16_t);
    if (samplesPerBuffer64 == 0 || bytesPerBuffer64 > std::numeric_limits<DWORD>::max()) {
        return false;
    }

    uint64_t const blockAlign64 = static_cast<uint64_t>(spec.channels) * static_cast<uint64_t>(spec.bitsPerSample / 8);
    uint64_t const avgBytesPerSec64 = static_cast<uint64_t>(spec.sampleRate) * blockAlign64;
    if (blockAlign64 > std::numeric_limits<WORD>::max() || avgBytesPerSec64 > std::numeric_limits<DWORD>::max()) {
        return false;
    }

    std::lock_guard lock(mImpl->mutex);
    if (mImpl->waveOut != nullptr) {
        return true;
    }

    WAVEFORMATEX wfx{};
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = spec.channels;
    wfx.nSamplesPerSec  = spec.sampleRate;
    wfx.wBitsPerSample  = spec.bitsPerSample;
    wfx.nBlockAlign     = static_cast<WORD>(blockAlign64);
    wfx.nAvgBytesPerSec = static_cast<DWORD>(avgBytesPerSec64);
    wfx.cbSize          = 0;

    if (waveOutOpen(&mImpl->waveOut, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        mImpl->waveOut = nullptr;
        return false;
    }

    mImpl->samplesPerBuffer = static_cast<std::size_t>(samplesPerBuffer64);
    mImpl->slots.clear();
    mImpl->slots.resize(spec.bufferCount);

    for (auto& slot : mImpl->slots) {
        slot.pcm.assign(mImpl->samplesPerBuffer, 0);
        slot.header                = {};
        slot.header.lpData         = reinterpret_cast<LPSTR>(slot.pcm.data());
        slot.header.dwBufferLength = static_cast<DWORD>(bytesPerBuffer64);
        slot.inFlight              = false;
        if (waveOutPrepareHeader(mImpl->waveOut, &slot.header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            mImpl->closeLocked();
            return false;
        }
        slot.prepared = true;
    }
    return true;
}

void WindowsWaveOutAudioOutput::close() {
    std::lock_guard lock(mImpl->mutex);
    mImpl->closeLocked();
}

void WindowsWaveOutAudioOutput::reset() {
    std::lock_guard lock(mImpl->mutex);
    if (mImpl->waveOut == nullptr) return;
    waveOutReset(mImpl->waveOut);
    for (auto& slot : mImpl->slots) {
        slot.inFlight = false;
    }
}

void WindowsWaveOutAudioOutput::reclaimCompleted() {
    std::lock_guard lock(mImpl->mutex);
    for (auto& slot : mImpl->slots) {
        if (slot.inFlight && (slot.header.dwFlags & WHDR_DONE) != 0) {
            slot.inFlight = false;
        }
    }
}

std::size_t WindowsWaveOutAudioOutput::inFlightCount() const noexcept {
    std::lock_guard lock(mImpl->mutex);
    std::size_t     count = 0;
    for (auto const& slot : mImpl->slots) {
        if (slot.inFlight) ++count;
    }
    return count;
}

std::size_t WindowsWaveOutAudioOutput::availableSlotCount() const noexcept {
    std::lock_guard lock(mImpl->mutex);
    std::size_t     count = 0;
    for (auto const& slot : mImpl->slots) {
        if (slot.prepared && !slot.inFlight) ++count;
    }
    return count;
}

bool WindowsWaveOutAudioOutput::submitBuffer(int16_t const* pcmInterleaved, std::size_t sampleCount) {
    std::lock_guard lock(mImpl->mutex);
    if (mImpl->waveOut == nullptr || pcmInterleaved == nullptr || sampleCount != mImpl->samplesPerBuffer) {
        return false;
    }

    for (auto& slot : mImpl->slots) {
        if (!slot.prepared || slot.inFlight) continue;
        std::copy_n(pcmInterleaved, sampleCount, slot.pcm.data());
        slot.header.dwFlags &= ~static_cast<DWORD>(WHDR_DONE);
        if (waveOutWrite(mImpl->waveOut, &slot.header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            mImpl->closeLocked();
            return false;
        }
        slot.inFlight = true;
        return true;
    }
    return false;
}

} // namespace playback::platform::windows

#endif
