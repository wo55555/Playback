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
#include <type_traits>
#include <utility>
#include <vector>

namespace playback::platform::windows {

namespace {

static_assert(sizeof(MMRESULT) == sizeof(WindowsWaveOutAudioOutput::WaveOutOps::Result));
static_assert(sizeof(HWAVEOUT) == sizeof(WindowsWaveOutAudioOutput::WaveOutOps::Handle));

using WaveOutOps    = WindowsWaveOutAudioOutput::WaveOutOps;
using WaveOutFormat = WindowsWaveOutAudioOutput::WaveOutFormat;

WaveOutOps::Result defaultWaveOutOpen(WaveOutOps::Handle* outHandle, WaveOutFormat const& format) {
    if (outHandle == nullptr) return MMSYSERR_INVALPARAM;
    *outHandle = nullptr;

    WAVEFORMATEX wfx{};
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = format.channels;
    wfx.nSamplesPerSec  = format.sampleRate;
    wfx.wBitsPerSample  = format.bitsPerSample;
    wfx.nBlockAlign     = format.blockAlign;
    wfx.nAvgBytesPerSec = format.avgBytesPerSec;
    wfx.cbSize          = 0;

    HWAVEOUT       handle = nullptr;
    MMRESULT const result = waveOutOpen(&handle, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
    if (result == MMSYSERR_NOERROR) {
        *outHandle = handle;
    }
    return static_cast<WaveOutOps::Result>(result);
}

WaveOutOps::Result defaultWaveOutPrepareHeader(WaveOutOps::Handle handle, void* header, uint32_t headerSize) {
    return static_cast<WaveOutOps::Result>(
        waveOutPrepareHeader(static_cast<HWAVEOUT>(handle), static_cast<LPWAVEHDR>(header), headerSize)
    );
}

WaveOutOps::Result defaultWaveOutUnprepareHeader(WaveOutOps::Handle handle, void* header, uint32_t headerSize) {
    return static_cast<WaveOutOps::Result>(
        waveOutUnprepareHeader(static_cast<HWAVEOUT>(handle), static_cast<LPWAVEHDR>(header), headerSize)
    );
}

WaveOutOps::Result defaultWaveOutWrite(WaveOutOps::Handle handle, void* header, uint32_t headerSize) {
    return static_cast<WaveOutOps::Result>(
        waveOutWrite(static_cast<HWAVEOUT>(handle), static_cast<LPWAVEHDR>(header), headerSize)
    );
}

WaveOutOps::Result defaultWaveOutReset(WaveOutOps::Handle handle) {
    return static_cast<WaveOutOps::Result>(waveOutReset(static_cast<HWAVEOUT>(handle)));
}

WaveOutOps::Result defaultWaveOutClose(WaveOutOps::Handle handle) {
    return static_cast<WaveOutOps::Result>(waveOutClose(static_cast<HWAVEOUT>(handle)));
}

bool defaultIsProcessShuttingDown() noexcept {
    HMODULE const ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return false;
    using RtlDllShutdownInProgressFn = BOOLEAN(WINAPI*)();
    auto const fn = reinterpret_cast<RtlDllShutdownInProgressFn>(GetProcAddress(ntdll, "RtlDllShutdownInProgress"));
    return fn != nullptr && fn() != 0;
}

WaveOutOps resolveWaveOutOps(WaveOutOps ops) {
    if (!ops.open) ops.open = &defaultWaveOutOpen;
    if (!ops.prepareHeader) ops.prepareHeader = &defaultWaveOutPrepareHeader;
    if (!ops.unprepareHeader) ops.unprepareHeader = &defaultWaveOutUnprepareHeader;
    if (!ops.write) ops.write = &defaultWaveOutWrite;
    if (!ops.reset) ops.reset = &defaultWaveOutReset;
    if (!ops.close) ops.close = &defaultWaveOutClose;
    if (!ops.isProcessShuttingDown) ops.isProcessShuttingDown = &defaultIsProcessShuttingDown;
    return ops;
}

} // namespace

struct WindowsWaveOutAudioOutput::Impl {
    // Heap-allocated per slot so WAVEHDR and pcm buffer addresses handed to WinMM never move across
    // container mutations or quarantine transitions.
    struct WaveBufferSlot {
        WAVEHDR              header{};
        std::vector<int16_t> pcm;
        bool                 prepared{false};
        bool                 inFlight{false};
        bool                 resetCompleted{false};
    };

    struct RetiredDevice {
        HWAVEOUT                                     waveOut{nullptr};
        std::vector<std::unique_ptr<WaveBufferSlot>> slots;
    };

    explicit Impl(WaveOutOps customOps) : ops(resolveWaveOutOps(std::move(customOps))) {}

    ~Impl() {
        // Never free buffers or handles that WinMM still owns.
        for (auto& slot : quarantined) {
            (void)slot.release();
        }
        quarantined.clear();
        for (auto& slot : slots) {
            if (slot && (slot->prepared || slot->inFlight || (slot->header.dwFlags & WHDR_INQUEUE) != 0)) {
                (void)slot.release();
            }
        }
        slots.clear();
        for (auto& retired : retiredDevices) {
            (void)retired.release();
        }
        retiredDevices.clear();
    }

    [[nodiscard]] bool isProcessShuttingDown() const noexcept {
        try {
            return ops.isProcessShuttingDown && ops.isProcessShuttingDown();
        } catch (...) {
            return false;
        }
    }

    [[nodiscard]] bool tryUnprepareSlotLocked(HWAVEOUT handle, WaveBufferSlot& slot) {
        if (!slot.prepared && !slot.inFlight) {
            return true;
        }
        if ((slot.header.dwFlags & WHDR_INQUEUE) != 0) {
            return false;
        }
        if (slot.inFlight && !slot.resetCompleted && (slot.header.dwFlags & WHDR_DONE) == 0) {
            return false;
        }
        if (!slot.prepared) {
            slot.inFlight       = false;
            slot.resetCompleted = false;
            slot.header         = {};
            return true;
        }
        MMRESULT const res =
            static_cast<MMRESULT>(ops.unprepareHeader(handle, &slot.header, static_cast<uint32_t>(sizeof(WAVEHDR))));
        if (res != MMSYSERR_NOERROR || (slot.header.dwFlags & WHDR_INQUEUE) != 0) {
            return false;
        }
        slot.prepared       = false;
        slot.inFlight       = false;
        slot.resetCompleted = false;
        slot.header         = {};
        return true;
    }

    void retryQuarantinedLocked() {
        if (waveOut == nullptr) return;
        auto it = quarantined.begin();
        while (it != quarantined.end()) {
            auto& slot = *it;
            if (!slot) {
                it = quarantined.erase(it);
                continue;
            }
            if (tryUnprepareSlotLocked(waveOut, *slot)) {
                if (slots.size() < targetBufferCount && slot->pcm.size() == samplesPerBuffer) {
                    slots.push_back(std::move(slot));
                }
                it = quarantined.erase(it);
            } else {
                ++it;
            }
        }
    }

    void reclaimCompletedLocked() {
        if (waveOut == nullptr) return;
        retryQuarantinedLocked();

        auto it = slots.begin();
        while (it != slots.end()) {
            auto& slot = *it;
            if (!slot) {
                it = slots.erase(it);
                continue;
            }
            if (slot->inFlight && (slot->header.dwFlags & WHDR_DONE) != 0
                && (slot->header.dwFlags & WHDR_INQUEUE) == 0) {
                if (tryUnprepareSlotLocked(waveOut, *slot)) {
                    ++it;
                } else {
                    quarantined.push_back(std::move(slot));
                    it = slots.erase(it);
                }
            } else {
                ++it;
            }
        }
    }

    void retryRetiredDevicesLocked() {
        auto it = retiredDevices.begin();
        while (it != retiredDevices.end()) {
            auto& retired = *it;
            if (!retired || retired->waveOut == nullptr) {
                it = retiredDevices.erase(it);
                continue;
            }
            if (!retired->slots.empty()) {
                MMRESULT const resetRes = static_cast<MMRESULT>(ops.reset(retired->waveOut));
                if (resetRes == MMSYSERR_NOERROR) {
                    for (auto& slot : retired->slots) {
                        if (slot && slot->inFlight) {
                            slot->resetCompleted = true;
                        }
                    }
                }
                auto slotIt = retired->slots.begin();
                while (slotIt != retired->slots.end()) {
                    auto& slot = *slotIt;
                    if (!slot || (!slot->prepared && !slot->inFlight)) {
                        slotIt = retired->slots.erase(slotIt);
                        continue;
                    }
                    if (tryUnprepareSlotLocked(retired->waveOut, *slot)) {
                        slotIt = retired->slots.erase(slotIt);
                    } else {
                        ++slotIt;
                    }
                }
            }
            if (retired->slots.empty()) {
                MMRESULT const closeRes = static_cast<MMRESULT>(ops.close(retired->waveOut));
                if (closeRes == MMSYSERR_NOERROR) {
                    retired->waveOut = nullptr;
                    it               = retiredDevices.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }

    void closeLocked() {
        retryRetiredDevicesLocked();
        if (waveOut == nullptr) return;

        MMRESULT const resetRes = static_cast<MMRESULT>(ops.reset(waveOut));
        if (resetRes == MMSYSERR_NOERROR) {
            for (auto& slot : slots) {
                if (slot && slot->inFlight) {
                    slot->resetCompleted = true;
                }
            }
            for (auto& slot : quarantined) {
                if (slot && slot->inFlight) {
                    slot->resetCompleted = true;
                }
            }
        }

        auto qIt = quarantined.begin();
        while (qIt != quarantined.end()) {
            auto& slot = *qIt;
            if (!slot || tryUnprepareSlotLocked(waveOut, *slot)) {
                qIt = quarantined.erase(qIt);
            } else {
                ++qIt;
            }
        }

        for (auto& slot : slots) {
            if (!slot) continue;
            if (!slot->prepared && !slot->inFlight) continue;
            if (!tryUnprepareSlotLocked(waveOut, *slot)) {
                quarantined.push_back(std::move(slot));
            }
        }
        slots.clear();

        if (!quarantined.empty()) {
            auto retired     = std::make_unique<RetiredDevice>();
            retired->waveOut = waveOut;
            retired->slots   = std::move(quarantined);
            retiredDevices.push_back(std::move(retired));
            quarantined.clear();
        } else {
            MMRESULT const closeRes = static_cast<MMRESULT>(ops.close(waveOut));
            if (closeRes != MMSYSERR_NOERROR) {
                auto retired     = std::make_unique<RetiredDevice>();
                retired->waveOut = waveOut;
                retiredDevices.push_back(std::move(retired));
            }
        }

        waveOut           = nullptr;
        samplesPerBuffer  = 0;
        bytesPerBuffer    = 0;
        targetBufferCount = 0;
    }

    WaveOutOps const                             ops;
    mutable std::mutex                           mutex;
    HWAVEOUT                                     waveOut{nullptr};
    std::vector<std::unique_ptr<WaveBufferSlot>> slots;
    std::vector<std::unique_ptr<WaveBufferSlot>> quarantined;
    std::vector<std::unique_ptr<RetiredDevice>>  retiredDevices;
    std::size_t                                  samplesPerBuffer{0};
    DWORD                                        bytesPerBuffer{0};
    std::size_t                                  targetBufferCount{0};
};

WindowsWaveOutAudioOutput::WindowsWaveOutAudioOutput() : WindowsWaveOutAudioOutput(WaveOutOps{}) {}

WindowsWaveOutAudioOutput::WindowsWaveOutAudioOutput(WaveOutOps ops) : mImpl(std::make_unique<Impl>(std::move(ops))) {}

WindowsWaveOutAudioOutput::~WindowsWaveOutAudioOutput() {
    if (!mImpl) return;
    if (mAbandoned.load(std::memory_order_acquire) || mImpl->isProcessShuttingDown()) {
        // Under OS loader lock / abrupt exit, never lock the mutex or call WinMM teardown APIs.
        (void)mImpl.release();
        return;
    }
    close();
}

void WindowsWaveOutAudioOutput::abandonForAbruptExit() noexcept { mAbandoned.store(true, std::memory_order_release); }

bool WindowsWaveOutAudioOutput::isOpen() const noexcept {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return false;
    std::lock_guard lock(mImpl->mutex);
    return mImpl->waveOut != nullptr;
}

bool WindowsWaveOutAudioOutput::open(audio::PcmAudioSpec const& spec) {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return false;
    if (spec.sampleRate == 0 || spec.channels == 0 || spec.bitsPerSample != 16 || spec.framesPerBuffer == 0
        || spec.bufferCount == 0) {
        return false;
    }

    uint64_t const samplesPerBuffer64 =
        static_cast<uint64_t>(spec.framesPerBuffer) * static_cast<uint64_t>(spec.channels);
    uint64_t const bytesPerBuffer64 = samplesPerBuffer64 * sizeof(int16_t);
    if (samplesPerBuffer64 == 0 || samplesPerBuffer64 > std::numeric_limits<std::size_t>::max()
        || bytesPerBuffer64 > std::numeric_limits<DWORD>::max()) {
        return false;
    }

    uint64_t const blockAlign64 = static_cast<uint64_t>(spec.channels) * static_cast<uint64_t>(spec.bitsPerSample / 8);
    uint64_t const avgBytesPerSec64 = static_cast<uint64_t>(spec.sampleRate) * blockAlign64;
    if (blockAlign64 > std::numeric_limits<WORD>::max() || avgBytesPerSec64 > std::numeric_limits<DWORD>::max()) {
        return false;
    }

    std::lock_guard lock(mImpl->mutex);
    mImpl->retryRetiredDevicesLocked();
    if (mImpl->waveOut != nullptr) {
        return true;
    }

    WaveOutFormat format{};
    format.channels       = spec.channels;
    format.sampleRate     = spec.sampleRate;
    format.bitsPerSample  = spec.bitsPerSample;
    format.blockAlign     = static_cast<uint16_t>(blockAlign64);
    format.avgBytesPerSec = static_cast<uint32_t>(avgBytesPerSec64);

    WaveOutOps::Handle handle = nullptr;
    if (static_cast<MMRESULT>(mImpl->ops.open(&handle, format)) != MMSYSERR_NOERROR || handle == nullptr) {
        mImpl->waveOut = nullptr;
        return false;
    }

    mImpl->waveOut           = static_cast<HWAVEOUT>(handle);
    mImpl->samplesPerBuffer  = static_cast<std::size_t>(samplesPerBuffer64);
    mImpl->bytesPerBuffer    = static_cast<DWORD>(bytesPerBuffer64);
    mImpl->targetBufferCount = spec.bufferCount;
    mImpl->slots.clear();
    mImpl->quarantined.clear();
    mImpl->slots.reserve(spec.bufferCount);

    for (uint32_t i = 0; i < spec.bufferCount; ++i) {
        auto slot = std::make_unique<Impl::WaveBufferSlot>();
        slot->pcm.assign(mImpl->samplesPerBuffer, 0);
        mImpl->slots.push_back(std::move(slot));
    }
    return true;
}

void WindowsWaveOutAudioOutput::close() {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return;
    std::lock_guard lock(mImpl->mutex);
    mImpl->closeLocked();
}

void WindowsWaveOutAudioOutput::reset() {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return;
    std::lock_guard lock(mImpl->mutex);
    mImpl->retryRetiredDevicesLocked();
    if (mImpl->waveOut == nullptr) return;

    MMRESULT const resetRes = static_cast<MMRESULT>(mImpl->ops.reset(mImpl->waveOut));
    if (resetRes == MMSYSERR_NOERROR) {
        for (auto& slot : mImpl->slots) {
            if (slot && slot->inFlight) {
                slot->resetCompleted = true;
            }
        }
        for (auto& slot : mImpl->quarantined) {
            if (slot && slot->inFlight) {
                slot->resetCompleted = true;
            }
        }
        mImpl->retryQuarantinedLocked();

        auto it = mImpl->slots.begin();
        while (it != mImpl->slots.end()) {
            auto& slot = *it;
            if (!slot) {
                it = mImpl->slots.erase(it);
                continue;
            }
            if (!slot->prepared && !slot->inFlight) {
                ++it;
                continue;
            }
            if (mImpl->tryUnprepareSlotLocked(mImpl->waveOut, *slot)) {
                ++it;
            } else {
                mImpl->quarantined.push_back(std::move(slot));
                it = mImpl->slots.erase(it);
            }
        }
        return;
    }

    // waveOutReset failed: quarantine in-flight/queued slots untouched rather than reusing or freeing them.
    auto it = mImpl->slots.begin();
    while (it != mImpl->slots.end()) {
        auto& slot = *it;
        if (!slot) {
            it = mImpl->slots.erase(it);
            continue;
        }
        if (slot->inFlight || (slot->header.dwFlags & WHDR_INQUEUE) != 0) {
            mImpl->quarantined.push_back(std::move(slot));
            it = mImpl->slots.erase(it);
            continue;
        }
        if (slot->prepared && !mImpl->tryUnprepareSlotLocked(mImpl->waveOut, *slot)) {
            mImpl->quarantined.push_back(std::move(slot));
            it = mImpl->slots.erase(it);
            continue;
        }
        ++it;
    }
    mImpl->retryQuarantinedLocked();
}

void WindowsWaveOutAudioOutput::reclaimCompleted() {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return;
    std::lock_guard lock(mImpl->mutex);
    mImpl->retryRetiredDevicesLocked();
    mImpl->reclaimCompletedLocked();
}

std::size_t WindowsWaveOutAudioOutput::inFlightCount() const noexcept {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return 0;
    std::lock_guard lock(mImpl->mutex);
    if (mImpl->waveOut == nullptr) return 0;
    std::size_t count = mImpl->quarantined.size();
    for (auto const& slot : mImpl->slots) {
        if (slot && slot->inFlight) ++count;
    }
    return count;
}

std::size_t WindowsWaveOutAudioOutput::availableSlotCount() const noexcept {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return 0;
    std::lock_guard lock(mImpl->mutex);
    if (mImpl->waveOut == nullptr) return 0;
    std::size_t count = 0;
    for (auto const& slot : mImpl->slots) {
        if (slot && !slot->prepared && !slot->inFlight && (slot->header.dwFlags & WHDR_INQUEUE) == 0) {
            ++count;
        }
    }
    return count;
}

std::size_t WindowsWaveOutAudioOutput::quarantinedSlotCount() const noexcept {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return 0;
    std::lock_guard lock(mImpl->mutex);
    return mImpl->quarantined.size();
}

std::size_t WindowsWaveOutAudioOutput::retiredDeviceCount() const noexcept {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return 0;
    std::lock_guard lock(mImpl->mutex);
    return mImpl->retiredDevices.size();
}

bool WindowsWaveOutAudioOutput::submitBuffer(int16_t const* pcmInterleaved, std::size_t sampleCount) {
    if (mAbandoned.load(std::memory_order_acquire) || !mImpl) return false;
    std::lock_guard lock(mImpl->mutex);
    mImpl->retryRetiredDevicesLocked();
    if (mImpl->waveOut == nullptr || pcmInterleaved == nullptr || sampleCount != mImpl->samplesPerBuffer) {
        return false;
    }

    mImpl->reclaimCompletedLocked();

    for (auto it = mImpl->slots.begin(); it != mImpl->slots.end(); ++it) {
        auto& slot = *it;
        if (!slot || slot->prepared || slot->inFlight || (slot->header.dwFlags & WHDR_INQUEUE) != 0) {
            continue;
        }
        if (slot->pcm.size() != mImpl->samplesPerBuffer) {
            slot->pcm.assign(mImpl->samplesPerBuffer, 0);
        }
        std::copy_n(pcmInterleaved, sampleCount, slot->pcm.data());
        slot->header                = {};
        slot->header.lpData         = reinterpret_cast<LPSTR>(slot->pcm.data());
        slot->header.dwBufferLength = mImpl->bytesPerBuffer;
        slot->resetCompleted        = false;

        if (static_cast<MMRESULT>(
                mImpl->ops.prepareHeader(mImpl->waveOut, &slot->header, static_cast<uint32_t>(sizeof(WAVEHDR)))
            )
            != MMSYSERR_NOERROR) {
            slot->header   = {};
            slot->prepared = false;
            slot->inFlight = false;
            mImpl->closeLocked();
            return false;
        }
        slot->prepared = true;

        if (static_cast<MMRESULT>(
                mImpl->ops.write(mImpl->waveOut, &slot->header, static_cast<uint32_t>(sizeof(WAVEHDR)))
            )
            != MMSYSERR_NOERROR) {
            if (!mImpl->tryUnprepareSlotLocked(mImpl->waveOut, *slot)) {
                slot->inFlight = true;
                mImpl->quarantined.push_back(std::move(slot));
                mImpl->slots.erase(it);
            }
            mImpl->closeLocked();
            return false;
        }
        slot->inFlight = true;
        return true;
    }
    return false;
}

} // namespace playback::platform::windows

namespace playback::audio {

struct PcmAudioOutput::Impl {
    platform::windows::WindowsWaveOutAudioOutput output;
};

PcmAudioOutput::PcmAudioOutput() : mImpl(std::make_unique<Impl>()) {}
PcmAudioOutput::~PcmAudioOutput() = default;

bool        PcmAudioOutput::isOpen() const noexcept { return mImpl->output.isOpen(); }
bool        PcmAudioOutput::open(PcmAudioSpec const& spec) { return mImpl->output.open(spec); }
void        PcmAudioOutput::close() { mImpl->output.close(); }
void        PcmAudioOutput::reset() { mImpl->output.reset(); }
void        PcmAudioOutput::reclaimCompleted() { mImpl->output.reclaimCompleted(); }
std::size_t PcmAudioOutput::inFlightCount() const noexcept { return mImpl->output.inFlightCount(); }
std::size_t PcmAudioOutput::availableSlotCount() const noexcept { return mImpl->output.availableSlotCount(); }
bool        PcmAudioOutput::submitBuffer(int16_t const* pcmInterleaved, std::size_t sampleCount) {
    return mImpl->output.submitBuffer(pcmInterleaved, sampleCount);
}

} // namespace playback::audio

#endif
