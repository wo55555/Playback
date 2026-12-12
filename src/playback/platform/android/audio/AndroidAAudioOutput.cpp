#include "playback/platform/android/audio/AndroidAAudioOutput.h"

#if defined(__ANDROID__)

#include <aaudio/AAudio.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace playback::platform::android {

struct AndroidAAudioOutput::Impl {
    static aaudio_data_callback_result_t
    dataCallback(AAudioStream* /*stream*/, void* userData, void* audioData, int32_t numFrames) {
        if (userData == nullptr || audioData == nullptr || numFrames <= 0) {
            return AAUDIO_CALLBACK_RESULT_CONTINUE;
        }
        auto* const self      = static_cast<Impl*>(userData);
        auto* const out       = static_cast<int16_t*>(audioData);
        auto const  requested = static_cast<uint64_t>(numFrames);

        uint64_t const r         = self->readFrames.load(std::memory_order_relaxed);
        uint64_t const w         = self->writeFrames.load(std::memory_order_acquire);
        uint64_t const available = (w > r) ? (w - r) : 0;
        uint64_t const toCopy    = std::min(requested, available);

        std::size_t const cap = self->capacityFrames;
        std::size_t const ch  = self->channels;

        if (toCopy > 0 && cap > 0 && ch > 0) {
            std::size_t const startFrame   = static_cast<std::size_t>(r % cap);
            std::size_t const firstFrames  = std::min(static_cast<std::size_t>(toCopy), cap - startFrame);
            std::size_t const secondFrames = static_cast<std::size_t>(toCopy) - firstFrames;

            std::copy_n(self->ring.data() + startFrame * ch, firstFrames * ch, out);
            if (secondFrames > 0) {
                std::copy_n(self->ring.data(), secondFrames * ch, out + firstFrames * ch);
            }
        }

        if (toCopy < requested && ch > 0) {
            std::size_t const zeroSamples = static_cast<std::size_t>(requested - toCopy) * ch;
            std::fill_n(out + static_cast<std::size_t>(toCopy) * ch, zeroSamples, int16_t{0});
        }

        self->readFrames.store(r + toCopy, std::memory_order_release);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    static void errorCallback(AAudioStream* /*stream*/, void* userData, aaudio_result_t /*error*/) {
        if (userData == nullptr) {
            return;
        }
        auto* const self = static_cast<Impl*>(userData);
        self->disconnected.store(true, std::memory_order_release);
    }

    void closeLocked() {
        if (stream != nullptr) {
            AAudioStream_requestStop(stream);
            AAudioStream_close(stream);
            stream = nullptr;
        }
        ring.clear();
        ring.shrink_to_fit();
        readFrames.store(0, std::memory_order_release);
        writeFrames.store(0, std::memory_order_release);
        disconnected.store(false, std::memory_order_release);
        capacityFrames   = 0;
        framesPerBuffer  = 0;
        channels         = 0;
        samplesPerBuffer = 0;
        bufferCount      = 0;
    }

    mutable std::mutex    mutex;
    AAudioStream*         stream{nullptr};
    std::vector<int16_t>  ring;
    std::atomic<uint64_t> readFrames{0};
    std::atomic<uint64_t> writeFrames{0};
    std::atomic<bool>     disconnected{false};
    std::size_t           capacityFrames{0};
    std::size_t           framesPerBuffer{0};
    std::size_t           channels{0};
    std::size_t           samplesPerBuffer{0};
    std::size_t           bufferCount{0};
};

AndroidAAudioOutput::AndroidAAudioOutput() : mImpl(std::make_unique<Impl>()) {}

AndroidAAudioOutput::~AndroidAAudioOutput() {
    if (mImpl) {
        close();
    }
}

bool AndroidAAudioOutput::isOpen() const noexcept {
    std::lock_guard lock(mImpl->mutex);
    return mImpl->stream != nullptr && !mImpl->disconnected.load(std::memory_order_acquire);
}

bool AndroidAAudioOutput::open(ports::PcmAudioSpec const& spec) {
    if (spec.sampleRate == 0 || spec.channels == 0 || spec.bitsPerSample != 16 || spec.framesPerBuffer == 0
        || spec.bufferCount == 0) {
        return false;
    }

    std::lock_guard lock(mImpl->mutex);
    if (mImpl->stream != nullptr && !mImpl->disconnected.load(std::memory_order_acquire)) {
        return true;
    }
    if (mImpl->stream != nullptr) {
        mImpl->closeLocked();
    }

    std::size_t const capacityFrames =
        static_cast<std::size_t>(spec.framesPerBuffer) * (static_cast<std::size_t>(spec.bufferCount) + 1);
    std::size_t const samplesPerBuffer =
        static_cast<std::size_t>(spec.framesPerBuffer) * static_cast<std::size_t>(spec.channels);
    if (capacityFrames == 0 || samplesPerBuffer == 0) {
        return false;
    }

    mImpl->ring.assign(capacityFrames * static_cast<std::size_t>(spec.channels), 0);
    mImpl->readFrames.store(0, std::memory_order_release);
    mImpl->writeFrames.store(0, std::memory_order_release);
    mImpl->disconnected.store(false, std::memory_order_release);
    mImpl->capacityFrames   = capacityFrames;
    mImpl->framesPerBuffer  = static_cast<std::size_t>(spec.framesPerBuffer);
    mImpl->channels         = static_cast<std::size_t>(spec.channels);
    mImpl->samplesPerBuffer = samplesPerBuffer;
    mImpl->bufferCount      = static_cast<std::size_t>(spec.bufferCount);

    AAudioStreamBuilder* builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || builder == nullptr) {
        mImpl->closeLocked();
        return false;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(spec.sampleRate));
    AAudioStreamBuilder_setChannelCount(builder, static_cast<int32_t>(spec.channels));
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(builder, &Impl::dataCallback, mImpl.get());
    AAudioStreamBuilder_setErrorCallback(builder, &Impl::errorCallback, mImpl.get());

    AAudioStream*   stream     = nullptr;
    aaudio_result_t openResult = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);

    if (openResult != AAUDIO_OK || stream == nullptr) {
        mImpl->closeLocked();
        return false;
    }

    mImpl->stream = stream;

    if (AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_I16
        || AAudioStream_getChannelCount(stream) != static_cast<int32_t>(spec.channels)) {
        mImpl->closeLocked();
        return false;
    }

    if (AAudioStream_requestStart(stream) != AAUDIO_OK) {
        mImpl->closeLocked();
        return false;
    }

    return true;
}

void AndroidAAudioOutput::close() {
    std::lock_guard lock(mImpl->mutex);
    mImpl->closeLocked();
}

void AndroidAAudioOutput::reset() {
    std::lock_guard lock(mImpl->mutex);
    if (mImpl->stream == nullptr) {
        return;
    }
    if (mImpl->disconnected.load(std::memory_order_acquire)) {
        mImpl->closeLocked();
        return;
    }

    if (AAudioStream_requestPause(mImpl->stream) != AAUDIO_OK) {
        mImpl->closeLocked();
        return;
    }

    aaudio_stream_state_t nextState = AAUDIO_STREAM_STATE_UNKNOWN;
    if (AAudioStream_waitForStateChange(mImpl->stream, AAUDIO_STREAM_STATE_PAUSING, &nextState, 50'000'000) != AAUDIO_OK
        || nextState != AAUDIO_STREAM_STATE_PAUSED) {
        mImpl->closeLocked();
        return;
    }

    if (AAudioStream_requestFlush(mImpl->stream) != AAUDIO_OK) {
        mImpl->closeLocked();
        return;
    }

    mImpl->readFrames.store(0, std::memory_order_release);
    mImpl->writeFrames.store(0, std::memory_order_release);

    if (AAudioStream_requestStart(mImpl->stream) != AAUDIO_OK) {
        mImpl->closeLocked();
    }
}

void AndroidAAudioOutput::reclaimCompleted() {
    std::lock_guard lock(mImpl->mutex);
    if (mImpl->stream != nullptr && mImpl->disconnected.load(std::memory_order_acquire)) {
        mImpl->closeLocked();
    }
}

std::size_t AndroidAAudioOutput::inFlightCount() const noexcept {
    std::lock_guard lock(mImpl->mutex);
    if (mImpl->stream == nullptr || mImpl->framesPerBuffer == 0) {
        return 0;
    }
    uint64_t const w      = mImpl->writeFrames.load(std::memory_order_acquire);
    uint64_t const r      = mImpl->readFrames.load(std::memory_order_acquire);
    uint64_t const queued = (w > r) ? (w - r) : 0;
    return std::min(
        static_cast<std::size_t>((queued + mImpl->framesPerBuffer - 1) / mImpl->framesPerBuffer),
        mImpl->bufferCount
    );
}

std::size_t AndroidAAudioOutput::availableSlotCount() const noexcept {
    std::lock_guard lock(mImpl->mutex);
    if (mImpl->stream == nullptr || mImpl->disconnected.load(std::memory_order_acquire)
        || mImpl->framesPerBuffer == 0) {
        return 0;
    }
    uint64_t const w      = mImpl->writeFrames.load(std::memory_order_acquire);
    uint64_t const r      = mImpl->readFrames.load(std::memory_order_acquire);
    uint64_t const queued = (w > r) ? (w - r) : 0;
    if (queued >= mImpl->capacityFrames) {
        return 0;
    }
    std::size_t const freeSlots = static_cast<std::size_t>(mImpl->capacityFrames - queued) / mImpl->framesPerBuffer;
    return std::min(freeSlots, mImpl->bufferCount);
}

bool AndroidAAudioOutput::submitBuffer(int16_t const* pcmInterleaved, std::size_t sampleCount) {
    std::lock_guard lock(mImpl->mutex);
    if (mImpl->stream == nullptr || mImpl->disconnected.load(std::memory_order_acquire) || pcmInterleaved == nullptr
        || sampleCount != mImpl->samplesPerBuffer || mImpl->framesPerBuffer == 0 || mImpl->capacityFrames == 0) {
        return false;
    }

    uint64_t const w      = mImpl->writeFrames.load(std::memory_order_relaxed);
    uint64_t const r      = mImpl->readFrames.load(std::memory_order_acquire);
    uint64_t const queued = (w > r) ? (w - r) : 0;
    if (queued + mImpl->framesPerBuffer > mImpl->capacityFrames) {
        return false;
    }

    std::size_t const cap          = mImpl->capacityFrames;
    std::size_t const ch           = mImpl->channels;
    std::size_t const startFrame   = static_cast<std::size_t>(w % cap);
    std::size_t const firstFrames  = std::min(mImpl->framesPerBuffer, cap - startFrame);
    std::size_t const secondFrames = mImpl->framesPerBuffer - firstFrames;

    std::copy_n(pcmInterleaved, firstFrames * ch, mImpl->ring.data() + startFrame * ch);
    if (secondFrames > 0) {
        std::copy_n(pcmInterleaved + firstFrames * ch, secondFrames * ch, mImpl->ring.data());
    }

    mImpl->writeFrames.store(w + mImpl->framesPerBuffer, std::memory_order_release);
    return true;
}

} // namespace playback::platform::android

#else

namespace playback::platform::android {

struct AndroidAAudioOutput::Impl {};

AndroidAAudioOutput::AndroidAAudioOutput() : mImpl(std::make_unique<Impl>()) {}

AndroidAAudioOutput::~AndroidAAudioOutput() = default;

bool AndroidAAudioOutput::isOpen() const noexcept { return false; }

bool AndroidAAudioOutput::open(ports::PcmAudioSpec const& /*spec*/) { return false; }

void AndroidAAudioOutput::close() {}

void AndroidAAudioOutput::reset() {}

void AndroidAAudioOutput::reclaimCompleted() {}

std::size_t AndroidAAudioOutput::inFlightCount() const noexcept { return 0; }

std::size_t AndroidAAudioOutput::availableSlotCount() const noexcept { return 0; }

bool AndroidAAudioOutput::submitBuffer(int16_t const* /*pcmInterleaved*/, std::size_t /*sampleCount*/) { return false; }

} // namespace playback::platform::android

#endif
