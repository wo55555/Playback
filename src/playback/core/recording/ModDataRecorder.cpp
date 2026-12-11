#include "playback/core/recording/ModDataRecorder.h"

#include <utility>

namespace playback::core::recording {

bool ModDataRecorder::record(
    std::string_view         channelName,
    uint32_t                 kind,
    uint32_t                 version,
    int64_t                  actorRuntimeId,
    int64_t                  localPlayerRuntimeId,
    std::span<uint8_t const> payload
) {
    if (channelName.empty() || channelName.size() > kMaxChannelNameLength) {
        return false;
    }
    if (kind > core::format::MaxModChannelKind) {
        return false;
    }
    if (payload.size() > kMaxPayloadSize) {
        return false;
    }

    bool    isLocalPlayer = false;
    int64_t storedActorId = actorRuntimeId;
    if (actorRuntimeId != 0 && localPlayerRuntimeId != 0 && actorRuntimeId == localPlayerRuntimeId) {
        isLocalPlayer = true;
        storedActorId = 0;
    }

    std::scoped_lock lock(mMutex);

    if (kind == kChannelKindState) {
        ModStateBaselineKey   baselineKey{std::string(channelName), isLocalPlayer, storedActorId};
        ModStateBaselineValue baselineValue{version, std::vector<uint8_t>(payload.begin(), payload.end())};
        mStateBaselines.insert_or_assign(std::move(baselineKey), std::move(baselineValue));
        if (!mChunkOpen) {
            return true;
        }
    }

    if (mPendingRecords.size() >= kMaxPendingRecordsPerTick) {
        return false;
    }

    PendingModRecord rec;
    rec.channel        = ModChannelKey{std::string(channelName), kind, version};
    rec.isLocalPlayer  = isLocalPlayer;
    rec.actorRuntimeId = storedActorId;
    rec.payload.assign(payload.begin(), payload.end());
    mPendingRecords.push_back(std::move(rec));
    return true;
}

void ModDataRecorder::notifyChunkOpened() {
    std::scoped_lock lock(mMutex);
    mChunkOpen = true;
}

void ModDataRecorder::notifyChunkClosed() {
    std::scoped_lock lock(mMutex);
    mChunkOpen = false;
}

void ModDataRecorder::resetChunkDictionary() {
    std::scoped_lock lock(mMutex);
    mChunkChannelIds.clear();
    mNextChunkChannelId = 1;
}

ModDataRecorder::FlushedModBatch ModDataRecorder::buildSnapshotBaselines() {
    FlushedModBatch  batch;
    std::scoped_lock lock(mMutex);

    mChunkChannelIds.clear();
    mNextChunkChannelId = 1;

    batch.entries.reserve(mStateBaselines.size());
    for (auto const& [key, value] : mStateBaselines) {
        ModChannelKey const channelKey{key.channelName, kChannelKindState, value.version};
        auto const          channelId = resolveChannelIdLocked(channelKey, batch.dictEntries);
        if (!channelId.has_value()) {
            continue;
        }

        core::format::ModDataEntry entry;
        entry.channelId      = *channelId;
        entry.isLocalPlayer  = key.isLocalPlayer;
        entry.actorRuntimeId = key.actorRuntimeId;
        entry.payload        = value.payload;
        batch.entries.push_back(std::move(entry));
    }

    return batch;
}

ModDataRecorder::FlushedModBatch ModDataRecorder::takePendingBatch() {
    FlushedModBatch  batch;
    std::scoped_lock lock(mMutex);

    if (mPendingRecords.empty()) {
        return batch;
    }

    std::vector<PendingModRecord> pending;
    pending.swap(mPendingRecords);

    batch.entries.reserve(pending.size());
    for (auto& rec : pending) {
        auto const channelId = resolveChannelIdLocked(rec.channel, batch.dictEntries);
        if (!channelId.has_value()) {
            continue;
        }

        core::format::ModDataEntry entry;
        entry.channelId      = *channelId;
        entry.isLocalPlayer  = rec.isLocalPlayer;
        entry.actorRuntimeId = rec.actorRuntimeId;
        entry.payload        = std::move(rec.payload);
        batch.entries.push_back(std::move(entry));
    }

    return batch;
}

void ModDataRecorder::clear() {
    std::scoped_lock lock(mMutex);
    mChunkOpen = false;
    mStateBaselines.clear();
    mChunkChannelIds.clear();
    mNextChunkChannelId = 1;
    mPendingRecords.clear();
}

std::optional<uint16_t> ModDataRecorder::resolveChannelIdLocked(
    ModChannelKey const&                            key,
    std::vector<core::format::ModChannelDictEntry>& dictEntries
) {
    if (auto const it = mChunkChannelIds.find(key); it != mChunkChannelIds.end()) {
        return it->second;
    }
    if (mChunkChannelIds.size() >= core::format::MaxModChannelDictEntries || mNextChunkChannelId == 0) {
        return std::nullopt;
    }

    uint16_t const channelId = mNextChunkChannelId++;
    mChunkChannelIds.emplace(key, channelId);
    dictEntries.push_back(
        core::format::ModChannelDictEntry{channelId, static_cast<uint8_t>(key.kind), key.version, key.name}
    );
    return channelId;
}

} // namespace playback::core::recording
