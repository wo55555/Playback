#include "playback/core/replay/ReplayMemorySoundCache.h"

#include "playback/io/ZipArchive.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <utility>

namespace playback::core::replay {

bool isValidMemorySoundRequest(MemorySoundRequestSpec const& spec) noexcept {
    return spec.byteSize > 0 && spec.byteSize <= kMaxMemorySoundPayloadBytes
        && std::isfinite(spec.volume) && spec.volume >= 0.f && std::isfinite(spec.pitch) && spec.pitch > 0.f
        && std::isfinite(spec.minDistance) && spec.minDistance >= 0.f
        && std::isfinite(spec.maxDistance) && spec.maxDistance >= 0.f;
}

bool isValidAudioListenerPos(float x, float y, float z) noexcept {
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
}

bool isValidMasterGain(std::optional<float> gain) noexcept {
    return !gain.has_value() || (std::isfinite(*gain) && *gain >= 0.f);
}

bool shouldDispatchReplayMemorySounds(MemorySoundDispatchState const& state) noexcept {
    bool const pausedNonExport = state.paused && !state.continuousExport;
    return !state.seekPending && !state.processingSnapshot && !pausedNonExport && !state.dropNewPreviewSounds;
}

float computeMemorySoundVolume(
    float baseVolume,
    bool  isFirstPersonRecorderFollow,
    bool  is3D,
    float minDistance,
    float maxDistance,
    float cameraDistanceToRecorder
) noexcept {
    if (baseVolume <= 0.0f || !std::isfinite(baseVolume)) return 0.0f;
    if (isFirstPersonRecorderFollow || is3D || !std::isfinite(cameraDistanceToRecorder)
        || cameraDistanceToRecorder < 0.0f) {
        return baseVolume;
    }

    float const nearDist = (std::max)(std::isfinite(minDistance) ? minDistance : 0.0f, 2.0f);
    float       farDist  = (std::max)((std::isfinite(maxDistance) ? maxDistance : 0.0f) * 2.0f, 32.0f);
    if (farDist <= nearDist) farDist = nearDist + 1.0f;

    if (cameraDistanceToRecorder <= nearDist) return baseVolume;
    if (cameraDistanceToRecorder >= farDist) return 0.0f;

    float const t    = (cameraDistanceToRecorder - nearDist) / (farDist - nearDist);
    float const gain = (1.0f - t) * (1.0f - t);
    return baseVolume * gain;
}

std::optional<float> resolveMemorySoundEffectiveVolume(
    float baseVolume,
    bool  isFirstPersonRecorderFollow,
    bool  is3D,
    float minDistance,
    float maxDistance,
    float cameraDistanceToRecorder
) noexcept {
    float const effective = computeMemorySoundVolume(
        baseVolume,
        isFirstPersonRecorderFollow,
        is3D,
        minDistance,
        maxDistance,
        cameraDistanceToRecorder
    );
    if (effective < kMinAudibleMemorySoundVolume) return std::nullopt;
    return effective;
}

std::string formatMemorySoundArchivePath(uint64_t contentHash) {
    return std::format("sounds/{:016x}.bin", contentHash);
}

ReplayMemorySoundCache::ReplayMemorySoundCache(std::size_t maxCacheBytes) noexcept : mMaxCacheBytes(maxCacheBytes) {}

std::vector<uint8_t> const* ReplayMemorySoundCache::find(uint64_t contentHash) const noexcept {
    auto const it = mEntries.find(contentHash);
    if (it == mEntries.end()) return nullptr;
    return &it->second.bytes;
}

std::vector<uint8_t> const* ReplayMemorySoundCache::put(uint64_t contentHash, std::vector<uint8_t> bytes) {
    if (bytes.size() > mMaxCacheBytes) return nullptr;

    if (auto existing = mEntries.find(contentHash); existing != mEntries.end()) {
        mCachedBytes -= existing->second.bytes.size();
        mFifoOrder.erase(existing->second.orderIt);
        mEntries.erase(existing);
    }

    while (!mFifoOrder.empty() && mCachedBytes + bytes.size() > mMaxCacheBytes) {
        uint64_t const oldestHash = mFifoOrder.front();
        mFifoOrder.pop_front();
        if (auto oldestIt = mEntries.find(oldestHash); oldestIt != mEntries.end()) {
            mCachedBytes -= oldestIt->second.bytes.size();
            mEntries.erase(oldestIt);
        }
    }

    mFifoOrder.push_back(contentHash);
    auto const orderIt                 = std::prev(mFifoOrder.end());
    mCachedBytes                      += bytes.size();
    auto const [insertedIt, inserted]  = mEntries.emplace(contentHash, Entry{std::move(bytes), orderIt});
    (void)inserted;
    return &insertedIt->second.bytes;
}

std::vector<uint8_t> const* ReplayMemorySoundCache::getOrLoadFromArchive(
    std::filesystem::path const& archivePath,
    uint64_t                     contentHash
) {
    if (auto const* cached = find(contentHash)) return cached;
    if (archivePath.empty()) return nullptr;

    auto const entryPath = formatMemorySoundArchivePath(contentHash);
    auto const rawBytes  = io::readEntry(archivePath, entryPath, mMaxCacheBytes);
    if (!rawBytes || rawBytes->empty()) return nullptr;

    std::vector<uint8_t> bytes(rawBytes->begin(), rawBytes->end());
    return put(contentHash, std::move(bytes));
}

void ReplayMemorySoundCache::clear() noexcept {
    mEntries.clear();
    mFifoOrder.clear();
    mCachedBytes = 0;
}

std::size_t ReplayMemorySoundCache::cachedBytes() const noexcept { return mCachedBytes; }

std::size_t ReplayMemorySoundCache::entryCount() const noexcept { return mEntries.size(); }

} // namespace playback::core::replay
