#pragma once

#include "playback/platform/windows/replay/WindowsReplayContext.h"
#include "playback/ports/NativeReplayPorts.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

class ClientInstance;
class CompoundTag;
class ItemRegistryPacket;
class ResourcePackStackPacket;
class ResourcePacksInfoPacket;
class StartGamePacket;
struct DimensionArguments;
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
struct ServerBlockProperty;
#endif

namespace playback::platform::windows::replay {

class WindowsNativeWorldLaunch final : public ports::INativeWorldLaunch {
public:
    explicit WindowsNativeWorldLaunch(WindowsReplayContext& context);
    void setOnRestoreSeekRequested(std::function<void(uint64_t)> callback);

    [[nodiscard]] bool                            isWorldLaunchReady() const noexcept override;
    [[nodiscard]] bool                            areResourcePacksReady() const noexcept override;
    [[nodiscard]] ports::ServerResourcePackStatus replayResourcePackStatus() const noexcept override;

    [[nodiscard]] bool enterReplayWorld(core::replay::ReplayWorldSpec const& spec, std::string* error) override;
    void               leaveReplayWorld() override;
    void               sweepOrphanWorldsIfIdle() override;
    [[nodiscard]] bool mountReplayResourcePacks(
        std::filesystem::path const& replayFile,
        ConfigurationPackets         packets,
        std::string*                 error
    ) override;
    [[nodiscard]] bool disableReplayResourcePacks(std::string* error) override;
    [[nodiscard]] bool prepareStartGame(ConfigurationPackets packets, std::string* error) override;
    [[nodiscard]] bool prepareRecordedBlockRegistry(ConfigurationPackets packets, std::string* error) override;
    [[nodiscard]] bool prepareRecordedItemRegistry(ConfigurationPackets packets, std::string* error) override;
    void               prepareCustomDimensions(
                      ConfigurationPackets                                   configPackets,
                      std::span<core::format::PlaybackSnapshotContext const> snapshotContexts
                  ) override;
    [[nodiscard]] bool
    schedulePendingReload(std::filesystem::path const& filePath, int restoreTick, std::string* error) override;
    [[nodiscard]] bool                          hasPendingReload() const noexcept override;
    [[nodiscard]] ports::NativeWorldLaunchState observeWorldLaunchState() const noexcept override;
    void                                        cancelPendingWorldLaunch() override;
    void                                        tickWorldLaunch() override;

    // Windows hook bridge and session teardown.
    void                                          onLevelStartJoin();
    void                                          onLevelJoinCancelled();
    void                                          onLevelJoined(Player& player);
    void                                          onLevelExit();
    void                                          configureReplayDimension(DimensionArguments& args) const;
    void                                          tryFinalizeWorldCleanup();
    [[nodiscard]] bool                            isReplayWorldCleanupPending() const noexcept;
    [[nodiscard]] ports::ServerResourcePackStatus serverResourcePackStatus() const noexcept;
    [[nodiscard]] std::shared_ptr<ResourcePacksInfoPacket const> getReplayResourcePacksInfo() const;
    [[nodiscard]] std::shared_ptr<ResourcePackStackPacket const> getReplayResourcePackStack() const;
    void                                                         applyRecordedBlockRegistry();
    [[nodiscard]] bool                                           hasRecordedItemRegistry() const noexcept;
    [[nodiscard]] std::shared_ptr<ItemRegistryPacket const>      takeRecordedItemRegistry();
    void logRecordedItemRegistryApplied(ItemRegistryPacket const& packet) const;
    void setMinecraftScreenModel(std::shared_ptr<MinecraftScreenModel> const& model);
    void resetForSessionEnd();

private:
    // Launch / hooks. Shared level identity, player and network handles live in the context.
    WindowsReplayContext&         mContext;
    std::atomic<bool>             mReplayFailed{false};
    std::function<void(uint64_t)> mOnRestoreSeekRequested;

    // Cleanup / reload. A queued reload survives teardown of the outgoing world.
    using Clock                             = std::chrono::steady_clock;
    static constexpr auto kLeaveTimeout     = std::chrono::seconds(30);
    static constexpr auto kDeleteTimeout    = std::chrono::seconds(30);
    static constexpr auto kOrphanRetryDelay = std::chrono::minutes(1);
    enum class CleanupState : uint8_t { None, WaitingForExit, ReadyToDelete, DeleteIssued };

    struct PendingReloadState {
        std::filesystem::path            replayPath;
        std::optional<Clock::time_point> cleanupFinishedAt;
        std::optional<Clock::time_point> lastPopAt;
    };

    void               setCleanupState(CleanupState state) noexcept;
    void               advanceWorldDeletion(ClientInstance& client);
    void               deferWorldCleanup(std::string_view reason);
    void               finishWorldCleanup();
    void               clearPendingReloadState() noexcept;
    [[nodiscard]] bool tryStartPendingReload(ClientInstance& client);

    std::atomic<CleanupState>                          mCleanupState{CleanupState::None};
    Clock::time_point                                  mCleanupDeadline{};
    Clock::time_point                                  mNextOrphanSweep{};
    std::unordered_map<std::string, Clock::time_point> mDeferredWorlds;
    std::optional<PendingReloadState>                  mPendingReload;
    std::optional<int>                                 mPendingRestoreTickAfterReload;

    // Packs / registries. The block property representation varies between SDK versions.
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
    using RecordedBlockProperty = ServerBlockProperty;
#else
    using RecordedBlockProperty = std::pair<std::string, CompoundTag>;
#endif

    void        releaseReplayResourcePacks();
    std::size_t preloadRecordedBlockGeometry(std::vector<RecordedBlockProperty> const& properties);
    std::size_t injectRecordedBlockMaterialComponents(std::vector<RecordedBlockProperty> const& properties);

    std::filesystem::path                                       mReplayFilePath;
    std::atomic<std::shared_ptr<ResourcePacksInfoPacket const>> mReplayResourcePacksInfo{nullptr};
    std::atomic<std::shared_ptr<ResourcePackStackPacket const>> mReplayResourcePackStack{nullptr};
    bool                                                        mReplayCachedResourcePacksLoaded{false};
    std::optional<std::filesystem::path>                        mMountedReplayPacks;
    bool                                                        mReplayHasServerResourcePacks{false};
    bool                                                        mLoadedWithServerResourcePacksDisabled{false};
    std::atomic<ports::ServerResourcePackStatus> mServerResourcePackStatus{ports::ServerResourcePackStatus::None};

    // Two loading hooks can apply the block registry concurrently. Decode items only on the item packet hook.
    std::recursive_mutex                   mRecordedBlockRegistryMutex;
    std::shared_ptr<StartGamePacket const> mReplayStartGame;
    bool                                   mRecordedBlockRegistryApplied{false};
    mutable std::mutex                     mReplayItemRegistryMutex;
    std::string                            mReplayItemRegistryPayload;
    std::atomic<bool>                      mRecordedItemRegistryApplied{false};

    // Custom dimensions. Publish the immutable profile through mContext.dimensionProfile.
    static void extractRecordedCustomDimensions(
        ConfigurationPackets                                     packets,
        ReplayDimensionProfile&                                  profile,
        std::vector<core::replay::RecordedDimensionDataPayload>& outPayloads
    );
    void        applyRecordedDimensionDataToClient();
    static void registerCustomDimension(
        Level&                                                 level,
        ReplayDimensionProfile::RecordedCustomDimension const& custom,
        std::string_view                                       side
    );

    std::vector<core::replay::RecordedDimensionDataPayload> mReplayDimensionDataPayloads;
};

} // namespace playback::platform::windows::replay
