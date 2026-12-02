#include "RecorderInternal.h"

#include "playback/Playback.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/generated/SdkExports.h"
#include "playback/io/AsyncReplaySaver.h"
#include "playback/io/ReplayResourcePacks.h"
#include "playback/utils/PathUtils.h"

#include "ll/api/Versions.h"
#include "ll/api/thread/ThreadPoolExecutor.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/common/Common.h"
#if !PLAYBACK_SDK_HAS_MC_COMMON_GET_GAME_VERSION
#include "mc/common/StringConstants.h"
#endif
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/storage/LevelData.h"

#include "nlohmann/json.hpp"
#include "nlohmann/json_fwd.hpp"

#include <uuid.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <format>
#include <functional>
#include <iomanip>
#include <iterator>
#include <latch>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if PLAYBACK_SDK_HAS_MC_PLAYER_INPUT_TICK_DECL_CTOR
PlayerInputTick::PlayerInputTick() { mValue = 0; }
#endif

namespace playback::record {
using namespace playback::io;

namespace {

std::string sanitizeFileName(std::string name) {
    for (auto& ch : name) {
        auto byte = static_cast<unsigned char>(ch);
        if (byte < 32 || ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '/' || ch == '\\' || ch == '|'
            || ch == '?' || ch == '*') {
            ch = '_';
        }
    }

    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) {
        name.pop_back();
    }

    return name.empty() ? "replay" : name;
}

std::string currentReplayTimestampName() {
    auto now  = std::chrono::system_clock::now();
    auto time = std::chrono::system_clock::to_time_t(now);

    std::tm localTime{};
#ifdef _WIN32
    localtime_s(&localTime, &time);
#else
    localtime_r(&time, &localTime);
#endif

    std::ostringstream stream;
    stream << std::put_time(&localTime, "%Y-%m-%dT%H-%M-%S");
    return stream.str();
}

std::string uuidReplayName() {
    static std::random_device randomDevice;
    static std::mt19937       generator(randomDevice());

    auto id = uuids::uuid_random_generator(generator)();
    return uuids::to_string(id);
}

std::string findAvailableReplayName(std::filesystem::path const& replayDir, std::string baseName) {
    constexpr std::string_view extension = ".playback";

    baseName = sanitizeFileName(std::move(baseName));

    for (int index = 0; index < 10000; ++index) {
        std::string filename = baseName;
        if (index > 0) {
            filename += " (" + std::to_string(index) + ")";
        }
        filename += extension;

        std::error_code ec;
        bool            exists = std::filesystem::exists(replayDir / filename, ec);
        if (ec) {
            detail::getRecorderLogger().error("Error while trying to determine replay filename: {}", ec.message());
            break;
        }
        if (!exists) {
            return filename;
        }
    }

    return uuidReplayName() + std::string(extension);
}

nlohmann::ordered_json chunkMetaToJson(PlaybackChunkMeta const& meta) {
    return {
        {"duration",          meta.duration         },
        {"forcePlaySnapshot", meta.forcePlaySnapshot}
    };
}

nlohmann::ordered_json metaToJson(PlaybackMeta const& meta) {
    auto chunks = nlohmann::ordered_json::object();
    for (auto const& [chunkName, chunkMeta] : meta.chunks) {
        chunks[chunkName] = chunkMetaToJson(chunkMeta);
    }

    nlohmann::ordered_json json{
        {"schemaVersion",   meta.schemaVersion  },
        {"replayUuid",      meta.replayUuid     },
        {"name",            meta.name           },
        {"worldName",       meta.worldName      },
        {"totalTicks",      meta.totalTicks     },
        {"gameVersion",     meta.gameVersion    },
        {"protocolVersion", meta.protocolVersion},
    };
    if (meta.storageVersion > 0) {
        json["storageVersion"] = meta.storageVersion;
    }
    json["chunks"] = std::move(chunks);

    return json;
}

PlaybackChunkMeta chunkMetaFromJson(nlohmann::ordered_json const& json) {
    return PlaybackChunkMeta{json.at("duration").get<int>(), json.at("forcePlaySnapshot").get<bool>()};
}

PlaybackMeta metaFromJson(nlohmann::ordered_json const& json) {
    PlaybackMeta meta;
    auto const   schemaIt = json.find("schemaVersion");
    if (schemaIt == json.end() || !schemaIt->is_number_integer()) {
        throw std::invalid_argument("Playback metadata schemaVersion must be an integer");
    }
    int const schemaVersion = schemaIt->get<int>();
    if (schemaVersion != PlaybackMeta::SchemaVersion) {
        throw std::invalid_argument(std::format("Unsupported playback metadata schemaVersion: {}", schemaVersion));
    }
    meta.schemaVersion = schemaVersion;
    if (auto const it = json.find("replayUuid"); it != json.end() && it->is_string()) {
        meta.replayUuid = it->get<std::string>();
    }
    meta.name       = json.at("name").get<std::string>();
    meta.worldName  = json.at("worldName").get<std::string>();
    meta.totalTicks = json.at("totalTicks").get<int>();
    if (auto const it = json.find("gameVersion"); it != json.end() && it->is_string()) {
        meta.gameVersion = it->get<std::string>();
    }
    if (auto const it = json.find("protocolVersion"); it != json.end() && it->is_number_integer()) {
        meta.protocolVersion = it->get<int>();
    }
    if (auto const it = json.find("storageVersion"); it != json.end() && it->is_number_integer()) {
        meta.storageVersion = it->get<int>();
    }

    auto const& chunks = json.at("chunks");
    if (!chunks.is_object()) {
        throw std::invalid_argument("Playback metadata chunks must be an object");
    }

    for (auto it = chunks.begin(); it != chunks.end(); ++it) {
        meta.chunks.insert_or_assign(it.key(), chunkMetaFromJson(it.value()));
    }
    return meta;
}

// One worker per core; the calling thread takes the last share.
size_t workerPoolThreads() { return std::max(1u, std::thread::hardware_concurrency()) - 1; }

} // namespace

PlaybackMeta PlaybackMeta::fromJson(std::string_view json) {
    auto j = nlohmann::ordered_json::parse(json);
    return metaFromJson(j);
}

std::string PlaybackMeta::currentGameVersion() {
#if PLAYBACK_SDK_HAS_MC_COMMON_GET_GAME_VERSION
    return Common::getGameVersionString();
#else
    return Common::_buildStringConstants().mGameVersionString;
#endif
}

int PlaybackMeta::currentProtocolVersion() { return static_cast<int>(ll::getNetworkProtocolVersion()); }

core::format::ReplayVersionInfo PlaybackMeta::versionInfo() const {
    return core::format::ReplayVersionInfo{
        .schemaVersion   = schemaVersion,
        .protocolVersion = protocolVersion,
        .storageVersion  = storageVersion,
        .gameVersion     = gameVersion,
    };
}

core::format::ReplayCompatibilityMode PlaybackMeta::compatibilityWithRuntime() const {
    return core::format::classifyReplayCompatibility(
        schemaVersion,
        SchemaVersion,
        protocolVersion,
        currentProtocolVersion()
    );
}

bool PlaybackMeta::isCompatibleWithRuntime() const {
    return compatibilityWithRuntime() != core::format::ReplayCompatibilityMode::Incompatible;
}

std::string PlaybackMeta::toJson() const { return metaToJson(*this).dump(); }

Recorder::Recorder()
: mSnapshotLevelChunks{},
  mSnapshotSubChunks{},
  mLastLocalHudItems(std::make_unique<HudItemCache>()) {
    if (auto level = playback::game::clientLevel()) {
        mMetadata.worldName = level->getLevelData().mLevelName;
    }
}

Recorder::~Recorder() = default;

void Recorder::start() {
    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer) {
        detail::getRecorderLogger().error("Recording requires a local player");
        return;
    }

    if (mState.load() == State::Paused) {
        mState = State::Recording;
        return;
    }

    auto& playback = playback::Playback::getInstance();
    if (playback.isReplayMode()) {
        mState = State::Idle;
        return;
    }

    if (mState.load() != State::Idle) {
        return;
    }

    // The pending recording still owns the pack worker that a new recording would replace, so it is saved first.
    if (hasPendingRecording()) {
        if (!savePendingRecording({})) {
            detail::getRecorderLogger().error(
                "Unable to save the finished recording; keeping it until it is saved or deleted"
            );
            return;
        }
        detail::getRecorderLogger().info("Saved the unnamed finished recording before starting a new one");
    }

    resetStateForNewRecording();
    mRecordedLocalPlayerId        = RecordedPlayerUniqueId;
    mRecordedLocalPlayerRuntimeId = detail::RecordedPlayerRuntimeId;
    mRecordedLocalPlayerUuid      = mce::UUID::random();
    if (auto error = mAsyncReplaySaver->getError()) {
        cancelRecording(*error);
        return;
    }

    if (!hookNetwork(true)) {
        cancelRecording("Required replay network hooks are unavailable");
        return;
    }

    mState = State::Recording;
    detail::getRecorderLogger().info("Recording started");
}

void Recorder::pause() {
    if (mState.load() != State::Recording) return;
    mState = State::Paused;
}

void Recorder::stop() {
    if (hasPendingRecording() && !savePendingRecording({})) {
        detail::getRecorderLogger().error(
            "Unsaved replay data was left at {}",
            core::util::pathToUtf8(mPendingRecordPath)
        );
        clearPendingRecording();
    }
    if (!closeRecording()) return;
    auto replayPath = finishSaver();
    if (replayPath.empty()) return;
    if (!exportRecording(replayPath, currentReplayTimestampName(), {})) {
        detail::getRecorderLogger().error("Failed to save replay data after recording stopped");
    }
}

void Recorder::discard() {
    auto const state = mState.load();
    if (state != State::Recording && state != State::Paused) return;
    detail::getRecorderLogger().info("Recording discarded");
    abortRecording();
}

bool Recorder::finishToPending() {
    if (hasPendingRecording()) return false;
    if (!closeRecording()) return false;
    auto replayPath = finishSaver();
    if (replayPath.empty()) return false;
    mPendingRecordPath    = std::move(replayPath);
    mPendingRecordingName = currentReplayTimestampName();
    mHasPendingRecording.store(true, std::memory_order_release);
    return true;
}

bool Recorder::savePendingRecording(std::string_view name) {
    if (!hasPendingRecording()) return false;
    auto const  first = name.find_first_not_of(" \t");
    auto const  last  = name.find_last_not_of(" \t");
    std::string trimmed =
        first == std::string_view::npos ? std::string{} : std::string(name.substr(first, last - first + 1));
    if (!exportRecording(mPendingRecordPath, trimmed.empty() ? mPendingRecordingName : trimmed, trimmed)) {
        detail::getRecorderLogger().error("Failed to save the finished recording");
        return false;
    }
    clearPendingRecording();
    return true;
}

void Recorder::discardPendingRecording() {
    if (!hasPendingRecording()) return;
    if (mPackWorker) {
        mPackWorker->cancel();
        mPackWorker.reset();
    }
    std::error_code ec;
    std::filesystem::remove_all(mPendingRecordPath, ec);
    if (ec) {
        detail::getRecorderLogger().error(
            "Failed to delete discarded replay data {}: {}",
            core::util::pathToUtf8(mPendingRecordPath),
            ec.message()
        );
    } else {
        detail::getRecorderLogger().info("Finished recording deleted");
    }
    clearPendingRecording();
}

void Recorder::clearPendingRecording() {
    mPendingRecordPath.clear();
    mPendingRecordingName.clear();
    mHasPendingRecording.store(false, std::memory_order_release);
}

bool Recorder::closeRecording() {
    State state = mState.exchange(State::Closing);
    if (state == State::Idle) {
        mState = State::Idle;
        return false;
    }
    if (state == State::Closing) {
        return false;
    }

    endTick(true);
    // endTick returns early without a local player, before it drops a rotation snapshot still in progress.
    discardRotationSnapshot();
    if (mState.load() != State::Closing) return false;
    if (mNeedsInitialSnapshot.load(std::memory_order_acquire)
        && !(mPendingDimensionSnapshot && !mMetadata.chunks.empty())) {
        auto reason = mSnapshotFailure.empty()
                        ? std::string("Recording stopped before the initial replay snapshot was ready")
                        : "Recording stopped without an initial replay snapshot: " + mSnapshotFailure;
        cancelRecording(reason);
        return false;
    }
    logRecordedGamePacketSummary();
    detail::getRecorderLogger().debug(
        "Recorded local view samples: rate={} ticks={}/{} samples={}",
        mLocalViewRate,
        mLocalViewTicks,
        mWrittenTicks,
        mLocalViewSamples
    );
    return true;
}

std::filesystem::path Recorder::finishSaver() {
    if (!mAsyncReplaySaver) {
        detail::getRecorderLogger().error("Failed to stop recording because replay saver is not initialized");
        mState = State::Idle;
        return {};
    }

    auto replayPath = mAsyncReplaySaver->finish();
    auto saverError = mAsyncReplaySaver->getError();
    mAsyncReplaySaver.reset();
    clearMemorySounds();
    mState = State::Idle;

    if (saverError || replayPath.empty()) {
        if (mPackWorker) {
            mPackWorker->cancel();
            mPackWorker.reset();
        }
        detail::getRecorderLogger().error(
            "Failed to save recording: {}",
            saverError.value_or("the replay saver did not return a completed recording path")
        );
        return {};
    }

    auto* thumbnailProvider = mThumbnailCaptureProvider.load(std::memory_order_acquire);
    if (!mThumbnailCaptureRequested || !thumbnailProvider
        || !thumbnailProvider->saveReplayThumbnail(replayPath / "icon.png")) {
        detail::getRecorderLogger().warn("Unable to save replay thumbnail for {}", core::util::pathToUtf8(replayPath));
    }
    return replayPath;
}

bool Recorder::exportRecording(
    std::filesystem::path const& replayPath,
    std::string const&           fileBaseName,
    std::string_view             metaName
) {
    auto            replayDir = utils::PathUtils::getReplaysDir();
    std::error_code ec;
    std::filesystem::create_directories(replayDir, ec);
    if (ec) {
        detail::getRecorderLogger().error("Error while trying to create replay folder: {}", ec.message());
        return false;
    }

    // Only one export at a time, so this one cannot pick the file name of a zip that is still being written.
    waitForExport();
    auto       outputPath    = replayDir / findAvailableReplayName(replayDir, fileBaseName);
    bool const completePacks = Playback::getInstance().getConfig().record.embedServerPacks;
    auto       packWorker    = std::move(mPackWorker);
    mExportThread            = std::jthread([replayPath,
                                  outputPath,
                                  completePacks,
                                  name       = std::string(metaName),
                                  packWorker = std::move(packWorker)]() mutable {
        auto const startedAt = std::chrono::steady_clock::now();
        try {
            if (packWorker) {
                packWorker->finish();
                packWorker.reset();
            }
            if (completePacks) (void)packs::completeServerPacks(replayPath);
            if (!ReplayExporter::exportReplay(replayPath, outputPath, name)) {
                detail::getRecorderLogger().error("Failed to save replay data after recording stopped");
                return;
            }
            detail::getRecorderLogger().info(
                "Exported replay {} in {:.1f} ms",
                core::util::pathToUtf8(outputPath.filename()),
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startedAt).count()
            );
        } catch (std::exception const& exception) {
            detail::getRecorderLogger().error(
                "Failed to save replay data after recording stopped: {}",
                exception.what()
            );
        } catch (...) {
            detail::getRecorderLogger().error("Failed to save replay data after recording stopped");
        }
    });
    return true;
}

void Recorder::waitForExport() {
    if (mExportThread.joinable()) mExportThread.join();
}

void Recorder::releaseWorkerPool() { mWorkerPool.reset(); }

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

void Recorder::logRecordedGamePacketSummary() const {
    std::scoped_lock lock(mPendingGamePacketsMutex);
    auto             count = [this](MinecraftPacketIds packetId) {
        auto const it = mRecordedGamePacketCounts.find(static_cast<int32_t>(packetId));
        return it == mRecordedGamePacketCounts.end() ? uint64_t{} : it->second;
    };
    detail::getRecorderLogger().debug(
        "Recorded timeline packet summary: AddActor={}, AddItemActor={}, RemoveActor={}, TakeItemActor={}, "
        "ActorEvent={}, LevelEvent={}, MobEquipment={}, MobArmorEquipment={}, SetActorData={}, UpdateBlock={}, "
        "UpdateBlockSynced={}, UpdateSubChunkBlocks={}, ChangeDimension={}, LevelChunk={}, SubChunk={}",
        count(MinecraftPacketIds::AddActor),
        count(MinecraftPacketIds::AddItemActor),
        count(MinecraftPacketIds::RemoveActor),
        count(MinecraftPacketIds::TakeItemActor),
        count(MinecraftPacketIds::ActorEvent),
        count(MinecraftPacketIds::LevelEvent),
        count(MinecraftPacketIds::PlayerEquipment),
        count(MinecraftPacketIds::MobArmorEquipment),
        count(MinecraftPacketIds::SetActorData),
        count(MinecraftPacketIds::UpdateBlock),
        count(MinecraftPacketIds::UpdateBlockSynced),
        count(MinecraftPacketIds::UpdateSubChunkBlocks),
        count(MinecraftPacketIds::ChangeDimension),
        count(MinecraftPacketIds::FullChunkData),
        count(MinecraftPacketIds::SubChunkPacket)
    );
}

void Recorder::resetStateForNewRecording() {
    mAsyncReplaySaver = std::make_unique<AsyncReplaySaver>();
    if (Playback::getInstance().getConfig().record.embedServerPacks) {
        mPackWorker = std::make_unique<packs::PackEmbedWorker>(mAsyncReplaySaver->getRecordPath());
    } else {
        mPackWorker.reset();
    }

    mMetadata.chunks.clear();
    mMetadata.totalTicks      = 0;
    mMetadata.schemaVersion   = PlaybackMeta::SchemaVersion;
    mMetadata.replayUuid      = uuidReplayName();
    mMetadata.gameVersion     = PlaybackMeta::currentGameVersion();
    mMetadata.protocolVersion = PlaybackMeta::currentProtocolVersion();
    mMetadata.storageVersion  = 1;
    mRecordingDimension.reset();
    discardRotationSnapshot();
    resetChunkSnapshot();
    resetSnapshotColumnCache();
    if (auto level = playback::game::clientLevel()) {
        mMetadata.worldName = level->getLevelData().mLevelName;
    }
    mChunkIndex                    = 0;
    mTicksInCurrentChunk           = 0;
    mWrittenTicks                  = 0;
    mLongestSnapshotStall          = {};
    mHasOpenChunk                  = false;
    mOpenChunkHasData              = false;
    mCurrentChunkForcePlaySnapshot = false;
    mThumbnailCaptureRequested     = false;
    mThumbnailRequestTick          = 0;
    mPendingDimensionSnapshot      = false;
    mNeedsInitialSnapshot          = true;
    mDimensionTransitionPending    = false;
    mDimensionTransitionTargetId   = 0;
    mLastEntityMovements.clear();
    discardLocalViewFrames();
    mLocalViewTicks   = 0;
    mLocalViewSamples = 0;
    mLocalViewRate    = configuration::clampLocalPlayerUpdatesPerSecond(
        Playback::getInstance().getConfig().record.localPlayerUpdatesPerSecond
    );
    mRecordedLocalPlayerId.reset();
    mRecordedLocalPlayerRuntimeId.reset();
    mRecordedLocalPlayerUuid.reset();
    mLastLocalPlayerDataPacket.reset();
    mLastLocalPlayerEquipmentPacket.reset();
    mLastLocalPlayerSwingTime.reset();
    mLocalFormOpen = false;
    mLastLocalHudPackets.fill(std::nullopt);
    mLastLocalHudItems->items.fill(ItemStack());
    mLastLocalSelectedSlot         = -1;
    mLastLocalAttributeValuesValid = false;
    mLastLocalGameTypeValue        = -1;
    mLastLocalGameTypePacket.reset();
    mLastLocalHeldMapIds.fill(std::nullopt);
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        mPendingGamePackets.clear();
        mDeferredCompletedChunks.clear();
        mRecordedGamePacketCounts.clear();
        // A registry built from the previous session's level must not be reused after a server change.
        if (mItemRegistrySource == ItemRegistrySource::Synthetic) {
            auto const itemRegistryId = static_cast<int32_t>(MinecraftPacketIds::ItemRegistryPacket);
            std::erase_if(mConfigurationPackets, [itemRegistryId](auto const& cached) {
                return cached.mPacketId == itemRegistryId;
            });
            mConfigurationPacketIndices.clear();
            for (size_t index = 0; index < mConfigurationPackets.size(); ++index) {
                mConfigurationPacketIndices.insert_or_assign(mConfigurationPackets[index].mPacketId, index);
            }
            mItemRegistrySource         = ItemRegistrySource::None;
            mItemRegistryItems          = 0;
            mItemRegistryCustom         = 0;
            mItemRegistryComponentBased = 0;
        }
    }
    {
        std::scoped_lock lock(mPendingPortableChunksMutex);
        mPendingPortableChunks.clear();
    }
    clearMemorySounds();
}

void Recorder::endTick(bool close) {
    const auto state = mState.load();
    if (state != State::Recording && state != State::Closing) return;

    if (mAsyncReplaySaver) {
        if (auto error = mAsyncReplaySaver->getError()) {
            failRecording("Replay saver failed: " + *error);
            return;
        }
    }

    // Keep the last completed chunk instead of forcing a snapshot of a dimension that is still loading.
    if (close && !mHasOpenChunk && mPendingDimensionSnapshot && !mMetadata.chunks.empty()) return;

    auto  clientInstance   = playback::game::clientInstance();
    auto* localPlayer      = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    bool  dimensionChanged = false;
    if (mRecordingDimension) {
        if (!localPlayer) {
            discardLocalViewFrames();
            if (!close && mDimensionTransitionPending.load(std::memory_order_acquire)) {
                if (mHasOpenChunk && (!flushGamePackets() || !flushMemorySounds() || !writeTickBoundary())) return;
                return;
            }
            if (close && mHasOpenChunk) {
                if (!flushGamePackets() || !flushMemorySounds() || !writeTickBoundary() || !finishCurrentChunk(true))
                    return;
                return;
            }
            if (!close && mPendingDimensionSnapshot) return;
            failRecording("The local player is unavailable while recording");
            return;
        }
        dimensionChanged = localPlayer->getDimensionId() != *mRecordingDimension;
    }

    // A rotation snapshot belongs to the chunk being finished. An initial snapshot still in slices has to survive a
    // close, or stopping during that first second would throw the recording away.
    if (dimensionChanged || (close && !(mRotationJob && mRotationJob->initial))) discardRotationSnapshot();

    if (dimensionChanged) {
        auto const currentDimensionId = localPlayer->getDimensionId();
        auto const previousDimension  = *mRecordingDimension;

        // Destination chunks can arrive on the same tick as ChangeDimension; hold them for the new dimension instead
        // of flushing them into the old chunk or dropping them with a superseded dimension.
        std::vector<PlaybackSerializedGamePacket> newDimensionPackets;
        std::vector<DeferredCompletedChunk>       newDimensionDeferred;
        {
            std::scoped_lock                          lock(mPendingGamePacketsMutex);
            std::vector<PlaybackSerializedGamePacket> oldDimensionPackets;
            std::vector<DeferredCompletedChunk>       oldDimensionDeferred;
            oldDimensionPackets.reserve(mPendingGamePackets.size());
            size_t deferredIndex             = 0;
            bool   seenTargetChangeDimension = false;
            for (auto& pending : mPendingGamePackets) {
                bool belongsToNewDimension = seenTargetChangeDimension;
                if (!seenTargetChangeDimension
                    && pending.mPacketId == static_cast<int32_t>(MinecraftPacketIds::ChangeDimension)) {
                    auto                 packet = MinecraftPackets::createPacket(MinecraftPacketIds::ChangeDimension);
                    ReadOnlyBinaryStream input(pending.mPayload, false);
                    if (packet && packet->read(input) && input.ensureReadCompleted()
                        && *static_cast<ChangeDimensionPacket const&>(*packet).mDimensionId == currentDimensionId) {
                        seenTargetChangeDimension = true;
                        belongsToNewDimension     = true;
                    }
                }
                if (pending.mPacketId == DeferredChunkPacketId) {
                    if (deferredIndex < mDeferredCompletedChunks.size()) {
                        auto& deferred        = mDeferredCompletedChunks[deferredIndex];
                        belongsToNewDimension = belongsToNewDimension || deferred.dimensionId == currentDimensionId;
                        if (belongsToNewDimension) newDimensionDeferred.push_back(std::move(deferred));
                        else oldDimensionDeferred.push_back(std::move(deferred));
                    }
                    ++deferredIndex;
                } else if (!belongsToNewDimension
                           && pending.mPacketId == static_cast<int32_t>(MinecraftPacketIds::FullChunkData)) {
                    auto                 packet = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
                    ReadOnlyBinaryStream input(pending.mPayload, false);
                    if (packet && packet->read(input)) {
                        belongsToNewDimension =
                            *static_cast<LevelChunkPacket const&>(*packet).mDimensionId == currentDimensionId;
                    }
                } else if (!belongsToNewDimension
                           && pending.mPacketId == static_cast<int32_t>(MinecraftPacketIds::SubChunkPacket)) {
                    auto                 packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
                    ReadOnlyBinaryStream input(pending.mPayload, false);
                    if (packet && packet->read(input)) {
                        belongsToNewDimension =
                            *static_cast<SubChunkPacket const&>(*packet).mDimensionType == currentDimensionId;
                    }
                }
                if (belongsToNewDimension) newDimensionPackets.push_back(std::move(pending));
                else oldDimensionPackets.push_back(std::move(pending));
            }
            mPendingGamePackets      = std::move(oldDimensionPackets);
            mDeferredCompletedChunks = std::move(oldDimensionDeferred);
        }

        if (mHasOpenChunk) {
            // The local player is already in the new dimension, so flush only the old-dimension packets and close the
            // old chunk without writing new-dimension player/entity/camera samples into its tail.
            discardLocalViewFrames();
            if (!flushGamePackets() || !flushMemorySounds() || !writeTickBoundary() || !finishCurrentChunk(close)) {
                return;
            }
        } else {
            // The superseded dimension has no snapshot. Its queued actions must not leak into the next one.
            discardLocalViewFrames();
            {
                std::scoped_lock lock(mPendingGamePacketsMutex);
                mPendingGamePackets.clear();
                mDeferredCompletedChunks.clear();
            }
            {
                std::scoped_lock lock(mPendingMemorySoundsMutex);
                for (auto const& sound : mPendingMemorySounds) {
                    if (!sound.blob.empty()) mSavedMemorySounds.erase(sound.contentHash);
                }
                mPendingMemorySounds.clear();
            }
        }
        {
            std::scoped_lock lock(mPendingPortableChunksMutex);
            mPendingPortableChunks.erase(game::compat::dimensionIdValue(previousDimension));
        }
        if (close) return;

        if (!newDimensionPackets.empty()) {
            std::scoped_lock lock(mPendingGamePacketsMutex);
            newDimensionPackets.insert(
                newDimensionPackets.end(),
                std::make_move_iterator(mPendingGamePackets.begin()),
                std::make_move_iterator(mPendingGamePackets.end())
            );
            newDimensionDeferred.insert(
                newDimensionDeferred.end(),
                std::make_move_iterator(mDeferredCompletedChunks.begin()),
                std::make_move_iterator(mDeferredCompletedChunks.end())
            );
            mPendingGamePackets      = std::move(newDimensionPackets);
            mDeferredCompletedChunks = std::move(newDimensionDeferred);
        }

        // The new dimension has no columns yet, so defer the snapshot to the retrying initial-snapshot path.
        mRecordingDimension       = currentDimensionId;
        mNeedsInitialSnapshot     = true;
        mPendingDimensionSnapshot = true;
        mDimensionEnteredAt       = std::chrono::steady_clock::now();

        bool const reachedRequestedDimension =
            !mDimensionTransitionPending.load(std::memory_order_acquire)
            || currentDimensionId == mDimensionTransitionTargetId.load(std::memory_order_acquire);
        if (reachedRequestedDimension) {
            mDimensionTransitionPending  = false;
            mDimensionTransitionTargetId = 0;
        }
        return;
    }

    bool const rotationDue =
        !close && !mNeedsInitialSnapshot.load() && mHasOpenChunk && mTicksInCurrentChunk + 1 >= RECORD_CHUNK_TICKS;

    // The terrain is serialized in bounded slices over the next ticks, which keep going into the current chunk.
    bool rotateChunk = false;
    if (rotationDue && !mRotationJob) {
        auto launched = launchRotationSnapshot(detail::ChunkRotationBarrierTimeout);
        if (launched == SnapshotCaptureResult::Failed) {
            detail::getRecorderLogger().error("Replay snapshot launch failed: {}", mSnapshotFailure);
            failRecording(mSnapshotFailure.empty() ? "Unable to prepare the replay chunk snapshot" : mSnapshotFailure);
            return;
        }
    } else if (rotationDue) {
        bool const drained = runRotationSlice();
        bool const capped  = mRotationJob->slices >= ROTATION_JOB_MAX_SLICES;
        // The slice that finishes the background pass already used this tick's budget. The final pass starts next tick.
        if (!mRotationJob->finalPass && drained && !capped) {
            auto const begun = beginSnapshotFinalPass();
            if (begun == SnapshotCaptureResult::Failed) {
                detail::getRecorderLogger().error("Replay snapshot final pass failed: {}", mSnapshotFailure);
                failRecording(
                    mSnapshotFailure.empty() ? "Unable to prepare the replay chunk snapshot" : mSnapshotFailure
                );
                return;
            }
        } else {
            rotateChunk = mRotationJob->finalPass ? (drained || capped) : capped;
        }
    }

    if (rotateChunk) {
        auto                                captureStart = std::chrono::steady_clock::now();
        std::chrono::steady_clock::duration barrierWait{};
        auto                                captureResult = finishRotationSnapshot(barrierWait);
        auto                                elapsed       = std::chrono::steady_clock::now() - captureStart;

        if (captureResult == SnapshotCaptureResult::Failed) {
            detail::getRecorderLogger().error(
                "Replay snapshot capture failed after {:.3f} ms: {}",
                std::chrono::duration<double, std::milli>(elapsed).count(),
                mSnapshotFailure
            );
            failRecording(mSnapshotFailure.empty() ? "Unable to prepare the replay chunk snapshot" : mSnapshotFailure);
            return;
        }

        if (captureResult == SnapshotCaptureResult::Success) {
            if (!writeLocalPlayerState() || !flushGamePackets() || !flushMemorySounds() || !writeEntityMovements()
                || !writeLocalCameraOffset() || !writeLocalViewSamples() || !writeTickBoundary()
                || !finishCurrentChunk(false) || !writeSnapshot() || !commitChunkSnapshot(elapsed, barrierWait)) {
                return;
            }
            return;
        }
    }

    if (!writeInitialSnapshotIfNeeded() || !writeLocalPlayerState() || !flushGamePackets() || !flushMemorySounds()
        || !writeEntityMovements() || !writeLocalCameraOffset() || !writeLocalViewSamples() || !writeTickBoundary()) {
        return;
    }
    if (close && !finishCurrentChunk(true)) return;
}

bool Recorder::finishCurrentChunk(bool close) {
    if (!mHasOpenChunk || !mOpenChunkHasData) return true;

    std::string chunkName = "chunk_" + std::to_string(mChunkIndex) + ".bin";

    PlaybackChunkMeta chunkMeta;
    chunkMeta.duration          = mTicksInCurrentChunk;
    chunkMeta.forcePlaySnapshot = mCurrentChunkForcePlaySnapshot;
    mMetadata.chunks.insert_or_assign(chunkName, chunkMeta);
    mMetadata.totalTicks = mWrittenTicks;

    if (!mAsyncReplaySaver) {
        failRecording("Replay saver is not initialized while finishing a replay chunk");
        return false;
    }

    if (!mAsyncReplaySaver->writeReplayChunk(chunkName, mMetadata.toJson())) {
        auto error = mAsyncReplaySaver->getError();
        failRecording(error.value_or("Unable to queue a replay chunk for writing"));
        return false;
    }

    ++mChunkIndex;
    mTicksInCurrentChunk           = 0;
    mHasOpenChunk                  = false;
    mOpenChunkHasData              = false;
    mCurrentChunkForcePlaySnapshot = false;

    if (!close) {
        mNeedsInitialSnapshot = true;
    }
    return true;
}

bool Recorder::flushMemorySounds() {
    if (!mAsyncReplaySaver) {
        failRecording("Replay saver is not initialized while writing memory sounds");
        return false;
    }

    std::vector<AsyncReplaySaver::MemorySoundEvent> pending;
    {
        std::scoped_lock lock(mPendingMemorySoundsMutex);
        if (mPendingMemorySounds.empty()) return true;
        pending.swap(mPendingMemorySounds);
    }

    if (mAsyncReplaySaver->writeMemorySounds(std::move(pending))) return true;

    auto error = mAsyncReplaySaver->getError();
    failRecording(error.value_or("Unable to queue memory sounds"));
    return false;
}

void Recorder::clearMemorySounds() {
    std::scoped_lock lock(mPendingMemorySoundsMutex);
    mPendingMemorySounds.clear();
    mSavedMemorySounds.clear();
}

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
    if (!data || dataSize == 0) return;
    if (mState.load(std::memory_order_acquire) != State::Recording) return;

    constexpr uint64_t FnvOffsetBasis     = 14695981039346656037ULL;
    constexpr uint64_t FnvPrime           = 1099511628211ULL;
    constexpr size_t   MaxSoundNameLength = 65536;
    constexpr size_t   MaxPendingSounds   = 4096;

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

    if (soundName.size() > MaxSoundNameLength) {
        soundName = soundName.substr(0, MaxSoundNameLength);
    }

    std::scoped_lock lock(mPendingMemorySoundsMutex);
    if (mState.load(std::memory_order_acquire) != State::Recording) return;
    if (mPendingMemorySounds.size() >= MaxPendingSounds) return;

    AsyncReplaySaver::MemorySoundEvent event;
    event.contentHash          = hash;
    event.soundName.assign(soundName);
    event.is3D                 = is3D;
    event.minDistance          = minDistance;
    event.maxDistance          = maxDistance;
    event.volume               = volume;
    event.pitch                = pitch;
    event.useLegacyMaxDistance = useLegacyMaxDistance;
    event.isTTS                = isTTS;
    if (mSavedMemorySounds.insert(hash).second) {
        event.blob.assign(data, dataSize);
    }
    mPendingMemorySounds.push_back(std::move(event));
}

void Recorder::failRecording(std::string_view reason) { cancelRecording(reason); }

void Recorder::cancelRecording(std::string_view reason) {
    detail::getRecorderLogger().error("Recording cancelled: {}", reason);
    abortRecording();
}

void Recorder::abortRecording() {
    if (mPackWorker) {
        mPackWorker->cancel();
        mPackWorker.reset();
    }
    if (mAsyncReplaySaver) {
        mAsyncReplaySaver->cancel();
        mAsyncReplaySaver.reset();
    }

    mState                       = State::Idle;
    mNeedsInitialSnapshot        = true;
    mPendingDimensionSnapshot    = false;
    mDimensionTransitionPending  = false;
    mDimensionTransitionTargetId = 0;
    discardRotationSnapshot();
    resetChunkSnapshot();
    resetSnapshotColumnCache();
    mLastEntityMovements.clear();
    mRecordedLocalPlayerId.reset();
    mRecordedLocalPlayerRuntimeId.reset();
    mRecordedLocalPlayerUuid.reset();
    mLastLocalPlayerDataPacket.reset();
    mLastLocalPlayerEquipmentPacket.reset();
    mLastLocalPlayerSwingTime.reset();
    mLocalFormOpen = false;
    mLastLocalHudPackets.fill(std::nullopt);
    mLastLocalHudItems->items.fill(ItemStack());
    mLastLocalSelectedSlot         = -1;
    mLastLocalAttributeValuesValid = false;
    mLastLocalGameTypeValue        = -1;
    mLastLocalGameTypePacket.reset();
    mLastLocalHeldMapIds.fill(std::nullopt);
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        mPendingGamePackets.clear();
        mDeferredCompletedChunks.clear();
    }
    {
        std::scoped_lock lock(mPendingPortableChunksMutex);
        mPendingPortableChunks.clear();
    }
    clearMemorySounds();
}

} // namespace playback::record
