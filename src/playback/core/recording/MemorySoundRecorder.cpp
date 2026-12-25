#include "playback/core/recording/MemorySoundRecorder.h"

#include <utility>

namespace playback::core::recording {

namespace {

[[nodiscard]] uint64_t computeSoundContentHash(char const* data, size_t dataSize) noexcept {
    constexpr uint64_t FnvOffsetBasis = 14695981039346656037ULL;
    constexpr uint64_t FnvPrime       = 1099511628211ULL;

    uint64_t hash = FnvOffsetBasis;
    for (size_t i = 0; i < dataSize; ++i) {
        hash ^= static_cast<uint8_t>(data[i]);
        hash *= FnvPrime;
    }
    uint64_t const sizeVal = static_cast<uint64_t>(dataSize);
    for (size_t byte = 0; byte < sizeof(sizeVal); ++byte) {
        hash ^= (sizeVal >> (byte * 8)) & 0xFFu;
        hash *= FnvPrime;
    }
    return hash;
}

} // namespace

void MemorySoundRecorder::record(
    std::string_view             soundName,
    char const*                  data,
    size_t                       dataSize,
    bool                         is3D,
    float                        minDistance,
    float                        maxDistance,
    float                        volume,
    float                        pitch,
    bool                         useLegacyMaxDistance,
    bool                         isTTS,
    std::function<bool()> const& sessionStillRecording
) {
    if (data == nullptr || dataSize == 0) {
        return;
    }

    uint64_t const hash = computeSoundContentHash(data, dataSize);
    if (soundName.size() > kMaxSoundNameLength) {
        soundName = soundName.substr(0, kMaxSoundNameLength);
    }

    std::scoped_lock lock(mMutex);
    if (!sessionStillRecording()) {
        return;
    }
    if (mPending.size() >= kMaxPendingSoundsPerTick) {
        return;
    }

    core::format::AsyncArchiveWriter::MemorySoundEvent event;
    event.contentHash = hash;
    event.soundName.assign(soundName);
    event.is3D                 = is3D;
    event.minDistance          = minDistance;
    event.maxDistance          = maxDistance;
    event.volume               = volume;
    event.pitch                = pitch;
    event.useLegacyMaxDistance = useLegacyMaxDistance;
    event.isTTS                = isTTS;
    if (mSavedHashes.insert(hash).second) {
        event.blob.assign(data, dataSize);
    }
    mPending.push_back(std::move(event));
}

std::vector<core::format::AsyncArchiveWriter::MemorySoundEvent> MemorySoundRecorder::takePending() {
    std::scoped_lock                                                lock(mMutex);
    std::vector<core::format::AsyncArchiveWriter::MemorySoundEvent> pending;
    pending.swap(mPending);
    return pending;
}

void MemorySoundRecorder::discardPending() {
    std::scoped_lock lock(mMutex);
    for (auto const& event : mPending) {
        if (!event.blob.empty()) {
            mSavedHashes.erase(event.contentHash);
        }
    }
    mPending.clear();
}

void MemorySoundRecorder::clear() {
    std::scoped_lock lock(mMutex);
    mPending.clear();
    mSavedHashes.clear();
}

} // namespace playback::core::recording
