#include "RecorderInternal.h"

#include "playback/Playback.h"
#include "playback/configuration/Config.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/io/ReplayResourcePacks.h"
#include "playback/ports/IArchiveEntryWriter.h"

#include "ll/api/thread/ThreadPoolExecutor.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/LevelData.h"

#include <algorithm>
#include <bit>
#include <filesystem>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace playback::record {
using namespace playback::io;

namespace {

// One worker per core; the calling thread takes the last share.
size_t workerPoolThreads() { return std::max(1u, std::thread::hardware_concurrency()) - 1; }

} // namespace

Recorder::Recorder() : mLastLocalHudItems(std::make_unique<HudItemCache>()), mEngine(*this) {
    integration::setCompatRecorderSource(this);
}

Recorder::~Recorder() {
    if (integration::compatRecorderSource() == this) {
        integration::setCompatRecorderSource(nullptr);
    }
}

void Recorder::start() {
    if (!isInWorld()) {
        detail::getRecorderLogger().error("Recording requires a local player");
        return;
    }
    if (mEngine.isPaused()) {
        (void)mEngine.resume();
        return;
    }
    if (mEngine.isReplayMode() || mEngine.isActive()) {
        return;
    }
    if (!hookNetwork(true)) {
        detail::getRecorderLogger().error("Required replay network hooks are unavailable");
        return;
    }
    std::string error;
    if (!mEngine.startRecording(&error) && !error.empty()) {
        detail::getRecorderLogger().error("Unable to start recording: {}", error);
    }
}

void Recorder::pause() { (void)mEngine.pause(); }

void Recorder::stop() { (void)mEngine.stopAndSave(); }

void Recorder::discard() { mEngine.discard(); }

bool Recorder::finishToPending() { return mEngine.finishToPending(); }

bool Recorder::savePendingRecording(std::string_view name) { return mEngine.savePendingRecording(name); }

void Recorder::discardPendingRecording() { mEngine.discardPendingRecording(); }

void Recorder::waitForExport() { mEngine.waitForExport(); }

void Recorder::recordMemorySound(
    std::string_view soundName,
    char const*      data,
    size_t           dataSize,
    bool             is3D,
    float            minDistance,
    float            maxDistance,
    float            volume,
    float            pitch,
    bool             useLegacyMaxDistance,
    bool             isTTS
) {
    mEngine.recordMemorySound(
        soundName,
        data,
        dataSize,
        is3D,
        minDistance,
        maxDistance,
        volume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    );
}

bool Recorder::recordModData(
    std::string_view         name,
    uint32_t                 kind,
    uint32_t                 version,
    int64_t                  actorRuntimeId,
    std::span<uint8_t const> payload
) {
    return mEngine.recordModData(name, kind, version, actorRuntimeId, payload);
}

void Recorder::recordLocalViewFrame(float alpha) { mEngine.recordLocalViewFrame(alpha); }

void Recorder::endTick(bool close) { mEngine.endTick(close); }

ports::RecordingBackendCapabilities Recorder::capabilities() const noexcept {
    ports::RecordingBackendCapabilities caps{
        .packetCapture                  = true,
        .passivePacketCache             = false,
        .requireInWorldToStart          = true,
        .supportsPersistentCrossVersion = true,
        .supportsResourcePackEmbed      = true,
        .supportsAsyncExport            = true,
    };
    caps.packetCodec = true;
    caps.clientTick  = true;
    return caps;
}

bool Recorder::isReplayMode() const noexcept { return Playback::getInstance().isReplayMode(); }

bool Recorder::isInWorld() const noexcept {
    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    return localPlayer != nullptr;
}

bool Recorder::isInWorldForThumbnail() const noexcept {
    auto clientInstance = playback::game::clientInstance();
    return clientInstance && clientInstance->isInWorldAndNotShowingAnyMenuScreens();
}

std::string Recorder::currentWorldName() const {
    if (auto level = playback::game::clientLevel()) {
        return level->getLevelData().mLevelName;
    }
    return {};
}

ports::RecordingDimensionInfo Recorder::currentDimension() const {
    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer) return {};

    auto& dim = localPlayer->getDimension();
    return ports::RecordingDimensionInfo{
        .dimensionId = game::compat::dimensionIdValue(localPlayer->getDimensionId()),
        .minHeight   = static_cast<int32_t>(dim.mHeightRange->mMin),
        .maxHeight   = static_cast<int32_t>(dim.mHeightRange->mMax),
        .name        = *dim.mName,
        .valid       = true,
    };
}

int64_t Recorder::currentLocalPlayerRuntimeId() const {
    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    return localPlayer ? static_cast<int64_t>(localPlayer->getRuntimeID().rawID) : 0;
}

ports::LivePose Recorder::readLivePose() const {
    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer) return {};

    auto const& position = localPlayer->getPosition();
    auto const& rotation = localPlayer->getRotation();
    return ports::LivePose{
        .x     = position.x,
        .y     = position.y,
        .z     = position.z,
        .yaw   = rotation.y,
        .pitch = rotation.x,
        .fov   = latestRenderedFov(),
        .valid = true,
    };
}

int Recorder::localViewSampleRate() const noexcept {
    return configuration::clampLocalPlayerUpdatesPerSecond(
        Playback::getInstance().getConfig().record.localPlayerUpdatesPerSecond
    );
}

void Recorder::setPacketCaptureEnabled(bool enabled) { (void)enabled; }

bool Recorder::hasThumbnailProvider() const noexcept {
    return mThumbnailCaptureProvider.load(std::memory_order_acquire) != nullptr;
}

void Recorder::requestThumbnailCapture() {
    if (auto* provider = mThumbnailCaptureProvider.load(std::memory_order_acquire)) {
        provider->requestReplayThumbnailCapture();
    }
}

void Recorder::requestThumbnailCapture(uint64_t sessionId) {
    if (auto* provider = mThumbnailCaptureProvider.load(std::memory_order_acquire)) {
        provider->requestReplayThumbnailCapture(sessionId);
    }
}

void Recorder::cancelThumbnailCapture(uint64_t sessionId) {
    if (auto* provider = mThumbnailCaptureProvider.load(std::memory_order_acquire)) {
        provider->cancelReplayThumbnailCapture(sessionId);
    }
}

bool Recorder::saveCapturedThumbnailPng(std::filesystem::path const& outPath) {
    auto* provider = mThumbnailCaptureProvider.load(std::memory_order_acquire);
    return provider != nullptr && provider->saveReplayThumbnail(outPath);
}

bool Recorder::saveCapturedThumbnailPng(uint64_t sessionId, std::filesystem::path const& outPath) {
    auto* provider = mThumbnailCaptureProvider.load(std::memory_order_acquire);
    return provider != nullptr && provider->saveReplayThumbnail(sessionId, outPath);
}

void Recorder::onRecordingStarted(std::filesystem::path const& stagingDir) {
    onRecordingStarted(stagingDir, ports::RecordingSessionIdentity{});
}

void Recorder::onRecordingStarted(
    std::filesystem::path const&           stagingDir,
    ports::RecordingSessionIdentity const& session
) {
    resetBackendCaches(true);
    if (std::ranges::any_of(session.localPlayerTargetUuid, [](uint8_t byte) { return byte != 0; })) {
        mRecordedLocalPlayerUuid = std::bit_cast<mce::UUID>(session.localPlayerTargetUuid);
    }
    if (Playback::getInstance().getConfig().record.embedServerPacks) {
        mPackWorker = std::make_unique<packs::PackEmbedWorker>(stagingDir);
    } else {
        mPackWorker.reset();
    }
    mBackendSessionActive.store(true, std::memory_order_release);
}

void Recorder::onRecordingStopped() {
    mBackendSessionActive.store(false, std::memory_order_release);
    resetBackendCaches(false);
}

void Recorder::onRecordingAborted() {
    mBackendSessionActive.store(false, std::memory_order_release);
    if (mPackWorker) {
        mPackWorker->cancel();
        mPackWorker.reset();
    }
    resetBackendCaches(false);
}

void Recorder::onRecordingFailed(std::string_view reason) { (void)reason; }

void Recorder::onPendingRecordingDiscarded() {
    if (mPackWorker) {
        mPackWorker->cancel();
        mPackWorker.reset();
    }
}

ports::RecordingPackExportJob Recorder::takePackExportJob() {
    bool const completePacks = Playback::getInstance().getConfig().record.embedServerPacks;
    auto       packWorker    = std::move(mPackWorker);
    // std::function requires CopyConstructible callables, so share ownership of the worker across copies.
    auto sharedWorker = std::shared_ptr<packs::PackEmbedWorker>(std::move(packWorker));
    return ports::RecordingPackExportJob{
        .finalizeStagedPacks =
            [sharedWorker, completePacks](std::filesystem::path const& stagingDir) mutable {
                if (sharedWorker) {
                    sharedWorker->finish();
                    sharedWorker.reset();
                }
                if (completePacks) {
                    (void)packs::completeServerPacks(stagingDir);
                }
            },
        .writeResourcePacks =
            [](ports::IArchiveEntryWriter& writer, std::filesystem::path const& dir) {
                auto const stats = packs::writeReplayResourcePacks(writer, dir);
                return core::recording::ReplayResourcePackStats{stats.packs, stats.entries, stats.bytes};
            },
    };
}

void Recorder::releaseWorkerPool() { mWorkerPool.reset(); }

void Recorder::resetBackendCaches(bool startingNewRecording) {
    mRecordingDimension.reset();
    mSnapshotFailure.clear();
    mLongestSnapshotStall = {};
    mDimensionEnteredAt   = {};
    discardRotationSnapshot();
    resetChunkSnapshot();
    resetSnapshotColumnCache();
    mEntityMovementTracker.clear();
    if (startingNewRecording) {
        mRecordedLocalPlayerId        = RecordedPlayerUniqueId;
        mRecordedLocalPlayerRuntimeId = detail::RecordedPlayerRuntimeId;
        mRecordedLocalPlayerUuid      = mce::UUID::random();
    } else {
        mRecordedLocalPlayerId.reset();
        mRecordedLocalPlayerRuntimeId.reset();
        mRecordedLocalPlayerUuid.reset();
    }
    mLastLocalPlayerDataPacket.reset();
    mLocalPlayerDataScratch.clear();
    mLastLocalPlayerEquipmentPacket.reset();
    mLastLocalPlayerSwingTime.reset();
    mLocalFormOpen = false;
    mLastLocalHudPackets.fill(std::nullopt);
    mLastLocalHudItems->items.fill(ItemStack());
    mLastLocalSelectedSlot = -1;
    mLastLocalAttributeValues.fill(0.0f);
    mLastLocalAttributeValuesValid = false;
    mLastLocalGameTypeValue        = -1;
    mLastLocalGameTypePacket.reset();
    mLastLocalHeldMapIds.fill(std::nullopt);
    std::size_t droppedDeferredSensitive = 0;
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        mPendingGamePackets.clear();
        mDeferredCompletedChunks.clear();
        mPendingPersistentChunks.clear();
        mPendingPersistentBlockUpdates.clear();
        mPendingPersistentBlockDimension.reset();
        mPendingPersistentItemUpdates.clear();
        clearDimensionTransitionStagingLocked();
        mStagingDimensionId.reset();
        droppedDeferredSensitive = mDeferredSensitivePackets.dropAllUnresolved();
        if (startingNewRecording) {
            mDeferredSensitivePackets.clearAndResetStats();
        }
        // A registry built from the previous session's level must not be reused after a server change.
        if (startingNewRecording && mItemRegistrySource == ItemRegistrySource::Synthetic) {
            auto const itemRegistryId = static_cast<uint16_t>(MinecraftPacketIds::ItemRegistryPacket);
            mConfigurationStore.erase(itemRegistryId);
            mItemRegistrySource         = ItemRegistrySource::None;
            mItemRegistryItems          = 0;
            mItemRegistryCustom         = 0;
            mItemRegistryComponentBased = 0;
        }
    }
    if (droppedDeferredSensitive > 0) {
        detail::getRecorderLogger().warn(
            "Dropped {} unresolved sensitive packet(s) while resetting recording state",
            droppedDeferredSensitive
        );
    }
    {
        std::scoped_lock lock(mPendingPortableChunksMutex);
        mPendingPortableChunks.clear();
    }
}

void Recorder::runParallel(size_t helpers, std::function<void()> const& work) {
    helpers = std::min(helpers, workerPoolThreads());
    if (helpers > 0 && !mWorkerPool) {
        mWorkerPool = std::make_unique<ll::thread::ThreadPoolExecutor>("playback_worker", workerPoolThreads());
    }
    // Shared so a task can still touch the latch after the waiter has returned.
    auto const done = std::make_shared<std::latch>(static_cast<std::ptrdiff_t>(helpers));
    for (size_t submitted = 0; submitted < helpers; ++submitted) {
        try {
            mWorkerPool->execute([&work, done] {
                struct CountDown {
                    std::latch& latch;
                    ~CountDown() { latch.count_down(); }
                } countDown{*done};
                work();
            });
        } catch (...) {
            done->count_down(static_cast<std::ptrdiff_t>(helpers - submitted));
            break;
        }
    }
    try {
        work();
    } catch (...) {
        done->wait();
        throw;
    }
    done->wait();
}

} // namespace playback::record
